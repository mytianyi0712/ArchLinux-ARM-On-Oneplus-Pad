// SPDX-License-Identifier: GPL-2.0-only
/*
 * OPD2407 (MediaTek MT6897) MFG/GPUEB bring-up driver
 *
 * Two platform drivers in one module, both needed before panthor can probe
 * and scale on this device:
 *
 *  1. "mediatek,mt6897-mfg" (0x13fbf000): the MFG clock provider.  MT6897
 *     has no mainline clk driver for this block, so panthor's clocks would
 *     not exist.  The provider exposes three clocks:
 *
 *       #0 coregroup - one gate bit in MFG_CG_CON (as before)
 *       #1 core      - GFX frequency.  Reading it returns the GPUEB live
 *                      frequency; setting it maps the rate to a GPUEB OPP
 *                      index and asks the firmware to apply it.
 *       #2 stacks    - no stack OPP on MT6897; rate is reported (0) and
 *                      set_rate is a no-op.
 *
 *     panthor asks for clock index 0 ("core") in its OPP table, so the OPP
 *     core's clk_set_rate() ends up in #1 and the GPIO/voltage work stays in
 *     GPUEB (the AP never touches MFG PLL or the GPU buck).
 *
 *  2. "mediatek,gpueb" (0x13c00000): the GPUEB power handshake.  On MT6897
 *     the GPU is powered by the GPUEB MCU, not by the AP.  The firmware is
 *     started by the boot chain; Linux only asks it to initialize the shared
 *     memory and to power the MFG block on.  The same shared memory carries
 *     the firmware GPU OPP table, which this driver reads after power-on and
 *     uses for the clock mapping above.
 *
 * This replaces the M2 module (power-on + a fixed 1.4 GHz fake clock).
 */

#include <linux/clk-provider.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>

/* ------------------------------------------------------------------ */
/* GPUEB power handshake and shared memory (mediatek,gpueb)           */
/* ------------------------------------------------------------------ */
#define GPR_LP_STATE		0x28
#define GPR_IPI_MAGIC		0x34

/* mailbox control registers, one bit per channel */
#define MBOX_TX_STS		0x00
#define MBOX_IRQ_SET		0x04
#define MBOX_IRQ_CLR		0x74
#define MBOX_RX_STS		0x78
#define MBOX_CH_GPUFREQ		1
#define MBOX_CH_TX_OFF		0x10	/* data regs, 8 words per channel */
#define MBOX_CH_RX_OFF		0xf0

/* shared-memory status, struct gpufreq_shared_status (vendor ABI) */
#define GF_MAGIC		0x0000
#define GF_GPU_OPP_IDX		0x0004	/* current OPP index */
#define GF_GPU_OPP_NUM		0x000c
#define GF_STK_OPP_NUM		0x0010
#define GF_FREQ_CUR_GPU		0x0044	/* kHz */
#define GF_FREQ_CUR_STK		0x0048	/* kHz */
#define GF_FREQ_OUT_GPU		0x004c	/* kHz */
#define GF_VOLT_CUR_GPU		0x005c	/* 10 uV */
#define GF_MAGIC_VAL		0xBABADADA

/* firmware GPU OPP table: 65 entries on this board, first 9 are empty */
#define GF_OPP_TABLE_GPU	0x0314
#define GF_OPP_ENTRY_SIZE	24	/* freq, volt, vsram, posdiv, margin, power */
#define GF_OPP_MAX		70

/* IPI commands (identical to vendor gpufreq / mainline mtk-mfg) */
#define CMD_INIT_SHARED_MEM	0
#define CMD_POWER_CONTROL	6
#define CMD_FIX_TARGET_OPPIDX	13
#define TARGET_GPU		1

struct opd_gpueb_opp {
	u32 freq_hz;
	u32 volt_uv;
	u32 index;	/* compact firmware index: 0 = fastest valid entry */
};

struct opd_gpueb {
	struct device *dev;
	void __iomem *gpr;
	void __iomem *data;
	void __iomem *mbox_tx_sts;
	void __iomem *mbox_irq_set;
	void __iomem *mbox_irq_clr;
	void __iomem *mbox_rx_sts;
	void __iomem *shared;
	phys_addr_t shared_addr;
	size_t shared_size;
	u32 ipi_magic;

	struct mutex ipi_lock;		/* serializes mailbox transactions */
	struct opd_gpueb_opp opps[GF_OPP_MAX];
	unsigned int num_opps;

	/* debug/verification counters, read through debugfs */
	u32 ipi_count;
	u32 ipi_errors;
	u32 last_req_hz;
	u32 last_set_hz;
	int last_oppidx;
	u32 pm_suspend_count;	/* runtime power-domain drops */
	u32 pm_resume_count;	/* runtime power-domain restores */
};

static struct opd_gpueb *opd_gpueb;
static struct dentry *opd_debugfs_dir;

static int opd_gpueb_send_ipi(struct opd_gpueb *g, u32 cmd, u32 target,
			      u32 a0, u32 a1, u32 a2, s32 *retval)
{
	u32 tx[8] = { g->ipi_magic, cmd, target, 0, a0, a1, a2, 0 };
	u32 rx[8], sts;
	int i, ret;

	ret = readl_poll_timeout(g->mbox_tx_sts, sts,
				 !(sts & BIT(MBOX_CH_GPUFREQ)), 10, 10000);
	if (ret) {
		dev_err(g->dev, "IPI %u: TX channel still busy (0x%08x)\n",
			cmd, sts);
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(tx); i++)
		writel(tx[i], g->data + MBOX_CH_TX_OFF + i * 4);
	wmb();
	writel(BIT(MBOX_CH_GPUFREQ), g->mbox_irq_set);

	ret = readl_poll_timeout(g->mbox_rx_sts, sts,
				 sts & BIT(MBOX_CH_GPUFREQ), 50, 200000);
	if (ret) {
		dev_err(g->dev, "IPI %u: no response (RX_STS=0x%08x TX_STS=0x%08x)\n",
			cmd, sts, readl(g->mbox_tx_sts));
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(rx); i++)
		rx[i] = readl(g->data + MBOX_CH_RX_OFF + i * 4);
	writel(BIT(MBOX_CH_GPUFREQ), g->mbox_irq_clr);

	*retval = (s32)rx[4];
	return 0;
}

/*
 * Bring MFG up through GPUEB.  The sequence matches what the vendor
 * gpufreq_mt6897 driver does on the AP side:
 *
 *   memset(shared) -> CMD_INIT_SHARED_MEM -> check magic
 *                  -> CMD_POWER_CONTROL(1)
 */
static int opd_gpueb_power_on(struct opd_gpueb *g)
{
	u32 lp_state, magic, val, opps, freq, volt;
	s32 rv = 0;
	int ret;

	lp_state = readl(g->gpr + GPR_LP_STATE);
	magic = readl(g->gpr + GPR_IPI_MAGIC);
	if (!magic) {
		dev_err(g->dev, "GPUEB is not running (IPI magic is 0)\n");
		return -ENODEV;
	}
	g->ipi_magic = magic;
	dev_info(g->dev, "GPUEB fw alive: LP_STATE=%u IPI_MAGIC=0x%08x\n",
		 lp_state, magic);

	memset_io(g->shared, 0, g->shared_size);

	ret = opd_gpueb_send_ipi(g, CMD_INIT_SHARED_MEM, 0,
				 g->shared_addr, 0, g->shared_size, &rv);
	if (ret)
		return ret;
	if (rv < 0) {
		dev_err(g->dev, "INIT_SHARED_MEM failed: %d\n", rv);
		return -EPROTO;
	}

	val = readl(g->shared + GF_MAGIC);
	opps = readl(g->shared + GF_GPU_OPP_NUM);
	if (val != GF_MAGIC_VAL) {
		dev_err(g->dev, "GPUEB did not initialise shared memory (magic=0x%08x)\n",
			val);
		return -EIO;
	}
	dev_info(g->dev, "shared memory ready: magic=0x%08x GPU OPPs=%u\n",
		 val, opps);

	ret = opd_gpueb_send_ipi(g, CMD_POWER_CONTROL, 0, 1, 0, 0, &rv);
	if (ret)
		return ret;
	if (rv < 0) {
		dev_err(g->dev, "POWER_CONTROL failed: %d\n", rv);
		return -EPROTO;
	}

	freq = readl(g->shared + GF_FREQ_CUR_GPU);
	volt = readl(g->shared + GF_VOLT_CUR_GPU);
	dev_info(g->dev, "MFG powered on: %u kHz @ %u mV\n",
		 freq, volt / 100);
	if (!freq)
		dev_warn(g->dev, "GPUEB reports no active GPU frequency\n");

	return 0;
}

/* ------------------------------------------------------------------ */
/* Runtime power domain: MFG power around panthor's PM callbacks      */
/* ------------------------------------------------------------------ */
/*
 * panthor's runtime resume/suspend only gate the MFG clocks; the MFG power
 * domain itself stays on, so an idle GPU still burns its leakage.  Attach a
 * dev_pm_domain to the GPU device: its suspend callback runs after panthor has
 * quiesced the GPU (pm_generic_runtime_suspend) and asks GPUEB to drop the
 * domain; resume powers it back before panthor touches any register.
 *
 * A dev_pm_domain (rather than a genpd) is enough here because the GPU node
 * has no power-domains property of its own, and it keeps the change entirely
 * inside this module.
 */
static int opd_gpu_power_control(struct opd_gpueb *g, bool on)
{
	s32 rv = 0;
	int ret;

	if (!g)
		return 0;

	mutex_lock(&g->ipi_lock);
	ret = opd_gpueb_send_ipi(g, CMD_POWER_CONTROL, 0, on ? 1 : 0,
				 0, 0, &rv);
	mutex_unlock(&g->ipi_lock);

	if (ret)
		return ret;
	if (rv < 0) {
		dev_err(g->dev, "POWER_CONTROL(%d) failed: %d\n", on, rv);
		return -EPROTO;
	}

	if (on)
		g->pm_resume_count++;
	else
		g->pm_suspend_count++;

	return 0;
}

static int opd_gpu_pm_suspend(struct device *dev)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);
	int ret;

	/* Let panthor quiesce the firmware and gate its clocks first. */
	ret = pm_generic_runtime_suspend(dev);
	if (ret)
		return ret;

	ret = opd_gpu_power_control(g, false);
	if (ret) {
		/* Keep the driver and the hardware in the same state. */
		pm_generic_runtime_resume(dev);
		return ret;
	}

	return 0;
}

static int opd_gpu_pm_resume(struct device *dev)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);
	int ret;

	/* Power the domain before panthor restores its registers. */
	ret = opd_gpu_power_control(g, true);
	if (ret)
		return ret;

	ret = pm_generic_runtime_resume(dev);
	if (ret) {
		opd_gpu_power_control(g, false);
		return ret;
	}
	return 0;
}

static const struct dev_pm_ops opd_gpu_pm_ops = {
	.runtime_suspend	= opd_gpu_pm_suspend,
	.runtime_resume		= opd_gpu_pm_resume,
	.suspend		= pm_generic_suspend,
	.resume			= pm_generic_resume,
	.freeze			= pm_generic_freeze,
	.thaw			= pm_generic_thaw,
	.poweroff		= pm_generic_poweroff,
	.restore		= pm_generic_restore,
};

static struct dev_pm_domain opd_gpu_pm_domain = {
	.ops = opd_gpu_pm_ops,
};

/* GPU device whose power domain we replaced, kept for detach on unload. */
static struct device *opd_gpu_dev;

static void opd_gpu_detach_pm_domain(void)
{
	if (!opd_gpu_dev)
		return;
	dev_pm_domain_set(opd_gpu_dev, NULL);
	put_device(opd_gpu_dev);
	opd_gpu_dev = NULL;
}

static void opd_gpu_attach_pm_domain(void)
{
	struct device_node *np;
	struct platform_device *gpu;

	np = of_find_compatible_node(NULL, NULL, "arm,mali-valhall-csf");
	if (!np)
		return;
	gpu = of_find_device_by_node(np);
	of_node_put(np);
	if (!gpu)
		return;

	if (device_is_bound(&gpu->dev)) {
		dev_warn(&gpu->dev,
			 "already bound; MFG power domain not attached\n");
		put_device(&gpu->dev);
		return;
	}
	dev_pm_domain_set(&gpu->dev, &opd_gpu_pm_domain);
	get_device(&gpu->dev);
	opd_gpu_dev = &gpu->dev;
	dev_info(&gpu->dev, "MFG power domain attached (GPUEB power control)\n");
	put_device(&gpu->dev);
}

/*
 * The firmware GPU OPP table is the authority for what the GPU can do.  Its
 * first entries are empty on MT6897 (nine zeros), so skip those instead of
 * rejecting the table like the current mainline mtk-mfg driver does.
 *
 * The index passed to CMD_FIX_TARGET_OPPIDX is compact: 0 is the fastest
 * valid entry (1.4 GHz) and the count only includes non-zero rows.  It is
 * NOT the row offset in shared memory; sending row 9 asks for row 18
 * (1.255 GHz) because the firmware skips the leading empty rows itself.
 */
static void opd_gpueb_read_opps(struct opd_gpueb *g)
{
	unsigned int num, i;

	num = readl(g->shared + GF_GPU_OPP_NUM);
	if (num > GF_OPP_MAX) {
		dev_warn(g->dev, "firmware reports %u GPU OPPs, clamping to %u\n",
			 num, GF_OPP_MAX);
		num = GF_OPP_MAX;
	}

	g->num_opps = 0;
	for (i = 0; i < num; i++) {
		void __iomem *e = g->shared + GF_OPP_TABLE_GPU +
				  i * GF_OPP_ENTRY_SIZE;
		u32 khz = readl(e);
		u32 volt = readl(e + 4);

		if (!khz)
			continue;
		g->opps[g->num_opps].freq_hz = khz * 1000;
		g->opps[g->num_opps].volt_uv = volt * 10;
		g->opps[g->num_opps].index = g->num_opps;
		g->num_opps++;
	}

	if (!g->num_opps) {
		dev_err(g->dev, "firmware GPU OPP table is empty\n");
		return;
	}

	dev_info(g->dev, "GPU OPPs: %u valid of %u, %u..%u kHz, %u..%u mV, compact index 0..%u\n",
		 g->num_opps, num,
		 g->opps[g->num_opps - 1].freq_hz / 1000,
		 g->opps[0].freq_hz / 1000,
		 g->opps[g->num_opps - 1].volt_uv / 1000,
		 g->opps[0].volt_uv / 1000,
		 g->num_opps - 1);
}

/* Nearest supported rate; ties go to the lower frequency. */
static unsigned long opd_gpueb_round_rate(struct opd_gpueb *g,
					  unsigned long rate)
{
	unsigned long best = 0, best_diff = ULONG_MAX;
	unsigned int i;

	for (i = 0; i < g->num_opps; i++) {
		unsigned long f = g->opps[i].freq_hz;
		unsigned long diff = f > rate ? f - rate : rate - f;

		if (diff < best_diff || (diff == best_diff && f < best)) {
			best_diff = diff;
			best = f;
		}
	}

	return best;
}

/*
 * Ask GPUEB to apply a compact firmware OPP index (0 = fastest).  This is the
 * single-GPU debug command the vendor gpufreq driver uses on MT6897
 * (g_dual_buck = 0, so TARGET_DEFAULT resolves to TARGET_GPU there too).
 * CMD_COMMIT looks like the natural alternative, but on this GPUEB build it
 * returns success without changing anything, so do not use it as a fallback.
 */
static int opd_gpueb_set_oppidx(struct opd_gpueb *g, u32 index)
{
	s32 rv = 0;
	int ret;

	if (!g)
		return -ENODEV;

	mutex_lock(&g->ipi_lock);
	ret = opd_gpueb_send_ipi(g, CMD_FIX_TARGET_OPPIDX, TARGET_GPU,
				 index, 0, 0, &rv);
	if (ret || rv < 0)
		g->ipi_errors++;
	else
		g->ipi_count++;
	mutex_unlock(&g->ipi_lock);

	if (ret)
		return ret;
	if (rv < 0) {
		dev_err(g->dev, "GPUEB refused GPU OPP %u: %d\n", index, rv);
		return -EPROTO;
	}

	return 0;
}

static int opd_gpueb_status_show(struct seq_file *s, void *unused)
{
	struct opd_gpueb *g = s->private;
	unsigned int i;

	if (!g->shared)
		return -ENODEV;

	seq_printf(s, "magic 0x%08x\n", readl(g->shared + GF_MAGIC));
	seq_printf(s, "cur_oppidx %d\n", readl(g->shared + GF_GPU_OPP_IDX));
	seq_printf(s, "cur_freq_khz %u\n", readl(g->shared + GF_FREQ_CUR_GPU));
	seq_printf(s, "cur_freq_out_khz %u\n", readl(g->shared + GF_FREQ_OUT_GPU));
	seq_printf(s, "cur_volt_uv %u\n", readl(g->shared + GF_VOLT_CUR_GPU) * 10);
	seq_printf(s, "num_opps %u\n", g->num_opps);
	seq_printf(s, "last_req_hz %u\n", g->last_req_hz);
	seq_printf(s, "last_set_hz %u\n", g->last_set_hz);
	seq_printf(s, "last_oppidx %d\n", g->last_oppidx);
	seq_printf(s, "ipi_count %u\n", g->ipi_count);
	seq_printf(s, "ipi_errors %u\n", g->ipi_errors);
	seq_printf(s, "pm_suspend_count %u\n", g->pm_suspend_count);
	seq_printf(s, "pm_resume_count %u\n", g->pm_resume_count);
	for (i = 0; i < g->num_opps; i++)
		seq_printf(s, "opp %u %u %u\n", g->opps[i].index,
			   g->opps[i].freq_hz / 1000, g->opps[i].volt_uv);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(opd_gpueb_status);

static int opd_gpueb_probe(struct platform_device *pdev)
{
	struct opd_gpueb *g;
	u64 shared_addr, shared_size;
	int ret;

	g = devm_kzalloc(&pdev->dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;
	g->dev = &pdev->dev;
	mutex_init(&g->ipi_lock);
	g->last_oppidx = -1;

	g->gpr = devm_platform_ioremap_resource_byname(pdev, "gpueb_gpr_base");
	if (IS_ERR(g->gpr))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->gpr),
				     "cannot map GPUEB GPR\n");

	g->data = devm_platform_ioremap_resource_byname(pdev, "mbox0_base");
	if (IS_ERR(g->data))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->data),
				     "cannot map GPUEB mailbox data\n");

	g->mbox_tx_sts = devm_platform_ioremap_resource_byname(pdev,
							      "mbox0_send");
	if (IS_ERR(g->mbox_tx_sts))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->mbox_tx_sts),
				     "cannot map mailbox TX status\n");

	g->mbox_irq_set = devm_platform_ioremap_resource_byname(pdev,
							       "mbox0_set");
	if (IS_ERR(g->mbox_irq_set))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->mbox_irq_set),
				     "cannot map mailbox IRQ set\n");

	g->mbox_irq_clr = devm_platform_ioremap_resource_byname(pdev,
							       "mbox0_clr");
	if (IS_ERR(g->mbox_irq_clr))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->mbox_irq_clr),
				     "cannot map mailbox IRQ clear\n");

	g->mbox_rx_sts = devm_platform_ioremap_resource_byname(pdev,
							      "mbox0_recv");
	if (IS_ERR(g->mbox_rx_sts))
		return dev_err_probe(&pdev->dev, PTR_ERR(g->mbox_rx_sts),
				     "cannot map mailbox RX status\n");

	ret = of_property_read_u64(pdev->dev.of_node, "gpueb_mem_addr",
				   &shared_addr);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "missing gpueb_mem_addr\n");
	ret = of_property_read_u64(pdev->dev.of_node, "gpueb_mem_size",
				   &shared_size);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "missing gpueb_mem_size\n");

	g->shared = devm_ioremap(&pdev->dev, shared_addr, shared_size);
	if (!g->shared)
		return dev_err_probe(&pdev->dev, -ENOMEM,
				     "cannot map GPUEB shared memory\n");
	g->shared_addr = shared_addr;
	g->shared_size = shared_size;

	dev_info(&pdev->dev, "shared memory at 0x%llx+0x%llx\n",
		 shared_addr, shared_size);

	ret = opd_gpueb_power_on(g);
	if (ret)
		return ret;

	opd_gpueb_read_opps(g);

	platform_set_drvdata(pdev, g);

	/* Publish only after the OPP map is ready: clock ops use it. */
	WRITE_ONCE(opd_gpueb, g);

	if (!opd_debugfs_dir)
		opd_debugfs_dir = debugfs_create_dir("opd-gpu", NULL);
	debugfs_create_file("gpueb-status", 0444, opd_debugfs_dir, g,
			    &opd_gpueb_status_fops);

	return 0;
}

static const struct of_device_id opd_gpueb_of_match[] = {
	{ .compatible = "mediatek,gpueb" },
	{ }
};
MODULE_DEVICE_TABLE(of, opd_gpueb_of_match);

static struct platform_driver opd_gpueb_driver = {
	.probe = opd_gpueb_probe,
	.driver = {
		.name = "opd-mt6897-gpueb-pwr",
		.of_match_table = opd_gpueb_of_match,
		.suppress_bind_attrs = true,
	},
};

/* ------------------------------------------------------------------ */
/* MFG clock provider (mediatek,mt6897-mfg)                           */
/* ------------------------------------------------------------------ */
#define MFG_CG_CON	0x000
#define MFG_CG_SET	0x004	/* write 1 -> gate the clock off */
#define MFG_CG_CLR	0x008	/* write 1 -> ungate the clock   */

/* rate reported for "coregroup" when the gate is not a real rate domain */
#define MFG_TOP_RATE_HZ	1400000000UL

struct opd_mfg {
	void __iomem *base;
	struct clk_hw gate_hw;
	struct clk_hw core_hw;
	struct clk_hw stacks_hw;
};

static int opd_mfg_gate_enable(struct clk_hw *hw)
{
	struct opd_mfg *m = container_of(hw, struct opd_mfg, gate_hw);

	writel(BIT(0), m->base + MFG_CG_CLR);
	return 0;
}

static void opd_mfg_gate_disable(struct clk_hw *hw)
{
	struct opd_mfg *m = container_of(hw, struct opd_mfg, gate_hw);

	writel(BIT(0), m->base + MFG_CG_SET);
}

static int opd_mfg_gate_is_enabled(struct clk_hw *hw)
{
	struct opd_mfg *m = container_of(hw, struct opd_mfg, gate_hw);

	return !(readl(m->base + MFG_CG_CON) & BIT(0));
}

static unsigned long opd_mfg_gate_recalc_rate(struct clk_hw *hw,
					      unsigned long prate)
{
	return MFG_TOP_RATE_HZ;
}

static int opd_mfg_gate_determine_rate(struct clk_hw *hw,
				       struct clk_rate_request *req)
{
	req->rate = MFG_TOP_RATE_HZ;
	return 0;
}

static const struct clk_ops opd_mfg_gate_ops = {
	.enable		= opd_mfg_gate_enable,
	.disable	= opd_mfg_gate_disable,
	.is_enabled	= opd_mfg_gate_is_enabled,
	.recalc_rate	= opd_mfg_gate_recalc_rate,
	.determine_rate	= opd_mfg_gate_determine_rate,
};

/*
 * "core": the real GPU frequency.  GPUEB owns the PLL and the buck, so the
 * AP side only translates a rate into a firmware OPP index and sends an IPI.
 */
static unsigned long opd_mfg_core_recalc_rate(struct clk_hw *hw,
					      unsigned long prate)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);
	u32 khz;

	if (!g || !g->shared)
		return 0;

	khz = readl(g->shared + GF_FREQ_CUR_GPU);
	if (!khz)
		khz = readl(g->shared + GF_FREQ_OUT_GPU);
	return (unsigned long)khz * 1000;
}

static int opd_mfg_core_determine_rate(struct clk_hw *hw,
				       struct clk_rate_request *req)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);
	unsigned long rate;

	if (!g || !g->num_opps)
		return -ENODEV;

	rate = opd_gpueb_round_rate(g, req->rate);
	if (!rate)
		return -EINVAL;

	req->rate = rate;
	return 0;
}

static int opd_mfg_core_set_rate(struct clk_hw *hw, unsigned long rate,
				 unsigned long prate)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);
	unsigned long best;
	unsigned int i;
	int ret;

	if (!g || !g->num_opps)
		return -ENODEV;

	best = opd_gpueb_round_rate(g, rate);
	for (i = 0; i < g->num_opps; i++) {
		if (g->opps[i].freq_hz == best)
			break;
	}
	if (i == g->num_opps)
		return -EINVAL;

	g->last_req_hz = rate;
	ret = opd_gpueb_set_oppidx(g, g->opps[i].index);
	if (ret)
		return ret;

	g->last_set_hz = best;
	g->last_oppidx = g->opps[i].index;
	return 0;
}

static const struct clk_ops opd_mfg_core_ops = {
	.recalc_rate	= opd_mfg_core_recalc_rate,
	.determine_rate	= opd_mfg_core_determine_rate,
	.set_rate	= opd_mfg_core_set_rate,
};

/*
 * "stacks": MT6897 has no stack OPP (firmware reports opp_num_stack = 0).
 * Keep the clock so panthor's optional clk_get("stacks") succeeds, but make
 * rate changes a no-op.
 */
static unsigned long opd_mfg_stacks_recalc_rate(struct clk_hw *hw,
						unsigned long prate)
{
	struct opd_gpueb *g = READ_ONCE(opd_gpueb);

	if (!g || !g->shared)
		return 0;

	return (unsigned long)readl(g->shared + GF_FREQ_CUR_STK) * 1000;
}

static int opd_mfg_stacks_determine_rate(struct clk_hw *hw,
					 struct clk_rate_request *req)
{
	return 0;
}

static int opd_mfg_stacks_set_rate(struct clk_hw *hw, unsigned long rate,
				   unsigned long prate)
{
	return 0;
}

static const struct clk_ops opd_mfg_stacks_ops = {
	.recalc_rate	= opd_mfg_stacks_recalc_rate,
	.determine_rate	= opd_mfg_stacks_determine_rate,
	.set_rate	= opd_mfg_stacks_set_rate,
};

static const struct clk_init_data opd_mfg_gate_init = {
	.name		= "mt6897-mfg-gate",
	.ops		= &opd_mfg_gate_ops,
};

static const struct clk_init_data opd_mfg_core_init = {
	.name		= "mt6897-mfg-core",
	.ops		= &opd_mfg_core_ops,
	.flags		= CLK_GET_RATE_NOCACHE,
};

static const struct clk_init_data opd_mfg_stacks_init = {
	.name		= "mt6897-mfg-stacks",
	.ops		= &opd_mfg_stacks_ops,
	.flags		= CLK_GET_RATE_NOCACHE,
};

#define OPD_MFG_NUM_CLKS	3

static int opd_mfg_probe(struct platform_device *pdev)
{
	struct clk_hw_onecell_data *data;
	struct opd_mfg *m;
	int ret;

	m = devm_kzalloc(&pdev->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(m->base))
		return dev_err_probe(&pdev->dev, PTR_ERR(m->base),
				     "cannot map MFG_CG registers\n");

	m->gate_hw.init = &opd_mfg_gate_init;
	m->core_hw.init = &opd_mfg_core_init;
	m->stacks_hw.init = &opd_mfg_stacks_init;

	ret = devm_clk_hw_register(&pdev->dev, &m->gate_hw);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "coregroup clk_hw_register failed\n");

	ret = devm_clk_hw_register(&pdev->dev, &m->core_hw);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "core clk_hw_register failed\n");

	ret = devm_clk_hw_register(&pdev->dev, &m->stacks_hw);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "stacks clk_hw_register failed\n");

	data = devm_kzalloc(&pdev->dev,
			    struct_size(data, hws, OPD_MFG_NUM_CLKS),
			    GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->num = OPD_MFG_NUM_CLKS;
	data->hws[0] = &m->gate_hw;	/* coregroup */
	data->hws[1] = &m->core_hw;	/* core */
	data->hws[2] = &m->stacks_hw;	/* stacks */

	ret = devm_of_clk_add_hw_provider(&pdev->dev, of_clk_hw_onecell_get,
					  data);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "clock provider registration failed\n");

	dev_info(&pdev->dev,
		 "MFG clocks ready: coregroup gate, core via GPUEB, stacks stub\n");
	return 0;
}

static const struct of_device_id opd_mfg_of_match[] = {
	{ .compatible = "mediatek,mt6897-mfg" },
	{ }
};
MODULE_DEVICE_TABLE(of, opd_mfg_of_match);

static struct platform_driver opd_mfg_driver = {
	.probe = opd_mfg_probe,
	.driver = {
		.name = "opd-mt6897-mfg-clks",
		.of_match_table = opd_mfg_of_match,
		.suppress_bind_attrs = true,
	},
};

/* ------------------------------------------------------------------ */
/* module                                                             */
/* ------------------------------------------------------------------ */
/*
 * Unloading this driver while panthor is bound is unsafe: panthor holds the
 * coregroup clock and the GPU stays powered, and a later reload was observed
 * to reset the whole SoC (see M1-RESULTS.md).  Pin the module by default.
 */
static bool allow_unload;
module_param(allow_unload, bool, 0444);
MODULE_PARM_DESC(allow_unload, "permit rmmod even though panthor depends on this module (unsafe, default: no)");

static int __init opd_gpu_pwr_init(void)
{
	int ret;

	/*
	 * Attach before panthor can bind: the GPU device exists as soon as the
	 * DT is populated, and udev is not allowed to auto-probe panthor
	 * (opd-gpu-blacklist.conf), so it is still unbound here.
	 */
	opd_gpu_attach_pm_domain();

	ret = platform_driver_register(&opd_mfg_driver);
	if (ret) {
		pr_err("opd-gpu-pwr: cannot register MFG clock driver: %d\n",
		       ret);
		opd_gpu_detach_pm_domain();
		return ret;
	}

	ret = platform_driver_register(&opd_gpueb_driver);
	if (ret) {
		pr_err("opd-gpu-pwr: cannot register GPUEB power driver: %d\n",
		       ret);
		platform_driver_unregister(&opd_mfg_driver);
		opd_gpu_detach_pm_domain();
		return ret;
	}

	if (!allow_unload)
		__module_get(THIS_MODULE);

	pr_info("opd-gpu-pwr: loaded (GPUEB power + DVFS clocks)\n");
	return 0;
}

static void __exit opd_gpu_pwr_exit(void)
{
	/* Undo opd_gpu_attach_pm_domain(): leave the device's own domain. */
	opd_gpu_detach_pm_domain();

	debugfs_remove_recursive(opd_debugfs_dir);
	opd_debugfs_dir = NULL;
	WRITE_ONCE(opd_gpueb, NULL);

	platform_driver_unregister(&opd_gpueb_driver);
	platform_driver_unregister(&opd_mfg_driver);
	pr_info("opd-gpu-pwr: unloaded\n");
}

module_init(opd_gpu_pwr_init);
module_exit(opd_gpu_pwr_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPD2407 (MT6897) GPUEB power-on and MFG DVFS clocks");
