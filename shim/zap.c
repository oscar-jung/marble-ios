/*
 * shim.zaptest=yes: hand the Adreno zap shader to TrustZone through the
 * Qualcomm SCM PAS calls, as Linux does before the GPU first starts
 * (drivers/gpu/drm/msm/adreno/adreno_gpu.c zap_shader_load_mdt ->
 * qcom_mdt_pas_init + qcom_mdt_load_no_init + qcom_scm_pas_auth_and_reset).
 * docs/gpu-plan.md G1 step 3: the first risk of the GPU path.
 *
 * The initrd is a MARBLZAP blob from tools/zapblob.py (metadata, segments,
 * reserved region). Nothing is written but the zap region (DT
 * gpu_microcode_region, reserved no-map for exactly this) and a metadata
 * buffer in the shim's own .bss. No GPU register is touched: TZ only
 * authenticates and keeps the image; the GPU runs it later (CP_SET_SECURE_MODE).
 *
 * SCM calling convention (drivers/firmware/qcom/qcom_scm-smc.c): SMC64 std
 * call, x0 = 0x42000000 | svc << 8 | cmd (owner SIP), x1 = arginfo
 * (nargs | type << (4 + 2 * i), 0 = value, 2 = read/write buffer), x2.. args;
 * x0 = status (0 ok, -12 busy: retry), x1.. results.
 * MMU and caches are off here, so TZ sees every store without maintenance.
 */
#include <stdint.h>
#include "console.h"
#include "shim.h"

#define SCM_SVC_INFO		0x06
#define SCM_INFO_IS_CALL_AVAIL	0x01
#define SCM_SVC_PIL		0x02
#define SCM_PIL_INIT_IMAGE	0x01
#define SCM_PIL_MEM_SETUP	0x02
#define SCM_PIL_AUTH_RESET	0x05
#define SCM_PIL_SHUTDOWN	0x06
#define SCM_PIL_IS_SUPPORTED	0x07
#define SCM_EBUSY		(-12)

#define ZAP_REGION		0x8b91a000UL	/* ukee DT gpu_microcode_region@8b91a000 */
#define ZAP_REGION_SIZE		0x2000u
#define GPU_PAS_ID		13u

struct scm_res {
	int64_t a0;
	uint64_t a1, a2, a3;
};

static struct scm_res scm(uint32_t svc, uint32_t cmd, uint64_t arginfo,
			  uint64_t p0, uint64_t p1, uint64_t p2)
{
	struct scm_res r;

	for (int tries = 0;; tries++) {
		register uint64_t x0 __asm__("x0") = 0x42000000u | svc << 8 | cmd;
		register uint64_t x1 __asm__("x1") = arginfo;
		register uint64_t x2 __asm__("x2") = p0;
		register uint64_t x3 __asm__("x3") = p1;
		register uint64_t x4 __asm__("x4") = p2;
		register uint64_t x5 __asm__("x5") = 0;
		register uint64_t x6 __asm__("x6") = 0;

		__asm__ volatile("smc #0"
				 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
				 :
				 : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
				   "x16", "x17", "memory");
		r.a0 = (int64_t)x0;
		r.a1 = x1;
		r.a2 = x2;
		r.a3 = x3;
		if (r.a0 != SCM_EBUSY || tries >= 20)
			return r;
		delay_ms(30);
	}
}

static void show(const char *what, struct scm_res r)
{
	con_color(r.a0 == 0 ? C_GREEN : C_RED);
	con_printf("ZAP: %s -> %d (x1 %lx x2 %lx x3 %lx)", what, (int)r.a0, r.a1, r.a2, r.a3);
	con_color(C_WHITE);
}

static int call_avail(uint32_t svc, uint32_t cmd, const char *name)
{
	struct scm_res r = scm(SCM_SVC_INFO, SCM_INFO_IS_CALL_AVAIL, 1,
			       0x02000000u | svc << 8 | cmd, 0, 0);
	con_printf("ZAP: %s available: status %d, %lu", name, (int)r.a0, r.a1);
	return r.a0 == 0 && r.a1 == 1;
}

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

static uint8_t meta_buf[8192] __attribute__((aligned(4096)));

/* The blob follows the vendor_boot ramdisk (header v4), at any alignment: byte reads. */
static uint32_t u32at(uintptr_t a)
{
	const volatile uint8_t *p = (const volatile uint8_t *)a;

	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t u64at(uintptr_t a)
{
	return u32at(a) | (uint64_t)u32at(a + 4) << 32;
}

void zap_test(uintptr_t rd_lo, uintptr_t rd_hi)
{
	static const char magic[] = "MARBLZAP";
	uintptr_t at = 0;

	stage = "zap blob";
	for (uintptr_t a = rd_lo; a + 64 <= rd_hi && !at; a++) {
		int i = 0;
		while (i < 8 && *(const volatile uint8_t *)(a + i) == (uint8_t)magic[i])
			i++;
		if (i == 8)
			at = a;
	}
	if (!at) {
		con_printf("ZAP: NO MARBLZAP BLOB IN THE INITRD");
		return;
	}
	con_printf("ZAP: BLOB AT %lx (INITRD %lx-%lx)", (uint64_t)at, (uint64_t)rd_lo, (uint64_t)rd_hi);
	rd_lo = at;
	const volatile uint8_t *b = (const volatile uint8_t *)rd_lo;
	uint32_t len = 64;
	uint32_t ver = u32at(rd_lo + 8), pas = u32at(rd_lo + 12);
	uint64_t region = u64at(rd_lo + 16);
	uint32_t region_size = u32at(rd_lo + 24), mem_size = u32at(rd_lo + 28);
	uint32_t meta_off = u32at(rd_lo + 32), meta_len = u32at(rd_lo + 36);
	uint32_t nseg = u32at(rd_lo + 40), want_crc = u32at(rd_lo + 44);

	/* Blob length: the end of its last part (the initrd may go on after it). */
	if (nseg > 8)
		nseg = 0;	/* rejected below */
	len = meta_off + meta_len;
	for (uint32_t i = 0; i < nseg; i++) {
		uint32_t e = u32at(rd_lo + 64 + 16 * i + 12) + u32at(rd_lo + 64 + 16 * i + 4);
		if (e > len)
			len = e;
	}
	if (len < 64 || rd_lo + len > rd_hi) {
		con_printf("ZAP: BLOB TRUNCATED, NOTHING DONE");
		return;
	}

	con_printf("ZAP: BLOB V%u %u B, PAS %u, REGION %lx+%x, SETUP %x", ver, len, pas,
		   region, region_size, mem_size);
	con_printf("ZAP: META %u B @%x, %u SEGMENT(S)", meta_len, meta_off, nseg);
	if (ver != 1 || crc32(b + 64, len - 64) != want_crc) {
		con_printf("ZAP: BAD VERSION OR CRC, NOTHING DONE");
		return;
	}
	/* Only the region the DT reserves for this; refuse anything else. */
	if (pas != GPU_PAS_ID || region != ZAP_REGION || region_size != ZAP_REGION_SIZE ||
	    mem_size == 0 || mem_size > region_size || meta_len == 0 ||
	    meta_len > sizeof(meta_buf) || meta_off + meta_len > len || nseg == 0 || nseg > 8) {
		con_printf("ZAP: BLOB DOES NOT MATCH THE UKEE ZAP REGION, NOTHING DONE");
		return;
	}
	for (uint32_t i = 0; i < nseg; i++) {
		uintptr_t s = rd_lo + 64 + 16 * i;
		uint32_t dst = u32at(s), fs = u32at(s + 4), ms = u32at(s + 8), off = u32at(s + 12);
		con_printf("ZAP: SEG %u -> +%x FILE %x MEM %x", i, dst, fs, ms);
		if (fs > ms || dst + ms > mem_size || off + fs > len) {
			con_printf("ZAP: SEGMENT OUT OF RANGE, NOTHING DONE");
			return;
		}
	}

	stage = "zap scm info";
	uint64_t v = psci(SMCCC_VERSION, 0, 0, 0);
	con_printf("ZAP: SMCCC VERSION %lx", v);
	int ok = call_avail(SCM_SVC_PIL, SCM_PIL_INIT_IMAGE, "PAS_INIT_IMAGE");
	ok &= call_avail(SCM_SVC_PIL, SCM_PIL_MEM_SETUP, "PAS_MEM_SETUP");
	ok &= call_avail(SCM_SVC_PIL, SCM_PIL_AUTH_RESET, "PAS_AUTH_AND_RESET");
	struct scm_res r = scm(SCM_SVC_PIL, SCM_PIL_IS_SUPPORTED, 1, pas, 0, 0);
	con_printf("ZAP: PAS %u SUPPORTED: status %d, %lu", pas, (int)r.a0, r.a1);
	if (!ok) {
		con_printf("ZAP: PAS CALLS NOT AVAILABLE, STOPPING HERE");
		return;
	}
	/* Informational only: on ukee TZ reports 0 for PAS 13 (zap-test-2), and the
	 * kgsl/upstream zap path does not ask. init_image decides. */
	if (r.a0 != 0 || r.a1 != 1)
		con_printf("ZAP: (PAS %u NOT REPORTED SUPPORTED; TRYING ANYWAY)", pas);

	stage = "zap init image";
	for (uint32_t i = 0; i < meta_len; i++)
		meta_buf[i] = b[meta_off + i];
	dsb();
	uintptr_t meta_pa = (uintptr_t)meta_buf;	/* MMU off: VA == PA */
	con_printf("ZAP: METADATA AT %lx", (uint64_t)meta_pa);
	r = scm(SCM_SVC_PIL, SCM_PIL_INIT_IMAGE, 2 | 2 << 6, pas, meta_pa, 0);
	show("PAS_INIT_IMAGE", r);
	if (r.a0 != 0 || r.a1 != 0)
		return;

	stage = "zap mem setup";
	r = scm(SCM_SVC_PIL, SCM_PIL_MEM_SETUP, 3, pas, region, mem_size);
	show("PAS_MEM_SETUP", r);
	if (r.a0 != 0 || r.a1 != 0)
		goto shutdown;

	stage = "zap load";
	for (uint32_t i = 0; i < nseg; i++) {
		uintptr_t s = rd_lo + 64 + 16 * i;
		uint32_t dst = u32at(s), fs = u32at(s + 4), ms = u32at(s + 8), off = u32at(s + 12);
		volatile uint8_t *d = (volatile uint8_t *)(region + dst);
		for (uint32_t k = 0; k < ms; k++)
			d[k] = k < fs ? b[off + k] : 0;
	}
	dsb();
	con_printf("ZAP: SEGMENTS COPIED");

	stage = "zap auth";
	r = scm(SCM_SVC_PIL, SCM_PIL_AUTH_RESET, 1, pas, 0, 0);
	show("PAS_AUTH_AND_RESET", r);
	if (r.a0 == 0 && r.a1 == 0) {
		con_color(C_GREEN);
		con_printf("ZAP: TRUSTZONE ACCEPTED THE ZAP SHADER");
		con_color(C_WHITE);
		return;
	}
shutdown:
	stage = "zap shutdown";
	r = scm(SCM_SVC_PIL, SCM_PIL_SHUTDOWN, 1, pas, 0, 0);
	show("PAS_SHUTDOWN", r);
}
