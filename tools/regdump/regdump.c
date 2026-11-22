// SPDX-License-Identifier: GPL-2.0
/*
 * regdump: print MMIO register windows to the kernel log, for comparing the
 * shipped Android's hardware state with marble-ios (touch: QUP0 SE4 SPI over
 * GPI). Read only. Built against android12-5.10, loaded with insmod as root:
 *
 *   insmod regdump.ko             default windows below
 *   insmod regdump.ko r=0x990000:0x100,0x990e00:0x40
 *
 * Windows avoid registers with read side effects (GENI FIFOs at SE+0x700..)
 * and the SE+0x2000 page (not accessible from HLOS on marble).
 */
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/string.h>

static char *r;
module_param(r, charp, 0444);
MODULE_PARM_DESC(r, "comma separated phys:len windows (hex)");

static const char *const defaults =
	/* QUP0 SE4 (0x990000): GENI common, SPI config, M cmd/irq, fifo status, DMA/GSI glue */
	"0x990000:0x80,0x990200:0x90,0x990600:0x60,0x990800:0x20,0x990c00:0x40,0x990e00:0x50,"
	/* QUP0 wrapper (0x9c0000) */
	"0x9c0000:0x40,"
	/* GPI gpi_dma0 (0x900000, ee_base = +0 - 0x10000): gpii 0 ch0/ch1, ev ring, cntxt irq/err */
	"0x910000:0x80,0x910080:0x80,0x911000:0x80,0x913000:0x20,0x913080:0x50,0x913100:0x30,0x913180:0x10,0x913200:0x20,0x913400:0x10,"
	/* GCC: QUP0 vote, S4 CBCR + RCG (cmd, cfg, DFSR, perf levels) */
	"0x162008:0x4,0x1274d4:0x4,0x1274e4:0x30,"
	/* apps SMMU (0x15000000): sCR0..IDR, SMRs, S2CRs (CB of stream 0x5b6 read in a second pass) */
	"0x15000000:0x30,0x15000800:0x1d0,0x15000c00:0x1d0,"
	/* TLMM gpio16..21 cfg/io */
	"0xf110000:0x8,0xf111000:0x8,0xf112000:0x8,0xf113000:0x8,0xf114000:0x8,0xf115000:0x8";

static void dump(phys_addr_t pa, size_t len)
{
	void __iomem *v = ioremap(pa, len);
	size_t o;

	if (!v) {
		pr_info("regdump: %pa: ioremap failed\n", &pa);
		return;
	}
	for (o = 0; o < len; o += 16) {
		u32 w[4] = { 0 };
		int i;

		for (i = 0; i < 4 && o + 4 * i < len; i++)
			w[i] = __raw_readl(v + o + 4 * i); /* no rwmmio tracing symbols */
		pr_info("regdump: %08llx: %08x %08x %08x %08x\n", (unsigned long long)(pa + o), w[0], w[1], w[2], w[3]);
	}
	iounmap(v);
}

static int __init regdump_init(void)
{
	char *s = kstrdup(r ? r : defaults, GFP_KERNEL), *p, *tok;

	if (!s)
		return -ENOMEM;
	p = s;
	while ((tok = strsep(&p, ",")) != NULL) {
		char *c = strchr(tok, ':');
		unsigned long long pa, len;

		if (!c)
			continue;
		*c = 0;
		if (kstrtoull(tok, 0, &pa) || kstrtoull(c + 1, 0, &len) || !len || len > 0x10000)
			continue;
		dump((phys_addr_t)pa, (size_t)len);
	}
	kfree(s);
	pr_info("regdump: done\n");
	return -EAGAIN; /* nothing to keep loaded */
}
module_init(regdump_init);
MODULE_LICENSE("GPL");
