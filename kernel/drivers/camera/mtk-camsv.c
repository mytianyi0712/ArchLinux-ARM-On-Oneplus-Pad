// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal MediaTek MT6897 CAMSV bring-up driver (M1b).
 *
 * Claims the DT node, maps the six register windows, enables the clocks
 * through runtime PM (CAM_MAIN is powered through the DT power domain) and
 * registers a V4L2 capture device backed by a vb2 dma-contig queue.  No
 * capture register is touched yet; M3 will add the single-frame DMA path.
 */

#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sprintf.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <media/media-device.h>
#include <media/media-entity.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-subdev.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#define CAMSV_NUM_CLKS	5
#define CAMSV_NUM_IRQS	4
#define CAMSV_DEF_W	1280
#define CAMSV_DEF_H	720
#define CAMSV_MAX_W	3264
#define CAMSV_MAX_H	2448
#define CAMSV_MAX_TAGS	4
#define CAMSV_TAG	0
#define CAMSV_PAD_SINK	0
#define CAMSV_PAD_SRC	1
#define CAMSV_NUM_PADS	2

/*
 * Sizes HI846 can produce on this 4-lane link (640x480 has no 4-lane
 * register list).  Both the subdev and the video node expose the same list
 * so libcamera sees a consistent pipeline.
 */
static const struct {
	unsigned int width;
	unsigned int height;
} mtk_camsv_sizes[] = {
	{ CAMSV_DEF_W, CAMSV_DEF_H },
	{ 1632, 1224 },
	{ CAMSV_MAX_W, CAMSV_MAX_H },
};

/* CAMSV central registers (ISP7SP layout) */
#define CAMSVCENTRAL_DCM_DIS		0x007C
#define CAMSVCENTRAL_SW_CTL		0x01D0
#define CAMSVCENTRAL_DMA_EN_IMG		0x0040
#define CAMSVCENTRAL_SEN_MODE		0x0140
#define CAMSVCENTRAL_VF_CON		0x0148
#define CAMSVCENTRAL_PATH_CFG		0x014C
#define CAMSVCENTRAL_MODULE_DB		0x01B4
#define CAMSVCENTRAL_GROUP_TAG0		0x01B8
#define CAMSVCENTRAL_LAST_TAG		0x01C8
#define CAMSVCENTRAL_FIRST_TAG		0x01CC
#define CAMSVCENTRAL_DONE_STATUS_EN	0x0344
#define CAMSVCENTRAL_DONE_STATUS	0x0348
#define CAMSVCENTRAL_ERR_STATUS_EN	0x034C
#define CAMSVCENTRAL_ERR_STATUS		0x0350
#define CAMSVCENTRAL_SOF_STATUS_EN	0x035C
#define CAMSVCENTRAL_SOF_STATUS		0x0360
#define CAMSVCENTRAL_COMMON_STATUS_EN	0x0364
#define CAMSVCENTRAL_CHANNEL_STATUS_EN	0x036C
#define CAMSVCENTRAL_FBC0_TAG1		0x0540
#define CAMSVCENTRAL_FBC1_TAG1		0x0544
#define CAMSVCENTRAL_FBC0_TAG1_RCNT_INC	BIT(7)
#define CAMSVCENTRAL_FBC0_TAG1_FBC_EN	BIT(15)
#define CAMSVCENTRAL_FBC0_TAG1_VALID_NUM	GENMASK(23, 16)
#define CAMSVCENTRAL_GRAB_PXL_TAG1	0x0548
#define CAMSVCENTRAL_GRAB_LIN_TAG1	0x054C
#define CAMSVCENTRAL_VF_ST_TAG1		0x0550
#define CAMSVCENTRAL_FRMSIZE_ST		0x0180
#define CAMSVCENTRAL_FORMAT_TAG1	0x0554
#define CAMSVCENTRAL_CONFIG_TAG1	0x055C
#define CAMSVCENTRAL_TAG_SHIFT		0x40

#define CAMSVCENTRAL_SEN_MODE_CMOS_EN	BIT(0)
#define CAMSVCENTRAL_SEN_MODE_TG_MODE_OFF	BIT(11)
#define CAMSVCENTRAL_VF_CON_VFDATA_EN	BIT(0)
#define CAMSVCENTRAL_MODULE_DB_EN	BIT(30)
#define CAMSVCENTRAL_PATH_CFG_TG_DB_DIS	BIT(8)
#define CAMSVCENTRAL_SW_GP_PASS1_DONE_0	BIT(16)
#define CAMSVCENTRAL_GP_PASS1_DONE_0	BIT(0)

/* CAMSV DMA top registers */
#define CAMSVDMATOP_SW_RST_CTL		0x0020
#define CAMSVDMATOP_CON1_IMG		0x0000
#define CAMSVDMATOP_CON2_IMG		0x0004
#define CAMSVDMATOP_CON3_IMG		0x0008
#define CAMSVDMATOP_CON4_IMG		0x000C
#define CAMSVDMATOP_CON1_LEN		0x0010
#define CAMSVDMATOP_CON2_LEN		0x0014
#define CAMSVDMATOP_CON3_LEN		0x0018
#define CAMSVDMATOP_CON4_LEN		0x001C
#define CAMSVDMATOP_CON1_IMG2		0x00E0
#define CAMSVDMATOP_CON2_IMG2		0x00E4
#define CAMSVDMATOP_CON3_IMG2		0x00E8
#define CAMSVDMATOP_CON4_IMG2		0x00EC
#define CAMSVSTG1_EN_CTRL		0x0C00
#define CAMSVSTG1_INIT_MODE_CTRL	0x0C04
#define CAMSVSTG2_EN_CTRL		0x0C80
#define CAMSVSTG2_INIT_MODE_CTRL	0x0C84

/* CAMSV CQ/SCQ registers */
#define CAMSVCQTOP_SW_RST_CTL		0x0010
#define CAMSVCQ_CQ_EN			0x0100
#define CAMSVCQ_CQ_SUB_THR0_CTL		0x0140

#define CAMSVDMATOP_WDMA_BASE_ADDR_IMG1	0x0200
#define CAMSVDMATOP_WDMA_BASE_ADDR_MSB_IMG1	0x0204
#define CAMSVDMATOP_WDMA_BASIC_IMG1	0x0210

#define CAMSV_FMT_RAW8	0x11

/* bring-up knobs */
static int hw_steps = 99;
module_param(hw_steps, int, 0644);
MODULE_PARM_DESC(hw_steps, "program CAMSV up to this step (0 = skip programming)");
/* 0 = BIT(tag); vary when the image DMA never starts. */
static int dma_en_val;
module_param(dma_en_val, int, 0444);
MODULE_PARM_DESC(dma_en_val, "override DMA_EN_IMG value (0 = BIT(tag))");
/* 0 = 0x11 (10-bit sensor data reduced to 8-bit) */
static int fmt_val;
module_param(fmt_val, int, 0444);
MODULE_PARM_DESC(fmt_val, "override FORMAT_TAG1 value (0 = 0x11 for 8-bit, or 0x01 when packed=1)");
/*
 * packed=0: FORMAT=0x11, which the hardware emits as one 8-bit byte per
 * pixel (the 10-bit sample divided by 4).  Advertise it as standard
 * V4L2_PIX_FMT_SGRBG8 with stride = width so libcamera's software ISP can
 * consume it.  It is lower quality than packed=1 but works with unmodified
 * libcamera/PipeWire.
 *
 * packed=1: MediaTek packed RAW10 (fourcc MBgA), stride width*10/8,
 * FORMAT=0x01.  This is the true 10-bit output.  The packing is MediaTek's
 * little-endian continuous bit stream, not MIPI CSI-2.
 *
 * The boot script (cam-libcamera.sh) and the validated configuration run
 * packed=0, so that is the default; 1 is only for raw 10-bit capture.
 */
static int packed;
module_param(packed, int, 0444);
MODULE_PARM_DESC(packed, "1 = packed RAW10 (MBgA, true 10-bit); 0 = 8-bit SGRBG8 (libcamera-compatible)");

/*
 * The "simple" libcamera pipeline has no autofocus algorithm and the sensor
 * is a raw Bayer device, so nothing in userspace ever moves the VCM.  The
 * CAMSV DMA path is the only place that sees every frame in the kernel, so
 * the contrast-detect loop lives here: measure sharpness on the centre of
 * each completed buffer and hill-climb the GT9779 lens.
 *
 * packed=1 stores 10-bit samples in a bit stream, which cannot be sampled
 * as pixels cheaply; AF therefore only runs in the packed=0 (8-bit) mode
 * that the OPD2407 boot script selects.
 */
static bool autofocus = true;
module_param(autofocus, bool, 0644);
MODULE_PARM_DESC(autofocus, "contrast autofocus the VCM while streaming");

#define CAMSV_AF_COARSE_POINTS	5
#define CAMSV_AF_FINE_POINTS	9
#define CAMSV_AF_FINE_STEP	32
#define CAMSV_AF_SETTLE		2
#define CAMSV_AF_TICK_MS	25
#define CAMSV_AF_TRACK_TICKS	8
#define CAMSV_AF_BAD_PERCENT	75
#define CAMSV_AF_FOCUS_MAX	1023

enum camsv_af_state {
	CAMSV_AF_OFF,
	CAMSV_AF_COARSE,
	CAMSV_AF_FINE,
	CAMSV_AF_TRACK,
};

#ifndef V4L2_PIX_FMT_MTISP_SGRBG10
#define V4L2_PIX_FMT_MTISP_SGRBG10 v4l2_fourcc('M', 'B', 'g', 'A')
#endif

static unsigned int camsv_bytesperline(unsigned int width)
{
	unsigned int bpp_bytes = packed ? (width * 10 / 8) : width;

	return ALIGN(bpp_bytes, 16);
}

static u32 camsv_pixfmt(void)
{
	return packed ? V4L2_PIX_FMT_MTISP_SGRBG10 : V4L2_PIX_FMT_SGRBG8;
}
/*
 * GRAB_PXL window multiplier.  1 = the window is priv->width pixels (vendor
 * HAL behaviour with the legacy, non-UFE FORMAT path).  With UFE_EN set the
 * window appears to be counted in output bytes, so 2 is needed for RAW10
 * unpacked (2 bytes/pixel).  Debug knob until the unit is confirmed.
 */
static int grab_mul = 1;
module_param(grab_mul, int, 0644);
MODULE_PARM_DESC(grab_mul, "multiply the GRAB_PXL window (1 = pixels, 2 = bytes for 16-bit)");
/* The vb2 path writes through the mdp IOMMU; without its driver the larb
 * resume oopses (larb->mmu is NULL) and DMA goes to an untranslated IOVA.
 * Read-only: turning the interlock off at runtime would let the next open
 * proceed straight into that oops.  An insmod-time override still works.
 */
static int require_iommu = 1;
module_param(require_iommu, int, 0444);
MODULE_PARM_DESC(require_iommu, "refuse open unless the mdp IOMMU driver is bound (insmod only)");
static int start_fail;
module_param(start_fail, int, 0444);
MODULE_PARM_DESC(start_fail, "1 = start_streaming returns -EIO before doing anything (vb2/v4l2 core isolation)");
/*
 * slow=1 adds a 150 ms sleep and a print per queued buffer.  That was a
 * bisection aid, not a runtime mode: the validated configuration runs with
 * the streaming path free of sleeps, so that is the default.
 */
static int slow;
module_param(slow, int, 0644);
MODULE_PARM_DESC(slow, "1 = add prints and msleeps in the streaming path (debug bisection)");
static int stop_hw = 1;
/*
 * Read-only: stop_hw=0 makes stop_streaming() skip hw_stop() and the final
 * reset, so the WDMA stays armed while the buffers it writes are handed back
 * to vb2 and freed.  It is only meaningful on the module command line (a
 * teardown-bisection aid), never as a runtime switch.
 */
module_param(stop_hw, int, 0444);
MODULE_PARM_DESC(stop_hw, "0 = stop_streaming skips all hardware writes (insmod only)");
/*
 * A done interrupt that lands between hw_stop() and return_buffers() would
 * program the WDMA with a buffer address that is about to be handed back to
 * vb2 (and freed when the file is closed), so the DMA would keep writing
 * frames into freed memory.  This is now handled unconditionally in
 * stop_streaming(): the software queue is detached first and disable_irq()
 * also waits for a running threaded handler to finish.
 */
/* Extra allocation slack per buffer, in KiB (WDMA overrun bisection). */
static int pad_kb;
module_param(pad_kb, int, 0444);
MODULE_PARM_DESC(pad_kb, "extra KiB added to sizeimage (WDMA overrun bisection)");
/* The vendor only ever reads the inner DMA window; it never programs it. */
static int inner_addr = 1;
module_param(inner_addr, int, 0444);
MODULE_PARM_DESC(inner_addr, "1 = also program the inner WDMA address/stride");
/*
 * On stop the WDMA is parked on a small driver-owned page before the vb2
 * queue is torn down.  Debug only: it cannot cancel a burst already in
 * flight, so stop safety does not depend on it.
 */
static int park;
module_param(park, int, 0444);
MODULE_PARM_DESC(park, "debug: park the WDMA on a driver buffer before stopping");
/*
 * Some boots leave the block in a state where the first arm never raises a
 * pass1-done: the frame arrives but the WDMA only reports OVRUN, so vb2 waits
 * forever and the camera looks dead until the next stop (or a reboot).  Wait
 * this long for the first frame, then reset and arm once more.  0 disables.
 */
static int first_frame_ms = 500;
module_param(first_frame_ms, int, 0644);
MODULE_PARM_DESC(first_frame_ms, "ms to wait for the first frame before re-arming (0=off)");
static int buf_skip;
module_param(buf_skip, int, 0444);
MODULE_PARM_DESC(buf_skip, "1 = buf_queue returns immediately (feeding-path bisection)");
/* Debug: 1 = program FBC0 as 0 instead of enabling the FBC ring */
static int fbc_off;
module_param(fbc_off, int, 0444);
MODULE_PARM_DESC(fbc_off, "program FBC0 as 0 (disable FBC ring) in the step test");
/*
 * Debug: FBC_VALID_NUM_TAG1 value.  0 matches the vendor direct-write path,
 * which only ever sets FBC_EN and never writes VALID_NUM.  A nonzero value is
 * a debug override only.
 */
static int fbc_vnum;
module_param(fbc_vnum, int, 0444);
MODULE_PARM_DESC(fbc_vnum, "FBC_VALID_NUM debug override (0 = vendor: FBC_EN only)");
/*
 * Debug: program the first WDMA address straight after sv_reset(), before the
 * double-buffer load and DMA_EN.  The vendor never enables the image DMA with
 * the reset address (0) still in the active bank: its CQ descriptor writes
 * DMA_EN and the buffer address in the same batch.  If the WDMA latches the
 * active bank when DMA_EN is set, our old order armed it with address 0.
 */
static int addr_early;
module_param(addr_early, int, 0444);
MODULE_PARM_DESC(addr_early, "write the first WDMA address right after reset, before DMA_EN");
/*
 * SMI bases are per instance (CAMSV_A uses larb14/sub-comm0, CAMSV_C uses
 * larb29/sub-comm2), so they come from DT (mediatek,larb-phys /
 * mediatek,subcomm-phys).  The old globals made every instance program the
 * first one's sub-common; keep them only as a warning fallback for a DT that
 * predates those properties.
 */
#define CAMSV_LARB_PHYS_FALLBACK		0x1a002000
#define CAMSV_SUBCOMM_PHYS_FALLBACK		0x1a005000
#define CAMSV_FRAME_SIZE		(ALIGN(CAMSV_MAX_W * 2, 16) * CAMSV_MAX_H)

/* CAMSYS top (0x1a000000) - reset of the whole CAMSV sub block */
#define CAMSYS_TOP_PHYS			0x1a000000
#define CAMSV_MDP_IOMMU_PHYS		0x1e810000
#define CAMSV_DISP_IOMMU_PHYS		0x1e802000
#define CAMSV_DISP_SMI_PHYS		0x1e800000
#define CAMSYS_TOP_CAM_MAIN_SW_RST_1	0x0058

struct mtk_camsv_buf {
	struct vb2_v4l2_buffer vb;
	dma_addr_t dma;
	struct list_head list;
};

#define MTK_CAMSV_DBG_NSPACE	10	/* debug windows, see mtk_camsv_dbg_space() */

struct mtk_camsv {
	struct kref ref;
	struct device *dev;
	bool dma_tainted;
	void __iomem *base;
	void __iomem *dma;
	void __iomem *scq;
	void __iomem *inner_base;
	void __iomem *inner_dma;
	void __iomem *inner_scq;
	void __iomem *camsys;		/* CAM_MAIN top registers */
	void __iomem *larb;		/* larb14, debug only */
	void __iomem *subcomm;		/* cam sub-common 0, debug only */
	void __iomem *iommu;		/* disp_iommu, debug only */
	void __iomem *dispsmi;		/* disp/mdp SMI commons + banks, debug */
	/* Debug windows and their sizes: the debugfs 'reg' file must refuse
	 * anything outside them (audit D-01).  A NULL base or a 0 len means
	 * "not mapped".
	 */
	void __iomem *dbg_win[MTK_CAMSV_DBG_NSPACE];
	u32 dbg_win_len[MTK_CAMSV_DBG_NSPACE];
	struct clk_bulk_data clks[CAMSV_NUM_CLKS];
	int irqs[CAMSV_NUM_IRQS];
	bool irqs_enabled;	/* IRQs unmasked for the current stream */
	u32 camsv_id;		/* mediatek,camsv-id (0 = CAMSV_A, 1 = CAMSV_B) */
	/* SMI bases of this instance, read from DT (see mtk_camsv_parse_smi()). */
	u32 larb_phys;
	u32 subcomm_phys;
	bool smi_done;		/* CAM SMI sub-common programmed */

	struct v4l2_subdev subdev;
	struct media_pad subdev_pads[CAMSV_NUM_PADS];
	struct media_pad vdev_pad;
	struct media_pipeline pipeline;
	struct video_device vdev;
	struct vb2_queue queue;
	struct mutex lock;	/* protects the vb2 queue and the video node */
	struct dentry *debugfs;
	bool held;
	bool pipe_started;
	bool vdev_registered;
	struct media_pad *seninf_pad;
	unsigned int width;
	unsigned int height;
	unsigned int bytesperline;
	void *test_buf;		/* coherent buffer for the debugfs step test */
	dma_addr_t test_dma;
	/* Driver-owned page the WDMA is parked on before the queue is torn
	 * down, so a frame still in flight cannot land in a buffer that vb2
	 * frees right after stop_streaming(). */
	void *park_buf;
	dma_addr_t park_dma;
	size_t park_size;
	char dbg_buf[4096];
	size_t dbg_len;

	struct list_head bufs;	/* queued, not yet armed */
	spinlock_t slock;	/* protects bufs/active/streaming */
	struct mtk_camsv_buf *active;
	bool streaming;
	u64 frames;
	u32 sequence;
	u32 last_done;
	u32 last_err;
	u32 last_sof;

	/* Contrast autofocus, see camsv_af_work(). */
	struct delayed_work af_work;
	struct v4l2_ctrl *af_focus;
	bool af_running;
	enum camsv_af_state af_state;
	u32 af_seq;		/* metrics produced by the done IRQ */
	u32 af_metric;
	u32 af_last_seq;	/* metric sequence at the last evaluation */
	int af_idx;
	int af_pos;
	int af_base;
	int af_best_pos;
	u32 af_best_metric;
	u32 af_track_best;
	int af_track_ticks;
	int af_track_bad;
};

static const char *const mtk_camsv_clk_names[CAMSV_NUM_CLKS] = {
	"cam", "camsv-top", "camsv-a", "top-cam", "top-camtm",
};

static irqreturn_t mtk_camsv_done_irq(int irq, void *data);
static irqreturn_t mtk_camsv_err_irq(int irq, void *data);
static irqreturn_t mtk_camsv_sof_irq(int irq, void *data);
static irqreturn_t mtk_camsv_cq_irq(int irq, void *data);

static const char *const mtk_camsv_irq_names[CAMSV_NUM_IRQS] = {
	"done", "err", "sof", "cq",
};

static const irq_handler_t mtk_camsv_irq_handlers[CAMSV_NUM_IRQS] = {
	mtk_camsv_done_irq, mtk_camsv_err_irq, mtk_camsv_sof_irq,
	mtk_camsv_cq_irq,
};

static void mtk_camsv_hw_wr_both(struct mtk_camsv *priv, u32 off, u32 val)
{
	writel(val, priv->base + off);
	writel(val, priv->inner_base + off);
}

static void mtk_camsv_hw_set_addr(struct mtk_camsv *priv, dma_addr_t addr)
{
	u32 lo = lower_32_bits(addr);
	u32 hi = upper_32_bits(addr);

	writel(lo, priv->dma + CAMSVDMATOP_WDMA_BASE_ADDR_IMG1);
	writel(hi, priv->dma + CAMSVDMATOP_WDMA_BASE_ADDR_MSB_IMG1);
	if (inner_addr) {
		writel(lo, priv->inner_dma + CAMSVDMATOP_WDMA_BASE_ADDR_IMG1);
		writel(hi, priv->inner_dma + CAMSVDMATOP_WDMA_BASE_ADDR_MSB_IMG1);
	}
}

/*
 * Tell the WDMA that one more buffer is available.  Vendor does this once
 * after programming the first address and once per frame when the next
 * address is latched (FBC0.RCNT_INC, "S:949-962" / H4 in M3).  Without it
 * the read counter stays at zero: the grab side overruns every frame and
 * no done interrupt is ever raised.
 */
static void mtk_camsv_hw_rcnt_inc(struct mtk_camsv *priv)
{
	u32 val = readl(priv->base + CAMSVCENTRAL_FBC0_TAG1);

	writel(val | CAMSVCENTRAL_FBC0_TAG1_RCNT_INC,
	       priv->base + CAMSVCENTRAL_FBC0_TAG1);
	writel(val & ~CAMSVCENTRAL_FBC0_TAG1_RCNT_INC,
	       priv->base + CAMSVCENTRAL_FBC0_TAG1);
}

static void mtk_camsv_hw_fbc_clear(struct mtk_camsv *priv);

/*
 * Enable the FBC ring.  This only sets FBC_EN (the vendor CAMSV path never
 * writes VALID_NUM); credits are granted separately, exactly once per WDMA
 * address that is actually programmed.
 */
static void mtk_camsv_hw_fbc_init(struct mtk_camsv *priv)
{
	u32 vnum = fbc_vnum > 0 ? (u32)fbc_vnum : 0;
	u32 val = CAMSVCENTRAL_FBC0_TAG1_FBC_EN |
		  ((vnum << 16) & CAMSVCENTRAL_FBC0_TAG1_VALID_NUM);

	if (fbc_off) {
		dev_info(priv->dev, "fbc_off: FBC0 cleared\n");
		mtk_camsv_hw_fbc_clear(priv);
		return;
	}

	writel(val, priv->base + CAMSVCENTRAL_FBC0_TAG1);
	writel(val, priv->inner_base + CAMSVCENTRAL_FBC0_TAG1);
	wmb();
}

/*
 * Drop the FBC ring for every tag: FBC_EN=0 and no outstanding credits or
 * VALID_NUM state.  Vendor does this explicitly on stop (isp7sp
 * mtk_cam-sv.c:894-902); merely not granting more credits leaves the ring
 * armed so it can drain a stale address after the queue is gone.
 */
static void mtk_camsv_hw_fbc_clear(struct mtk_camsv *priv)
{
	unsigned int i;

	for (i = 0; i < CAMSV_MAX_TAGS; i++) {
		u32 off = CAMSVCENTRAL_FBC0_TAG1 +
			  CAMSVCENTRAL_TAG_SHIFT * i;

		writel(0, priv->base + off);
		writel(0, priv->inner_base + off);
	}
	wmb();
}

/*
 * Vendor order (sv_reset): disable DMA DCM, reset the WDMA, re-enable DCM,
 * pulse SW_CTL, then reset the CQ/SCQ block.  Leaving the SCQ armed lets a
 * stale descriptor start a CQI fetch, so clear it explicitly as well.
 */
static int mtk_camsv_hw_reset(struct mtk_camsv *priv)
{
	unsigned long end;
	bool dma_idle = false, scq_idle = false;
	int ret = 0;

	writel(1, priv->base + CAMSVCENTRAL_DCM_DIS);

	writel(0, priv->dma + CAMSVDMATOP_SW_RST_CTL);
	writel(1, priv->dma + CAMSVDMATOP_SW_RST_CTL);
	wmb();
	end = jiffies + msecs_to_jiffies(100);
	while (time_before(jiffies, end)) {
		if (readl(priv->dma + CAMSVDMATOP_SW_RST_CTL) & BIT(1)) {
			dma_idle = true;
			break;
		}
		usleep_range(10, 20);
	}
	/* enable dma dcm after dma is idle */
	writel(0, priv->base + CAMSVCENTRAL_DCM_DIS);
	writel(0, priv->base + CAMSVCENTRAL_SW_CTL);
	writel(1, priv->base + CAMSVCENTRAL_SW_CTL);
	writel(0, priv->dma + CAMSVDMATOP_SW_RST_CTL);
	writel(0, priv->base + CAMSVCENTRAL_SW_CTL);
	wmb();

	/* reset the CQ DMA and make sure no command thread stays enabled */
	writel(0, priv->scq + CAMSVCQTOP_SW_RST_CTL);
	writel(1, priv->scq + CAMSVCQTOP_SW_RST_CTL);
	wmb();
	end = jiffies + msecs_to_jiffies(100);
	while (time_before(jiffies, end)) {
		if (readl(priv->scq + CAMSVCQTOP_SW_RST_CTL) & BIT(1)) {
			scq_idle = true;
			break;
		}
		usleep_range(10, 20);
	}
	writel(0, priv->scq + CAMSVCQTOP_SW_RST_CTL);
	writel(0, priv->scq + CAMSVCQ_CQ_SUB_THR0_CTL);
	writel(0, priv->scq + CAMSVCQ_CQ_EN);

	/* No FBC credit or tag window may survive a reset. */
	mtk_camsv_hw_fbc_clear(priv);
	wmb();

	if (!dma_idle || !scq_idle) {
		dev_err(priv->dev,
			"reset timeout: dma_idle=%d scq_idle=%d (dma 0x%08x scq 0x%08x)\n",
			dma_idle, scq_idle,
			readl(priv->dma + CAMSVDMATOP_SW_RST_CTL),
			readl(priv->scq + CAMSVCQTOP_SW_RST_CTL));
		ret = -ETIMEDOUT;
	} else {
		dev_info(priv->dev, "reset done, FBC0 0x%08x/0x%08x FBC1 0x%08x/0x%08x\n",
			 readl(priv->base + CAMSVCENTRAL_FBC0_TAG1),
			 readl(priv->inner_base + CAMSVCENTRAL_FBC0_TAG1),
			 readl(priv->base + CAMSVCENTRAL_FBC1_TAG1),
			 readl(priv->inner_base + CAMSVCENTRAL_FBC1_TAG1));
	}
	return ret;
}

/*
 * WDMA thresholds and staging configuration.  The unit test for CAMSV_0
 * programs exactly these values (mtk_cam_ut-camsv.c,
 * ut_mtk_cam_sv_dmao_common_config); without them the DMAO stays at its
 * reset value (all thresholds 0) and the write channel misbehaves.
 */
/* 1 = unit-test thresholds, 0 = mt6897 platform (flag-only) */
static int dmao_ut;
module_param(dmao_ut, int, 0644);
MODULE_PARM_DESC(dmao_ut, "use CAMSV unit-test DMAO thresholds (default: platform)");

static void mtk_camsv_hw_dmao_config(struct mtk_camsv *priv)
{
	if (dmao_ut) {
		writel(0x86660555, priv->dma + CAMSVDMATOP_CON3_IMG);
		writel(0x14440333, priv->dma + CAMSVDMATOP_CON2_IMG);
		writel(0x12220111, priv->dma + CAMSVDMATOP_CON1_IMG);
		writel(0x81110000, priv->dma + CAMSVDMATOP_CON4_IMG);

		writel(0x84000355, priv->dma + CAMSVDMATOP_CON3_IMG2);
		writel(0x12ab0200, priv->dma + CAMSVDMATOP_CON2_IMG2);
		writel(0x115600ab, priv->dma + CAMSVDMATOP_CON1_IMG2);
		writel(0x80ab0000, priv->dma + CAMSVDMATOP_CON4_IMG2);
	} else {
		/*
		 * mtk_cam-plat-mt6897 computes FIFO_THRESHOLD(size, 4/10,
		 * 3/10); with C integer division both ratios are 0, so the
		 * result is the bare urgency flags.  The unit-test thresholds
		 * are sized for a different resolution and leave the WDMA
		 * waiting for a fill level this pipeline never reaches.
		 */
		writel(0x80000000, priv->dma + CAMSVDMATOP_CON3_IMG);
		writel(0x10000000, priv->dma + CAMSVDMATOP_CON2_IMG);
		writel(0x10000000, priv->dma + CAMSVDMATOP_CON1_IMG);
		writel(0x80000000, priv->dma + CAMSVDMATOP_CON4_IMG);

		writel(0x80000000, priv->dma + CAMSVDMATOP_CON3_LEN);
		writel(0x10000000, priv->dma + CAMSVDMATOP_CON2_LEN);
		writel(0x10000000, priv->dma + CAMSVDMATOP_CON1_LEN);
		writel(0x80000000, priv->dma + CAMSVDMATOP_CON4_LEN);
	}

	writel(0xfff, priv->dma + CAMSVSTG1_EN_CTRL);
	writel(0xfff, priv->dma + CAMSVSTG1_INIT_MODE_CTRL);
	writel(0xfff, priv->dma + CAMSVSTG2_EN_CTRL);
	writel(0xfff, priv->dma + CAMSVSTG2_INIT_MODE_CTRL);
}

static void mtk_camsv_hw_vf_on(struct mtk_camsv *priv, dma_addr_t addr)
{
	/*
	 * Vendor direct-write order (isp7_1 O:1426-1457, ut-camsv:276-292):
	 * DB load -> TG DB load -> CMOS_EN -> first address + RCNT_INC ->
	 * VFDATA_EN.  The first buffer address must be written *after* the
	 * double-buffer load, otherwise the WDMA keeps whatever stale address
	 * was in the active bank and writes the frame somewhere else.
	 *
	 * Exactly one address is armed here, so exactly one FBC credit is
	 * granted.  Requeuing a buffer must never grant another credit.
	 */
	writel(readl(priv->base + CAMSVCENTRAL_SEN_MODE) |
	       CAMSVCENTRAL_SEN_MODE_CMOS_EN,
	       priv->base + CAMSVCENTRAL_SEN_MODE);
	mtk_camsv_hw_set_addr(priv, addr);
	mtk_camsv_hw_fbc_init(priv);
	mtk_camsv_hw_rcnt_inc(priv);

	writel(readl(priv->base + CAMSVCENTRAL_VF_CON) |
	       CAMSVCENTRAL_VF_CON_VFDATA_EN,
	       priv->base + CAMSVCENTRAL_VF_CON);
	wmb();
	dev_info(priv->dev, "hw vf on: dma 0x%pad sen_mode 0x%08x vf_con 0x%08x\n",
		 &addr, readl(priv->base + CAMSVCENTRAL_SEN_MODE),
		 readl(priv->base + CAMSVCENTRAL_VF_CON));
	msleep(150);
}

static int camsv_wait_first_frame(struct mtk_camsv *priv, int ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(ms);

	while (time_before(jiffies, deadline)) {
		if (READ_ONCE(priv->frames))
			return 0;
		usleep_range(2000, 3000);
	}
	return -ETIMEDOUT;
}

static void mtk_camsv_hw_toggle_db(struct mtk_camsv *priv)
{
	writel(readl(priv->base + CAMSVCENTRAL_MODULE_DB) &
	       ~CAMSVCENTRAL_MODULE_DB_EN,
	       priv->base + CAMSVCENTRAL_MODULE_DB);
	writel(readl(priv->base + CAMSVCENTRAL_MODULE_DB) |
	       CAMSVCENTRAL_MODULE_DB_EN,
	       priv->base + CAMSVCENTRAL_MODULE_DB);
}

static void mtk_camsv_hw_toggle_tg_db(struct mtk_camsv *priv)
{
	writel(readl(priv->base + CAMSVCENTRAL_PATH_CFG) |
	       CAMSVCENTRAL_PATH_CFG_TG_DB_DIS,
	       priv->base + CAMSVCENTRAL_PATH_CFG);
	writel(readl(priv->base + CAMSVCENTRAL_PATH_CFG) &
	       ~CAMSVCENTRAL_PATH_CFG_TG_DB_DIS,
	       priv->base + CAMSVCENTRAL_PATH_CFG);
}

/* Allocate (once) the page the WDMA is parked on during teardown. */
static int mtk_camsv_park_get(struct mtk_camsv *priv)
{
	size_t size = PAGE_ALIGN(priv->bytesperline * priv->height);

	if (priv->park_buf)
		return 0;

	priv->park_buf = dma_alloc_attrs(priv->dev, size, &priv->park_dma,
					 GFP_KERNEL, 0);
	if (!priv->park_buf)
		return -ENOMEM;

	priv->park_size = size;
	dev_info(priv->dev, "park buffer %zu bytes dma 0x%pad\n",
		 size, &priv->park_dma);
	return 0;
}

static void mtk_camsv_park_put(struct mtk_camsv *priv)
{
	if (!priv->park_buf)
		return;

	dma_free_attrs(priv->dev, priv->park_size, priv->park_buf,
		       priv->park_dma, 0);
	priv->park_buf = NULL;
}

/*
 * Program the CAMSV pipeline.  "last" stops after the given step so the
 * debugfs "step" file can bisect which register group wedges the bus.
 */
static int mtk_camsv_hw_program(struct mtk_camsv *priv, dma_addr_t addr,
				int last)
{
	u32 stride = priv->bytesperline;
	int i;

	dev_info(priv->dev, "hw step 1: reset\n");
	msleep(150);
	if (mtk_camsv_hw_reset(priv)) {
		dev_err(priv->dev, "hw step 1: reset failed, aborting\n");
		return -ETIMEDOUT;
	}

	/*
	 * Vendor CQ order: the WDMA address and DMA_EN are applied in one
	 * command batch, i.e. the address is in the active bank when the
	 * channel is enabled.  Our old order set DMA_EN first and only wrote
	 * the address afterwards, so the WDMA could latch the reset value (0).
	 */
	if (addr_early) {
		mtk_camsv_hw_set_addr(priv, addr);
		dev_info(priv->dev, "hw addr early: 0x%pad\n", &addr);
	}
	if (last <= 1)
		return 0;

	dev_info(priv->dev, "hw step 2: dmao\n");
	msleep(150);
	mtk_camsv_hw_dmao_config(priv);
	if (last <= 2)
		return 0;

	/* clear per-tag window config so stale tags cannot leak data */
	for (i = 0; i < CAMSV_MAX_TAGS; i++) {
		mtk_camsv_hw_wr_both(priv,
			CAMSVCENTRAL_GRAB_PXL_TAG1 + CAMSVCENTRAL_TAG_SHIFT * i, 0);
		mtk_camsv_hw_wr_both(priv,
			CAMSVCENTRAL_GRAB_LIN_TAG1 + CAMSVCENTRAL_TAG_SHIFT * i, 0);
	}

	/* single tag 0 lives in group 0 */
	for (i = 0; i < CAMSV_MAX_TAGS; i++)
		mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_GROUP_TAG0 + 4 * i,
				     i == CAMSV_TAG ? BIT(CAMSV_TAG) : 0);
	mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_FIRST_TAG, BIT(CAMSV_TAG));
	mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_LAST_TAG, BIT(CAMSV_TAG));

	/* tag 0: full window; packed RAW10 or 8-bit output */
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_GRAB_PXL_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG,
		((priv->width * grab_mul) << 16) | 0);
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_GRAB_LIN_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG,
		(priv->height << 16) | 0);
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_FORMAT_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG,
		fmt_val ? (u32)fmt_val :
			(packed ? 0x01 : CAMSV_FMT_RAW8));
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_CONFIG_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG, 0);
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_FBC0_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG, 0);
	mtk_camsv_hw_wr_both(priv,
		CAMSVCENTRAL_VF_ST_TAG1 + CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG,
		0x0102);
	dev_info(priv->dev, "hw step 3: tags\n");
	dev_info(priv->dev,
		 "rb3: fmt 0x%08x/0x%08x pxl 0x%08x/0x%08x lin 0x%08x/0x%08x wdma 0x%08x\n",
		 readl(priv->base + CAMSVCENTRAL_FORMAT_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FORMAT_TAG1),
		 readl(priv->base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		 readl(priv->base + CAMSVCENTRAL_GRAB_LIN_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_GRAB_LIN_TAG1),
		 readl(priv->dma + CAMSVDMATOP_WDMA_BASIC_IMG1));
	msleep(150);
	if (last <= 3)
		return 0;

	/* DMA: stride in the upper half, keep the reset MAX_BURST_LEN[4:0]
	 * (0x10 on this hw; vendor only ever RMWs STRIDE_IMG1). */
	{
		u32 basic;

		basic = readl(priv->dma + CAMSVDMATOP_WDMA_BASIC_IMG1);
		writel((basic & 0x1f) | (stride << 16),
		       priv->dma + CAMSVDMATOP_WDMA_BASIC_IMG1);
		if (inner_addr) {
			basic = readl(priv->inner_dma +
				      CAMSVDMATOP_WDMA_BASIC_IMG1);
			writel((basic & 0x1f) | (stride << 16),
			       priv->inner_dma + CAMSVDMATOP_WDMA_BASIC_IMG1);
		}
	}

	/*
	 * Interrupts: group pass1 done of group 0.  Enable both the hardware
	 * bit (BIT(0)) and the CQ software bit (BIT(16)); the vendor
	 * direct-write template uses 0x00010001 and with no CQ the hardware
	 * bit is the one that fires.  Error: tag0 GRAB/OVRUN (0x300,
	 * vendor sv L:1334-1337).  Status registers are read-clear.
	 */
	mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_DONE_STATUS_EN,
			     CAMSVCENTRAL_SW_GP_PASS1_DONE_0 |
			     CAMSVCENTRAL_GP_PASS1_DONE_0);
	mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_ERR_STATUS_EN, 0x300);
	mtk_camsv_hw_wr_both(priv, CAMSVCENTRAL_SOF_STATUS_EN, 0);

	/*
	 * Vendor order: DB load -> TG DB load, then CMOS_EN, then the first
	 * buffer address.  The address is written in step 6 (below) *after*
	 * these toggles so it lands in the bank the WDMA actually uses.
	 */
	mtk_camsv_hw_toggle_db(priv);
	mtk_camsv_hw_toggle_tg_db(priv);
	dev_info(priv->dev, "hw step 4: module_db+path_cfg\n");
	dev_info(priv->dev,
		 "rb4: fmt 0x%08x/0x%08x pxl 0x%08x/0x%08x sen 0x%08x vf 0x%08x dma_en 0x%08x\n",
		 readl(priv->base + CAMSVCENTRAL_FORMAT_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FORMAT_TAG1),
		 readl(priv->base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		 readl(priv->base + CAMSVCENTRAL_SEN_MODE),
		 readl(priv->base + CAMSVCENTRAL_VF_CON),
		 readl(priv->base + CAMSVCENTRAL_DMA_EN_IMG));
	msleep(150);
	if (last <= 4)
		return 0;

	/* image DMA on (outer page is the one the vendor writes) */
	writel(0, priv->inner_base + CAMSVCENTRAL_DMA_EN_IMG);
	writel(dma_en_val ? (u32)dma_en_val : BIT(CAMSV_TAG),
	       priv->base + CAMSVCENTRAL_DMA_EN_IMG);
	dev_info(priv->dev, "hw step 5: dma_en 0x%08x\n",
		 readl(priv->base + CAMSVCENTRAL_DMA_EN_IMG));
	msleep(150);
	if (last <= 5)
		return 0;

	/* CMOS_EN, then the first buffer: address + MSB + FBC_EN + one credit */
	writel(readl(priv->base + CAMSVCENTRAL_SEN_MODE) |
	       CAMSVCENTRAL_SEN_MODE_CMOS_EN,
	       priv->base + CAMSVCENTRAL_SEN_MODE);
	mtk_camsv_hw_set_addr(priv, addr);
	mtk_camsv_hw_fbc_init(priv);
	mtk_camsv_hw_rcnt_inc(priv);	/* one address, one credit */
	dev_info(priv->dev, "hw step 6: addr 0x%pad\n", &addr);
	msleep(150);
	if (last <= 6)
		return 0;

	writel(readl(priv->base + CAMSVCENTRAL_VF_CON) |
	       CAMSVCENTRAL_VF_CON_VFDATA_EN,
	       priv->base + CAMSVCENTRAL_VF_CON);
	wmb();
	dev_info(priv->dev, "hw step 7: vf on, vf_con 0x%08x\n",
		 readl(priv->base + CAMSVCENTRAL_VF_CON));
	msleep(150);
	return 0;
}

static int mtk_camsv_hw_stop(struct mtk_camsv *priv)
{
	int i;
	int ret;

	dev_info(priv->dev,
		 "stop: before FBC0 0x%08x/0x%08x FBC1 0x%08x/0x%08x\n",
		 readl(priv->base + CAMSVCENTRAL_FBC0_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FBC0_TAG1),
		 readl(priv->base + CAMSVCENTRAL_FBC1_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FBC1_TAG1));

	/*
	 * Follow vendor mtk_cam_sv_central_common_disable() (isp7sp
	 * mtk_cam-sv.c:844).  Clearing the enable bits alone is not enough:
	 * the CAMSV address/format bank is double buffered and is only flashed
	 * by the DB toggles.  Without them the WDMA bank keeps the previous
	 * buffer address, so the next arm (or a WDMA still draining) writes a
	 * frame to a buffer that vb2 may already have freed.
	 */
	writel(0, priv->base + CAMSVCENTRAL_CHANNEL_STATUS_EN);
	writel(0, priv->base + CAMSVCENTRAL_COMMON_STATUS_EN);
	writel(0, priv->base + CAMSVCENTRAL_DONE_STATUS_EN);
	writel(0, priv->base + CAMSVCENTRAL_ERR_STATUS_EN);
	writel(0, priv->base + CAMSVCENTRAL_SOF_STATUS_EN);

	/* No tag window may survive, or the next arm leaks a stale one. */
	for (i = 0; i < CAMSV_MAX_TAGS; i++) {
		writel(0, priv->inner_base + CAMSVCENTRAL_GRAB_PXL_TAG1 +
		       CAMSVCENTRAL_TAG_SHIFT * i);
		writel(0, priv->inner_base + CAMSVCENTRAL_GRAB_LIN_TAG1 +
		       CAMSVCENTRAL_TAG_SHIFT * i);
	}

	/* Bypass TG mode before video data off, then flash the TG bank. */
	writel(readl(priv->base + CAMSVCENTRAL_SEN_MODE) |
	       CAMSVCENTRAL_SEN_MODE_TG_MODE_OFF,
	       priv->base + CAMSVCENTRAL_SEN_MODE);
	writel(readl(priv->base + CAMSVCENTRAL_VF_CON) &
	       ~CAMSVCENTRAL_VF_CON_VFDATA_EN,
	       priv->base + CAMSVCENTRAL_VF_CON);
	mtk_camsv_hw_toggle_tg_db(priv);

	writel(readl(priv->base + CAMSVCENTRAL_SEN_MODE) &
	       ~CAMSVCENTRAL_SEN_MODE_CMOS_EN,
	       priv->base + CAMSVCENTRAL_SEN_MODE);

	/* Drop FBC credits before the reset so nothing can start a new burst. */
	mtk_camsv_hw_fbc_clear(priv);
	writel(0, priv->base + CAMSVCENTRAL_DMA_EN_IMG);
	writel(0, priv->inner_base + CAMSVCENTRAL_DMA_EN_IMG);

	ret = mtk_camsv_hw_reset(priv);
	if (ret)
		dev_err(priv->dev, "stop: reset did not complete: %d\n", ret);

	mtk_camsv_hw_toggle_db(priv);
	wmb();

	dev_info(priv->dev,
		 "stop: after FBC0 0x%08x/0x%08x FBC1 0x%08x/0x%08x reset=%d\n",
		 readl(priv->base + CAMSVCENTRAL_FBC0_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FBC0_TAG1),
		 readl(priv->base + CAMSVCENTRAL_FBC1_TAG1),
		 readl(priv->inner_base + CAMSVCENTRAL_FBC1_TAG1), ret);
	return ret;
}

static const u16 camsv_af_coarse[CAMSV_AF_COARSE_POINTS] = {
	0, 256, 512, 768, 1023
};

/*
 * Normalised gradient on the green samples of the centre crop.  Dividing by
 * the average level keeps the number comparable when the software ISP's AE
 * changes exposure between two positions; only relative values matter.
 */
static u32 camsv_af_metric(struct mtk_camsv *priv, struct mtk_camsv_buf *buf)
{
	const u8 *base, *row, *row2;
	unsigned int step, x, y, x0, x1, y0, y1;
	u64 grad = 0, sum = 0;
	u32 count = 0, metric = 0;
	size_t bytes = (size_t)priv->bytesperline * priv->height;
	size_t plane = vb2_plane_size(&buf->vb.vb2_buf, 0);

	if (packed || bytes > plane)
		return 0;

	/*
	 * These buffers come from vb2-dma-contig, which allocates coherent
	 * memory: a completed frame can be read from the CPU without cache
	 * maintenance.  Do not issue a manual dma_sync here.  For an imported
	 * dma-buf the sg dma address belongs to the exporter's mapping in
	 * another IOMMU domain; iommu_dma_sync_single_for_cpu() then resolves
	 * it to a bogus physical address and faults inside the cache flush,
	 * which is what took the tablet down in this function.  Imported
	 * buffers are filtered out in mtk_camsv_done_irq().
	 */

	base = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
	if (!base)
		goto out;

	step = max_t(unsigned int, 4, priv->width / 320);
	step = (step + 1) & ~1u;
	x0 = ALIGN(priv->width * 15 / 100, 2);
	x1 = priv->width * 85 / 100;
	y0 = ALIGN(priv->height * 15 / 100, 2);
	y1 = priv->height * 85 / 100;

	/* GRBG: (x + y) even is green, so an even step stays on green. */
	for (y = y0; y + 2 < y1; y += step) {
		row = base + (size_t)y * priv->bytesperline;
		row2 = row + 2 * priv->bytesperline;
		for (x = x0; x + 2 < x1; x += step) {
			u8 c = row[x];

			grad += abs((int)c - row[x + 2]);
			grad += abs((int)c - row2[x]);
			sum += c;
			count++;
		}
	}

	if (count)
		metric = (u32)((grad * 1000) / (sum + (u64)count * 8 + 1));

out:
	return metric;
}

static void camsv_af_apply(struct mtk_camsv *priv, int pos)
{
	pos = clamp(pos, 0, CAMSV_AF_FOCUS_MAX);
	priv->af_pos = pos;
	if (priv->af_focus)
		v4l2_ctrl_s_ctrl(priv->af_focus, pos);
}

static int camsv_af_target(struct mtk_camsv *priv, int idx)
{
	if (priv->af_state == CAMSV_AF_COARSE)
		return camsv_af_coarse[idx];

	return clamp(priv->af_base +
		     (idx - CAMSV_AF_FINE_POINTS / 2) * CAMSV_AF_FINE_STEP,
		     0, CAMSV_AF_FOCUS_MAX);
}

static void camsv_af_restart(struct mtk_camsv *priv, int base)
{
	priv->af_state = CAMSV_AF_FINE;
	priv->af_base = base;
	priv->af_idx = 0;
	priv->af_best_metric = 0;
	camsv_af_apply(priv, camsv_af_target(priv, 0));
}

static void camsv_af_work(struct work_struct *work)
{
	struct mtk_camsv *priv = container_of(to_delayed_work(work),
					      struct mtk_camsv, af_work);
	u32 seq, metric;

	if (!READ_ONCE(priv->af_running))
		return;

	seq = READ_ONCE(priv->af_seq);
	if (seq - priv->af_last_seq < CAMSV_AF_SETTLE) {
		schedule_delayed_work(&priv->af_work,
				      msecs_to_jiffies(CAMSV_AF_TICK_MS));
		return;
	}
	priv->af_last_seq = seq;
	metric = READ_ONCE(priv->af_metric);

	switch (priv->af_state) {
	case CAMSV_AF_COARSE:
	case CAMSV_AF_FINE:
		if (metric > priv->af_best_metric) {
			priv->af_best_metric = metric;
			priv->af_best_pos = priv->af_pos;
		}
		priv->af_idx++;

		if (priv->af_state == CAMSV_AF_COARSE &&
		    priv->af_idx < CAMSV_AF_COARSE_POINTS) {
			camsv_af_apply(priv,
				       camsv_af_target(priv, priv->af_idx));
			break;
		}
		if (priv->af_state == CAMSV_AF_FINE &&
		    priv->af_idx < CAMSV_AF_FINE_POINTS) {
			camsv_af_apply(priv,
				       camsv_af_target(priv, priv->af_idx));
			break;
		}

		if (priv->af_state == CAMSV_AF_COARSE) {
			dev_dbg(priv->dev,
				"af: coarse best %d (%u), fine sweep\n",
				priv->af_best_pos, priv->af_best_metric);
			camsv_af_restart(priv, priv->af_best_pos);
		} else {
			priv->af_state = CAMSV_AF_TRACK;
			priv->af_track_best = priv->af_best_metric;
			priv->af_track_ticks = 0;
			priv->af_track_bad = 0;
			camsv_af_apply(priv, priv->af_best_pos);
			dev_info(priv->dev, "af: locked at %d (metric %u)\n",
				 priv->af_best_pos, priv->af_best_metric);
		}
		break;

	case CAMSV_AF_TRACK:
		if (metric > priv->af_track_best)
			priv->af_track_best = metric;
		else
			priv->af_track_best -= priv->af_track_best / 64;

		if (++priv->af_track_ticks < CAMSV_AF_TRACK_TICKS)
			break;
		priv->af_track_ticks = 0;

		if (metric * 100 >=
		    priv->af_track_best * CAMSV_AF_BAD_PERCENT) {
			priv->af_track_bad = 0;
			break;
		}
		if (++priv->af_track_bad < 2)
			break;

		dev_dbg(priv->dev, "af: sharpness dropped, re-hunting\n");
		priv->af_track_bad = 0;
		/*
		 * A scene change can move the optimum outside the local
		 * window, so restart with the full coarse sweep instead of
		 * hill-climbing around the stale position.
		 */
		priv->af_state = CAMSV_AF_COARSE;
		priv->af_idx = 0;
		priv->af_base = 0;
		priv->af_best_metric = 0;
		camsv_af_apply(priv, camsv_af_coarse[0]);
		break;

	default:
		break;
	}

	if (READ_ONCE(priv->af_running))
		schedule_delayed_work(&priv->af_work,
				      msecs_to_jiffies(CAMSV_AF_TICK_MS));
}

static struct v4l2_ctrl *camsv_af_find_focus(struct mtk_camsv *priv)
{
	struct media_device *mdev;
	struct media_entity *entity;
	struct v4l2_subdev *sd;
	struct v4l2_ctrl *ctrl;

	if (!priv->subdev.v4l2_dev)
		return NULL;
	mdev = priv->subdev.v4l2_dev->mdev;
	if (!mdev)
		return NULL;

	media_device_for_each_entity(entity, mdev) {
		if (!is_media_entity_v4l2_subdev(entity))
			continue;
		sd = media_entity_to_v4l2_subdev(entity);
		if (!sd->ctrl_handler)
			continue;
		ctrl = v4l2_ctrl_find(sd->ctrl_handler,
				      V4L2_CID_FOCUS_ABSOLUTE);
		if (ctrl)
			return ctrl;
	}

	return NULL;
}

static void camsv_af_start(struct mtk_camsv *priv)
{
	if (!autofocus || packed)
		return;

	if (!priv->af_focus)
		priv->af_focus = camsv_af_find_focus(priv);
	if (!priv->af_focus) {
		dev_info_once(priv->dev,
			      "af: no focus control, autofocus disabled\n");
		return;
	}

	priv->af_state = CAMSV_AF_COARSE;
	priv->af_idx = 0;
	priv->af_base = 0;
	priv->af_best_pos = 512;
	priv->af_best_metric = 0;
	priv->af_track_best = 0;
	priv->af_track_ticks = 0;
	priv->af_track_bad = 0;
	priv->af_last_seq = READ_ONCE(priv->af_seq);

	camsv_af_apply(priv, camsv_af_coarse[0]);
	WRITE_ONCE(priv->af_running, true);
	schedule_delayed_work(&priv->af_work, msecs_to_jiffies(100));
	dev_info(priv->dev, "af: contrast autofocus started\n");
}

static void camsv_af_stop(struct mtk_camsv *priv)
{
	WRITE_ONCE(priv->af_running, false);
	cancel_delayed_work_sync(&priv->af_work);
	priv->af_state = CAMSV_AF_OFF;
}

/*
 * Contrast AF peeks at the frame from the completion IRQ.  That is only safe
 * for buffers the driver allocated itself: vb2-dma-contig memory is coherent,
 * so the CPU may read it without cache maintenance.  An imported dma-buf
 * carries a dma address from the exporter's mapping (usually another IOMMU
 * domain); handing it to dma_sync_single_for_cpu() translates to a bogus
 * physical address and faults in the cache flush.  Skip those buffers and
 * leave focusing to the application's AF when it supplies its own buffers.
 */
static bool camsv_af_sample_buffer(struct mtk_camsv_buf *buf)
{
	struct vb2_queue *q = buf->vb.vb2_buf.vb2_queue;

	return q && q->memory == VB2_MEMORY_MMAP;
}

static irqreturn_t mtk_camsv_done_irq(int irq, void *data)
{
	struct mtk_camsv *priv = data;
	struct mtk_camsv_buf *buf = NULL, *next = NULL;
	unsigned long flags;
	bool af_sample = false;
	u32 status;

	status = readl(priv->base + CAMSVCENTRAL_DONE_STATUS);
	priv->last_done = status;
	if (!(status & (CAMSVCENTRAL_SW_GP_PASS1_DONE_0 |
			CAMSVCENTRAL_GP_PASS1_DONE_0)))
		return IRQ_HANDLED;

	spin_lock_irqsave(&priv->slock, flags);
	buf = priv->active;
	priv->active = NULL;
	if (!list_empty(&priv->bufs)) {
		next = list_first_entry(&priv->bufs, struct mtk_camsv_buf, list);
		list_del_init(&next->list);
		priv->active = next;
	}
	if (next) {
		mtk_camsv_hw_set_addr(priv, next->dma);
		mtk_camsv_hw_rcnt_inc(priv);
	}
	if (!priv->frames) {
		/* First frame: report what the TG actually latched. */
		writel((0 << 22) | (0 << 27),
		       priv->inner_base + 0x0174 /* TAG_R_SEL */);
		dev_info(priv->dev,
			 "f0: frm_size 0x%08x raw 0x%08x fmt 0x%08x pxl 0x%08x lin 0x%08x vfst 0x%08x done 0x%08x err 0x%08x\n",
			 readl(priv->inner_base + 0x0188),
			 readl(priv->inner_base + 0x0180),
			 readl(priv->inner_base + CAMSVCENTRAL_FORMAT_TAG1),
			 readl(priv->inner_base + CAMSVCENTRAL_GRAB_PXL_TAG1),
			 readl(priv->inner_base + CAMSVCENTRAL_GRAB_LIN_TAG1),
			 readl(priv->inner_base + CAMSVCENTRAL_VF_ST_TAG1),
			 readl(priv->base + CAMSVCENTRAL_DONE_STATUS),
			 readl(priv->inner_base + CAMSVCENTRAL_ERR_STATUS));
	}
	if (buf) {
		/*
		 * vb2 does not assign sequence numbers or timestamps for the
		 * driver.  Consumers (libcamera, PipeWire, camera apps) use
		 * both to detect new frames; leaving them at zero makes every
		 * buffer look like the first one, which freezes previews and
		 * makes still capture wait forever.
		 */
		buf->vb.sequence = priv->sequence++;
		buf->vb.vb2_buf.timestamp = ktime_get_ns();
	}
	af_sample = !(priv->frames & 1) && READ_ONCE(priv->af_running) &&
		    buf && camsv_af_sample_buffer(buf);
	priv->frames++;
	spin_unlock_irqrestore(&priv->slock, flags);

	if (buf && af_sample) {
		WRITE_ONCE(priv->af_metric, camsv_af_metric(priv, buf));
		WRITE_ONCE(priv->af_seq, READ_ONCE(priv->af_seq) + 1);
	}

	if (buf)
		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);

	return IRQ_HANDLED;
}

static irqreturn_t mtk_camsv_err_irq(int irq, void *data)
{
	struct mtk_camsv *priv = data;
	/* Vendor reads the error status from the inner page ("S:1856"). */
	u32 status = readl(priv->inner_base + CAMSVCENTRAL_ERR_STATUS);

	priv->last_err |= status;
	dev_warn_ratelimited(priv->dev, "err irq status 0x%08x\n", status);
	return IRQ_HANDLED;
}

static irqreturn_t mtk_camsv_sof_irq(int irq, void *data)
{
	struct mtk_camsv *priv = data;

	priv->last_sof = readl(priv->base + CAMSVCENTRAL_SOF_STATUS);
	return IRQ_HANDLED;
}

static irqreturn_t mtk_camsv_cq_irq(int irq, void *data)
{
	return IRQ_HANDLED;
}

/*
 * Vendor mtk_camsv_runtime_resume() runs sv_reset_by_camsys_top() on every
 * power-on: reset the SCQ DMA, then pulse the CAMSV reset bit in the CAM_MAIN
 * top block (0x1a000000 + 0x58).  Without it the block keeps whatever state
 * the previous OS left behind - a still armed SCQ/WDMA with stale addresses -
 * and the first DMA setup wedges the interconnect with no IOMMU fault.
 */
static void mtk_camsv_top_reset(struct mtk_camsv *priv)
{
	unsigned long end = jiffies + msecs_to_jiffies(100);

	writel(0, priv->scq + CAMSVCQTOP_SW_RST_CTL);
	writel(1, priv->scq + CAMSVCQTOP_SW_RST_CTL);
	wmb();
	while (time_before(jiffies, end)) {
		if (readl(priv->scq + CAMSVCQTOP_SW_RST_CTL) & BIT(1))
			break;
		usleep_range(10, 20);
	}
	writel(0, priv->scq + CAMSVCQTOP_SW_RST_CTL);

	if (priv->camsys) {
		u32 mask = 3u << (priv->camsv_id * 2);

		writel(0, priv->camsys + CAMSYS_TOP_CAM_MAIN_SW_RST_1);
		writel(mask, priv->camsys + CAMSYS_TOP_CAM_MAIN_SW_RST_1);
		writel(0, priv->camsys + CAMSYS_TOP_CAM_MAIN_SW_RST_1);
	}
	wmb();
	dev_info(priv->dev, "top reset done (id %u mask 0x%x rst1 0x%08x)\n",
		 priv->camsv_id, 3u << (priv->camsv_id * 2),
		 priv->camsys ? readl(priv->camsys + CAMSYS_TOP_CAM_MAIN_SW_RST_1)
			      : 0);
}

static int mtk_camsv_runtime_resume(struct device *dev)
{
	struct mtk_camsv *priv = dev_get_drvdata(dev);
	int ret;

	ret = clk_bulk_prepare_enable(CAMSV_NUM_CLKS, priv->clks);
	if (ret) {
		dev_err(dev, "failed to enable clocks: %d\n", ret);
		return ret;
	}
	mtk_camsv_top_reset(priv);
	return 0;
}

static int mtk_camsv_runtime_suspend(struct device *dev)
{
	struct mtk_camsv *priv = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(CAMSV_NUM_CLKS, priv->clks);
	return 0;
}

static const struct dev_pm_ops mtk_camsv_pm_ops = {
	RUNTIME_PM_OPS(mtk_camsv_runtime_suspend, mtk_camsv_runtime_resume, NULL)
};

static void mtk_camsv_pm_disable(void *data)
{
	pm_runtime_disable(data);
}

/* ------------------------------------------------------------------ vb2 */

static int mtk_camsv_queue_setup(struct vb2_queue *q, unsigned int *num_buffers,
				 unsigned int *num_planes, unsigned int sizes[],
				 struct device *alloc_devs[])
{
	struct mtk_camsv *priv = vb2_get_drv_priv(q);
	unsigned int size = priv->bytesperline * priv->height + pad_kb * 1024u;

	dev_info(q->dev, "vb2 queue_setup: buffers=%u planes=%u size=%u\n",
		 *num_buffers, *num_planes, size);

	if (*num_planes) {
		if (sizes[0] < size)
			return -EINVAL;
		return 0;
	}

	*num_planes = 1;
	sizes[0] = size;
	return 0;
}

static int mtk_camsv_buf_prepare(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct mtk_camsv *priv = vb2_get_drv_priv(vb->vb2_queue);
	unsigned int size = priv->bytesperline * priv->height;

	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;

	dev_info(vb->vb2_queue->dev, "vb2 prepare: idx=%u size=%lu\n",
		 vb->index, vb2_plane_size(vb, 0));

	vb2_set_plane_payload(vb, 0, size);
	vbuf->field = V4L2_FIELD_NONE;
	return 0;
}

static void mtk_camsv_buf_queue(struct vb2_buffer *vb)
{
	struct mtk_camsv *priv = vb2_get_drv_priv(vb->vb2_queue);
	struct mtk_camsv_buf *buf =
		container_of(vb, struct mtk_camsv_buf, vb.vb2_buf);
	unsigned long flags;

	if (buf_skip) {
		/*
		 * Feeding-path bisection: buf_queue must not touch the
		 * plane cookie, the queue lock or any register.  vb2
		 * reclaims the ACTIVE buffers itself in the WARN path of
		 * vb2_start_streaming(), so the queue contract is kept.
		 */
		return;
	}

	buf->dma = vb2_dma_contig_plane_dma_addr(vb, 0);
	if (slow) {
		dev_info(vb->vb2_queue->dev, "vb2 queue: idx=%u dma=0x%pad\n",
			 vb->index, &buf->dma);
		msleep(150);
	}

	spin_lock_irqsave(&priv->slock, flags);
	if (priv->streaming && !priv->active) {
		priv->active = buf;
		mtk_camsv_hw_set_addr(priv, buf->dma);
		/*
		 * This path arms the address itself, so it must be paired
		 * with exactly one FBC credit.  A buffer that only lands on
		 * the list waits for the done IRQ, which grants its credit
		 * when it writes that address.
		 */
		mtk_camsv_hw_rcnt_inc(priv);
	} else if (priv->active != buf) {
		/*
		 * vb2 feeds every queued buffer through buf_queue after
		 * start_streaming, including the one already armed as the
		 * active buffer.  Never list it twice or the done/stop paths
		 * complete the same buffer twice (use-after-free).
		 */
		list_add_tail(&buf->list, &priv->bufs);
	}
	spin_unlock_irqrestore(&priv->slock, flags);
}

static void mtk_camsv_return_buffers(struct mtk_camsv *priv,
				      enum vb2_buffer_state state);

/*
 * Fail-closed teardown: if the engine did not confirm idle, the buffers may
 * still be DMA targets.  Drop the driver's list links without completing them
 * and keep the runtime-PM hold until a later successful reset proves idle.
 */
static void mtk_camsv_discard_buffers(struct list_head *head,
				      struct mtk_camsv_buf *active)
{
	struct mtk_camsv_buf *buf, *tmp;

	list_for_each_entry_safe(buf, tmp, head, list)
		list_del_init(&buf->list);
	if (active)
		INIT_LIST_HEAD(&active->list);
}

static void mtk_camsv_abandon_buffers(struct mtk_camsv *priv)
{
	unsigned long flags;
	struct mtk_camsv_buf *active;
	LIST_HEAD(head);

	spin_lock_irqsave(&priv->slock, flags);
	priv->streaming = false;
	active = priv->active;
	priv->active = NULL;
	list_splice_init(&priv->bufs, &head);
	spin_unlock_irqrestore(&priv->slock, flags);

	mtk_camsv_discard_buffers(&head, active);
}

/*
 * Bring-up: mainline mtk-smi never programs the CAM sub-commons.
 * mtk_smi_common_resume() returns early for GEN2_SUB_COMM and the mt6897
 * sub-common platform data has no init table, so L1LEN stays at its 0x2
 * reset value and every write crossing the sub-common wedges the
 * interconnect.  Program the vendor values here, but only once the larb
 * clock is running: the sub-common register file is gated by it and the
 * writes are silently dropped otherwise.
 */
/* The bus node is /soc in mainline style and was /soc@0 in r215..r245. */
static struct device_node *camsv_soc_node(void)
{
	struct device_node *soc = of_find_node_by_path("/soc");

	if (!soc)
		soc = of_find_node_by_path("/soc@0");
	return soc;
}

static struct platform_device *camsv_pdev_by_addr(u32 addr)
{
	struct device_node *soc = camsv_soc_node();
	struct device_node *np;
	struct platform_device *pdev = NULL;

	if (!soc)
		return NULL;

	for_each_child_of_node(soc, np) {
		struct resource r;

		if (!of_address_to_resource(np, 0, &r) && r.start == addr) {
			pdev = of_find_device_by_node(np);
			break;
		}
	}
	of_node_put(soc);
	return pdev;
}

/* Size of a named DT window of this device; 0 when it is not described. */
static u32 mtk_camsv_res_len(struct platform_device *pdev, const char *name)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	return res ? (u32)resource_size(res) : 0;
}

/*
 * Map a physical window that belongs to another device (the SMI larb, the
 * sub-common, the CAMSYS syscon).  Those drivers own their region, so an
 * exclusive request_mem_region()/devm_ioremap_resource() would fail with
 * -EBUSY.  Instead check that a single DT node really covers the whole
 * window, then map it with devm_ioremap().  A window that spans several
 * nodes (the old hardcoded 64 KiB disp-SMI range did) is refused: mapping it
 * would cross into unrelated registers.  Returns NULL when the DT does not
 * describe the window, so the caller degrades to "no debug peek".
 */
static void __iomem *mtk_camsv_map_phys(struct device *dev, u32 addr,
					resource_size_t size, const char *what)
{
	struct device_node *soc = camsv_soc_node();
	struct device_node *np;
	bool covered = false;

	if (!soc)
		return NULL;

	for_each_child_of_node(soc, np) {
		struct resource r;

		if (of_address_to_resource(np, 0, &r) || addr < r.start ||
		    addr + size > r.end + 1)
			continue;
		covered = true;
		of_node_put(np);
		break;
	}
	of_node_put(soc);

	if (!covered) {
		dev_warn(dev, "no single DT node covers %s 0x%x+0x%zx, not mapping\n",
			 what, addr, (size_t)size);
		return NULL;
	}
	return devm_ioremap(dev, addr, size);
}

static bool mtk_camsv_iommu_ready(void)
{
	struct platform_device *pdev = camsv_pdev_by_addr(CAMSV_MDP_IOMMU_PHYS);
	bool ready;

	ready = pdev && pdev->dev.driver;
	if (pdev)
		platform_device_put(pdev);
	return ready;
}

static void mtk_camsv_smi_bc(const char *s)
{
	struct file *f;
	loff_t pos = 0;
	char buf[80];
	int len = scnprintf(buf, sizeof(buf), "%s\n", s);

	f = filp_open("/root/smi-bc.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (IS_ERR(f))
		return;
	if (kernel_write(f, buf, len, &pos) > 0)
		vfs_fsync(f, 0);
	filp_close(f, NULL);
}

static void mtk_camsv_smi_init(struct mtk_camsv *priv)
{
	struct platform_device *larb, *sub;
	struct clk *ck;
	u32 l1len;

	if (priv->smi_done || !priv->subcomm)
		return;

	mtk_camsv_smi_bc("enter");

	sub = camsv_pdev_by_addr(priv->subcomm_phys);
	if (sub)
		pm_runtime_get_sync(&sub->dev);
	mtk_camsv_smi_bc("sub resumed");

	/*
	 * The larb's MMU-enable bits are programmed by its runtime resume
	 * (mtk_smi_larb_resume -> config_port) using larb->mmu, which the
	 * mdp IOMMU fills in at component bind.  Without that bind larb->mmu
	 * is NULL and the resume oopses, so open() refuses to start unless
	 * the IOMMU driver is bound (see mtk_camsv_iommu_ready()).
	 */
	larb = camsv_pdev_by_addr(priv->larb_phys);
	if (larb) {
		pm_runtime_get_sync(&larb->dev);
		ck = clk_get(&larb->dev, NULL);
		if (!IS_ERR(ck))
			clk_prepare_enable(ck);
		platform_device_put(larb);
	}
	mtk_camsv_smi_bc("larb resumed + clk");

	writel(0xa, priv->subcomm + 0x100);
	writel(0x2146, priv->subcomm + 0x244);
	writel(0x1, priv->subcomm + 0x444);
	wmb();
	mtk_camsv_smi_bc("writes done");

	l1len = readl(priv->subcomm + 0x100);
	dev_info(priv->dev,
		 "smi sub-common init: L1LEN=%#x PRE=%#x DUMMY=%#x (%s)\n",
		 l1len, readl(priv->subcomm + 0x244),
		 readl(priv->subcomm + 0x444),
		 l1len == 0xa ? "ok" : "DROPPED");
	priv->smi_done = (l1len == 0xa);
}

/*
 * The CAMSV IRQs stay masked while the block is idle.  disable_irq() also
 * waits for a threaded handler that is already running, so masking them is
 * what makes the stop path race-free.  The IRQ core reference counts these
 * calls; the helpers keep enable/disable balanced.
 */
static void mtk_camsv_irqs_enable(struct mtk_camsv *priv)
{
	int i;

	if (priv->irqs_enabled)
		return;
	for (i = 0; i < CAMSV_NUM_IRQS; i++)
		enable_irq(priv->irqs[i]);
	priv->irqs_enabled = true;
}

static void mtk_camsv_irqs_disable(struct mtk_camsv *priv)
{
	int i;

	if (!priv->irqs_enabled)
		return;
	/* disable_irq() waits for a running threaded handler to finish. */
	for (i = 0; i < CAMSV_NUM_IRQS; i++)
		disable_irq(priv->irqs[i]);
	priv->irqs_enabled = false;
}

static int mtk_camsv_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct mtk_camsv *priv = vb2_get_drv_priv(q);
	struct mtk_camsv_buf *buf = NULL;
	unsigned long flags;
	int ret, hwret;

	if (start_fail) {
		dev_info(priv->dev,
			 "start_streaming: start_fail set, returning -EIO\n");
		mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
		return -EIO;
	}

	if (slow) {
		dev_info(priv->dev, "start_streaming enter (count=%u)\n", count);
		msleep(150);
	}

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
		return ret;
	}
	if (priv->dma_tainted) {
		ret = mtk_camsv_hw_reset(priv);
		if (ret) {
			dev_err(priv->dev,
				"start: cannot clear tainted DMA state: %d\n",
				ret);
			pm_runtime_put_noidle(priv->dev);
			mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
			return -EIO;
		}
		priv->dma_tainted = false;
		/* Release the runtime-PM hold kept from the failed teardown. */
		pm_runtime_put_noidle(priv->dev);
	}
	if (slow) {
		dev_info(priv->dev, "start_streaming: pm get ok\n");
		msleep(150);
	}

	mtk_camsv_smi_init(priv);

	priv->frames = 0;
	priv->sequence = 0;
	priv->last_done = 0;
	priv->last_err = 0;
	priv->last_sof = 0;

	/* Pick the first buffer before arming DMA: the address must be valid. */
	spin_lock_irqsave(&priv->slock, flags);
	priv->streaming = true;
	if (!list_empty(&priv->bufs)) {
		buf = list_first_entry(&priv->bufs, struct mtk_camsv_buf, list);
		list_del_init(&buf->list);
		priv->active = buf;
	}
	spin_unlock_irqrestore(&priv->slock, flags);

	if (WARN_ON(!buf)) {
		mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
		pm_runtime_put_sync(priv->dev);
		return -EINVAL;
	}

	if (hw_steps) {
		ret = mtk_camsv_hw_program(priv, buf->dma,
					   min_t(int, hw_steps, 5));
		if (ret) {
			dev_err(priv->dev, "programming failed: %d\n", ret);
			goto err_hw;
		}
	}

	if (hw_steps) {
		ret = video_device_pipeline_start(&priv->vdev, &priv->pipeline);
		if (ret) {
			dev_err(priv->dev, "pipeline start failed: %d\n", ret);
			goto err_hw;
		}
		priv->pipe_started = true;

		/* Enable the sensor through SENINF, then let the VF run. */
		ret = v4l2_subdev_enable_streams(&priv->subdev, CAMSV_PAD_SRC,
						 BIT(0));
		if (ret) {
			dev_err(priv->dev, "subdev stream on failed: %d\n", ret);
			goto err_pipeline;
		}

		if (hw_steps > 5) {
			/* The engine starts at VF on; arm IRQs just before it. */
			mtk_camsv_irqs_enable(priv);
			mtk_camsv_hw_vf_on(priv, buf->dma);
		}
	}

	if (slow) {
		dev_info(priv->dev, "start_streaming: programmed (hw_steps=%d)\n",
			 hw_steps);
		dev_info(priv->dev, "stream on: dma 0x%pad, %ux%u\n", &buf->dma,
			 priv->width, priv->height);
	}

	/*
	 * A first arm that never completes passes no frames to vb2, so the
	 * client blocks in DQBUF and the camera looks dead until the next
	 * close (which sets TG_MODE_OFF) or a reboot.  Reset and arm once
	 * more; if the hardware still does not deliver, fail the start so
	 * userspace can retry instead of waiting forever.
	 */
	if (hw_steps > 5 && first_frame_ms > 0 &&
	    camsv_wait_first_frame(priv, first_frame_ms)) {
		dev_warn(priv->dev,
			 "start: no frame in %d ms (sen 0x%08x vf 0x%08x dma_en 0x%08x done 0x%08x err 0x%08x), re-arming\n",
			 first_frame_ms,
			 readl(priv->base + CAMSVCENTRAL_SEN_MODE),
			 readl(priv->base + CAMSVCENTRAL_VF_CON),
			 readl(priv->base + CAMSVCENTRAL_DMA_EN_IMG),
			 readl(priv->base + CAMSVCENTRAL_DONE_STATUS),
			 readl(priv->inner_base + CAMSVCENTRAL_ERR_STATUS));
		mtk_camsv_irqs_disable(priv);
		hwret = mtk_camsv_hw_stop(priv);
		if (hwret) {
			dev_err(priv->dev, "start: re-arm stop failed: %d\n",
				hwret);
			ret = hwret;
			goto err_stream;
		}
		ret = mtk_camsv_hw_program(priv, buf->dma,
					   min_t(int, hw_steps, 5));
		if (ret) {
			dev_err(priv->dev,
				"start: re-arm programming failed: %d\n", ret);
			goto err_stream;
		}
		priv->frames = 0;
		priv->last_done = 0;
		priv->last_err = 0;
		mtk_camsv_irqs_enable(priv);
		mtk_camsv_hw_vf_on(priv, buf->dma);
		if (camsv_wait_first_frame(priv, first_frame_ms)) {
			dev_err(priv->dev,
				"start: still no frame after re-arm, returning -EIO\n");
			ret = -EIO;
			goto err_stream;
		}
		dev_info(priv->dev, "start: first frame recovered after re-arm\n");
	}

	if (park) {
		ret = mtk_camsv_park_get(priv);
		if (ret)
			dev_warn(priv->dev,
				 "park buffer alloc failed: %d (teardown unguarded)\n",
				 ret);
	}

	camsv_af_start(priv);
	return 0;

err_stream:
	if (priv->pipe_started) {
		v4l2_subdev_disable_streams(&priv->subdev, CAMSV_PAD_SRC,
					    BIT(0));
		video_device_pipeline_stop(&priv->vdev);
		priv->pipe_started = false;
	}
	mtk_camsv_irqs_disable(priv);
	hwret = stop_hw ? mtk_camsv_hw_stop(priv) : -EIO;
	if (hwret) {
		priv->dma_tainted = true;
		mtk_camsv_abandon_buffers(priv);
		dev_err(priv->dev,
			"start error: DMA not proven stopped (%d); buffers retained, runtime PM held\n",
			hwret);
		return ret;
	}
	mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
	pm_runtime_put_sync(priv->dev);
	return ret;

err_pipeline:
	video_device_pipeline_stop(&priv->vdev);
	priv->pipe_started = false;
err_hw:
	mtk_camsv_irqs_disable(priv);
	hwret = stop_hw ? mtk_camsv_hw_stop(priv) : -EIO;
	if (hwret) {
		priv->dma_tainted = true;
		mtk_camsv_abandon_buffers(priv);
		dev_err(priv->dev,
			"start error: DMA not proven stopped (%d); buffers retained, runtime PM held\n",
			hwret);
		return ret;
	}
	mtk_camsv_return_buffers(priv, VB2_BUF_STATE_QUEUED);
	pm_runtime_put_sync(priv->dev);
	return ret;
}

static void mtk_camsv_return_buffers(struct mtk_camsv *priv,
				      enum vb2_buffer_state state);

/*
 * Detach every buffer from the driver without completing it yet.  Once this
 * returns, buf_queue() and the done interrupt can no longer arm the WDMA, so
 * the hardware can be stopped without a handler racing us and leaving the
 * DMA pointed at a buffer that is about to go back to vb2 (and be freed when
 * the file is closed).
 */
static void mtk_camsv_detach_buffers(struct mtk_camsv *priv,
				     struct list_head *head,
				     struct mtk_camsv_buf **active)
{
	unsigned long flags;

	spin_lock_irqsave(&priv->slock, flags);
	priv->streaming = false;
	*active = priv->active;
	priv->active = NULL;
	list_splice_init(&priv->bufs, head);
	spin_unlock_irqrestore(&priv->slock, flags);
}

static void mtk_camsv_complete_buffers(struct list_head *head,
				       struct mtk_camsv_buf *active,
				       enum vb2_buffer_state state)
{
	struct mtk_camsv_buf *buf, *tmp;

	list_for_each_entry_safe(buf, tmp, head, list) {
		list_del_init(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}

	if (active)
		vb2_buffer_done(&active->vb.vb2_buf, state);
}

static void mtk_camsv_return_buffers(struct mtk_camsv *priv,
				      enum vb2_buffer_state state)
{
	struct mtk_camsv_buf *active;
	LIST_HEAD(head);

	mtk_camsv_detach_buffers(priv, &head, &active);
	mtk_camsv_complete_buffers(&head, active, state);
}

static void mtk_camsv_stop_streaming(struct vb2_queue *q)
{
	struct mtk_camsv *priv = vb2_get_drv_priv(q);
	struct mtk_camsv_buf *active = NULL;
	LIST_HEAD(head);
	int ret, hwret;

	dev_info(priv->dev, "stop_streaming enter (stop_hw=%d)\n", stop_hw);

	/* Freeze the lens before the buffers it measures start to disappear. */
	camsv_af_stop(priv);

	/*
	 * 1. Detach the software queue unconditionally: after this neither
	 *    buf_queue() nor the done IRQ can arm another address.  Masking
	 *    the IRQs afterwards also waits for a running threaded handler,
	 *    so the stop is not concurrent with a next-buffer arm.
	 */
	mtk_camsv_detach_buffers(priv, &head, &active);
	mtk_camsv_irqs_disable(priv);
	dev_info(priv->dev, "stop: detached, irqs masked\n");

	/* Debug only: a park write cannot cancel a burst already in flight. */
	if (park && priv->park_buf) {
		mtk_camsv_hw_set_addr(priv, priv->park_dma);
		mtk_camsv_hw_toggle_db(priv);
		dev_info(priv->dev, "stop: wdma parked at 0x%pad (debug)\n",
			 &priv->park_dma);
	}

	/* 2. Stop the CAMSV engine first, while the sensor may still clock. */
	hwret = -EIO;
	if (stop_hw) {
		hwret = mtk_camsv_hw_stop(priv);
		if (hwret)
			dev_err(priv->dev, "stop: CAMSV stop failed: %d\n",
				hwret);
	}
	dev_info(priv->dev, "stop: hw stop returned %d\n", hwret);

	/* 3. Only now stop SENINF/sensor and the pipeline. */
	if (priv->pipe_started) {
		ret = v4l2_subdev_disable_streams(&priv->subdev, CAMSV_PAD_SRC,
						  BIT(0));
		if (ret)
			dev_warn(priv->dev,
				 "subdev stream off failed: %d\n", ret);
		dev_info(priv->dev, "stop: seninf off ret=%d\n", ret);
		video_device_pipeline_stop(&priv->vdev);
		dev_info(priv->dev, "stop: pipeline stopped\n");
		priv->pipe_started = false;
	}

	/*
	 * 4. Second reset with the sensor off: confirm that nothing can write
	 *    any more before the buffers are handed back to vb2.
	 */
	ret = -EIO;
	if (stop_hw) {
		ret = mtk_camsv_hw_reset(priv);
		if (ret)
			dev_err(priv->dev,
				"stop: post-sensor reset failed: %d\n", ret);
	}

	if (hwret || ret) {
		priv->dma_tainted = true;
		mtk_camsv_discard_buffers(&head, active);
		dev_err(priv->dev,
			"stop: DMA not proven quiescent (stop=%d reset=%d); buffers retained, runtime PM held\n",
			hwret, ret);
		return;
	}

	/* 5. Both resets proved idle, so the buffers are safe to recycle. */
	mtk_camsv_complete_buffers(&head, active, VB2_BUF_STATE_ERROR);
	dev_info(priv->dev, "stop: buffers returned\n");

	pm_runtime_put_sync(priv->dev);
	dev_info(priv->dev, "stop: pm put done\n");
}

static const struct vb2_ops mtk_camsv_vb2_ops = {
	.queue_setup = mtk_camsv_queue_setup,
	.buf_prepare = mtk_camsv_buf_prepare,
	.buf_queue = mtk_camsv_buf_queue,
	.start_streaming = mtk_camsv_start_streaming,
	.stop_streaming = mtk_camsv_stop_streaming,
};

/* --------------------------------------------------------------- v4l2 */

static int mtk_camsv_querycap(struct file *file, void *fh,
			      struct v4l2_capability *cap)
{
	strscpy(cap->driver, "mtk-camsv", sizeof(cap->driver));
	strscpy(cap->card, "MT6897 CAMSV", sizeof(cap->card));
	return 0;
}

static int mtk_camsv_enum_fmt(struct file *file, void *fh,
			      struct v4l2_fmtdesc *f)
{
	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return -EINVAL;
	if (f->index)
		return -EINVAL;
	if (f->mbus_code && f->mbus_code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;
	f->pixelformat = camsv_pixfmt();
	return 0;
}

static int mtk_camsv_enum_framesizes(struct file *file, void *fh,
				     struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index >= ARRAY_SIZE(mtk_camsv_sizes))
		return -EINVAL;
	if (fsize->pixel_format != V4L2_PIX_FMT_SGRBG8 &&
	    fsize->pixel_format != V4L2_PIX_FMT_SGRBG10 &&
	    fsize->pixel_format != V4L2_PIX_FMT_MTISP_SGRBG10)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = mtk_camsv_sizes[fsize->index].width;
	fsize->discrete.height = mtk_camsv_sizes[fsize->index].height;
	return 0;
}

static void mtk_camsv_fill_fmt(struct mtk_camsv *priv,
			       struct v4l2_pix_format_mplane *pix)
{
	memset(pix, 0, sizeof(*pix));
	pix->width = priv->width;
	pix->height = priv->height;
	pix->pixelformat = camsv_pixfmt();
	pix->field = V4L2_FIELD_NONE;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->num_planes = 1;
	pix->plane_fmt[0].bytesperline = priv->bytesperline;
	pix->plane_fmt[0].sizeimage = priv->bytesperline * priv->height;
}

static int mtk_camsv_g_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mtk_camsv *priv = video_drvdata(file);

	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return -EINVAL;

	mtk_camsv_fill_fmt(priv, &f->fmt.pix_mp);
	return 0;
}

static int mtk_camsv_try_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mtk_camsv *priv = video_drvdata(file);
	struct v4l2_pix_format_mplane *pix = &f->fmt.pix_mp;
	unsigned int width, height;

	if (f->type != V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
		return -EINVAL;

	width = pix->width ? pix->width : priv->width;
	height = pix->height ? pix->height : priv->height;
	if (width > CAMSV_MAX_W)
		width = CAMSV_MAX_W;
	if (height > CAMSV_MAX_H)
		height = CAMSV_MAX_H;
	width = ALIGN(width, 2);
	height = ALIGN(height, 2);
	if (width < 2)
		width = CAMSV_DEF_W;
	if (height < 2)
		height = CAMSV_DEF_H;

	pix->width = width;
	pix->height = height;
	pix->pixelformat = camsv_pixfmt();
	pix->field = V4L2_FIELD_NONE;
	pix->colorspace = V4L2_COLORSPACE_RAW;
	pix->num_planes = 1;
	pix->plane_fmt[0].bytesperline = camsv_bytesperline(width);
	pix->plane_fmt[0].sizeimage = pix->plane_fmt[0].bytesperline * height;
	return 0;
}

static int mtk_camsv_s_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	struct mtk_camsv *priv = video_drvdata(file);
	int ret;

	if (vb2_is_busy(&priv->queue))
		return -EBUSY;

	ret = mtk_camsv_try_fmt(file, fh, f);
	if (ret)
		return ret;

	priv->width = f->fmt.pix_mp.width;
	priv->height = f->fmt.pix_mp.height;
	priv->bytesperline = f->fmt.pix_mp.plane_fmt[0].bytesperline;

	/* Keep the media bus side in sync with the video node. */
	{
		struct v4l2_subdev_state *state;
		struct v4l2_subdev_format fmt = {
			.which = V4L2_SUBDEV_FORMAT_ACTIVE,
			.pad = CAMSV_PAD_SRC,
			.format = {
				.code = MEDIA_BUS_FMT_SGRBG10_1X10,
				.width = priv->width,
				.height = priv->height,
				.field = V4L2_FIELD_NONE,
			},
		};

		state = v4l2_subdev_lock_and_get_active_state(&priv->subdev);
		if (state) {
			v4l2_subdev_call(&priv->subdev, pad, set_fmt, state,
					 &fmt);
			v4l2_subdev_unlock_state(state);
		}
	}

	return 0;
}

static const struct v4l2_ioctl_ops mtk_camsv_ioctl_ops = {
	.vidioc_querycap = mtk_camsv_querycap,
	.vidioc_enum_fmt_vid_cap = mtk_camsv_enum_fmt,
	.vidioc_enum_framesizes = mtk_camsv_enum_framesizes,
	.vidioc_g_fmt_vid_cap_mplane = mtk_camsv_g_fmt,
	.vidioc_s_fmt_vid_cap_mplane = mtk_camsv_s_fmt,
	.vidioc_try_fmt_vid_cap_mplane = mtk_camsv_try_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static int mtk_camsv_vb2_open(struct file *file)
{
	struct video_device *vdev = video_devdata(file);
	struct mtk_camsv *priv = video_get_drvdata(vdev);
	int ret;

	if (require_iommu && !mtk_camsv_iommu_ready()) {
		dev_err_ratelimited(priv->dev,
			"mdp IOMMU driver not bound; load mtk_iommu_mt6895 first\n");
		return -ENODEV;
	}

	/*
	 * Keep CAM_MAIN (and the CAMSV registers) powered for as long as the
	 * video node is open.  buf_queue() writes CAMSV registers already at
	 * REQBUFS/QBUF time, before start_streaming() takes its own PM
	 * reference; touching the block while the domain is off wedges the
	 * interconnect.
	 */
	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	mtk_camsv_smi_init(priv);

	ret = v4l2_fh_open(file);
	if (ret) {
		pm_runtime_put_sync(priv->dev);
		return ret;
	}
	return 0;
}

static int mtk_camsv_vb2_release(struct file *file)
{
	struct video_device *vdev = video_devdata(file);
	struct mtk_camsv *priv = video_get_drvdata(vdev);
	int ret = vb2_fop_release(file);

	pm_runtime_put_sync(priv->dev);
	return ret;
}

static const struct v4l2_file_operations mtk_camsv_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_vb2_open,
	.release = mtk_camsv_vb2_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* ------------------------------------------------------- media graph */

static const struct v4l2_mbus_framefmt mtk_camsv_default_fmt = {
	.code = MEDIA_BUS_FMT_SGRBG10_1X10,
	.width = CAMSV_DEF_W,
	.height = CAMSV_DEF_H,
	.field = V4L2_FIELD_NONE,
	.colorspace = V4L2_COLORSPACE_RAW,
	.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT,
	.quantization = V4L2_QUANTIZATION_DEFAULT,
	.xfer_func = V4L2_XFER_FUNC_DEFAULT,
};

static int mtk_camsv_init_state(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state)
{
	struct v4l2_mbus_framefmt *fmt;
	int i;

	for (i = 0; i < CAMSV_NUM_PADS; i++) {
		fmt = v4l2_subdev_state_get_format(state, i, 0);
		*fmt = mtk_camsv_default_fmt;
	}

	return 0;
}

static int mtk_camsv_enum_mbus_code(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *state,
				    struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index || code->pad >= CAMSV_NUM_PADS)
		return -EINVAL;

	code->code = MEDIA_BUS_FMT_SGRBG10_1X10;
	return 0;
}

static int mtk_camsv_enum_frame_size(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index >= ARRAY_SIZE(mtk_camsv_sizes) ||
	    fse->pad >= CAMSV_NUM_PADS)
		return -EINVAL;
	if (fse->code != MEDIA_BUS_FMT_SGRBG10_1X10)
		return -EINVAL;

	fse->min_width = mtk_camsv_sizes[fse->index].width;
	fse->max_width = mtk_camsv_sizes[fse->index].width;
	fse->min_height = mtk_camsv_sizes[fse->index].height;
	fse->max_height = mtk_camsv_sizes[fse->index].height;
	return 0;
}

static int mtk_camsv_set_fmt(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct mtk_camsv *priv = v4l2_get_subdevdata(sd);
	struct v4l2_mbus_framefmt *format, *other;

	if (fmt->pad >= CAMSV_NUM_PADS)
		return -EINVAL;

	if (fmt->format.code != MEDIA_BUS_FMT_SGRBG10_1X10)
		fmt->format.code = MEDIA_BUS_FMT_SGRBG10_1X10;
	fmt->format.field = V4L2_FIELD_NONE;
	if (!fmt->format.width)
		fmt->format.width = CAMSV_DEF_W;
	if (!fmt->format.height)
		fmt->format.height = CAMSV_DEF_H;
	fmt->format.width = ALIGN(fmt->format.width, 2);
	fmt->format.height = ALIGN(fmt->format.height, 2);

	format = v4l2_subdev_state_get_format(state, fmt->pad, fmt->stream);
	if (!format)
		return -EINVAL;
	*format = fmt->format;

	/* CAMSV is a pass-through formatter: both pads carry one format. */
	other = v4l2_subdev_state_get_format(state,
					     fmt->pad == CAMSV_PAD_SINK ?
					     CAMSV_PAD_SRC : CAMSV_PAD_SINK, 0);
	if (other)
		*other = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		priv->width = fmt->format.width;
		priv->height = fmt->format.height;
		priv->bytesperline = camsv_bytesperline(priv->width);
	}

	return 0;
}

static int mtk_camsv_enable_streams(struct v4l2_subdev *sd,
				    struct v4l2_subdev_state *state,
				    u32 pad, u64 streams_mask)
{
	struct mtk_camsv *priv = v4l2_get_subdevdata(sd);
	struct media_pad *remote;
	struct v4l2_subdev *seninf;

	if (pad != CAMSV_PAD_SRC)
		return -EINVAL;

	remote = media_pad_remote_pad_first(&priv->subdev_pads[CAMSV_PAD_SINK]);
	if (!remote)
		return -ENOLINK;
	priv->seninf_pad = remote;
	seninf = media_entity_to_v4l2_subdev(remote->entity);

	return v4l2_subdev_enable_streams(seninf, remote->index, BIT(0));
}

static int mtk_camsv_disable_streams(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     u32 pad, u64 streams_mask)
{
	struct mtk_camsv *priv = v4l2_get_subdevdata(sd);
	struct v4l2_subdev *seninf;
	int ret;

	if (pad != CAMSV_PAD_SRC || !priv->seninf_pad)
		return -EINVAL;

	seninf = media_entity_to_v4l2_subdev(priv->seninf_pad->entity);
	ret = v4l2_subdev_disable_streams(seninf, priv->seninf_pad->index,
					  BIT(0));
	priv->seninf_pad = NULL;
	return ret;
}

static void mtk_camsv_free(struct kref *ref)
{
	struct mtk_camsv *priv = container_of(ref, struct mtk_camsv, ref);

	kfree(priv);
}

static void mtk_camsv_put(struct mtk_camsv *priv)
{
	kref_put(&priv->ref, mtk_camsv_free);
}

static void mtk_camsv_dev_put(void *data)
{
	mtk_camsv_put(data);
}

static void mtk_camsv_vdev_release(struct video_device *vdev)
{
	struct mtk_camsv *priv = video_get_drvdata(vdev);

	mtk_camsv_put(priv);
}

static void mtk_camsv_video_unregister(struct mtk_camsv *priv);

static int mtk_camsv_video_register(struct mtk_camsv *priv)
{
	struct video_device *vdev = &priv->vdev;
	int ret;

	if (priv->vdev_registered)
		return 0;

	priv->vdev_pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&vdev->entity, 1, &priv->vdev_pad);
	if (ret)
		return ret;

	vdev->v4l2_dev = priv->subdev.v4l2_dev;
	vdev->fops = &mtk_camsv_fops;
	vdev->ioctl_ops = &mtk_camsv_ioctl_ops;
	vdev->release = mtk_camsv_vdev_release;
	vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE_MPLANE |
			    V4L2_CAP_STREAMING | V4L2_CAP_IO_MC;
	vdev->lock = &priv->lock;
	vdev->queue = &priv->queue;
	vdev->vfl_dir = VFL_DIR_RX;
	vdev->entity.function = MEDIA_ENT_F_IO_V4L;
	strscpy(vdev->name, "mtk-camsv", sizeof(vdev->name));
	video_set_drvdata(vdev, priv);

	kref_get(&priv->ref);
	ret = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		vdev->release = video_device_release_empty;
		mtk_camsv_put(priv);
		media_entity_cleanup(&vdev->entity);
		return ret;
	}

	ret = media_create_pad_link(&priv->subdev.entity, CAMSV_PAD_SRC,
				    &vdev->entity, 0,
				    MEDIA_LNK_FL_IMMUTABLE |
				    MEDIA_LNK_FL_ENABLED);
	if (ret) {
		video_unregister_device(vdev);
		media_entity_cleanup(&vdev->entity);
		return ret;
	}

	priv->vdev_registered = true;
	dev_info(priv->dev, "video node %s registered\n",
		 video_device_node_name(vdev));
	return 0;
}

static void mtk_camsv_video_unregister(struct mtk_camsv *priv)
{
	if (!priv->vdev_registered)
		return;

	video_unregister_device(&priv->vdev);
	vb2_queue_release(&priv->queue);
	media_entity_cleanup(&priv->vdev.entity);
	priv->vdev_registered = false;
}

static const struct v4l2_subdev_pad_ops mtk_camsv_pad_ops = {
	.enum_mbus_code = mtk_camsv_enum_mbus_code,
	.enum_frame_size = mtk_camsv_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = mtk_camsv_set_fmt,
	.enable_streams = mtk_camsv_enable_streams,
	.disable_streams = mtk_camsv_disable_streams,
	.link_validate = v4l2_subdev_link_validate_default,
};

static const struct v4l2_subdev_ops mtk_camsv_subdev_ops = {
	.pad = &mtk_camsv_pad_ops,
};

static const struct media_entity_operations mtk_camsv_media_ops = {
	.get_fwnode_pad = v4l2_subdev_get_fwnode_pad_1_to_1,
	.link_validate = v4l2_subdev_link_validate,
};

static int mtk_camsv_subdev_registered(struct v4l2_subdev *sd)
{
	struct mtk_camsv *priv = v4l2_get_subdevdata(sd);

	return mtk_camsv_video_register(priv);
}

static void mtk_camsv_subdev_unregistered(struct v4l2_subdev *sd)
{
	struct mtk_camsv *priv = v4l2_get_subdevdata(sd);

	priv->seninf_pad = NULL;
	mtk_camsv_video_unregister(priv);
}

static const struct v4l2_subdev_internal_ops mtk_camsv_internal_ops = {
	.init_state = mtk_camsv_init_state,
	.registered = mtk_camsv_subdev_registered,
	.unregistered = mtk_camsv_subdev_unregistered,
};

static int mtk_camsv_subdev_init(struct mtk_camsv *priv)
{
	struct v4l2_subdev *sd = &priv->subdev;
	int ret;

	priv->subdev_pads[CAMSV_PAD_SINK].flags = MEDIA_PAD_FL_SINK;
	priv->subdev_pads[CAMSV_PAD_SRC].flags = MEDIA_PAD_FL_SOURCE;

	ret = media_entity_pads_init(&sd->entity, CAMSV_NUM_PADS,
				     priv->subdev_pads);
	if (ret)
		return ret;

	v4l2_subdev_init(sd, &mtk_camsv_subdev_ops);
	sd->internal_ops = &mtk_camsv_internal_ops;
	sd->dev = priv->dev;
	sd->fwnode = dev_fwnode(priv->dev);
	sd->entity.function = MEDIA_ENT_F_PROC_VIDEO_PIXEL_FORMATTER;
	sd->entity.ops = &mtk_camsv_media_ops;
	sd->flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	strscpy(sd->name, dev_name(priv->dev), sizeof(sd->name));
	v4l2_set_subdevdata(sd, priv);

	ret = v4l2_subdev_init_finalize(sd);
	if (ret)
		goto err_entity;

	ret = v4l2_async_register_subdev(sd);
	if (ret)
		goto err_cleanup;

	return 0;

err_cleanup:
	v4l2_subdev_cleanup(sd);
err_entity:
	media_entity_cleanup(&sd->entity);
	return ret;
}

static void mtk_camsv_subdev_release(void *data)
{
	struct mtk_camsv *priv = data;

	v4l2_async_unregister_subdev(&priv->subdev);
	v4l2_subdev_cleanup(&priv->subdev);
	media_entity_cleanup(&priv->subdev.entity);
}

/* ------------------------------------------------------------- debugfs */

static void mtk_camsv_dbg_add(struct mtk_camsv *priv, const char *fmt, ...)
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

/* Index into priv->dbg_win/dbg_win_len; MTK_CAMSV_DBG_NSPACE must stay in
 * sync with this table and with mtk_camsv_dbg_space().
 */
enum {
	CAMSV_DBG_BASE, CAMSV_DBG_DMA, CAMSV_DBG_SCQ,
	CAMSV_DBG_INNER_BASE, CAMSV_DBG_INNER_DMA, CAMSV_DBG_INNER_SCQ,
	CAMSV_DBG_LARB, CAMSV_DBG_SUBCOMM, CAMSV_DBG_IOMMU, CAMSV_DBG_DISPSMI,
	CAMSV_DBG_NSPACE,
};

static int mtk_camsv_dbg_space(char space)
{
	switch (space) {
	case 'b': return CAMSV_DBG_BASE;
	case 'd': return CAMSV_DBG_DMA;
	case 's': return CAMSV_DBG_SCQ;
	case 'i': return CAMSV_DBG_INNER_BASE;
	case 'j': return CAMSV_DBG_INNER_DMA;
	case 'k': return CAMSV_DBG_INNER_SCQ;
	case 'l': return CAMSV_DBG_LARB;
	case 'm': return CAMSV_DBG_SUBCOMM;
	case 'p': return CAMSV_DBG_IOMMU;
	case 'n': return CAMSV_DBG_DISPSMI;
	}
	return -EINVAL;
}

/* Resolve one debug window.  Returns NULL when the space is unknown, the
 * window is unmapped, or the access would leave it; *words then holds how
 * many 32-bit words remain from off to the end of the window.
 */
static void __iomem *mtk_camsv_dbg_map(struct mtk_camsv *priv, char space,
				       u32 off, u32 *words)
{
	void __iomem *base;
	int idx = mtk_camsv_dbg_space(space);
	u32 len;

	if (words)
		*words = 0;
	if (idx < 0)
		return NULL;
	base = priv->dbg_win[idx];
	len = priv->dbg_win_len[idx];
	if (!base || !len || off > len - 4)
		return NULL;
	if (words)
		*words = (len - off) / 4;
	return base + off;
}

static ssize_t mtk_camsv_reg_write(struct file *file, const char __user *ubuf,
				   size_t len, loff_t *ppos)
{
	struct mtk_camsv *priv = file->private_data;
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

	addr = mtk_camsv_dbg_map(priv, space, off, &words);
	if (!addr) {
		ret = -EINVAL;
		goto out;
	}

	switch (cmd) {
	case 'r':
		mtk_camsv_dbg_add(priv, "%c%05x = 0x%08x\n", space, off,
				  readl(addr));
		break;
	case 'w':
		if (!p || kstrtou32(skip_spaces(p), 0, &val)) {
			ret = -EINVAL;
			break;
		}
		writel(val, addr);
		mtk_camsv_dbg_add(priv, "%c%05x <- 0x%08x (rb 0x%08x)\n",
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
		mtk_camsv_dbg_add(priv, "%c%05x <- 0x%08x (mask 0x%08x rb 0x%08x)\n",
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
			mtk_camsv_dbg_add(priv, "%c%05x = 0x%08x\n",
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

static ssize_t mtk_camsv_reg_read(struct file *file, char __user *ubuf,
				  size_t len, loff_t *ppos)
{
	struct mtk_camsv *priv = file->private_data;

	return simple_read_from_buffer(ubuf, len, ppos, priv->dbg_buf,
				       priv->dbg_len);
}

static int mtk_camsv_reg_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_camsv_reg_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_reg_open,
	.read = mtk_camsv_reg_read,
	.write = mtk_camsv_reg_write,
};

static ssize_t mtk_camsv_hold_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *ppos)
{
	struct mtk_camsv *priv = file->private_data;
	char buf[8];
	int val, ret = 0;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (kstrtoint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (val && !priv->held) {
		ret = pm_runtime_get_sync(priv->dev);
		if (ret < 0)
			pm_runtime_put_noidle(priv->dev);
		else
			priv->held = true;
	} else if (!val && priv->held) {
		priv->held = false;
		pm_runtime_put_sync(priv->dev);
	}
	mutex_unlock(&priv->lock);

	return ret < 0 ? ret : len;
}

static int mtk_camsv_hold_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_camsv_hold_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_hold_open,
	.write = mtk_camsv_hold_write,
};

/*
 * Bring-up helper: run the CAMSV programming sequence up to step N using a
 * driver owned coherent buffer.  Lets us bisect a bus hang step by step
 * without involving v4l2/vb2.  The runtime PM reference is deliberately not
 * dropped so the clocks stay on between steps.
 */
static ssize_t mtk_camsv_step_write(struct file *file, const char __user *ubuf,
				    size_t len, loff_t *ppos)
{
	struct mtk_camsv *priv = file->private_data;
	char buf[8];
	int n, ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';
	if (kstrtoint(buf, 0, &n) || n < 1 || n > 7)
		return -EINVAL;

	mutex_lock(&priv->lock);
	if (!priv->test_buf) {
		priv->test_buf = dma_alloc_coherent(priv->dev, CAMSV_FRAME_SIZE,
						    &priv->test_dma, GFP_KERNEL);
		if (!priv->test_buf) {
			mutex_unlock(&priv->lock);
			return -ENOMEM;
		}
		dev_info(priv->dev, "step test buffer: 0x%pad size %u\n",
			 &priv->test_dma, CAMSV_FRAME_SIZE);
		/* poison so any WDMA write shows up in the dump */
		memset(priv->test_buf, 0xa5, CAMSV_FRAME_SIZE);
	}

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		mutex_unlock(&priv->lock);
		return ret;
	}

	dev_info(priv->dev, "step test %d: start\n", n);
	ret = mtk_camsv_hw_program(priv, priv->test_dma, n);
	if (ret)
		dev_err(priv->dev, "step test %d failed: %d\n", n, ret);
	dev_info(priv->dev, "step test %d: done\n", n);
	mutex_unlock(&priv->lock);
	return len;
}

static int mtk_camsv_step_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

static const struct file_operations mtk_camsv_step_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_step_open,
	.write = mtk_camsv_step_write,
};

static int mtk_camsv_regs_show(struct seq_file *s, void *unused)
{
	struct mtk_camsv *priv = s->private;
	int ret;

	ret = pm_runtime_get_sync(priv->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(priv->dev);
		return ret;
	}

	seq_printf(s, "dma_en     0x%08x sen_mode 0x%08x vf_con 0x%08x\n",
		   readl_relaxed(priv->base + CAMSVCENTRAL_DMA_EN_IMG),
		   readl_relaxed(priv->base + CAMSVCENTRAL_SEN_MODE),
		   readl_relaxed(priv->base + CAMSVCENTRAL_VF_CON));
	seq_printf(s, "path_cfg   0x%08x module_db 0x%08x frmsize 0x%08x\n",
		   readl_relaxed(priv->base + CAMSVCENTRAL_PATH_CFG),
		   readl_relaxed(priv->base + CAMSVCENTRAL_MODULE_DB),
		   readl_relaxed(priv->base + CAMSVCENTRAL_FRMSIZE_ST));
	seq_printf(s, "tags       first 0x%08x last 0x%08x group0 0x%08x\n",
		   readl_relaxed(priv->base + CAMSVCENTRAL_FIRST_TAG),
		   readl_relaxed(priv->base + CAMSVCENTRAL_LAST_TAG),
		   readl_relaxed(priv->base + CAMSVCENTRAL_GROUP_TAG0));
	seq_printf(s, "tag0 out   pxl 0x%08x lin 0x%08x vfst 0x%08x fmt 0x%08x cfg 0x%08x\n",
		   readl_relaxed(priv->base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		   readl_relaxed(priv->base + CAMSVCENTRAL_GRAB_LIN_TAG1),
		   readl_relaxed(priv->base + CAMSVCENTRAL_VF_ST_TAG1),
		   readl_relaxed(priv->base + CAMSVCENTRAL_FORMAT_TAG1),
		   readl_relaxed(priv->base + CAMSVCENTRAL_CONFIG_TAG1));
	seq_printf(s, "tag0 in    pxl 0x%08x lin 0x%08x vfst 0x%08x fmt 0x%08x cfg 0x%08x\n",
		   readl_relaxed(priv->inner_base + CAMSVCENTRAL_GRAB_PXL_TAG1),
		   readl_relaxed(priv->inner_base + CAMSVCENTRAL_GRAB_LIN_TAG1),
		   readl_relaxed(priv->inner_base + CAMSVCENTRAL_VF_ST_TAG1),
		   readl_relaxed(priv->inner_base + CAMSVCENTRAL_FORMAT_TAG1),
		   readl_relaxed(priv->inner_base + CAMSVCENTRAL_CONFIG_TAG1));
	seq_printf(s, "wdma       basic 0x%08x addr 0x%08x/0x%08x\n",
		   readl_relaxed(priv->dma + CAMSVDMATOP_WDMA_BASIC_IMG1),
		   readl_relaxed(priv->dma + CAMSVDMATOP_WDMA_BASE_ADDR_IMG1),
		   readl_relaxed(priv->dma + CAMSVDMATOP_WDMA_BASE_ADDR_MSB_IMG1));
	seq_printf(s, "con        %08x %08x %08x %08x\n",
		   readl_relaxed(priv->dma + CAMSVDMATOP_CON1_IMG),
		   readl_relaxed(priv->dma + CAMSVDMATOP_CON2_IMG),
		   readl_relaxed(priv->dma + CAMSVDMATOP_CON3_IMG),
		   readl_relaxed(priv->dma + CAMSVDMATOP_CON4_IMG));
	seq_printf(s, "status     done 0x%08x err 0x%08x sof 0x%08x\n",
		   readl_relaxed(priv->base + CAMSVCENTRAL_DONE_STATUS),
		   readl_relaxed(priv->base + CAMSVCENTRAL_ERR_STATUS),
		   readl_relaxed(priv->base + CAMSVCENTRAL_SOF_STATUS));

	pm_runtime_put_sync(priv->dev);
	return 0;
}

static int mtk_camsv_regs_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv_regs_show, inode->i_private);
}

static const struct file_operations mtk_camsv_regs_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_regs_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mtk_camsv_state_show(struct seq_file *s, void *unused)
{
	struct mtk_camsv *priv = s->private;
	int i, ret;

	seq_printf(s, "runtime_status: %d\n", priv->dev->power.runtime_status);
	seq_printf(s, "streaming: %d frames: %llu\n", priv->streaming,
		   priv->frames);
	seq_printf(s, "last done 0x%08x err 0x%08x sof 0x%08x\n",
		   priv->last_done, priv->last_err, priv->last_sof);

	ret = pm_runtime_get_sync(priv->dev);
	if (ret >= 0) {
		seq_printf(s, "sen_mode 0x%08x vf_con 0x%08x dma_en 0x%08x\n",
			   readl(priv->base + CAMSVCENTRAL_SEN_MODE),
			   readl(priv->base + CAMSVCENTRAL_VF_CON),
			   readl(priv->base + CAMSVCENTRAL_DMA_EN_IMG));
		seq_printf(s, "frmsize_st 0x%08x vf_st_tag1 0x%08x\n",
			   readl(priv->base + CAMSVCENTRAL_FRMSIZE_ST),
			   readl(priv->base + CAMSVCENTRAL_VF_ST_TAG1 +
				 CAMSVCENTRAL_TAG_SHIFT * CAMSV_TAG));
		pm_runtime_put_sync(priv->dev);
	} else {
		pm_runtime_put_noidle(priv->dev);
	}
	for (i = 0; i < CAMSV_NUM_CLKS; i++)
		seq_printf(s, "clk %-12s rate %lu\n", priv->clks[i].id,
			   clk_get_rate(priv->clks[i].clk));
	for (i = 0; i < CAMSV_NUM_IRQS; i++)
		seq_printf(s, "irq %-5s %d\n", mtk_camsv_irq_names[i],
			   priv->irqs[i]);
	return 0;
}

static int mtk_camsv_state_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv_state_show, inode->i_private);
}

static const struct file_operations mtk_camsv_state_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_state_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int mtk_camsv_af_show(struct seq_file *s, void *unused)
{
	struct mtk_camsv *priv = s->private;

	seq_printf(s, "enabled %d running %d state %d\n",
		   autofocus, READ_ONCE(priv->af_running), priv->af_state);
	seq_printf(s, "pos %d best %d seq %u metric %u best_metric %u\n",
		   priv->af_pos, priv->af_best_pos,
		   READ_ONCE(priv->af_seq), READ_ONCE(priv->af_metric),
		   priv->af_best_metric);
	seq_printf(s, "focus %s\n",
		   priv->af_focus ? "available" : "none");
	return 0;
}

static int mtk_camsv_af_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv_af_show, inode->i_private);
}

static const struct file_operations mtk_camsv_af_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_af_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/*
 * Hexdump of the debugfs step test buffer, so the CAMSV WDMA can be checked
 * without going through v4l2 at all.
 */
static int mtk_camsv_dump_show(struct seq_file *s, void *unused)
{
	struct mtk_camsv *priv = s->private;
	u32 *p = priv->test_buf;
	unsigned int dirty = 0, first = ~0U;
	int i;

	if (!p) {
		seq_puts(s, "no test buffer: write a number to 'step' first\n");
		return 0;
	}
	seq_printf(s, "test_buf 0x%pad size %u\n", &priv->test_dma,
		   (u32)CAMSV_FRAME_SIZE);
	for (i = 0; i < CAMSV_FRAME_SIZE; i++) {
		if (((u8 *)p)[i] != 0xa5) {
			if (!dirty)
				first = i;
			dirty++;
		}
	}
	seq_printf(s, "poison: %u/%u bytes written, first=0x%x\n",
		   dirty, (u32)CAMSV_FRAME_SIZE, first);
	{
		struct iommu_domain *dom = iommu_get_domain_for_dev(priv->dev);
		phys_addr_t pa = dom ? iommu_iova_to_phys(dom, priv->test_dma) : 0;

		seq_printf(s, "iova_map: dom=%px pa=0x%llx cpu_phys=0x%llx\n",
			   dom, (u64)pa,
			   (u64)virt_to_phys(priv->test_buf));
	}
	for (i = 0; i < 32; i++) {
		if ((i % 4) == 0)
			seq_printf(s, "%04x:", i * 4);
		seq_printf(s, " %08x", p[i]);
		if ((i % 4) == 3)
			seq_puts(s, "\n");
	}
	return 0;
}

static int mtk_camsv_dump_open(struct inode *inode, struct file *file)
{
	return single_open(file, mtk_camsv_dump_show, inode->i_private);
}

static const struct file_operations mtk_camsv_dump_fops = {
	.owner = THIS_MODULE,
	.open = mtk_camsv_dump_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/* --------------------------------------------------------------- probe */

/*
 * Per-instance SMI bases.  CAMSV_A is fed through larb14/sub-comm0, CAMSV_C
 * through larb29/sub-comm2; sharing one global made the second instance
 * program the first one's sub-common (silently wedging that path).  The DT
 * carries the right values; fall back to the CAMSV_A pair with a warning so
 * an older DTB still boots.
 */
static void mtk_camsv_parse_smi(struct mtk_camsv *priv)
{
	struct device *dev = priv->dev;

	if (device_property_read_u32(dev, "mediatek,larb-phys",
				     &priv->larb_phys)) {
		priv->larb_phys = CAMSV_LARB_PHYS_FALLBACK;
		dev_warn(dev, "no mediatek,larb-phys in DT, assuming larb14 (0x%x)\n",
			 priv->larb_phys);
	}
	if (device_property_read_u32(dev, "mediatek,subcomm-phys",
				     &priv->subcomm_phys)) {
		priv->subcomm_phys = CAMSV_SUBCOMM_PHYS_FALLBACK;
		dev_warn(dev, "no mediatek,subcomm-phys in DT, assuming sub-comm0 (0x%x)\n",
			 priv->subcomm_phys);
	}
}

static int mtk_camsv_probe(struct platform_device *pdev)
{
	struct mtk_camsv *priv;
	struct vb2_queue *q;
	int i, ret;

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	kref_init(&priv->ref);
	ret = devm_add_action_or_reset(&pdev->dev, mtk_camsv_dev_put, priv);
	if (ret)
		return ret;
	priv->dev = &pdev->dev;
	mutex_init(&priv->lock);
	INIT_LIST_HEAD(&priv->bufs);
	spin_lock_init(&priv->slock);
	priv->width = CAMSV_DEF_W;
	priv->height = CAMSV_DEF_H;
	priv->bytesperline = camsv_bytesperline(CAMSV_DEF_W);

	mtk_camsv_parse_smi(priv);

	priv->base = devm_platform_ioremap_resource_byname(pdev, "base");
	if (IS_ERR(priv->base))
		return PTR_ERR(priv->base);
	priv->dma = devm_platform_ioremap_resource_byname(pdev, "dma");
	if (IS_ERR(priv->dma))
		return PTR_ERR(priv->dma);
	priv->scq = devm_platform_ioremap_resource_byname(pdev, "scq");
	if (IS_ERR(priv->scq))
		return PTR_ERR(priv->scq);
	priv->inner_base = devm_platform_ioremap_resource_byname(pdev,
								"inner-base");
	if (IS_ERR(priv->inner_base))
		return PTR_ERR(priv->inner_base);
	priv->inner_dma = devm_platform_ioremap_resource_byname(pdev,
							       "inner-dma");
	if (IS_ERR(priv->inner_dma))
		return PTR_ERR(priv->inner_dma);
	priv->inner_scq = devm_platform_ioremap_resource_byname(pdev,
							       "inner-scq");
	if (IS_ERR(priv->inner_scq))
		return PTR_ERR(priv->inner_scq);

	/*
	 * Bring-up only: peek at the larb and the SMI sub-common.  These
	 * windows belong to the SMI/syscon devices, so resolve them through
	 * DT instead of blindly ioremapping a hardcoded address (the old
	 * disp IOMMU / disp SMI / CAMSYS literals were global and wrong for
	 * the second CAMSV).
	 */
	priv->larb = mtk_camsv_map_phys(&pdev->dev, priv->larb_phys, 0x1000,
					"larb");
	priv->subcomm = mtk_camsv_map_phys(&pdev->dev, priv->subcomm_phys,
					   0x1000, "SMI sub-common");
	priv->iommu = mtk_camsv_map_phys(&pdev->dev, CAMSV_DISP_IOMMU_PHYS,
					 0x1000, "disp IOMMU");
	/*
	 * The old 64 KiB disp-SMI window spans many DT nodes, so it is not
	 * mapped any more; the per-block windows above are enough for the
	 * debug register dump.
	 */
	priv->dispsmi = NULL;

	/* Fill the debug window table used by the 'reg' file (audit D-01). */
	priv->dbg_win[CAMSV_DBG_BASE] = priv->base;
	priv->dbg_win_len[CAMSV_DBG_BASE] = mtk_camsv_res_len(pdev, "base");
	priv->dbg_win[CAMSV_DBG_DMA] = priv->dma;
	priv->dbg_win_len[CAMSV_DBG_DMA] = mtk_camsv_res_len(pdev, "dma");
	priv->dbg_win[CAMSV_DBG_SCQ] = priv->scq;
	priv->dbg_win_len[CAMSV_DBG_SCQ] = mtk_camsv_res_len(pdev, "scq");
	priv->dbg_win[CAMSV_DBG_INNER_BASE] = priv->inner_base;
	priv->dbg_win_len[CAMSV_DBG_INNER_BASE] = mtk_camsv_res_len(pdev, "inner-base");
	priv->dbg_win[CAMSV_DBG_INNER_DMA] = priv->inner_dma;
	priv->dbg_win_len[CAMSV_DBG_INNER_DMA] = mtk_camsv_res_len(pdev, "inner-dma");
	priv->dbg_win[CAMSV_DBG_INNER_SCQ] = priv->inner_scq;
	priv->dbg_win_len[CAMSV_DBG_INNER_SCQ] = mtk_camsv_res_len(pdev, "inner-scq");
	priv->dbg_win[CAMSV_DBG_LARB] = priv->larb;
	priv->dbg_win_len[CAMSV_DBG_LARB] = priv->larb ? 0x1000 : 0;
	priv->dbg_win[CAMSV_DBG_SUBCOMM] = priv->subcomm;
	priv->dbg_win_len[CAMSV_DBG_SUBCOMM] = priv->subcomm ? 0x1000 : 0;
	priv->dbg_win[CAMSV_DBG_IOMMU] = priv->iommu;
	priv->dbg_win_len[CAMSV_DBG_IOMMU] = priv->iommu ? 0x1000 : 0;
	priv->dbg_win[CAMSV_DBG_DISPSMI] = priv->dispsmi;

	if (device_property_read_u32(&pdev->dev, "mediatek,camsv-id",
				     &priv->camsv_id))
		priv->camsv_id = 0;
	dev_info(&pdev->dev, "camsv-id %u, larb 0x%x, sub-comm 0x%x\n",
		 priv->camsv_id, priv->larb_phys, priv->subcomm_phys);

	priv->camsys = mtk_camsv_map_phys(&pdev->dev, CAMSYS_TOP_PHYS, 0x1000,
					  "CAMSYS top");
	if (!priv->camsys)
		dev_warn(&pdev->dev,
			 "cannot map CAMSYS top, skipping top reset\n");

	for (i = 0; i < CAMSV_NUM_CLKS; i++)
		priv->clks[i].id = mtk_camsv_clk_names[i];
	ret = devm_clk_bulk_get(&pdev->dev, CAMSV_NUM_CLKS, priv->clks);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "failed to get clocks\n");

	for (i = 0; i < CAMSV_NUM_IRQS; i++) {
		priv->irqs[i] = platform_get_irq_byname(pdev,
						       mtk_camsv_irq_names[i]);
		if (priv->irqs[i] < 0)
			return priv->irqs[i];
		ret = devm_request_threaded_irq(&pdev->dev, priv->irqs[i], NULL,
						mtk_camsv_irq_handlers[i],
						IRQF_ONESHOT,
						mtk_camsv_irq_names[i], priv);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "failed to request %s irq\n",
					     mtk_camsv_irq_names[i]);
	}

	/* Keep every CAMSV IRQ masked until start_streaming() arms it. */
	for (i = 0; i < CAMSV_NUM_IRQS; i++)
		disable_irq(priv->irqs[i]);
	priv->irqs_enabled = false;

	platform_set_drvdata(pdev, priv);
	pm_runtime_enable(&pdev->dev);
	ret = devm_add_action_or_reset(&pdev->dev, mtk_camsv_pm_disable,
				       &pdev->dev);
	if (ret)
		return ret;

	INIT_DELAYED_WORK(&priv->af_work, camsv_af_work);

	q = &priv->queue;
	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	q->io_modes = VB2_MMAP | VB2_DMABUF;
	q->drv_priv = priv;
	q->dev = &pdev->dev;
	q->ops = &mtk_camsv_vb2_ops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->buf_struct_size = sizeof(struct mtk_camsv_buf);
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &priv->lock;
	q->min_queued_buffers = 1;
	ret = vb2_queue_init(q);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "vb2_queue_init\n");

	ret = mtk_camsv_subdev_init(priv);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "subdev init\n");
	ret = devm_add_action_or_reset(&pdev->dev, mtk_camsv_subdev_release,
				       priv);
	if (ret)
		return ret;

	/* Two CAMSV instances (1a101000 / 1a102000) share this driver.  A fixed
	 * "mtk-camsv" directory makes the second probe's dir and every file in
	 * it fail with -EEXIST ("debugfs 'mtk-camsv' already exists"), leaving
	 * that instance invisible.  Name the directory after the device.
	 */
	priv->debugfs = debugfs_create_dir(dev_name(&pdev->dev), NULL);
	debugfs_create_file("regs", 0444, priv->debugfs, priv,
			    &mtk_camsv_regs_fops);
	debugfs_create_file("state", 0444, priv->debugfs, priv,
			    &mtk_camsv_state_fops);
	debugfs_create_file("af", 0444, priv->debugfs, priv,
			    &mtk_camsv_af_fops);
	priv->dbg_len = 0;
	debugfs_create_file("reg", 0600, priv->debugfs, priv,
			    &mtk_camsv_reg_fops);
	debugfs_create_file("hold", 0200, priv->debugfs, priv,
			    &mtk_camsv_hold_fops);
	debugfs_create_file("step", 0200, priv->debugfs, priv,
			    &mtk_camsv_step_fops);
	debugfs_create_file("dump", 0444, priv->debugfs, priv,
			    &mtk_camsv_dump_fops);

	dev_info(&pdev->dev, "probed: subdev ready, irqs %d/%d/%d/%d\n",
		 priv->irqs[0], priv->irqs[1], priv->irqs[2], priv->irqs[3]);
	return 0;
}

static void mtk_camsv_remove(struct platform_device *pdev)
{
	struct mtk_camsv *priv = platform_get_drvdata(pdev);

	camsv_af_stop(priv);
	debugfs_remove_recursive(priv->debugfs);
	mtk_camsv_irqs_disable(priv);
	if (priv->held) {
		priv->held = false;
		pm_runtime_put_sync(priv->dev);
	}
	mtk_camsv_park_put(priv);
}

static const struct of_device_id mtk_camsv_of_match[] = {
	{ .compatible = "mediatek,mt6897-camsv" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk_camsv_of_match);

static struct platform_driver mtk_camsv_driver = {
	.probe = mtk_camsv_probe,
	.remove = mtk_camsv_remove,
	.driver = {
		.name = "mtk-camsv",
		.of_match_table = mtk_camsv_of_match,
		.pm = &mtk_camsv_pm_ops,
	},
};
module_platform_driver(mtk_camsv_driver);

MODULE_DESCRIPTION("MediaTek MT6897 CAMSV minimal bring-up driver");
MODULE_LICENSE("GPL");