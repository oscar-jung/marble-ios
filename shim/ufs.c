/*
 * Page 6: can we talk to the internal UFS that ABL booted from? READ-ONLY.
 *
 * Adapted from ios-sweet's shim/ufs.c (MIT, dipa-studio): runs with the MMU
 * off (all memory is Device, so DMA is coherent without cache maintenance),
 * dumps the UFSHCI registers ABL left behind and, if the host is enabled and
 * the link is up, points the transfer request list at our own buffers and
 * issues only TEST UNIT READY, READ CAPACITY(10) and READ(10). The register
 * writes below (UTRLRSR, UTRLBA, doorbell) are controller state, which
 * Android's driver resets on the next boot anyway.
 *
 * marble additions: capacity of every LUN (Qualcomm splits the device into
 * several LUNs; sda = LUN 0 has userdata), UFSHCI version and the 64-bit
 * addressing capability the XNU driver needs for DMA above 4 GiB.
 *
 * Writes: WRITE(10) exists for exactly two guarded paths at the end of this
 * file, both off unless asked for on the command line: shim.writetest=NAME
 * (rewrite one block of a partition and put it back) and shim.gptwrite=yes
 * (replace LUN 0's GPT with the one packed in the initrd, docs/gpt-plan.md).
 * Nothing else issues a data-out command.
 *
 * Register layout and descriptor formats: JEDEC UFSHCI (JESD223).
 */
#include <stdint.h>
#include "board.h"
#include "console.h"
#include "shim.h"

#ifdef UFS_BASE

#define REG_CAP		0x00
#define REG_VER		0x08
#define REG_IS		0x20
#define REG_HCS		0x30
#define REG_HCE		0x34
#define REG_UTRLBA	0x50
#define REG_UTRLBAU	0x54
#define REG_UTRLDBR	0x58
#define REG_UTRLCLR	0x5c
#define REG_UTRLRSR	0x60

#define HCS_DP		(1u << 0)
#define HCS_UTRLRDY	(1u << 1)
#define CAP_64AS	(1u << 24)

#define BLOCK		4096u
#define MAX_LUN		8

/* Plain 32-bit accesses (no writeback forms). */
static inline uint32_t ufs_rd(uint32_t off)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(UFS_BASE + off) : "memory");
	return v;
}

static inline void ufs_wr(uint32_t off, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" : : "r"(v), "r"(UFS_BASE + off) : "memory");
}

struct utrd {
	uint32_t dw0;		/* [31:28] CT, [26:25] DD, [24] I */
	uint32_t dw1;
	uint32_t dw2;		/* [7:0] OCS */
	uint32_t dw3;
	uint32_t ucdba;		/* command descriptor base, 128-byte aligned */
	uint32_t ucdbau;
	uint32_t resp;		/* [31:16] response UPIU offset, [15:0] length (DWORDs) */
	uint32_t prdt;		/* [31:16] PRDT offset, [15:0] entries */
};

struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;	/* dbc = byte count - 1 */
	} prdt[1];
};

static struct utrd utrl[32] __attribute__((aligned(1024)));
static struct ucd ucd __attribute__((aligned(128)));
static uint8_t data[2 * BLOCK] __attribute__((aligned(4096)));
static uint8_t ents[32 * BLOCK] __attribute__((aligned(4096)));	/* up to 1024 GPT entries */
#define DUMP_CHUNK	(64u * BLOCK)	/* 256 KiB: the most one PRDT entry can describe */
static uint8_t dump_buf[DUMP_CHUNK] __attribute__((aligned(4096)));
static int ufs_ready;			/* page_ufs got a good TUR on LUN 0 */

/* Sense data of the last CHECK CONDITION (response UPIU: length at 30, fixed-format data at 32). */
static uint8_t sense_key, sense_asc, sense_ascq, sense_len;

static void zero(void *p, unsigned n)
{
	volatile uint8_t *b = p;

	for (unsigned i = 0; i < n; i++)
		b[i] = 0;
}

static uint32_t be32p(const volatile uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint64_t le64p(const volatile uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static uint32_t le32p(const volatile uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

/* One SCSI command in slot 0: data-in, data-out (out = 1) or none. 0 = success, else the failing stage. */
static uint32_t scsi_xfer(uint8_t lun, const uint8_t *cdb, unsigned cdb_len, void *buf, uint32_t len,
    int out, uint32_t *ocs_out, uint32_t *status_out)
{
	static uint8_t tag;

	zero(&utrl[0], sizeof(utrl[0]));
	zero(&ucd, sizeof(ucd));
	ucd.cmd[0] = 0x01;			/* transaction type: COMMAND */
	ucd.cmd[1] = !len ? 0x00 : out ? 0x20 : 0x40;	/* flags: W (data out) / R (data in) */
	ucd.cmd[2] = lun;
	ucd.cmd[3] = ++tag;
	ucd.cmd[12] = len >> 24;
	ucd.cmd[13] = len >> 16;
	ucd.cmd[14] = len >> 8;
	ucd.cmd[15] = len;
	for (unsigned i = 0; i < cdb_len; i++)
		ucd.cmd[16 + i] = cdb[i];

	uintptr_t ucd_pa = (uintptr_t)&ucd;
	/* UFS storage; data direction 1 = host->device, 2 = device->host */
	utrl[0].dw0 = (1u << 28) | ((!len ? 0u : out ? 1u : 2u) << 25) | (1u << 24);
	utrl[0].dw2 = 0x0f;			/* OCS: invalid until the host writes it */
	utrl[0].ucdba = (uint32_t)ucd_pa;
	utrl[0].ucdbau = (uint32_t)(ucd_pa >> 32);
	utrl[0].resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uintptr_t buf_pa = (uintptr_t)buf;
		ucd.prdt[0].addr_lo = (uint32_t)buf_pa;
		ucd.prdt[0].addr_hi = (uint32_t)(buf_pa >> 32);
		ucd.prdt[0].dbc = len - 1;
		utrl[0].prdt = (1024u / 4) << 16 | 1;
	}
	dsb();

	ufs_wr(REG_UTRLDBR, 1);
	uint64_t end = ticks() + rsr("cntfrq_el0");	/* 1 s */
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (ticks() > end) {
			ufs_wr(REG_UTRLCLR, ~1u);	/* clear slot 0 (write 0 to its bit) */
			return 1;
		}
	}
	dsb();
	*ocs_out = utrl[0].dw2 & 0xff;
	*status_out = ucd.resp[7];
	sense_len = ucd.resp[31];
	sense_key = sense_asc = sense_ascq = 0;
	if (ucd.resp[7] == 2 && sense_len >= 14) {
		sense_key = ucd.resp[32 + 2] & 0xf;
		sense_asc = ucd.resp[32 + 12];
		sense_ascq = ucd.resp[32 + 13];
	}
	if (*ocs_out)
		return 2;
	if (ucd.resp[0] != 0x21)		/* RESPONSE UPIU */
		return 3;
	return *status_out ? 4 : 0;
}

static uint32_t scsi(uint8_t lun, const uint8_t *cdb, unsigned cdb_len, void *buf, uint32_t len,
    uint32_t *ocs_out, uint32_t *status_out)
{
	return scsi_xfer(lun, cdb, cdb_len, buf, len, 0, ocs_out, status_out);
}

static uint32_t read_blocks(uint8_t lun, uint32_t lba, uint32_t count, void *buf)
{
	uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	uint32_t ocs, st;

	return scsi(lun, cdb, sizeof(cdb), buf, count * BLOCK, &ocs, &st);
}

static const char *fs_type(uint8_t lun, uint32_t lba)
{
	if (read_blocks(lun, lba, 1, data))
		return "READ ERROR";
	const volatile uint8_t *sb = data + 1024;
	if (sb[0] == 0x10 && sb[1] == 0x20 && sb[2] == 0xf5 && sb[3] == 0xf2)
		return "F2FS";
	if (sb[56] == 0x53 && sb[57] == 0xef)
		return "EXT4";
	if (data[0] == 'A' && data[1] == 'N' && data[2] == 'D')
		return "ANDROID BOOT IMG";
	return "OTHER";
}

static void gpt(uint8_t lun, int show_all)
{
	uint32_t rc = read_blocks(lun, 0, 2, data);

	if (rc) {
		con_printf("LUN%u GPT READ RC=%u", lun, rc);
		return;
	}
	const volatile uint8_t *h = data + BLOCK;
	if (!(h[0] == 'E' && h[1] == 'F' && h[2] == 'I' && h[3] == ' ' && h[4] == 'P' && h[5] == 'A')) {
		con_printf("LUN%u: NO GPT HEADER AT LBA 1", lun);
		return;
	}
	uint32_t elba = (uint32_t)le64p(h + 72), nent = le32p(h + 80), esz = le32p(h + 84);
	if (esz != 128 || nent > sizeof(ents) / 128) {
		con_printf("LUN%u GPT: %u ENTRIES OF %u B (UNSUPPORTED)", lun, nent, esz);
		return;
	}
	uint32_t blocks = (nent * 128 + BLOCK - 1) / BLOCK;
	if (read_blocks(lun, elba, blocks, ents)) {
		con_printf("LUN%u GPT ENTRIES READ ERROR", lun);
		return;
	}
	int used = 0;
	for (uint32_t i = 0; i < nent; i++)
		used += le64p(ents + i * 128 + 32) != 0;
	con_printf("LUN%u GPT: %d PARTITIONS%s", lun, used, show_all ? "" : " (>= 64 MIB SHOWN)");
	for (uint32_t i = 0; i < nent; i++) {
		const volatile uint8_t *e = ents + i * 128;
		uint64_t first = le64p(e + 32), last = le64p(e + 40);
		if (!first)
			continue;
		uint64_t mib = (last - first + 1) >> 8;
		if (!show_all && mib < 64)
			continue;
		char name[24];
		int c = 0;
		for (; c < 23; c++) {
			uint8_t ch = e[56 + 2 * c];
			if (!ch)
				break;
			name[c] = (ch >= 32 && ch < 127) ? (char)ch : '?';
		}
		name[c] = 0;
		int interesting = mib >= 1024;
		con_printf(" %-20s LBA %8lX %7lu MIB%s%s", name, first, mib, interesting ? " " : "",
			   interesting ? fs_type(lun, (uint32_t)first) : "");
	}
}

/* GPT lookup by name on a LUN: first block and block count (4 KiB). 0 = found. */
static int gpt_find(uint8_t lun, const char *want, uint64_t *first, uint64_t *count)
{
	if (read_blocks(lun, 0, 2, data))
		return -1;
	const volatile uint8_t *h = data + BLOCK;
	if (!(h[0] == 'E' && h[1] == 'F' && h[2] == 'I' && h[3] == ' '))
		return -1;
	uint32_t elba = (uint32_t)le64p(h + 72), nent = le32p(h + 80), esz = le32p(h + 84);
	if (esz != 128 || nent > sizeof(ents) / 128 ||
	    read_blocks(lun, elba, (nent * 128 + BLOCK - 1) / BLOCK, ents))
		return -1;
	for (uint32_t i = 0; i < nent; i++) {
		const volatile uint8_t *e = ents + i * 128;
		int c = 0;
		for (; want[c]; c++)
			if (e[56 + 2 * c] != (uint8_t)want[c] || e[57 + 2 * c])
				break;
		if (want[c] || e[56 + 2 * c])
			continue;
		*first = le64p(e + 32);
		*count = le64p(e + 40) - *first + 1;
		return 0;
	}
	return -1;
}

void page_ufs(void);

/*
 * Stream a whole LUN-0 partition to the host over the USB log channel:
 * a text line "MARBLE-DUMP-BEGIN <name> <bytes>", then exactly <bytes> raw
 * bytes, then "MARBLE-DUMP-END". Host: tools/usbdump.py. Reads only.
 */
static void dump_range(const char *name, uint64_t first, uint64_t count)
{
	con_printf("DUMP: %s LBA %lX, %lu BLOCKS (%lu MIB)", name, first, count, count >> 8);
	con_printf("MARBLE-DUMP-BEGIN %s %lu", name, count * BLOCK);
	usb_flush(5000);
	usb_set_raw(1);
	uint64_t t0 = ticks();
	uint32_t errors = 0;
	for (uint64_t done = 0; done < count;) {
		uint32_t n = count - done > 64 ? 64 : (uint32_t)(count - done);
		if (read_blocks(0, (uint32_t)(first + done), n, dump_buf)) {
			errors++;
			zero(dump_buf, n * BLOCK);	/* keep the stream length; reported below */
		}
		if (usb_send(dump_buf, n * BLOCK))
			break;
		done += n;
	}
	usb_set_raw(0);
	uint64_t ms = (ticks() - t0) / (rsr("cntfrq_el0") / 1000);
	con_printf("MARBLE-DUMP-END %s READ ERRORS %u, %lu MS (%lu KIB/S)", name, errors, ms,
		   ms ? (count * BLOCK / 1024) * 1000 / ms : 0);
}

/*
 * shim.dump=gpt: LUN 0's two GPT areas, as "gpt-primary" (LBA 0 up to the
 * first usable LBA: protective MBR, header, entries) and "gpt-backup" (after
 * the last usable LBA up to the backup header). The header fields go to
 * the log first. Read only (docs/gpt-plan.md step 1).
 */
static void dump_gpt(void)
{
	if (read_blocks(0, 0, 2, data)) {
		con_printf("DUMP GPT: LBA 0-1 READ ERROR");
		return;
	}
	const volatile uint8_t *h = data + BLOCK;
	if (!(h[0] == 'E' && h[1] == 'F' && h[2] == 'I' && h[3] == ' ')) {
		con_printf("DUMP GPT: NO HEADER AT LBA 1");
		return;
	}
	uint64_t my = le64p(h + 24), alt = le64p(h + 32), fu = le64p(h + 40), lu = le64p(h + 48);
	uint64_t elba = le64p(h + 72);
	uint32_t nent = le32p(h + 80), esz = le32p(h + 84);
	con_printf("GPT HDR: REV %08X SIZE %u MY %lu ALT %lu FIRST USABLE %lu LAST USABLE %lu",
		   le32p(h + 8), le32p(h + 12), my, alt, fu, lu);
	con_printf("GPT HDR: ENTRIES AT %lu, %u x %u B, HDR CRC %08X, ENTRY CRC %08X",
		   elba, nent, esz, le32p(h + 16), le32p(h + 88));
	if (my != 1 || fu < 2 || fu > 64 || alt <= lu || alt - lu > 64) {
		con_printf("DUMP GPT: UNEXPECTED LAYOUT, NOT DUMPED");
		return;
	}
	dump_range("gpt-primary", 0, fu);
	dump_range("gpt-backup", lu + 1, alt - lu);
}

void ufs_dump(const char *name)
{
	uint64_t first, count;

	page_ufs();
	if (!ufs_ready || !usb_configured()) {
		con_printf("DUMP: %s", !ufs_ready ? "UFS NOT READY" : "NO USB HOST");
		return;
	}
	stage = "ufs dump";
	if (name[0] == 'g' && name[1] == 'p' && name[2] == 't' && !name[3]) {
		dump_gpt();
		return;
	}
	if (gpt_find(0, name, &first, &count)) {
		con_printf("DUMP: PARTITION %s NOT FOUND ON LUN0", name);
		return;
	}
	dump_range(name, first, count);
}

void page_ufs(void)
{
	stage = "ufs regs";
	uint32_t cap = ufs_rd(REG_CAP), hcs = ufs_rd(REG_HCS), hce = ufs_rd(REG_HCE);
	uint32_t ver = ufs_rd(REG_VER);
	con_printf("UFSHCI %08lX VER %X.%X  CAP %08X", UFS_BASE, (ver >> 8) & 0xf, (ver >> 4) & 0xf, cap);
	con_printf(" NUTRS %u  64-BIT DMA %s", (cap & 0x1f) + 1, cap & CAP_64AS ? "YES" : "NO");
	con_printf(" HCE %X HCS %08X IS %08X RSR %X", hce, hcs, ufs_rd(REG_IS), ufs_rd(REG_UTRLRSR));
	con_printf(" ABL UTRLBA %08X%08X DBR %08X", ufs_rd(REG_UTRLBAU), ufs_rd(REG_UTRLBA), ufs_rd(REG_UTRLDBR));

	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		con_color(C_RED);
		con_printf("HOST NOT ENABLED / LINK NOT UP: STOP");
		return;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		con_color(C_RED);
		con_printf("REQUESTS OUTSTANDING: STOP");
		return;
	}

	stage = "ufs take list";
	ufs_wr(REG_UTRLRSR, 0);
	uintptr_t list = (uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	/* Never ring a doorbell unless the host uses OUR list (ABL's slot 0 could be anything). */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		con_color(C_RED);
		con_printf("LIST BASE NOT TAKEN: STOP");
		return;
	}
	con_printf("OUR UTRL AT %08lX, RSR %X", list, ufs_rd(REG_UTRLRSR));

	stage = "ufs tur";
	uint32_t ocs = 0, st = 0, rc = 1;
	static const uint8_t tur[6] = { 0 };
	for (int i = 0; i < 3 && rc; i++) {	/* first command may see a unit attention */
		rc = scsi(0, tur, sizeof(tur), 0, 0, &ocs, &st);
		con_printf("TUR LUN0 RC %u OCS %X STATUS %X SENSE LEN %u KEY %X ASC %02X ASCQ %02X", rc, ocs, st,
			   sense_len, sense_key, sense_asc, sense_ascq);
	}
	if (rc) {
		/*
		 * Still failing: wake the device. START STOP UNIT to the UFS Device
		 * well-known LUN (0xD0) with POWER CONDITION = ACTIVE (1). It only
		 * changes the device power mode; no data is written.
		 */
		stage = "ufs ssu";
		static const uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };
		uint32_t r2 = scsi(0xd0, ssu, sizeof(ssu), 0, 0, &ocs, &st);
		con_printf("SSU W-LUN D0 ACTIVE: RC %u OCS %X STATUS %X KEY %X ASC %02X ASCQ %02X", r2, ocs, st,
			   sense_key, sense_asc, sense_ascq);
		for (int i = 0; i < 3 && rc; i++) {
			rc = scsi(0, tur, sizeof(tur), 0, 0, &ocs, &st);
			con_printf("TUR LUN0 RC %u OCS %X STATUS %X KEY %X ASC %02X ASCQ %02X", rc, ocs, st,
				   sense_key, sense_asc, sense_ascq);
		}
	}

	ufs_ready = rc == 0;

	stage = "ufs capacity";
	static const uint8_t cap10[10] = { 0x25 };
	for (uint8_t lun = 0; lun < MAX_LUN; lun++) {
		rc = scsi(lun, cap10, sizeof(cap10), data, 8, &ocs, &st);
		if (rc)
			con_printf("LUN%u: RC %u OCS %X STATUS %X KEY %X ASC %02X ASCQ %02X", lun, rc, ocs, st,
				   sense_key, sense_asc, sense_ascq);
		else
			con_printf("LUN%u: %8u BLOCKS OF %u = %lu MIB", lun, be32p(data) + 1, be32p(data + 4),
				   ((uint64_t)be32p(data) + 1) * be32p(data + 4) >> 20);
	}

	stage = "ufs gpt";
	con_skip();
	gpt(0, 0);
	con_color(C_GREEN);
	con_printf("READ-ONLY PROBE DONE (NO SCSI WRITE ISSUED)");
	con_color(C_WHITE);
}

#else
void page_ufs(void)
{
	con_printf("NO UFS ON THIS BOARD");
}

void ufs_dump(const char *name)
{
	(void)name;
}
#endif

/* ======================================================================
 * Guarded writes (see the header comment). Both paths read what they are
 * about to change first, write, SYNCHRONIZE CACHE, then read back.
 * ====================================================================== */

#ifdef UFS_BASE
static uint32_t write_block(uint8_t lun, uint32_t lba, const void *buf)
{
	uint8_t cdb[10] = { 0x2a, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 1, 0 };	/* WRITE(10), 1 block */
	uint32_t ocs, st;

	return scsi_xfer(lun, cdb, sizeof(cdb), (void *)buf, BLOCK, 1, &ocs, &st);
}

static uint32_t sync_cache(uint8_t lun)
{
	uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };	/* SYNCHRONIZE CACHE(10), whole LUN */
	uint32_t ocs, st;

	return scsi(lun, cdb, sizeof(cdb), 0, 0, &ocs, &st);
}

static int same(const volatile uint8_t *a, const volatile uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

static void copy(volatile uint8_t *d, const volatile uint8_t *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		d[i] = s[i];
}

static int ufs_ready_for_write(void)
{
	page_ufs();
	if (!ufs_ready || !usb_configured()) {
		con_color(C_RED);
		con_printf("WRITE: %s, NOTHING WRITTEN", !ufs_ready ? "UFS NOT READY" : "NO USB HOST");
		return 0;
	}
	return 1;
}

/*
 * shim.writetest=NAME: the write path on a harmless block. Takes the last
 * block of LUN-0 partition NAME (on marble: cust, outside the 64 MiB test
 * root), saves it, writes a pattern, reads it back, writes the saved data
 * back and reads that back. The block ends as it started.
 */
static uint8_t wt_orig[BLOCK] __attribute__((aligned(4096)));
static uint8_t wt_pat[BLOCK] __attribute__((aligned(4096)));

void ufs_write_test(const char *name)
{
	uint64_t first, count;

	if (!ufs_ready_for_write())
		return;
	stage = "ufs write test";
	if (gpt_find(0, name, &first, &count)) {
		con_printf("WRITE TEST: PARTITION %s NOT FOUND", name);
		return;
	}
	uint32_t lba = (uint32_t)(first + count - 1);
	con_printf("WRITE TEST: %s LAST BLOCK, LBA %u", name, lba);
	if (read_blocks(0, lba, 1, wt_orig)) {
		con_printf("WRITE TEST: READ FAILED, NOTHING WRITTEN");
		return;
	}
	for (uint32_t i = 0; i < BLOCK; i++)
		wt_pat[i] = (uint8_t)(i * 7 + 0x5a) ^ wt_orig[i];	/* differs from the original in every byte */
	uint32_t rc1 = write_block(0, lba, wt_pat), rs1 = sync_cache(0);
	uint32_t rr1 = read_blocks(0, lba, 1, data);
	int ok1 = !rc1 && !rr1 && same(data, wt_pat, BLOCK);
	con_printf("WRITE TEST: PATTERN WRITE RC %u SYNC RC %u READBACK %s", rc1, rs1, ok1 ? "MATCHES" : "DIFFERS");
	uint32_t rc2 = write_block(0, lba, wt_orig), rs2 = sync_cache(0);
	uint32_t rr2 = read_blocks(0, lba, 1, data);
	int ok2 = !rc2 && !rr2 && same(data, wt_orig, BLOCK);
	con_printf("WRITE TEST: RESTORE WRITE RC %u SYNC RC %u READBACK %s", rc2, rs2, ok2 ? "MATCHES" : "DIFFERS");
	con_color(ok1 && ok2 ? C_GREEN : C_RED);
	con_printf("WRITE TEST: %s", ok1 && ok2 ? "PASS (BLOCK RESTORED)" : "FAIL");
}

/*
 * shim.gptwrite=yes: replace LUN 0's GPT with the one in the initrd blob
 * built by tools/gpt_marble.py pack:
 *
 *   0  "MARBLGPT"  8  u32 version 1  12 u32 P (primary blocks, LBA 0..P-1)
 *   16 u32 K (backup blocks)  20 u32 backup first LBA  24 u32 CRC32 of the
 *   data  28 u32 0  32 data: expected primary, expected backup, new primary,
 *   new backup (P + K + P + K blocks)
 *
 * It writes only if the disk holds exactly the expected bytes (or reports
 * that the new GPT is already there), never LBA 0, only blocks inside the
 * two GPT areas, and only blocks that change. Order: backup entries, backup
 * header, check; primary entries, primary header, check. Some complete GPT
 * stays valid at every point.
 */
#define GPT_MAX_BLOCKS	8
static uint8_t gb[4 * GPT_MAX_BLOCKS * BLOCK] __attribute__((aligned(4096)));

static uint32_t crc32(const volatile uint8_t *p, uint32_t n)
{
	uint32_t c = 0xffffffffu;

	for (uint32_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
	}
	return ~c;
}

static int read_area(uint32_t lba, uint32_t blocks, volatile uint8_t *out)
{
	for (uint32_t i = 0; i < blocks; i++) {
		if (read_blocks(0, lba + i, 1, data))
			return -1;
		copy(out + i * BLOCK, data, BLOCK);
	}
	return 0;
}

static int gpt_dry;	/* shim.gptwrite=dry: every check, then list the writes without doing them */

/* Write the blocks of one area that differ from `cur`, header block last; then sync and verify. */
static int write_area(const char *what, uint32_t lba0, uint32_t blocks, uint32_t hdr_index,
    const volatile uint8_t *cur, const volatile uint8_t *want, uint32_t lo, uint32_t hi)
{
	uint32_t n = 0;

	for (uint32_t pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < blocks; i++) {
			if ((i == hdr_index) != (pass == 1))
				continue;
			if (same(cur + i * BLOCK, want + i * BLOCK, BLOCK))
				continue;
			uint32_t lba = lba0 + i;
			if (lba < lo || lba > hi || lba == 0) {
				con_printf("GPT WRITE: LBA %u OUTSIDE %u..%u, STOP", lba, lo, hi);
				return -1;
			}
			if (gpt_dry) {
				con_printf("GPT DRY RUN: WOULD WRITE %s LBA %u (%s)", what, lba, i == hdr_index ? "HEADER" : "ENTRIES");
				n++;
				continue;
			}
			copy(wt_pat, want + i * BLOCK, BLOCK);
			uint32_t rc = write_block(0, lba, wt_pat);
			con_printf("GPT WRITE: %s LBA %u (%s) RC %u", what, lba, i == hdr_index ? "HEADER" : "ENTRIES", rc);
			if (rc)
				return -1;
			n++;
		}
	}
	if (gpt_dry)
		return 0;
	uint32_t rs = sync_cache(0);
	for (uint32_t i = 0; i < blocks; i++) {
		if (read_blocks(0, lba0 + i, 1, data) || !same(data, want + i * BLOCK, BLOCK)) {
			con_printf("GPT WRITE: %s READBACK DIFFERS AT LBA %u", what, lba0 + i);
			return -1;
		}
	}
	con_printf("GPT WRITE: %s: %u BLOCKS WRITTEN, SYNC RC %u, READBACK MATCHES", what, n, rs);
	return 0;
}

static uintptr_t gpt_blob_find(uintptr_t lo, uintptr_t hi)
{
	static const char m[8] = { 'M', 'A', 'R', 'B', 'L', 'G', 'P', 'T' };

	for (uintptr_t a = lo; a + 32 <= hi; a++) {
		int k = 0;
		while (k < 8 && *(volatile uint8_t *)(a + k) == (uint8_t)m[k])
			k++;
		if (k == 8)
			return a;
	}
	return 0;
}

void ufs_gpt_write(uintptr_t rd_lo, uintptr_t rd_hi, int dry)
{
	stage = "gpt write";
	gpt_dry = dry;
	if (dry)
		con_printf("GPT DRY RUN: CHECKS ONLY, NO WRITE COMMAND WILL BE ISSUED");
	uintptr_t b = gpt_blob_find(rd_lo, rd_hi);
	if (!b) {
		con_printf("GPT WRITE: NO MARBLGPT BLOB IN THE INITRD, NOTHING WRITTEN");
		return;
	}
	const volatile uint8_t *h = (const volatile uint8_t *)b;
	uint32_t ver = le32p(h + 8), P = le32p(h + 12), K = le32p(h + 16), bfirst = le32p(h + 20);
	uint32_t want_crc = le32p(h + 24);
	uint32_t len = 2 * (P + K) * BLOCK;
	if (ver != 1 || P < 2 || K < 2 || P + K > 2 * GPT_MAX_BLOCKS || P > GPT_MAX_BLOCKS ||
	    K > GPT_MAX_BLOCKS || b + 32 + len > rd_hi) {
		con_printf("GPT WRITE: BAD BLOB HEADER (V%u P%u K%u), NOTHING WRITTEN", ver, P, K);
		return;
	}
	if (crc32(h + 32, len) != want_crc) {
		con_printf("GPT WRITE: BLOB CRC MISMATCH, NOTHING WRITTEN");
		return;
	}
	volatile uint8_t *exp_p = gb, *exp_b = gb + P * BLOCK;
	volatile uint8_t *new_p = gb + (P + K) * BLOCK, *new_b = new_p + P * BLOCK;
	copy(gb, h + 32, len);
	con_printf("GPT WRITE: BLOB OK: PRIMARY LBA 0..%u, BACKUP LBA %u..%u", P - 1, bfirst, bfirst + K - 1);

	if (!ufs_ready_for_write())
		return;
	stage = "gpt write";
	/* the disk must agree with the blob about where the GPT areas are */
	if (read_blocks(0, 0, 2, data)) {
		con_printf("GPT WRITE: LBA 0-1 READ FAILED, NOTHING WRITTEN");
		return;
	}
	const volatile uint8_t *dh = data + BLOCK;
	uint64_t alt = le64p(dh + 32), fu = le64p(dh + 40), lu = le64p(dh + 48);
	if (fu != P || lu + 1 != bfirst || alt != bfirst + K - 1 ||
	    !same(exp_p, new_p, BLOCK) /* LBA 0 never changes */ ||
	    !same(new_p + BLOCK, (const volatile uint8_t *)"EFI PART", 8) ||
	    !same(new_b + (K - 1) * BLOCK, (const volatile uint8_t *)"EFI PART", 8)) {
		con_printf("GPT WRITE: LAYOUT CHECK FAILED (FU %lu LU %lu ALT %lu), NOTHING WRITTEN", fu, lu, alt);
		return;
	}
	static uint8_t cur_p[GPT_MAX_BLOCKS * BLOCK] __attribute__((aligned(4096)));
	static uint8_t cur_b[GPT_MAX_BLOCKS * BLOCK] __attribute__((aligned(4096)));
	if (read_area(0, P, cur_p) || read_area(bfirst, K, cur_b)) {
		con_printf("GPT WRITE: READING THE CURRENT GPT FAILED, NOTHING WRITTEN");
		return;
	}
	if (same(cur_p, new_p, P * BLOCK) && same(cur_b, new_b, K * BLOCK)) {
		con_color(C_GREEN);
		con_printf("GPT WRITE: THE NEW GPT IS ALREADY ON THE DISK, NOTHING WRITTEN");
		return;
	}
	if (!same(cur_p, exp_p, P * BLOCK) || !same(cur_b, exp_b, K * BLOCK)) {
		con_color(C_RED);
		con_printf("GPT WRITE: DISK DOES NOT MATCH THE EXPECTED GPT (PRIMARY %s, BACKUP %s), NOTHING WRITTEN",
			   same(cur_p, exp_p, P * BLOCK) ? "SAME" : "DIFFERENT", same(cur_b, exp_b, K * BLOCK) ? "SAME" : "DIFFERENT");
		return;
	}
	con_printf("GPT WRITE: DISK MATCHES THE EXPECTED GPT, %s", dry ? "LISTING THE WRITES" : "WRITING");
	if (write_area("BACKUP", bfirst, K, K - 1, cur_b, new_b, bfirst, bfirst + K - 1)) {
		con_color(C_RED);
		con_printf("GPT WRITE: STOPPED IN THE BACKUP GPT; PRIMARY UNTOUCHED (STILL THE OLD GPT)");
		return;
	}
	if (write_area("PRIMARY", 0, P, 1, cur_p, new_p, 1, P - 1)) {
		con_color(C_RED);
		con_printf("GPT WRITE: STOPPED IN THE PRIMARY GPT; BACKUP ALREADY HOLDS THE NEW GPT");
		return;
	}
	con_color(C_GREEN);
	con_printf(dry ? "GPT DRY RUN: ALL CHECKS PASSED, NOTHING WRITTEN" : "GPT WRITE: DONE, BOTH COPIES HOLD THE NEW GPT");
}
#else
void ufs_write_test(const char *name)
{
	(void)name;
}

void ufs_gpt_write(uintptr_t rd_lo, uintptr_t rd_hi, int dry)
{
	(void)rd_lo;
	(void)rd_hi;
	(void)dry;
}
#endif
