// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read-only diagnostic dump of the connsys EMI (plain DRAM, safe to read at
 * any time).  Register reads are deliberately left out: they hang the bus
 * while the WF side is powered down.
 *
 * There is nothing to configure and nothing stays loaded: insmod/modprobe
 * dumps into the kernel log and the init returns -EINVAL, so the module is
 * removed again immediately.  Use it when the firmware download or the
 * WiFi/BT shared EMI hand-off has to be inspected:
 *
 *     modprobe opd-wifi-dump
 *     dmesg | grep wifi-dump:
 *
 * Addresses are MT6897 (OPD2407) specific.
 */

#include <linux/io.h>
#include <linux/module.h>
#include <linux/kernel.h>

#define EMI_BASE	0x8ca00000UL
#define EMI_SIZE	0xc00000UL

static void dump(const char *tag, void __iomem *base, u32 off, u32 len)
{
	u32 i;

	pr_info("wifi-dump: %s +0x%x:\n", tag, off);
	for (i = 0; i < len; i += 16)
		pr_info("wifi-dump:  %04x: %08x %08x %08x %08x\n", off + i,
			readl(base + off + i), readl(base + off + i + 4),
			readl(base + off + i + 8), readl(base + off + i + 12));
}

static void scan(void __iomem *emi, const char *name, u32 val)
{
	u32 off;
	int found = 0;

	for (off = 0; off < EMI_SIZE && found < 8; off += 4) {
		if (readl(emi + off) == val) {
			pr_info("wifi-dump: scan %s (%08x) at emi+0x%x\n",
				name, val, off);
			dump(name, emi, off, 32);
			found++;
		}
	}
}

static int __init opd_wifi_dump_init(void)
{
	void __iomem *emi;
	u32 val;

	emi = ioremap(EMI_BASE, EMI_SIZE);
	if (!emi) {
		pr_err("wifi-dump: ioremap failed\n");
		return -ENOMEM;
	}

	dump("emi", emi, 0, 64);
	dump("emi", emi, 0xb00000, 64);
	val = readl(emi + 0xb00024);
	pr_info("wifi-dump: emi manifest word = %08x (masked %06x)\n",
		val, val & 0xffffff);
	if ((val & 0xffffff) + 64 < EMI_SIZE)
		dump("manifest", emi, (val & 0xffffff) & ~0xf, 64);
	dump("emi", emi, 0xc7e00, 64);
	dump("emi", emi, 0xc8000, 64);
	dump("emi", emi, 0x2e0000, 32);
	dump("emi", emi, 0x3adff0, 64);
	dump("emi", emi, 0xb40000, 32);

	scan(emi, "wifi-first-word", 0x0023d047);
	scan(emi, "bt-first-word", 0x2022d047);

	iounmap(emi);

	return -EINVAL; /* dump only, never stay loaded */
}

module_init(opd_wifi_dump_init);
MODULE_DESCRIPTION("OnePlus Pad MT6897 connsys EMI dump");
MODULE_LICENSE("GPL");
