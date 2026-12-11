// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MediaTek MT6897 SENINF bring-up driver (M1b).
 *
 * This driver only claims the DT node, maps the two register windows,
 * enables the clocks through runtime PM (which also powers CAM_MAIN and
 * CSI_RX through the generic power domains) and requests the SENINF IRQ.
 * It deliberately does not touch any register while the camera domains are
 * off: a camsys access with CAM_MAIN powered down hangs the SoC.
 *
 * Register access is provided through debugfs, always wrapped in
 * pm_runtime_get_sync()/pm_runtime_put_sync().
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <media/media-device.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mediabus.h>
#include <media/v4l2-mc.h>
#include <media/v4l2-subdev.h>

#include "regs/mtk_cam-seninf-top-ctrl.h"
#include "regs/mtk_cam-seninf-seninf1.h"
#include "regs/mtk_cam-seninf-seninf1-mux.h"
#include "regs/mtk_cam-seninf-seninf1-csi2.h"
#include "regs/mtk_cam-seninf-tg1.h"
#include "regs/mtk_cam-seninf-cammux-pcsr.h"
#include "regs/mtk_cam-seninf-cammux-gcsr.h"
#include "regs/mtk_cam-seninf-csirx_mac_top.h"
#include "regs/mtk_cam-seninf-csirx_mac_csi0.h"
#include "regs/mtk_cam-seninf-mipi-rx-ana-cdphy-csi0a.h"
#include "regs/mtk_cam-seninf-csi0-dphy.h"

#define SENINF_NUM_CLKS	6

/*
 * DT graph port layout:
 *
 *   port 0 = rear sensor  (CSI port 2)
 *   port 1 = front sensor (CSI port 0)
 *   port 2 = CAMSV_B (id 1, cam-mux 8)
 *   port 3 = CAMSV_C (id 2, cam-mux 16)
 *
 * The simple libcamera pipeline follows every source pad of a subdev when
 * the subdev does not implement the (still experimental) V4L2 streams
 * routing API.  Two cameras behind one 4-pad entity would therefore both
 * resolve to the first source pad.  Instead each port is exposed as its own
 * two-pad subdev, so the breadth-first search can only reach the CAMSV that
 * belongs to the sensor it started from.
 */
#define SENINF_DT_PORT_SINK_REAR	0
#define SENINF_DT_PORT_SINK_FRONT	1
#define SENINF_DT_PORT_SRC_REAR		2
#define SENINF_DT_PORT_SRC_FRONT	3
#define SENINF_DT_NUM_PORTS		4
#define SENINF_NUM_PORTS		2

/* Media pads of one per-port subdev. */
#define SENINF_PORT_PAD_SINK	0
#define SENINF_PORT_PAD_SRC	1
#define SENINF_PORT_NUM_PADS	2

/* SENINF register windows, see vendor mtk_cam_seninf_init_iomem(). */
#define SENINF_IF_STRIDE	0x1000
#define SENINF_IF_BASE		0x0200	/* SENINF index 0 (SENINF_1) */
#define SENINF_CSI2_BASE	0x0a00
#define SENINF_MUX_BASE		0x0d00	/* mux 0 (SENINF_MUX1) */
#define SENINF_MUX_STRIDE	0x1000
#define SENINF_CAMMUX0		0x17000
#define CAM_MUX_GCSR		0x17f00

/*
 * Legacy module parameter, kept so the r215 boot script (which passes
 * cammux_id=8) still loads.  The cam-mux is now selected per route, so this
 * value is only logged; runtime writes could not change anything.
 */
static int cammux_id;
module_param(cammux_id, int, 0444);
/* SENINF mux pixel mode: 0 = 1 px/cycle ... 3 = 8 px/cycle.
 * Vendor defaults to 2; this driver historically used 3.
 * Set at insmod time only: changing it after probe leaves the already
 * programmed mux banks inconsistent. */
static int pix_mode = 3;
module_param(pix_mode, int, 0444);
MODULE_PARM_DESC(pix_mode, "SENINF mux/cammux pixel mode (0..3)");
/* CSI-2 data type the cam_mux/CSI2 receiver filters for.
 * RAW10 = 0x2b, RAW8 = 0x2a.  Insmod-time only, see pix_mode. */
static int dt = 0x2b;
module_param(dt, int, 0444);
MODULE_PARM_DESC(dt, "CSI-2 data type filter (0x2b = RAW10, 0x2a = RAW8)");
/* Bus-width select for the CSI2 RX / top mux.
 * The vendor driver sets both to 1 for split ports only; these were
 * bisection knobs and are not used by the validated configuration. */
static int csi2_pix16;
module_param(csi2_pix16, int, 0444);
MODULE_PARM_DESC(csi2_pix16, "debug: set RG_CSI2_8_16_PIXEL_SEL");
static int top_share16;
module_param(top_share16, int, 0444);
MODULE_PARM_DESC(top_share16, "debug: set RG_8PIX_SHARE_16PIX_DATA");
MODULE_PARM_DESC(cammux_id, "SENINF cam-mux feeding the bound CAMSV (0 = camsv1, 8 = camsv2)");

#define SENINF_BITS(base, reg, field, val) do { \
	u32 __iomem *__p = (u32 __iomem *)((char __iomem *)(base) + (reg)); \
	u32 __v = readl(__p); \
	__v &= ~field##_MASK; \
	__v |= (((val) << field##_SHIFT) & field##_MASK); \
	writel(__v, __p); \
} while (0)

#define SENINF_REG(base, reg) \
	readl((u32 __iomem *)((char __iomem *)(base) + (reg)))

#define SENINF_SET(base, reg, val) do { \
	writel((val), (u32 __iomem *)((char __iomem *)(base) + (reg))); \
} while (0)

/**
 * struct mtk_seninf_port - one CSI receiver port of the SENINF block
 *
 * The two camera ports differ only in their register windows and in the
 * crossbar resources (SENINF instance, mux block, cam-mux) they use.  All
 * of the programming sequences are shared.
 */
struct mtk_seninf;

struct mtk_seninf_port {
	struct mtk_seninf *parent;
	const char *name;
	unsigned int csi_port;	/* CSI port number: 0 (front), 2 (rear) */
	unsigned int dt_sink;	/* DT graph port of the sensor endpoint */
	unsigned int dt_src;	/* DT graph port of the CAMSV endpoint */
	unsigned int seninf_idx;	/* SENINF_1 = 0, SENINF_5 = 4 */
	unsigned int mux_idx;	/* SENINF_MUXn index, 0-based */
	unsigned int cammux;	/* cam-mux block, 0 (CAMSV_A) / 8 (CAMSV_B) */
	u32 mux_vr;		/* mux_vr seen by the cam-mux src selector */

	void __iomem *if_ctrl;
	void __iomem *if_csi2;
	void __iomem *csi_rx_ana;
	void __iomem *csi_rx_anab;	/* second PHY half, AFIFO flush */
	void __iomem *dphy_top;
	void __iomem *mac_top;
	void __iomem *mac_csi;

	struct device_node *sensor_np;
	struct i2c_client *sensor_client;
	struct v4l2_subdev *sensor_sd;
	struct v4l2_mbus_framefmt fmt;
	bool streaming;

	/* One media entity per port; pads: 0 = sink, 1 = source. */
	struct v4l2_subdev sd;
	struct media_pad pads[SENINF_PORT_NUM_PADS];
};

struct mtk_seninf {
	struct device *dev;
	void __iomem *base;
	void __iomem *ana;
	/* Mapped window sizes for the debugfs 'reg' file (audit D-01). */
	u32 len_base;
	u32 len_ana;
	struct mtk_seninf_port ports[SENINF_NUM_PORTS];
	struct clk_bulk_data clks[SENINF_NUM_CLKS];
	int irq;
	struct dentry *debugfs;
	struct device *pd[2];		/* cam-main, csi-rx (attached by id) */
	u32 last_irq;
	u32 last_rcv;
	u32 last_frames;
	u32 last_mux_size;
	u32 last_mux_pixcnt;
	u32 last_mux_irq;
	u32 last_cam0_res;
	u32 last_cam0_err;
	char dbg_buf[8192];
	size_t dbg_len;

	/* media controller graph, shared with the sensors and CAMSVs */
	struct media_device media_dev;
	struct v4l2_device v4l2_dev;
	struct v4l2_async_notifier notifier;
};

static const char *const mtk_seninf_clk_names[SENINF_NUM_CLKS] = {
	"seninf", "cam", "camtg", "top-seninf", "top-seninf2", "top-camtm",
};

static const struct v4l2_mbus_framefmt mtk_seninf_default_fmt = {
	.code = MEDIA_BUS_FMT_SGRBG10_1X10,
	.width = 1280,
	.height = 720,
	.field = V4L2_FIELD_NONE,
	.colorspace = V4L2_COLORSPACE_RAW,
	.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT,
	.quantization = V4L2_QUANTIZATION_DEFAULT,
	.xfer_func = V4L2_XFER_FUNC_DEFAULT,
};

static irqreturn_t mtk_seninf_irq(int irq, void *data)
{
	struct mtk_seninf *priv = data;

	/*
	 * Do not read any register here.  The hardware interrupt is only
	 * unmasked by the streaming code, which keeps the device runtime
	 * active.  A spurious line while suspended must not touch camsys.
	 */
	dev_dbg_ratelimited(priv->dev, "irq %d\n", irq);
	return IRQ_HANDLED;
}

static int mtk_seninf_runtime_resume(struct device *dev)
{
	struct mtk_seninf *priv = dev_get_drvdata(dev);
	int ret;

	/* cam-main first, then csi-rx (the ana/CSI2 MAC block). */
	ret = pm_runtime_resume_and_get(priv->pd[0]);
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(priv->pd[1]);
	if (ret) {
		pm_runtime_put(priv->pd[0]);
		return ret;
	}

	ret = clk_bulk_prepare_enable(SENINF_NUM_CLKS, priv->clks);
	if (ret) {
		dev_err(dev, "failed to enable clocks: %d\n", ret);
		pm_runtime_put(priv->pd[1]);
		pm_runtime_put(priv->pd[0]);
	}
	return ret;
}

static int mtk_seninf_runtime_suspend(struct device *dev)
{
	struct mtk_seninf *priv = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(SENINF_NUM_CLKS, priv->clks);
	pm_runtime_put(priv->pd[1]);
	pm_runtime_put(priv->pd[0]);
	return 0;
}

static const struct dev_pm_ops mtk_seninf_pm_ops = {
	RUNTIME_PM_OPS(mtk_seninf_runtime_suspend, mtk_seninf_runtime_resume,
		       NULL)
};

/* ---------------------------------------------------------- port 2 */

static void mtk_port2_phyA_cal_one(void __iomem *base)
{
	SENINF_BITS(base, CDPHY_RX_ANA_1, RG_CSI0_BG_LPRX_VTL_SEL, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_1, RG_CSI0_BG_LPRX_VTH_SEL, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_BG_ALP_RX_VTL_SEL, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_BG_ALP_RX_VTH_SEL, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_1, RG_CSI0_BG_VREF_SEL, 0x8);
	SENINF_BITS(base, CDPHY_RX_ANA_1, RG_CSI0_CDPHY_EQ_DES_VREF_SEL, 0x2);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_BW, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_IS, 0x1);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_LATCH_EN, 0x1);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG0_EN, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG1_EN, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR0, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR1, 0x0);

	/* r50 termination */
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_L0P_T0A_HSRT_CODE, 0x10);
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_L0N_T0B_HSRT_CODE, 0x10);
	SENINF_BITS(base, CDPHY_RX_ANA_3, RG_CSI0_L1P_T0C_HSRT_CODE, 0x10);
	SENINF_BITS(base, CDPHY_RX_ANA_3, RG_CSI0_L1N_T1A_HSRT_CODE, 0x10);
	SENINF_BITS(base, CDPHY_RX_ANA_4, RG_CSI0_L2P_T1B_HSRT_CODE, 0x10);
	SENINF_BITS(base, CDPHY_RX_ANA_4, RG_CSI0_L2N_T1C_HSRT_CODE, 0x10);

	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_CPHY_T0_CDR_FIRST_EDGE_EN, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_CPHY_T1_CDR_FIRST_EDGE_EN, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_CPHY_T0_CDR_SELF_CAL_EN, 0x0);
	SENINF_BITS(base, CDPHY_RX_ANA_2, RG_CSI0_CPHY_T1_CDR_SELF_CAL_EN, 0x0);

	SENINF_BITS(base, CDPHY_RX_ANA_6, RG_CSI0_CPHY_T0_CDR_CK_DELAY, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_7, RG_CSI0_CPHY_T1_CDR_CK_DELAY, 0x4);
	SENINF_BITS(base, CDPHY_RX_ANA_6, RG_CSI0_CPHY_T0_CDR_AB_WIDTH, 0x9);
	SENINF_BITS(base, CDPHY_RX_ANA_6, RG_CSI0_CPHY_T0_CDR_BC_WIDTH, 0x9);
	SENINF_BITS(base, CDPHY_RX_ANA_6, RG_CSI0_CPHY_T0_CDR_CA_WIDTH, 0x9);
	SENINF_BITS(base, CDPHY_RX_ANA_7, RG_CSI0_CPHY_T1_CDR_AB_WIDTH, 0x9);
	SENINF_BITS(base, CDPHY_RX_ANA_7, RG_CSI0_CPHY_T1_CDR_BC_WIDTH, 0x9);
	SENINF_BITS(base, CDPHY_RX_ANA_7, RG_CSI0_CPHY_T1_CDR_CA_WIDTH, 0x9);

	/* MT6897: disable non-ULPS mode (iomem_ver == NULL branch) */
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_RESERVE, 0x400);
}

static void mtk_port2_phyA_cal(struct mtk_seninf_port *p)
{
	/* Every camera port is a 4D1C port: both PHY halves take part. */
	mtk_port2_phyA_cal_one(p->csi_rx_ana);
	mtk_port2_phyA_cal_one(p->csi_rx_anab);

	/*
	 * Vendor csirx_phyA_setting() programs the async-FIFO dummy-valid
	 * generator on the A half only, from the computed data rate
	 * (< 4 Gbps, multi-lane case).
	 */
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_1,
		    RG_CSI0_ASYNC_OPTION, 0x4);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_1,
		    RG_AFIFO_DUMMY_VALID_NUM, 0x3);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_1,
		    RG_AFIFO_DUMMY_VALID_EN, 0x1);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_1,
		    RG_AFIFO_DUMMY_VALID_PREPARE_NUM, 0x4);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_1,
		    AFIFO_DUMMY_VALID_GAP_NUM, 0x4);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ANA_SETTING_0,
		    CSR_ASYNC_FIFO_GATING_SEL, 0x2);
}

static void mtk_port2_phy_power_one(void __iomem *base, bool en)
{
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L0_T0AB_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L1_T1AB_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L2_T1BC_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T0BC_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T0CA_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T1CA_EQ_OS_CAL_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_BG_LPF_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_BG_CORE_EN, 0);
	udelay(200);

	if (!en)
		return;

	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_BG_CORE_EN, 1);
	udelay(30);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_BG_LPF_EN, 1);
	udelay(1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L0_T0AB_EQ_OS_CAL_EN, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L1_T1AB_EQ_OS_CAL_EN, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_L2_T1BC_EQ_OS_CAL_EN, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T0BC_EQ_OS_CAL_EN, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T0CA_EQ_OS_CAL_EN, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_8, RG_CSI0_XX_T1CA_EQ_OS_CAL_EN, 1);
	udelay(1);
}

static void mtk_port2_phy_power(struct mtk_seninf_port *p, bool en)
{
	mtk_port2_phy_power_one(p->csi_rx_ana, en);
	mtk_port2_phy_power_one(p->csi_rx_anab, en);
}

static void mtk_port2_dphy_params(struct mtk_seninf_port *p)
{
	void __iomem *base = p->dphy_top;
	/* HI846 vendor csi_param: settle 0x1a, clk settle 0x9, trail 0x10. */
	const u32 settle_dt = 0x1a;
	const u32 settle_ck = 0x9;
	const u32 trail = 0x10;

	SENINF_BITS(base, DPHY_RX_DATA_LANE0_HS_PARAMETER,
		    RG_CDPHY_RX_LD0_TRIO0_HS_SETTLE_PARAMETER, settle_dt);
	SENINF_BITS(base, DPHY_RX_DATA_LANE1_HS_PARAMETER,
		    RG_CDPHY_RX_LD1_TRIO1_HS_SETTLE_PARAMETER, settle_dt);
	SENINF_BITS(base, DPHY_RX_DATA_LANE2_HS_PARAMETER,
		    RG_CDPHY_RX_LD2_TRIO2_HS_SETTLE_PARAMETER, settle_dt);
	SENINF_BITS(base, DPHY_RX_DATA_LANE3_HS_PARAMETER,
		    RG_CDPHY_RX_LD3_TRIO3_HS_SETTLE_PARAMETER, settle_dt);

	SENINF_BITS(base, DPHY_RX_CLOCK_LANE0_HS_PARAMETER,
		    RG_DPHY_RX_LC0_HS_SETTLE_PARAMETER, settle_ck);
	SENINF_BITS(base, DPHY_RX_CLOCK_LANE1_HS_PARAMETER,
		    RG_DPHY_RX_LC1_HS_SETTLE_PARAMETER, settle_ck);

	SENINF_BITS(base, DPHY_RX_DATA_LANE0_HS_PARAMETER,
		    RG_CDPHY_RX_LD0_TRIO0_HS_PREPARE_PARAMETER, 0);
	SENINF_BITS(base, DPHY_RX_DATA_LANE1_HS_PARAMETER,
		    RG_CDPHY_RX_LD1_TRIO1_HS_PREPARE_PARAMETER, 0);
	SENINF_BITS(base, DPHY_RX_DATA_LANE2_HS_PARAMETER,
		    RG_CDPHY_RX_LD2_TRIO2_HS_PREPARE_PARAMETER, 0);
	SENINF_BITS(base, DPHY_RX_DATA_LANE3_HS_PARAMETER,
		    RG_CDPHY_RX_LD3_TRIO3_HS_PREPARE_PARAMETER, 0);

	SENINF_BITS(base, DPHY_RX_DATA_LANE0_HS_PARAMETER,
		    RG_CDPHY_RX_LD0_TRIO0_HS_TRAIL_PARAMETER, trail);
	SENINF_BITS(base, DPHY_RX_DATA_LANE1_HS_PARAMETER,
		    RG_CDPHY_RX_LD1_TRIO1_HS_TRAIL_PARAMETER, trail);
	SENINF_BITS(base, DPHY_RX_DATA_LANE2_HS_PARAMETER,
		    RG_CDPHY_RX_LD2_TRIO2_HS_TRAIL_PARAMETER, trail);
	SENINF_BITS(base, DPHY_RX_DATA_LANE3_HS_PARAMETER,
		    RG_CDPHY_RX_LD3_TRIO3_HS_TRAIL_PARAMETER, trail);

	SENINF_BITS(base, DPHY_RX_DATA_LANE0_HS_PARAMETER,
		    RG_CDPHY_RX_LD0_TRIO0_HS_TRAIL_EN, 1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE1_HS_PARAMETER,
		    RG_CDPHY_RX_LD1_TRIO1_HS_TRAIL_EN, 1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE2_HS_PARAMETER,
		    RG_CDPHY_RX_LD2_TRIO2_HS_TRAIL_EN, 1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE3_HS_PARAMETER,
		    RG_CDPHY_RX_LD3_TRIO3_HS_TRAIL_EN, 1);

	/*
	 * Vendor csirx_dphy_init() enables the deskew block with all lane
	 * delay inputs at zero; only the initial delay calibration
	 * (INIT_DESKEW_SUPPORT) is absent on this build.
	 */
	SENINF_BITS(base, DPHY_RX_DESKEW_CTRL, RG_DPHY_RX_DESKEW_EN, 1);
	SENINF_BITS(base, DPHY_RX_DESKEW_LANE0_CTRL,
		    DPHY_RX_DESKEW_L0_DELAY_EN, 0);
	SENINF_BITS(base, DPHY_RX_DESKEW_LANE1_CTRL,
		    DPHY_RX_DESKEW_L1_DELAY_EN, 0);
	SENINF_BITS(base, DPHY_RX_DESKEW_LANE2_CTRL,
		    DPHY_RX_DESKEW_L2_DELAY_EN, 0);
	SENINF_BITS(base, DPHY_RX_DESKEW_LANE3_CTRL,
		    DPHY_RX_DESKEW_L3_DELAY_EN, 0);

	SENINF_BITS(base, DPHY_RX_DATA_LANE0_HS_PARAMETER,
		    RG_CDPHY_RX_LD0_TRIO0_HS_PREPARE_EN, 0x1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE1_HS_PARAMETER,
		    RG_CDPHY_RX_LD1_TRIO1_HS_PREPARE_EN, 0x1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE2_HS_PARAMETER,
		    RG_CDPHY_RX_LD2_TRIO2_HS_PREPARE_EN, 0x1);
	SENINF_BITS(base, DPHY_RX_DATA_LANE3_HS_PARAMETER,
		    RG_CDPHY_RX_LD3_TRIO3_HS_PREPARE_EN, 0x1);

	SENINF_BITS(base, DPHY_RX_CLOCK_LANE0_HS_PARAMETER,
		    RG_DPHY_RX_LC0_HS_PREPARE_PARAMETER, 0x0);
	SENINF_BITS(base, DPHY_RX_CLOCK_LANE0_HS_PARAMETER,
		    RG_DPHY_RX_LC0_HS_PREPARE_EN, 0x1);
	SENINF_BITS(base, DPHY_RX_CLOCK_LANE1_HS_PARAMETER,
		    RG_DPHY_RX_LC1_HS_PREPARE_PARAMETER, 0x0);
	SENINF_BITS(base, DPHY_RX_CLOCK_LANE1_HS_PARAMETER,
		    RG_DPHY_RX_LC1_HS_PREPARE_EN, 0x1);
}

static void mtk_port2_mac_top(struct mtk_seninf_port *p)
{
	void __iomem *base = p->mac_top;

	/* Neither camera port is a split port. */
	SENINF_BITS(base, CSIRX_MAC_TOP_CTRL, RG_8PIX_SHARE_16PIX_DATA,
		    top_share16 ? 1 : 0);
	SENINF_BITS(base, CSIRX_MAC_TOP_PHY_CTRL_CSI0,
		    PHY_SENINF_MUX0_CPHY_EN, 0);
	SENINF_BITS(base, CSIRX_MAC_TOP_PHY_CTRL_CSI0,
		    PHY_SENINF_MUX0_DPHY_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_TOP_PHY_CTRL_CSI0,
		    RG_PHY_SENINF_MUX0_CPHY_MODE, 0);
}

static void mtk_port2_mac_csi(struct mtk_seninf_port *p)
{
	void __iomem *base = p->mac_csi;
	u32 dt0_before = SENINF_REG(base, CSIRX_MAC_CSI2_DT0);
	u32 dt2_before = SENINF_REG(base, CSIRX_MAC_CSI2_DT2);

	dev_info(p->parent->dev, "%s mac_csi before: dt0=0x%08x dt2=0x%08x\n",
		 p->name, dt0_before, dt2_before);

	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_CPHY_SEL, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_EN, CSI2_LANE0_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_EN, CSI2_LANE1_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_EN, CSI2_LANE2_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_EN, CSI2_LANE3_EN, 1);

	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_8_16_PIXEL_SEL,
		    csi2_pix16 ? 1 : 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_ECC_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_B2P_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_IMG_PACKET_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_SPEC_V2P0_SEL, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_MULTI_FRAME_VLD_EN, 1);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_VS_OUTPUT_MODE, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_OPT, RG_CSI2_VS_OUPUT_LEN_SEL, 0);

	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_CYCLE_CNT, 0x1f);
	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_CYCLE_CNT_OPT, 1);

	/*
	 * CSI2 RX data-type map (vendor mtk_cam_seninf_reset_dt_remap()).
	 * The MAC needs these DT numbers to know how many bits each RAW
	 * packet carries.  Without the RAW10 entry the RAW10 packet (DT
	 * 0x2b) is not expanded and reaches CAMSV as 8-bit samples.
	 */
	SENINF_SET(base, CSIRX_MAC_CSI2_FORCEDT0, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_DT0, RG_CSI2_RAW10_DT, 0x2b);
	SENINF_BITS(base, CSIRX_MAC_CSI2_DT0, RG_CSI2_RAW12_DT, 0x2c);
	SENINF_BITS(base, CSIRX_MAC_CSI2_DT0, RG_CSI2_RAW14_DT, 0x2d);
	SENINF_BITS(base, CSIRX_MAC_CSI2_DT0, RG_CSI2_RAW16_DT, 0x2e);
	/* Never force every packet to RAW8. */
	SENINF_BITS(base, CSIRX_MAC_CSI2_DT2, RG_FORCE_RAW8_PKT, 0);

	SENINF_SET(base, CSIRX_MAC_CSI2_IRQ_EN, 0xffffffff);
	SENINF_BITS(base, CSIRX_MAC_CSI2_DBG_CTRL,
		    RG_CSI2_DBG_PACKET_CNT_EN, 1);

	/* D-PHY resync defaults */
	SENINF_BITS(base, CSIRX_MAC_CSI2_HDR_MODE_0, RG_CSI2_HEADER_MODE, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_HDR_MODE_0, RG_CSI2_HEADER_LEN, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_DMY_CYCLE, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_DMY_CNT, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_DMY_EN, 0);
	SENINF_BITS(base, CSIRX_MAC_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_LRTE_EN, 0);

	/*
	 * The vendor driver never enables the CSI2 size checker on MT6897
	 * (iomem_ver == NULL).  It was only added here as a probe and its
	 * HSIZE unit does not match pixel counts, so keep it off.
	 */
	SENINF_SET(base, CSIRX_MAC_CSI2_SIZE_CHK_CTRL0, 0);
	SENINF_SET(base, CSIRX_MAC_CSI2_SIZE_CHK_EXP0, 0);
}

static void mtk_port2_seninf_ctrl(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;
	u32 val;

	/*
	 * Vendor mtk_cam_seninf_set_seninf_top_ctrl2(): bit N belongs to CSI
	 * port N.  It splits the AFIFO pop from 1T to 2T.
	 */
	val = SENINF_REG(priv->base, SENINF_TOP_CTRL2);
	SENINF_SET(priv->base, SENINF_TOP_CTRL2,
		   val | BIT(p->csi_port));

	SENINF_BITS(p->if_ctrl, SENINF_CSI2_CTRL, RG_SENINF_CSI2_EN, 1);
	SENINF_BITS(p->if_ctrl, SENINF_CTRL, SENINF_EN, 1);
}

/*
 * SENINF CSI2 source select: one virtual channel, VC0 / DT 0x2b (RAW10),
 * routed into channel group 0.  Without this the SENINF block never
 * forwards the packets that the CSI2 MAC already receives.
 */
static void mtk_port2_vc_ctrl(struct mtk_seninf_port *p)
{
	void __iomem *base = p->if_csi2;

	SENINF_SET(base, SENINF_CSI2_S0_DI_CTRL, 0);
	SENINF_SET(base, SENINF_CSI2_S1_DI_CTRL, 0);
	SENINF_SET(base, SENINF_CSI2_CH0_CTRL, 0);
	SENINF_SET(base, SENINF_CSI2_CH1_CTRL, 0);

	SENINF_BITS(base, SENINF_CSI2_S0_DI_CTRL, RG_CSI2_S0_DT_SEL,
		    (u32)dt);
	SENINF_BITS(base, SENINF_CSI2_S0_DI_CTRL, RG_CSI2_S0_VC_SEL, 0);
	SENINF_BITS(base, SENINF_CSI2_S0_DI_CTRL,
		    RG_CSI2_S0_DT_INTERLEAVE_MODE, 1);
	SENINF_BITS(base, SENINF_CSI2_S0_DI_CTRL,
		    RG_CSI2_S0_VC_INTERLEAVE_EN, 1);
	SENINF_BITS(base, SENINF_CSI2_CH0_CTRL, RG_CSI2_CH0_S0_GRP_EN, 1);
}

/*
 * Point top-level mux n at SENINF instance p->seninf_idx.  SENINF_TOP_MUX_CTRL_0
 * holds four 5-bit source selectors, one per mux, at 8-bit stride.
 */
static void mtk_port2_top_mux(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;
	u32 shift = p->mux_idx * 8;
	u32 val;

	val = SENINF_REG(priv->base, SENINF_TOP_MUX_CTRL_0);
	val &= ~(0x1f << shift);
	val |= (p->seninf_idx & 0x1f) << shift;
	SENINF_SET(priv->base, SENINF_TOP_MUX_CTRL_0, val);
}

/*
 * SENINF mux block -> mux_vr, pixel mode 3 (8-pixel/10-bit).
 * Mirrors vendor mtk_cam_seninf_mux() + _set_mux_ctrl() + _set_top_mux_ctrl()
 * + _set_mux_vc_split_all() for a single VC.
 */
static void mtk_port2_mux1(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;
	void __iomem *mux = priv->base + SENINF_MUX_BASE +
			    SENINF_MUX_STRIDE * p->mux_idx;
	u32 tmp;

	SENINF_BITS(mux, SENINF_MUX_CTRL_1, RG_SENINF_MUX_SRC_SEL,
		    0x8 /* MIPI_SENSOR | VC_CH_GROUP_0 */);
	SENINF_BITS(mux, SENINF_MUX_CTRL_1, RG_SENINF_MUX_PIX_MODE_SEL,
		    (u32)pix_mode);
	SENINF_BITS(mux, SENINF_MUX_OPT, RG_SENINF_MUX_VS_SPLIT_EN, 1);
	SENINF_BITS(mux, SENINF_MUX_OPT, RG_SENINF_MUX_HSYNC_POL, 0);
	SENINF_BITS(mux, SENINF_MUX_OPT, RG_SENINF_MUX_VSYNC_POL, 0);

	/* Software reset pulse (CTRL_0 bits 1-2), as vendor does. */
	tmp = SENINF_REG(mux, SENINF_MUX_CTRL_0);
	SENINF_SET(mux, SENINF_MUX_CTRL_0, tmp | 0x6);
	SENINF_SET(mux, SENINF_MUX_CTRL_0, tmp & ~0x6);

	/* VC split bank 0: B0 takes VC0 and becomes the reference bank. */
	SENINF_BITS(mux, SENINF_MUX_VC_SEL0, RG_SENINF_MUX_B0_VC_SEL, 0);
	SENINF_BITS(mux, SENINF_MUX_VC_SEL0, RG_SENINF_MUX_B0_VC_REF_EN, 1);

	mtk_port2_top_mux(p);

	SENINF_BITS(mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 1);
}

static void mtk_port2_cammux0_page(struct mtk_seninf_port *p, bool inner)
{
	struct mtk_seninf *priv = p->parent;
	void __iomem *pcsr = priv->base + SENINF_CAMMUX0 +
			     0x40 * p->cammux;
	void __iomem *gcsr = priv->base + CAM_MUX_GCSR;

	/* inner = page 0, outer = page 1 */
	SENINF_BITS(gcsr, SENINF_CAM_MUX_GCSR_DYN_CTRL,
		    RG_SENINF_CAM_MUX_GCSR_DYN_PAGE_SEL, inner ? 0 : 1);

	/* VC0 / RAW10 filter, tag 0 page 0. */
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_OPT,
		    RG_SENINF_CAM_MUX_PCSR_TAG_VC_DT_PAGE_SEL, 0);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_OPT,
		    RG_SENINF_CAM_MUX_PCSR_VC_SEL, 0);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_OPT,
		    RG_SENINF_CAM_MUX_PCSR_VC_SEL_EN, 1);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_OPT,
		    RG_SENINF_CAM_MUX_PCSR_DT_SEL, (u32)dt);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_OPT,
		    RG_SENINF_CAM_MUX_PCSR_DT_SEL_EN, 1);

	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_TAG_VC_SEL,
		    RG_SENINF_CAM_MUX_TAG_VC_SEL_4N_0, 0);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_TAG_VC_SEL,
		    RG_SENINF_CAM_MUX_TAG_VC_SEL_4N_0_EN, 1);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_TAG_DT_SEL,
		    RG_SENINF_CAM_MUX_TAG_DT_SEL_4N_0, (u32)dt);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_TAG_DT_SEL,
		    RG_SENINF_CAM_MUX_TAG_DT_SEL_4N_0_EN, 1);

	/* Source = this mux's mux_vr, expected frame size, pixel mode 3. */
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_CTRL,
		    RG_SENINF_CAM_MUX_PCSR_SRC_SEL, p->mux_vr);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_CTRL,
		    CAM_MUX_PCSR_NEXT_SRC_SEL, p->mux_vr);
	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_CTRL,
		    RG_SENINF_CAM_MUX_PCSR_CHK_PIX_MODE, (u32)pix_mode);
	SENINF_SET(pcsr, SENINF_CAM_MUX_PCSR_CHK_CTL,
		   (p->fmt.height << 16) | p->fmt.width);

	SENINF_BITS(pcsr, SENINF_CAM_MUX_PCSR_CTRL,
		    RG_SENINF_CAM_MUX_PCSR_EN, 1);
}

static void mtk_port2_cammux0(struct mtk_seninf_port *p)
{
	mtk_port2_cammux0_page(p, false);
	mtk_port2_cammux0_page(p, true);
}

static void mtk_port2_phyA_lane_one(void __iomem *base, bool is_b)
{
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_CPHY_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L0_CKMODE_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L1_CKMODE_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L2_CKMODE_EN, 0);

	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L0_CKSEL, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L1_CKSEL, 1);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L2_CKSEL, 1);

	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L0_CKMODE_EN, 0);
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L1_CKMODE_EN, 0);
	/*
	 * In 4D1C only PHY A carries the clock lane (L2).  Vendor leaves
	 * PHY B's L2 in data mode; treating it as a clock lane silently
	 * kills one of the four data lanes.
	 */
	SENINF_BITS(base, CDPHY_RX_ANA_0, RG_CSI0_DPHY_L2_CKMODE_EN,
		    is_b ? 0 : 1);
}

static void mtk_port2_phyA_lane(struct mtk_seninf_port *p)
{
	mtk_port2_phyA_lane_one(p->csi_rx_ana, false);
	mtk_port2_phyA_lane_one(p->csi_rx_anab, true);

	/* Vendor csirx_phyA_setting() powers both PHY halves here. */
	mtk_port2_phy_power(p, true);
}

static void mtk_port2_dphy_lanes(struct mtk_seninf_port *p)
{
	void __iomem *base = p->dphy_top;

	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LC0_EN, 1);
	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LC1_EN, 0);
	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LD0_EN, 1);
	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LD1_EN, 1);
	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LD2_EN, 1);
	SENINF_BITS(base, DPHY_RX_LANE_EN, DPHY_RX_LD3_EN, 1);

	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LC0_SEL, 2);
	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LC1_SEL, 0);
	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LD0_SEL, 1);
	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LD1_SEL, 3);
	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LD2_SEL, 0);
	SENINF_BITS(base, DPHY_RX_LANE_SELECT, RG_DPHY_RX_LD3_SEL, 4);

	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ASYM_AFIFO_CTRL_0,
		    L0_AFIFO_FLUSH_EN, 0x1);
	SENINF_BITS(p->csi_rx_ana, CDPHY_RX_ASYM_AFIFO_CTRL_0,
		    L1_AFIFO_FLUSH_EN, 0x1);
	SENINF_BITS(p->csi_rx_anab, CDPHY_RX_ASYM_AFIFO_CTRL_0,
		    L0_AFIFO_FLUSH_EN, 0x1);
	SENINF_BITS(p->csi_rx_anab, CDPHY_RX_ASYM_AFIFO_CTRL_0,
		    L1_AFIFO_FLUSH_EN, 0x1);

	SENINF_BITS(base, DPHY_RX_LANE_SELECT, DPHY_RX_CK_DATA_MUX_EN, 1);
	SENINF_BITS(base, DPHY_RX_HS_RX_EN_SW, RG_DPHY_PHY_PN_SWAP_EN, 0);
	SENINF_BITS(base, DPHY_DPHYV21_CTRL, RG_DPHY_RX_SYNC_METH_SEL, 1);
	SENINF_SET(base, DPHY_RX_SPARE0, 0xf1);
	SENINF_SET(base, DPHY_RX_IRQ_EN, 0xf);
}

static void mtk_port2_reset(struct mtk_seninf_port *p)
{
	SENINF_BITS(p->if_ctrl, SENINF_CSI2_CTRL, SENINF_CSI2_SW_RST, 1);
	udelay(1);
	SENINF_BITS(p->if_ctrl, SENINF_CSI2_CTRL, SENINF_CSI2_SW_RST, 0);
	SENINF_BITS(p->mac_top, CSIRX_MAC_TOP_CTRL, SENINF_TOP_SW_RST, 1);
	udelay(1);
	SENINF_BITS(p->mac_top, CSIRX_MAC_TOP_CTRL, SENINF_TOP_SW_RST, 0);
}

static int mtk_seninf_sensor_stream(struct mtk_seninf_port *p, int on)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
		.pad = 0,
	};
	struct v4l2_subdev *sd;
	int ret;

	if (!p->sensor_np)
		return -ENODEV;

	if (on)
		fmt.format = p->fmt;

	if (p->sensor_sd) {
		sd = p->sensor_sd;
	} else {
		if (!p->sensor_client) {
			struct device *d;

			d = bus_find_device_by_of_node(&i2c_bus_type,
						       p->sensor_np);
			if (!d)
				return -EPROBE_DEFER;
			p->sensor_client = to_i2c_client(d);
		}

		sd = i2c_get_clientdata(p->sensor_client);
		if (!sd)
			return -ENODEV;
	}

	if (on) {
		ret = v4l2_subdev_call(sd, pad, set_fmt, NULL, &fmt);
		if (ret)
			return ret;
		/* The sensor may have clamped the size to a supported mode. */
		p->fmt = fmt.format;
		dev_info(p->parent->dev, "%s sensor format %ux%u code 0x%x\n",
			 p->name, fmt.format.width, fmt.format.height,
			 fmt.format.code);
	}

	return v4l2_subdev_call(sd, video, s_stream, on);
}

static void mtk_port2_dump_route(struct mtk_seninf_port *p, const char *tag)
{
	struct mtk_seninf *priv = p->parent;
	void __iomem *mux = priv->base + SENINF_MUX_BASE +
			    SENINF_MUX_STRIDE * p->mux_idx;
	void __iomem *pcsr = priv->base + SENINF_CAMMUX0 + 0x40 * p->cammux;
	u32 mux0 = SENINF_REG(mux, SENINF_MUX_CTRL_0);
	u32 mux1 = SENINF_REG(mux, SENINF_MUX_CTRL_1);
	u32 top = SENINF_REG(priv->base, SENINF_TOP_MUX_CTRL_0);
	u32 cam = SENINF_REG(pcsr, SENINF_CAM_MUX_PCSR_CTRL);
	u32 camopt = SENINF_REG(pcsr, SENINF_CAM_MUX_PCSR_OPT);

	dev_info(priv->dev,
		 "%s route[%s]: mux%u 0x%08x/0x%08x top=0x%08x cam=0x%08x opt=0x%08x dt0=0x%08x dt2=0x%08x\n",
		 p->name, tag, p->mux_idx, mux0, mux1, top, cam, camopt,
		 SENINF_REG(p->mac_csi, CSIRX_MAC_CSI2_DT0),
		 SENINF_REG(p->mac_csi, CSIRX_MAC_CSI2_DT2));
}

static void mtk_port2_sample(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;
	void __iomem *mux = priv->base + SENINF_MUX_BASE +
			    SENINF_MUX_STRIDE * p->mux_idx;
	void __iomem *pcsr = priv->base + SENINF_CAMMUX0 + 0x40 * p->cammux;

	priv->last_irq = SENINF_REG(p->mac_csi, CSIRX_MAC_CSI2_IRQ_STATUS);
	priv->last_rcv = SENINF_REG(p->mac_csi, CSIRX_MAC_CSI2_SIZE_CHK_RCV0);
	priv->last_frames = SENINF_REG(p->mac_csi,
				       CSIRX_MAC_CSI2_LINE_FRAME_NUM);
	priv->last_mux_size = SENINF_REG(mux, SENINF_MUX_SIZE);
	priv->last_mux_pixcnt = SENINF_REG(mux, SENINF_MUX_PIX_CNT);
	priv->last_mux_irq = SENINF_REG(mux, SENINF_MUX_IRQ_STATUS);
	priv->last_cam0_res = SENINF_REG(pcsr, SENINF_CAM_MUX_PCSR_CHK_RES);
	priv->last_cam0_err = SENINF_REG(pcsr,
					 SENINF_CAM_MUX_PCSR_CHK_ERR_RES);
}

static int mtk_seninf_port2_start(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;
	int ret;

	if (p->streaming)
		return 0;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	mtk_port2_reset(p);
	mtk_port2_phyA_cal(p);
	mtk_port2_dphy_params(p);
	mtk_port2_mac_top(p);
	mtk_port2_mac_csi(p);
	mtk_port2_vc_ctrl(p);
	mtk_port2_seninf_ctrl(p);
	mtk_port2_phyA_lane(p);
	mtk_port2_dphy_lanes(p);
	mtk_port2_mux1(p);
	mtk_port2_cammux0(p);
	mtk_port2_dump_route(p, "after-config");

	/* Clear stale MAC status before the sensor starts. */
	SENINF_SET(p->mac_csi, CSIRX_MAC_CSI2_IRQ_STATUS, 0xffffffff);

	ret = mtk_seninf_sensor_stream(p, 1);
	if (ret) {
		dev_err(priv->dev, "%s sensor stream on failed: %d\n",
			p->name, ret);
		mtk_port2_phy_power(p, false);
		SENINF_SET(p->if_csi2, SENINF_CSI2_EN, 0);
		pm_runtime_put_sync(priv->dev);
		return ret;
	}

	msleep(300);
	mtk_port2_dump_route(p, "after-stream");
	mtk_port2_sample(p);
	dev_info(priv->dev,
		 "%s sample1: irq=0x%08x mux=0x%08x pix=0x%08x mxirq=0x%08x cam=0x%08x/%08x\n",
		 p->name, priv->last_irq, priv->last_mux_size,
		 priv->last_mux_pixcnt, priv->last_mux_irq,
		 priv->last_cam0_res, priv->last_cam0_err);

	msleep(300);
	mtk_port2_dump_route(p, "final");
	mtk_port2_sample(p);
	p->streaming = true;

	dev_info(priv->dev,
		 "%s up: irq=0x%08x mux=0x%08x (h=%u v=%u) pix=0x%08x mxirq=0x%08x cam=0x%08x/%08x frames=0x%08x\n",
		 p->name, priv->last_irq, priv->last_mux_size,
		 priv->last_mux_size & 0xffff, priv->last_mux_size >> 16,
		 priv->last_mux_pixcnt, priv->last_mux_irq,
		 priv->last_cam0_res, priv->last_cam0_err, priv->last_frames);
	return 0;
}

static int mtk_seninf_port2_stop(struct mtk_seninf_port *p)
{
	struct mtk_seninf *priv = p->parent;

	if (!p->streaming)
		return 0;

	mtk_seninf_sensor_stream(p, 0);
	mtk_port2_phy_power(p, false);
	SENINF_SET(p->if_csi2, SENINF_CSI2_EN, 0);
	SENINF_SET(p->mac_csi, CSIRX_MAC_CSI2_IRQ_STATUS, 0xffffffff);
	p->streaming = false;
	pm_runtime_put_sync(priv->dev);
	return 0;
}

/* ------------------------------------------------------- media graph */

struct mtk_seninf_async_subdev {
	struct v4l2_async_connection asc;
	unsigned int port;
};

static int mtk_seninf_init_state(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt;
	unsigned int pad;

	for (pad = 0; pad < SENINF_PORT_NUM_PADS; pad++) {
		fmt = v4l2_subdev_state_get_format(state, pad, 0);
		if (!fmt)
			return -EINVAL;
		*fmt = mtk_seninf_default_fmt;
	}

	return 0;
}

static int mtk_seninf_enum_mbus_code(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index || code->pad >= SENINF_PORT_NUM_PADS)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	return 0;
}

static int mtk_seninf_enum_frame_size(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *state,
				      struct v4l2_subdev_frame_size_enum *fse)
{
	static const struct v4l2_area sizes[] = {
		{ .width = 1280, .height = 720 },
		{ .width = 1632, .height = 1224 },
	};

	if (fse->index >= ARRAY_SIZE(sizes) ||
	    fse->pad >= SENINF_PORT_NUM_PADS)
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;

	fse->min_width = sizes[fse->index].width;
	fse->max_width = sizes[fse->index].width;
	fse->min_height = sizes[fse->index].height;
	fse->max_height = sizes[fse->index].height;
	return 0;
}

/* Return the port behind a DT graph port number. */
static struct mtk_seninf_port *mtk_seninf_port_by_dt_port(struct mtk_seninf *priv,
							  u32 port)
{
	unsigned int i;

	for (i = 0; i < SENINF_NUM_PORTS; i++) {
		if (port == priv->ports[i].dt_sink ||
		    port == priv->ports[i].dt_src)
			return &priv->ports[i];
	}
	return NULL;
}

static int mtk_seninf_set_fmt(struct v4l2_subdev *sd,
			      struct v4l2_subdev_state *state,
			      struct v4l2_subdev_format *fmt)
{
	struct mtk_seninf_port *p = v4l2_get_subdevdata(sd);
	struct v4l2_mbus_framefmt *format, *other;
	u32 other_pad;

	if (fmt->pad >= SENINF_PORT_NUM_PADS)
		return -EINVAL;

	if (fmt->format.code != MEDIA_BUS_FMT_SGRBG10_1X10)
		fmt->format.code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	if (!fmt->format.width)
		fmt->format.width = mtk_seninf_default_fmt.width;
	if (!fmt->format.height)
		fmt->format.height = mtk_seninf_default_fmt.height;

	format = v4l2_subdev_state_get_format(state, fmt->pad, fmt->stream);
	if (!format)
		return -EINVAL;
	*format = fmt->format;

	/* SENINF is a bridge: both pads of this route carry one format. */
	other_pad = fmt->pad == SENINF_PORT_PAD_SINK ?
		    SENINF_PORT_PAD_SRC : SENINF_PORT_PAD_SINK;
	other = v4l2_subdev_state_get_format(state, other_pad, 0);
	if (other)
		*other = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE)
		p->fmt = fmt->format;

	return 0;
}

static int mtk_seninf_enable_streams(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     u32 pad, u64 streams_mask)
{
	struct mtk_seninf_port *p = v4l2_get_subdevdata(sd);

	if (pad != SENINF_PORT_PAD_SRC)
		return -EINVAL;

	return mtk_seninf_port2_start(p);
}

static int mtk_seninf_disable_streams(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *state,
				      u32 pad, u64 streams_mask)
{
	struct mtk_seninf_port *p = v4l2_get_subdevdata(sd);

	if (pad != SENINF_PORT_PAD_SRC)
		return -EINVAL;

	return mtk_seninf_port2_stop(p);
}

static const struct v4l2_subdev_pad_ops mtk_seninf_pad_ops = {
	.enum_mbus_code = mtk_seninf_enum_mbus_code,
	.enum_frame_size = mtk_seninf_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = mtk_seninf_set_fmt,
	.enable_streams = mtk_seninf_enable_streams,
	.disable_streams = mtk_seninf_disable_streams,
	.link_validate = v4l2_subdev_link_validate_default,
};

static const struct v4l2_subdev_ops mtk_seninf_subdev_ops = {
	.pad = &mtk_seninf_pad_ops,
};

static const struct v4l2_subdev_internal_ops mtk_seninf_internal_ops = {
	.init_state = mtk_seninf_init_state,
};

static int mtk_seninf_get_fwnode_pad(struct media_entity *entity,
				     struct fwnode_endpoint *endpoint)
{
	struct v4l2_subdev *sd = media_entity_to_v4l2_subdev(entity);
	struct mtk_seninf_port *p = v4l2_get_subdevdata(sd);

	if (endpoint->id)
		return -ENXIO;

	if (endpoint->port == p->dt_sink)
		return SENINF_PORT_PAD_SINK;
	if (endpoint->port == p->dt_src)
		return SENINF_PORT_PAD_SRC;

	return -ENXIO;
}

static const struct media_entity_operations mtk_seninf_media_ops = {
	.get_fwnode_pad = mtk_seninf_get_fwnode_pad,
	.link_validate = v4l2_subdev_link_validate,
};

static int mtk_seninf_parse_endpoint(struct mtk_seninf *priv,
				     unsigned int port)
{
	struct mtk_seninf_async_subdev *asd;
	struct fwnode_handle *ep, *remote;

	ep = fwnode_graph_get_endpoint_by_id(dev_fwnode(priv->dev), port, 0, 0);
	if (!ep)
		return 0;

	remote = fwnode_graph_get_remote_endpoint(ep);
	fwnode_handle_put(ep);
	if (!remote)
		return 0;

	asd = v4l2_async_nf_add_fwnode(&priv->notifier, remote,
				       struct mtk_seninf_async_subdev);
	fwnode_handle_put(remote);
	if (IS_ERR(asd))
		return PTR_ERR(asd);

	asd->port = port;
	return 0;
}

static int mtk_seninf_notifier_bound(struct v4l2_async_notifier *notifier,
				     struct v4l2_subdev *sd,
				     struct v4l2_async_connection *asc)
{
	struct mtk_seninf *priv = container_of(notifier, struct mtk_seninf,
					       notifier);
	struct mtk_seninf_async_subdev *asd =
		container_of(asc, struct mtk_seninf_async_subdev, asc);
	struct mtk_seninf_port *p = mtk_seninf_port_by_dt_port(priv, asd->port);
	int ret;

	if (!p) {
		dev_err(priv->dev, "no port for SENINF DT port %u\n", asd->port);
		return -EINVAL;
	}

	dev_info(priv->dev, "%s bound to SENINF %s DT port %u\n",
		 sd->entity.name, p->name, asd->port);

	if (asd->port == p->dt_sink) {
		p->sensor_sd = sd;
		ret = media_create_pad_link(&sd->entity, 0, &p->sd.entity,
					    SENINF_PORT_PAD_SINK,
					    MEDIA_LNK_FL_IMMUTABLE |
					    MEDIA_LNK_FL_ENABLED);
	} else {
		ret = media_create_pad_link(&p->sd.entity, SENINF_PORT_PAD_SRC,
					    &sd->entity, 0,
					    MEDIA_LNK_FL_IMMUTABLE |
					    MEDIA_LNK_FL_ENABLED);
	}

	if (ret)
		dev_err(priv->dev, "failed to link %s on pad %u: %d\n",
			sd->entity.name, asd->port, ret);
	return ret;
}

static int mtk_seninf_notifier_complete(struct v4l2_async_notifier *notifier)
{
	struct mtk_seninf *priv = container_of(notifier, struct mtk_seninf,
					       notifier);

	return v4l2_device_register_subdev_nodes(&priv->v4l2_dev);
}

static const struct v4l2_async_notifier_operations mtk_seninf_async_ops = {
	.bound = mtk_seninf_notifier_bound,
	.complete = mtk_seninf_notifier_complete,
};

static int mtk_seninf_async_register(struct mtk_seninf *priv)
{
	unsigned int i;
	int ret;

	v4l2_async_nf_init(&priv->notifier, &priv->v4l2_dev);
	priv->notifier.ops = &mtk_seninf_async_ops;

	for (i = 0; i < SENINF_DT_NUM_PORTS; i++) {
		ret = mtk_seninf_parse_endpoint(priv, i);
		if (ret)
			goto err_cleanup;
	}

	ret = v4l2_async_nf_register(&priv->notifier);
	if (ret)
		goto err_cleanup;

	return 0;

err_cleanup:
	v4l2_async_nf_cleanup(&priv->notifier);
	return ret;
}

static int mtk_seninf_subdev_init(struct mtk_seninf *priv)
{
	unsigned int i;
	int ret;

	for (i = 0; i < SENINF_NUM_PORTS; i++) {
		struct mtk_seninf_port *p = &priv->ports[i];
		struct v4l2_subdev *sd = &p->sd;

		p->pads[SENINF_PORT_PAD_SINK].flags = MEDIA_PAD_FL_SINK;
		p->pads[SENINF_PORT_PAD_SRC].flags = MEDIA_PAD_FL_SOURCE;

		ret = media_entity_pads_init(&sd->entity, SENINF_PORT_NUM_PADS,
					     p->pads);
		if (ret)
			goto err_cleanup;

		v4l2_subdev_init(sd, &mtk_seninf_subdev_ops);
		sd->internal_ops = &mtk_seninf_internal_ops;
		sd->dev = priv->dev;
		sd->fwnode = dev_fwnode(priv->dev);
		sd->entity.function = MEDIA_ENT_F_VID_IF_BRIDGE;
		sd->entity.ops = &mtk_seninf_media_ops;
		sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE |
			     V4L2_SUBDEV_FL_HAS_EVENTS;
		snprintf(sd->name, sizeof(sd->name), "%s.%s",
			 dev_name(priv->dev), p->name);
		v4l2_set_subdevdata(sd, p);

		ret = v4l2_subdev_init_finalize(sd);
		if (ret)
			goto err_cleanup;

		ret = v4l2_device_register_subdev(&priv->v4l2_dev, sd);
		if (ret) {
			v4l2_subdev_cleanup(sd);
			media_entity_cleanup(&sd->entity);
			goto err_cleanup;
		}
	}

	return 0;

err_cleanup:
	while (i--) {
		struct v4l2_subdev *sd = &priv->ports[i].sd;

		v4l2_device_unregister_subdev(sd);
		v4l2_subdev_cleanup(sd);
		media_entity_cleanup(&sd->entity);
	}
	return ret;
}

static void mtk_seninf_subdevs_cleanup(struct mtk_seninf *priv)
{
	unsigned int i;

	for (i = 0; i < SENINF_NUM_PORTS; i++) {
		struct v4l2_subdev *sd = &priv->ports[i].sd;

		v4l2_subdev_cleanup(sd);
		media_entity_cleanup(&sd->entity);
	}
}

static void mtk_seninf_media_release(void *data)
{
	struct mtk_seninf *priv = data;

	v4l2_async_nf_unregister(&priv->notifier);
	v4l2_async_nf_cleanup(&priv->notifier);
	v4l2_device_unregister(&priv->v4l2_dev);
	mtk_seninf_subdevs_cleanup(priv);
	media_device_unregister(&priv->media_dev);
	media_device_cleanup(&priv->media_dev);
}

static int mtk_seninf_media_init(struct mtk_seninf *priv)
{
	int ret;

	priv->media_dev.dev = priv->dev;
	strscpy(priv->media_dev.model, "MT6897 Camera",
		sizeof(priv->media_dev.model));
	media_device_init(&priv->media_dev);
	priv->v4l2_dev.mdev = &priv->media_dev;

	ret = v4l2_device_register(priv->dev, &priv->v4l2_dev);
	if (ret)
		goto err_media;

	ret = mtk_seninf_subdev_init(priv);
	if (ret)
		goto err_v4l2;

	ret = mtk_seninf_async_register(priv);
	if (ret)
		goto err_subdev;

	ret = media_device_register(&priv->media_dev);
	if (ret)
		goto err_notifier;

	return 0;

err_notifier:
	v4l2_async_nf_unregister(&priv->notifier);
	v4l2_async_nf_cleanup(&priv->notifier);
err_subdev:
	v4l2_device_unregister(&priv->v4l2_dev);
	mtk_seninf_subdevs_cleanup(priv);
err_v4l2:
err_media:
	media_device_cleanup(&priv->media_dev);
	return ret;
}

/*
 * Internal SENINF test model: feeds a synthetic frame straight into the
 * SENINF block, bypassing CSI2 MAC/PHY and the sensor.  Used to validate
 * the mux/cammux path independently of the MIPI link.
 */
static int mtk_seninf_testmodel_start(struct mtk_seninf *priv)
{
	struct mtk_seninf_port *p = &priv->ports[0];
	void __iomem *mux = priv->base + SENINF_MUX_BASE +
			    SENINF_MUX_STRIDE * p->mux_idx;
	void __iomem *tg = p->if_ctrl;
	int ret;

	if (p->streaming)
		return -EBUSY;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	mtk_port2_reset(p);
	mtk_port2_seninf_ctrl(p);
	mtk_port2_mux1(p);
	SENINF_BITS(mux, SENINF_MUX_CTRL_1, RG_SENINF_MUX_SRC_SEL,
		    0x1 /* TEST_MODEL | VC_CH_GROUP_0 */);
	mtk_port2_cammux0(p);

	/* Same order/values as vendor mtk_cam_seninf_set_test_model(). */
	SENINF_BITS(p->if_ctrl, SENINF_TESTMDL_CTRL,
		    RG_SENINF_TESTMDL_EN, 1);
	SENINF_BITS(p->if_ctrl, SENINF_CTRL, SENINF_EN, 1);

	SENINF_BITS(tg, TM_SIZE, TM_LINE, 4224);
	SENINF_BITS(tg, TM_SIZE, TM_PXL, 5632);
	SENINF_BITS(tg, TM_CLK, TM_CLK_CNT, 7);
	SENINF_BITS(tg, TM_DUM, TM_VSYNC, 100);
	SENINF_BITS(tg, TM_DUM, TM_DUMMYPXL, 100);
	SENINF_BITS(tg, TM_CTL, TM_PAT, 0xC);
	SENINF_BITS(tg, TM_CTL, TM_EN, 1);

	msleep(300);
	mtk_port2_sample(p);
	dev_info(priv->dev,
		 "testmodel: mux=0x%08x (h %u v %u) mxirq=0x%08x cam=0x%08x/%08x frames=0x%08x tm=0x%08x/0x%08x/0x%08x/0x%08x/0x%08x\n",
		 priv->last_mux_size, priv->last_mux_size & 0xffff,
		 priv->last_mux_size >> 16, priv->last_mux_irq,
		 priv->last_cam0_res, priv->last_cam0_err, priv->last_frames,
		 SENINF_REG(tg, 0x0008), SENINF_REG(tg, 0x000c),
		 SENINF_REG(tg, 0x0010), SENINF_REG(tg, 0x0018),
		 SENINF_REG(p->if_ctrl, 0x0020));
	return 0;
}

static int mtk_seninf_testmodel_stop(struct mtk_seninf *priv)
{
	struct mtk_seninf_port *p = &priv->ports[0];
	void __iomem *mux = priv->base + SENINF_MUX_BASE +
			    SENINF_MUX_STRIDE * p->mux_idx;
	void __iomem *tg = p->if_ctrl;

	SENINF_BITS(p->if_ctrl, SENINF_TESTMDL_CTRL, RG_SENINF_TESTMDL_EN, 0);
	SENINF_BITS(tg, TM_CTL, TM_EN, 0);
	SENINF_BITS(mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 0);
	pm_runtime_put_sync(priv->dev);
	return 0;
}

static ssize_t mtk_seninf_testmodel_write(struct file *file,
					  const char __user *ubuf, size_t len,
					  loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[8];
	int val, ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	ret = kstrtoint(buf, 0, &val);
	if (ret)
		return ret;

	ret = val ? mtk_seninf_testmodel_start(priv)
		  : mtk_seninf_testmodel_stop(priv);
	return ret ? ret : len;
}

static int mtk_seninf_testmodel_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_seninf_testmodel_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_testmodel_open,
	.write = mtk_seninf_testmodel_write,
};

static ssize_t mtk_seninf_stream_write(struct file *file,
				       const char __user *ubuf, size_t len,
				       loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[8];
	int val, ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	ret = kstrtoint(buf, 0, &val);
	if (ret)
		return ret;

	if (val)
		ret = mtk_seninf_port2_start(&priv->ports[0]);
	else
		ret = mtk_seninf_port2_stop(&priv->ports[0]);
	return ret ? ret : len;
}

static int mtk_seninf_stream_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_seninf_stream_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_stream_open,
	.write = mtk_seninf_stream_write,
};

static int mtk_seninf_lock_show(struct seq_file *s, void *unused)
{
	struct mtk_seninf *priv = s->private;

	seq_printf(s, "rear streaming: %d\n", priv->ports[0].streaming);
	seq_printf(s, "front streaming: %d\n", priv->ports[1].streaming);
	seq_printf(s, "last_irq: 0x%08x\n", priv->last_irq);
	seq_printf(s, "last_rcv: 0x%08x (hsize %u, vsize %u)\n",
		   priv->last_rcv, priv->last_rcv & 0xffff,
		   priv->last_rcv >> 16);
	seq_printf(s, "last_frames: 0x%08x (line %u, frame %u)\n",
		   priv->last_frames, priv->last_frames & 0xffff,
		   priv->last_frames >> 16);
	seq_printf(s, "mux1 size: 0x%08x (h %u v %u) pixcnt 0x%08x irq 0x%08x\n",
		   priv->last_mux_size, priv->last_mux_size & 0xffff,
		   priv->last_mux_size >> 16, priv->last_mux_pixcnt,
		   priv->last_mux_irq);
	seq_printf(s, "cammux0 res: 0x%08x err: 0x%08x\n",
		   priv->last_cam0_res, priv->last_cam0_err);
	return 0;
}

static int mtk_seninf_lock_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_seninf_lock_show, inode->i_private);
}

static const struct file_operations mtk_seninf_lock_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_lock_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mtk_seninf_rwtest_show(struct seq_file *s, void *unused)
{
	struct mtk_seninf *priv = s->private;
	u32 orig_top, orig_ctl, val_top, val_ctl;
	u32 mux_orig, mux_rb, topmux_orig, topmux_rb, cam_orig, cam_rb;
	int ret;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	orig_top = SENINF_REG(priv->base, 0x18);
	SENINF_SET(priv->base, 0x18, 0x5a5a1234);
	val_top = SENINF_REG(priv->base, 0x18);
	SENINF_SET(priv->base, 0x18, orig_top);

	orig_ctl = SENINF_REG(priv->ports[0].if_ctrl, SENINF_CTRL);
	SENINF_SET(priv->ports[0].if_ctrl, SENINF_CTRL, 0xa5a50001);
	val_ctl = SENINF_REG(priv->ports[0].if_ctrl, SENINF_CTRL);
	SENINF_SET(priv->ports[0].if_ctrl, SENINF_CTRL, orig_ctl);

	/* Are the MUX / CAMMUX sub-blocks writable at all? */
	mux_orig = SENINF_REG(priv->base, 0x0d04);
	SENINF_SET(priv->base, 0x0d04, (mux_orig & ~0xf) | 0x8);
	mux_rb = SENINF_REG(priv->base, 0x0d04);
	SENINF_SET(priv->base, 0x0d04, mux_orig);

	topmux_orig = SENINF_REG(priv->base, 0x0010);
	SENINF_SET(priv->base, 0x0010, (topmux_orig & ~0x1f) | 0x4);
	topmux_rb = SENINF_REG(priv->base, 0x0010);
	SENINF_SET(priv->base, 0x0010, topmux_orig);

	cam_orig = SENINF_REG(priv->base, 0x17000);
	SENINF_SET(priv->base, 0x17000, (cam_orig & ~0x7f) | 0x5);
	cam_rb = SENINF_REG(priv->base, 0x17000);
	SENINF_SET(priv->base, 0x17000, cam_orig);

	seq_printf(s, "mux1 ctrl1: orig 0x%08x rb 0x%08x\n", mux_orig, mux_rb);
	seq_printf(s, "top mux ctrl0: orig 0x%08x rb 0x%08x\n",
		   topmux_orig, topmux_rb);
	seq_printf(s, "cammux0 ctrl: orig 0x%08x rb 0x%08x\n",
		   cam_orig, cam_rb);

	seq_printf(s, "top 0x18: orig 0x%08x, readback 0x%08x\n",
		   orig_top, val_top);
	seq_printf(s, "seninf5 ctrl: orig 0x%08x, readback 0x%08x\n",
		   orig_ctl, val_ctl);

	pm_runtime_put_sync(priv->dev);
	return 0;
}

static int mtk_seninf_rwtest_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_seninf_rwtest_show, inode->i_private);
}

static const struct file_operations mtk_seninf_rwtest_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_rwtest_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void mtk_seninf_dbg_add(struct mtk_seninf *priv, const char *fmt, ...)
{
	va_list args;
	int n;

	if (priv->dbg_len >= sizeof(priv->dbg_buf) - 1)
		return;
	va_start(args, fmt);
	n = vscnprintf(priv->dbg_buf + priv->dbg_len,
		       sizeof(priv->dbg_buf) - priv->dbg_len, fmt, args);
	va_end(args);
	priv->dbg_len += n;
}

/* MAC CSI window inside 'ana-rx', see priv->ports[].mac_csi. */
#define SENINF_MAC_CSI_OFF	0x15000
#define SENINF_MAC_CSI_LEN	0x1000

/* Resolve one debug window.  NULL when the space is unknown, unmapped, or
 * the access would leave the window; *words then holds how many 32-bit
 * words remain from off to the end of it.
 */
static void __iomem *mtk_seninf_dbg_map(struct mtk_seninf *priv, char space,
					u32 off, u32 *words)
{
	void __iomem *base = NULL;
	u32 len = 0;

	switch (space) {
	case 'a':
		base = priv->ana;
		len = priv->len_ana;
		break;
	case 'b':
		base = priv->base;
		len = priv->len_base;
		break;
	case 'c':
		/* The MAC CSI block sits at +0x15000 inside 'ana-rx'. */
		if (priv->len_ana > SENINF_MAC_CSI_OFF) {
			base = priv->ana + SENINF_MAC_CSI_OFF;
			len = min_t(u32, SENINF_MAC_CSI_LEN,
				    priv->len_ana - SENINF_MAC_CSI_OFF);
		}
		break;
	}

	if (words)
		*words = 0;
	if (!base || !len || off > len - 4)
		return NULL;
	if (words)
		*words = (len - off) / 4;
	return base + off;
}

static ssize_t mtk_seninf_reg_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;
	char buf[128], cmd, space;
	char *p, *tok;
	u32 off, val, mask, count, i, words;
	void __iomem *addr;
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	p = strim(buf);
	if (!*p)
		return len;

	cmd = *p;
	if (cmd == 'c') {
		priv->dbg_len = 0;
		return len;
	}

	p = strchr(p, ' ');
	if (!p)
		return -EINVAL;
	p = skip_spaces(p);
	space = *p++;
	if (space != 'a' && space != 'b' && space != 'c')
		return -EINVAL;
	tok = p;
	p = strchr(p, ' ');
	if (p)
		*p++ = '\0';
	if (kstrtou32(tok, 16, &off))
		return -EINVAL;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	addr = mtk_seninf_dbg_map(priv, space, off, &words);
	if (!addr) {
		ret = -EINVAL;
		goto out;
	}

	switch (cmd) {
	case 'r':
		mtk_seninf_dbg_add(priv, "%c%05x = 0x%08x\n", space, off,
				   readl(addr));
		break;
	case 'w':
		if (!p || kstrtou32(skip_spaces(p), 0, &val)) {
			ret = -EINVAL;
			break;
		}
		writel(val, addr);
		mtk_seninf_dbg_add(priv, "%c%05x <- 0x%08x (rb 0x%08x)\n",
				   space, off, val, readl(addr));
		break;
	case 'm':
		if (!p)
			goto bad;
		tok = p;
		p = strchr(p, ' ');
		if (p)
			*p++ = '\0';
		if (kstrtou32(tok, 0, &mask) || !p ||
		    kstrtou32(skip_spaces(p), 0, &val))
			goto bad;
		val = (readl(addr) & ~mask) | (val & mask);
		writel(val, addr);
		mtk_seninf_dbg_add(priv, "%c%05x <- 0x%08x (mask 0x%08x rb 0x%08x)\n",
				   space, off, val, mask, readl(addr));
		break;
	case 'd':
		if (!p || kstrtou32(skip_spaces(p), 0, &count))
			goto bad;
		if (count > words)
			count = words;
		if (count > 128)
			count = 128;
		for (i = 0; i < count; i++)
			mtk_seninf_dbg_add(priv, "%c%05x = 0x%08x\n",
					   space, off + i * 4,
					   readl(addr + i * 4));
		break;
	default:
		goto bad;
	}

	pm_runtime_put_sync(priv->dev);
	return len;

bad:
	ret = -EINVAL;
out:
	pm_runtime_put_sync(priv->dev);
	return ret;
}

static ssize_t mtk_seninf_reg_read(struct file *file, char __user *ubuf,
				   size_t len, loff_t *ppos)
{
	struct mtk_seninf *priv = file->private_data;

	return simple_read_from_buffer(ubuf, len, ppos, priv->dbg_buf,
				       priv->dbg_len);
}

static int mtk_seninf_reg_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_seninf_reg_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_reg_open,
	.read = mtk_seninf_reg_read,
	.write = mtk_seninf_reg_write,
};

static int mtk_seninf_regs_show(struct seq_file *s, void *unused)
{
	struct mtk_seninf *priv = s->private;
	static const u32 base_offs[] = {
		0x0010, 0x0004, 0x0d00, 0x0d04, 0x0d08, 0x0d10, 0x0d18,
		0x0d20, 0x0d30, 0x0da4,
		0x4200, 0x4204, 0x4210, 0x4220, 0x4260,
		0x4a00, 0x4a04, 0x4a20, 0x4a60, 0x4ac8,
		0x17000, 0x17004, 0x17014, 0x17018, 0x1701c,
		0x17020, 0x17024, 0x17f04,
	};
	static const u32 ana_offs[] = {
		0x10000, 0x12000, 0x1209c, 0x120a0, 0x120a4, 0x14000,
		0x140a0, 0x15000, 0x150c8, 0x150d0, 0x150d8, 0x150dc, 0x15104,
		0x15108, 0x15110, 0x15114, 0x15118, 0x15220,
		0x15300, 0x15304, 0x15308, 0x1530c,
	};
	int ret, i;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	seq_puts(s, "== base ==\n");
	for (i = 0; i < ARRAY_SIZE(base_offs); i++)
		seq_printf(s, "0x%05x: 0x%08x\n", base_offs[i],
			   readl_relaxed(priv->base + base_offs[i]));
	seq_puts(s, "== ana-rx ==\n");
	for (i = 0; i < ARRAY_SIZE(ana_offs); i++)
		seq_printf(s, "0x%05x: 0x%08x\n", ana_offs[i],
			   readl_relaxed(priv->ana + ana_offs[i]));

	pm_runtime_put_sync(priv->dev);
	return 0;
}

static int mtk_seninf_regs_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_seninf_regs_show, inode->i_private);
}

static const struct file_operations mtk_seninf_regs_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_regs_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mtk_seninf_state_show(struct seq_file *s, void *unused)
{
	struct mtk_seninf *priv = s->private;
	int i;

	seq_printf(s, "irq: %d\nruntime_status: %d\n", priv->irq,
		   priv->dev->power.runtime_status);
	for (i = 0; i < SENINF_NUM_CLKS; i++)
		seq_printf(s, "clk %-12s rate %lu\n", priv->clks[i].id,
			   clk_get_rate(priv->clks[i].clk));
	return 0;
}

static int mtk_seninf_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_seninf_state_show, inode->i_private);
}

static const struct file_operations mtk_seninf_state_fops = {
	.owner = THIS_MODULE,
	.open = mtk_seninf_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static void mtk_seninf_pm_disable(void *data)
{
	pm_runtime_disable(data);
}

static void mtk_seninf_detach_domains(void *data)
{
	struct mtk_seninf *priv = data;
	int i;

	for (i = 0; i < 2; i++)
		if (!IS_ERR_OR_NULL(priv->pd[i]))
			dev_pm_domain_detach(priv->pd[i], true);
}

static int mtk_seninf_probe(struct platform_device *pdev)
{
	struct mtk_seninf *priv;
	struct device_node *ep;
	int i, ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = &pdev->dev;

	priv->base = devm_platform_ioremap_resource_byname(pdev, "base");
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);
	priv->ana = devm_platform_ioremap_resource_byname(pdev, "ana-rx");
	if (IS_ERR(priv->ana))
		return PTR_ERR(priv->ana);

	/* Window sizes for the 'reg' file (audit D-01). */
	{
		struct resource *res;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "base");
		priv->len_base = res ? (u32)resource_size(res) : 0;
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM,
						   "ana-rx");
		priv->len_ana = res ? (u32)resource_size(res) : 0;
		dev_info(&pdev->dev, "dbg windows: base %u, ana %u\n",
			 priv->len_base, priv->len_ana);
	}

	/*
	 * Rear camera: CSI port 2 -> SENINF5 -> mux 0 -> cam-mux 8 (CAMSV_B).
	 * Front camera: CSI port 0 -> SENINF1 -> mux 1 -> cam-mux 16 (CAMSV_C).
	 * Vendor mtk_cam_seninf_init_iomem()/init_port() define the windows;
	 * the vendor routes cam-mux through mux_vr = mux * 8.
	 */
	priv->ports[0] = (struct mtk_seninf_port){
		.parent		= priv,
		.name		= "rear",
		.csi_port	= 2,
		.dt_sink	= SENINF_DT_PORT_SINK_REAR,
		.dt_src	= SENINF_DT_PORT_SRC_REAR,
		.seninf_idx	= 4,	/* SENINF_5 */
		.mux_idx	= 0,
		.cammux		= 8,
		.mux_vr		= 0,
		.if_ctrl	= priv->base + SENINF_IF_BASE +
				  SENINF_IF_STRIDE * 4,
		.if_csi2	= priv->base + SENINF_CSI2_BASE +
				  SENINF_IF_STRIDE * 4,
		.csi_rx_ana	= priv->ana + 0x10000,
		.csi_rx_anab	= priv->ana + 0x11000,
		.dphy_top	= priv->ana + 0x12000,
		.mac_top	= priv->ana + 0x14000,
		.mac_csi	= priv->ana + 0x15000,
		.fmt		= mtk_seninf_default_fmt,
	};
	priv->ports[1] = (struct mtk_seninf_port){
		.parent		= priv,
		.name		= "front",
		.csi_port	= 0,
		.dt_sink	= SENINF_DT_PORT_SINK_FRONT,
		.dt_src	= SENINF_DT_PORT_SRC_FRONT,
		.seninf_idx	= 0,	/* SENINF_1 */
		.mux_idx	= 1,
		.cammux		= 16,
		.mux_vr		= 8,
		.if_ctrl	= priv->base + SENINF_IF_BASE,
		.if_csi2	= priv->base + SENINF_CSI2_BASE,
		.csi_rx_ana	= priv->ana + 0x0000,
		.csi_rx_anab	= priv->ana + 0x1000,
		.dphy_top	= priv->ana + 0x2000,
		.mac_top	= priv->ana + 0x4000,
		.mac_csi	= priv->ana + 0x5000,
		.fmt		= mtk_seninf_default_fmt,
	};

	for (i = 0; i < SENINF_NUM_PORTS; i++) {
		struct mtk_seninf_port *p = &priv->ports[i];

		ep = of_graph_get_endpoint_by_regs(pdev->dev.of_node,
						   p->dt_sink, 0);
		if (ep) {
			p->sensor_np = of_graph_get_remote_port_parent(ep);
			of_node_put(ep);
		}
		if (!p->sensor_np)
			dev_warn(&pdev->dev, "%s: no remote sensor endpoint\n",
				 p->name);
		dev_info(&pdev->dev,
			 "%s: CSI port %u, SENINF%u, mux %u, cam-mux %u\n",
			 p->name, p->csi_port, p->seninf_idx + 1,
			 p->mux_idx, p->cammux);
	}
	dev_info(&pdev->dev, "legacy cammux_id=%d ignored (per-route cam-mux)\n",
		 cammux_id);

	for (i = 0; i < SENINF_NUM_CLKS; i++)
		priv->clks[i].id = mtk_seninf_clk_names[i];
	ret = devm_clk_bulk_get(&pdev->dev, SENINF_NUM_CLKS, priv->clks);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to get clocks\n");

	priv->irq = platform_get_irq_byname(pdev, "seninf");
	if (priv->irq < 0)
		return priv->irq;
	ret = devm_request_threaded_irq(&pdev->dev, priv->irq, NULL,
					mtk_seninf_irq, IRQF_ONESHOT,
					dev_name(&pdev->dev), priv);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to request irq\n");

	platform_set_drvdata(pdev, priv);

	/*
	 * The device has two power domains (cam-main and csi-rx).  genpd only
	 * attaches a single domain automatically, so attach both by index and
	 * drive them explicitly from the runtime PM callbacks.
	 */
	for (i = 0; i < 2; i++) {
		priv->pd[i] = dev_pm_domain_attach_by_id(&pdev->dev, i);
		if (IS_ERR(priv->pd[i])) {
			ret = PTR_ERR(priv->pd[i]);
			return dev_err_probe(&pdev->dev, ret,
					     "failed to attach power domain %d\n",
					     i);
		}
		if (!priv->pd[i])
			return dev_err_probe(&pdev->dev, -ENODEV,
					     "missing power domain %d\n", i);
	}
	ret = devm_add_action_or_reset(&pdev->dev, mtk_seninf_detach_domains,
				       priv);
	if (ret)
		return ret;

	pm_runtime_enable(&pdev->dev);
	ret = devm_add_action_or_reset(&pdev->dev, mtk_seninf_pm_disable,
				       &pdev->dev);
	if (ret)
		return ret;

	ret = mtk_seninf_media_init(priv);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "failed to register media device\n");
	ret = devm_add_action_or_reset(&pdev->dev, mtk_seninf_media_release,
				       priv);
	if (ret)
		return ret;

	priv->debugfs = debugfs_create_dir("mtk-seninf", NULL);
	debugfs_create_file("regs", 0444, priv->debugfs, priv,
			    &mtk_seninf_regs_fops);
	debugfs_create_file("state", 0444, priv->debugfs, priv,
			    &mtk_seninf_state_fops);
	debugfs_create_file("stream", 0200, priv->debugfs, priv,
			    &mtk_seninf_stream_fops);
	debugfs_create_file("lock", 0444, priv->debugfs, priv,
			    &mtk_seninf_lock_fops);
	debugfs_create_file("rwtest", 0444, priv->debugfs, priv,
			    &mtk_seninf_rwtest_fops);
	priv->dbg_len = 0;
	debugfs_create_file("reg", 0600, priv->debugfs, priv,
			    &mtk_seninf_reg_fops);
	debugfs_create_file("testmodel", 0200, priv->debugfs, priv,
			    &mtk_seninf_testmodel_fops);

	dev_info(&pdev->dev, "probed: irq %d, base %p, ana %p\n", priv->irq,
		 priv->base, priv->ana);
	return 0;
}

static void mtk_seninf_remove(struct platform_device *pdev)
{
	struct mtk_seninf *priv = platform_get_drvdata(pdev);
	int i;

	debugfs_remove_recursive(priv->debugfs);
	for (i = 0; i < SENINF_NUM_PORTS; i++) {
		struct mtk_seninf_port *p = &priv->ports[i];

		if (p->streaming)
			mtk_seninf_port2_stop(p);
		if (p->sensor_client)
			put_device(&p->sensor_client->dev);
		of_node_put(p->sensor_np);
	}
}

static const struct of_device_id mtk_seninf_of_match[] = {
	{ .compatible = "mediatek,mt6897-seninf" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk_seninf_of_match);

static struct platform_driver mtk_seninf_driver = {
	.probe = mtk_seninf_probe,
	.remove = mtk_seninf_remove,
	.driver = {
		.name = "mtk-seninf",
		.of_match_table = mtk_seninf_of_match,
		.pm = &mtk_seninf_pm_ops,
	},
};
module_platform_driver(mtk_seninf_driver);

MODULE_DESCRIPTION("MediaTek MT6897 SENINF minimal bring-up driver");
MODULE_LICENSE("GPL");