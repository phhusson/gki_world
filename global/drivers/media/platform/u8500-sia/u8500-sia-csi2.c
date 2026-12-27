// SPDX-License-Identifier: GPL-2.0-only
/*
 * ST-Ericsson NovaThor U8500 (DB8500) SIA MIPI CSI-2 / IPP / DMA_OUT
 * blobless V4L2 camera capture driver.
 *
 * Drives the DB8500 SIA Image Pre-Processor (IPP) primary (CSI0) and
 * secondary (CSI1) CSI-2 receivers, Sensor Direct (SD) pipe, STBus plug,
 * and DMA_OUT channel 11/15 directly from ARM without loading MMDSP
 * firmware or nmf-cm.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_graph.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <media/media-device.h>
#include <media/v4l2-async.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-subdev.h>
#include <media/videobuf2-dma-contig.h>

/*
 * DB8500 SIA 16-bit peripheral MMIO view starts at physical 0xa0254000
 * (corresponding to MMDSP data address 0xa000, stride 2 bytes per reg).
 */
#define SIA_REG_TOP_CTRL		0xa000
#define SIA_REG_CLK_EN			0xa008
#define SIA_REG_GRAB_EN			0xa040

/* DMA_OUT engine (channel 11 = bit 11 = 0x0800 for CAM/SD raster pipe) */
#define SIA_DMA_CH11			BIT(11)
#define SIA_DMA_CH15			BIT(15)
#define SIA_REG_DMA_EN			0xa200
#define SIA_REG_DMA_STAT		0xa201
#define SIA_REG_DMA_EOT_STAT		0xa210
#define SIA_REG_DMA_EOT_CLR		0xa211
#define SIA_REG_DMA_EOT_MASK		0xa212
#define SIA_REG_DMA_ABORT_ACK		0xa218
#define SIA_REG_DMA_ADDR_LO		0xa220
#define SIA_REG_DMA_ADDR_HI		0xa221
#define SIA_REG_DMA_WRAP_LO		0xa22c
#define SIA_REG_DMA_WRAP_HI		0xa22d
#define SIA_REG_DMA_BSTREAM_ADDR_LO	0xa234
#define SIA_REG_DMA_BSTREAM_ADDR_HI	0xa235
#define SIA_REG_DMA_LINE_BYTES		0xa236
#define SIA_REG_DMA_STRIDE_BYTES	0xa237
#define SIA_REG_DMA_HEIGHT		0xa238
#define SIA_REG_DMA_BSTREAM_SZ_LO	0xa239
#define SIA_REG_DMA_BSTREAM_SZ_HI	0xa23a
#define SIA_REG_DMA_BSTREAM_CTRL	0xa23b
#define SIA_REG_DMA_FMT_CTRL		0xa23c

/* STBus Plug */
#define SIA_REG_STBUS_PLUG_EN		0xa360
#define SIA_REG_STBUS_PLUG_DIS		0xa361

/* IPP (Image Pre-Processor) & MIPI CSI-2 receiver */
#define SIA_REG_IPP_CTRL		0xa400
#define SIA_REG_IPP_IF_CFG		0xa401
#define SIA_REG_IPP_CSI_MISC		0xa402
#define SIA_REG_IPP_CSI_RST		0xa403
#define SIA_REG_IPP_DPHY_COMP_CTRL	0xa404
#define SIA_REG_IPP_DPHY_COMP_STAT	0xa405
#define SIA_REG_IPP_DPHY_ANA_CFG	0xa406
#define SIA_REG_IPP_CSI0_UI_X4		0xa407
#define SIA_REG_IPP_CSI0_DPHY_DL1	0xa408
#define SIA_REG_IPP_CSI0_DPHY_DL2	0xa409
#define SIA_REG_IPP_CSI0_DPHY_DL3	0xa40a
#define SIA_REG_IPP_CSI1_UI_X4		0xa411
#define SIA_REG_IPP_CSI1_DPHY_CFG	0xa412
#define SIA_REG_IPP_ERR_STAT0		0xa42e
#define SIA_REG_IPP_CSI_ERR_CLR		0xa433
#define SIA_REG_IPP_ERR_STAT1		0xa434
#define SIA_REG_IPP_SD_ERR_CLR		0xa439
#define SIA_REG_IPP_SD_EOF_EN		0xa43a
#define SIA_REG_IPP_SD_ABORT		0xa468
#define SIA_REG_IPP_SD_START		0xa469
#define SIA_REG_IPP_SD_IF_EN		0xa46a
#define SIA_REG_IPP_CSI0_IF_EN		0xa46b
#define SIA_REG_IPP_SD_CFG0		0xa46c
#define SIA_REG_IPP_SD_CFG1		0xa46d
#define SIA_REG_IPP_SD_BSTREAM		0xa46e
#define SIA_REG_IPP_SD_PIPE_MODE	0xa46f
#define SIA_REG_IPP_SD_WIN_EN		0xa470
#define SIA_REG_IPP_SD_CROP_X		0xa471
#define SIA_REG_IPP_SD_CROP_Y		0xa472
#define SIA_REG_IPP_SD_WIDTH		0xa473
#define SIA_REG_IPP_SD_HEIGHT		0xa474
#define SIA_REG_IPP_SD_ERR_MASK		0xa47a
#define SIA_REG_IPP_SD_EOF_CLR		0xa47c
#define SIA_REG_IPP_SD_STAT_CLR		0xa47f
#define SIA_REG_IPP_CSI0_DPHY_DL4	0xa4c0
#define SIA_REG_IPP_CSI_DT01		0xa4d1
#define SIA_REG_IPP_CSI_DT2		0xa4d2
#define SIA_REG_IPP_CSI_PIXW		0xa4d6

#define SIA_NUM_PORTS			2
#define SIA_POLL_INTERVAL_NS		(1000 * 1000) /* 1 ms */

struct u8500_sia_fmt {
	u32 fourcc;
	u32 mbus_code;
	u8 csi_dt;
	u8 csi_pixw;
	u8 bpp_num;	/* bytes per pixel numerator */
	u8 bpp_den;	/* bytes per pixel denominator */
	u16 sd_pipe_mode;
	u16 dma_fmt_ctrl;
	bool bstream_mode;
	bool unpack_8plus2;
};

static const struct u8500_sia_fmt u8500_sia_formats[] = {
	{
		.fourcc = V4L2_PIX_FMT_UYVY,
		.mbus_code = MEDIA_BUS_FMT_UYVY8_2X8,
		.csi_dt = 0x1e,
		.csi_pixw = 8,
		.bpp_num = 2,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	/* Aptina MT9V115 (CSI1) 8+2 RAW10 over DT 0x1E -> unpacked LE 16-bit */
	{
		.fourcc = V4L2_PIX_FMT_SGRBG10,
		.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.csi_dt = 0x1e,
		.csi_pixw = 8,
		.bpp_num = 2,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = true,
	},
	/* Native MIPI CSI-2 RAW10 (DT 0x2B) unpacked to LE 16-bit by SIA IPP */
	{
		.fourcc = V4L2_PIX_FMT_SBGGR10,
		.mbus_code = MEDIA_BUS_FMT_SBGGR10_1X10,
		.csi_dt = 0x2b,
		.csi_pixw = 10,
		.bpp_num = 2,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	/* Native MIPI CSI-2 packed RAW10 (DT 0x2B, 5 bytes per 4 pixels) */
	{
		.fourcc = V4L2_PIX_FMT_SBGGR10P,
		.mbus_code = MEDIA_BUS_FMT_SBGGR10_1X10,
		.csi_dt = 0x2b,
		.csi_pixw = 10,
		.bpp_num = 5,
		.bpp_den = 4,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SGRBG10P,
		.mbus_code = MEDIA_BUS_FMT_SGRBG10_1X10,
		.csi_dt = 0x2b,
		.csi_pixw = 10,
		.bpp_num = 5,
		.bpp_den = 4,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SRGGB10P,
		.mbus_code = MEDIA_BUS_FMT_SRGGB10_1X10,
		.csi_dt = 0x2b,
		.csi_pixw = 10,
		.bpp_num = 5,
		.bpp_den = 4,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SGBRG10P,
		.mbus_code = MEDIA_BUS_FMT_SGBRG10_1X10,
		.csi_dt = 0x2b,
		.csi_pixw = 10,
		.bpp_num = 5,
		.bpp_den = 4,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	/* Native 8-bit raw Bayer (CSI-2 DT 0x2A) */
	{
		.fourcc = V4L2_PIX_FMT_SGRBG8,
		.mbus_code = MEDIA_BUS_FMT_SGRBG8_1X8,
		.csi_dt = 0x2a,
		.csi_pixw = 8,
		.bpp_num = 1,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SRGGB8,
		.mbus_code = MEDIA_BUS_FMT_SRGGB8_1X8,
		.csi_dt = 0x2a,
		.csi_pixw = 8,
		.bpp_num = 1,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SGBRG8,
		.mbus_code = MEDIA_BUS_FMT_SGBRG8_1X8,
		.csi_dt = 0x2a,
		.csi_pixw = 8,
		.bpp_num = 1,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_SBGGR8,
		.mbus_code = MEDIA_BUS_FMT_SBGGR8_1X8,
		.csi_dt = 0x2a,
		.csi_pixw = 8,
		.bpp_num = 1,
		.bpp_den = 1,
		.sd_pipe_mode = 4,
		.dma_fmt_ctrl = 1,
		.bstream_mode = false,
		.unpack_8plus2 = false,
	},
};

struct u8500_sia;

struct u8500_sia_buffer {
	struct vb2_v4l2_buffer vb;
	struct list_head list;
	dma_addr_t paddr;
};

struct u8500_sia_port {
	struct u8500_sia *sia;
	u8 csi_port;	/* 0 = CSI0 (primary), 1 = CSI1 (secondary) */
	u8 lanes;
	bool present;
	bool registered;
	bool used_pre_streamon;

	struct video_device vdev;
	struct media_pad pad;
	struct vb2_queue queue;
	struct v4l2_async_notifier notifier;
	struct v4l2_subdev *sensor;
	struct media_pad *sensor_pad;

	struct mutex lock;
	struct list_head buf_list;
	struct list_head done_list;
	struct work_struct done_work;
	struct u8500_sia_buffer *active_buf;
	void *drop_vaddr;
	dma_addr_t drop_paddr;
	size_t drop_size;
	bool drop_active;

	struct v4l2_pix_format pix;
	const struct u8500_sia_fmt *fmt;
	u32 link_mbps;
	u32 sequence;
	bool streaming;
};

struct u8500_sia {
	struct device *dev;
	void __iomem *base;
	void __iomem *itremap;
	struct clk *bml_clk;
	struct clk *ipi2c_clk;
	struct regulator *sia_mmdsp_reg;
	struct regulator *sia_pipe_reg;
	struct regulator *esram12_reg;
	struct regulator *esram34_reg;

	struct media_device mdev;
	struct v4l2_device v4l2_dev;

	struct mutex hw_lock;
	spinlock_t irqlock;
	struct hrtimer poll_timer;
	struct u8500_sia_port *active_port;
	bool hw_powered;
	bool pipe_powered;

	struct u8500_sia_port ports[SIA_NUM_PORTS];
};

static inline u16 sia_read(struct u8500_sia *sia, u16 dsp_reg)
{
	return readw(sia->base + ((u32)(dsp_reg - 0xa000u) << 1));
}

static inline void sia_write(struct u8500_sia *sia, u16 dsp_reg, u16 val)
{
	writew(val, sia->base + ((u32)(dsp_reg - 0xa000u) << 1));
}

static bool u8500_sia_fmt_allowed(const struct u8500_sia_port *port,
				  const struct u8500_sia_fmt *fmt)
{
	/* CSI1 (MT9V115) uses 8+2 RAW10 over DT 0x1E; CSI0 uses native DT 0x2B */
	if (fmt->unpack_8plus2)
		return port->csi_port == 1;
	if (fmt->csi_dt == 0x2b)
		return port->csi_port == 0;
	return true;
}

static const struct u8500_sia_fmt *u8500_sia_find_fmt(const struct u8500_sia_port *port,
						      u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(u8500_sia_formats); i++) {
		if (u8500_sia_formats[i].fourcc == fourcc &&
		    u8500_sia_fmt_allowed(port, &u8500_sia_formats[i]))
			return &u8500_sia_formats[i];
	}
	return NULL;
}

static const struct u8500_sia_fmt *u8500_sia_find_mbus(const struct u8500_sia_port *port,
						       u32 mbus_code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(u8500_sia_formats); i++) {
		if (u8500_sia_formats[i].mbus_code == mbus_code &&
		    u8500_sia_fmt_allowed(port, &u8500_sia_formats[i]))
			return &u8500_sia_formats[i];
	}
	return NULL;
}

static bool u8500_sia_sensor_supports_mbus(struct u8500_sia_port *port,
					   u32 mbus_code)
{
	struct v4l2_subdev_mbus_code_enum code = {
		.pad = port->sensor_pad ? port->sensor_pad->index : 0,
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};
	int ret;

	if (!port->sensor)
		return false;

	for (code.index = 0; code.index < 32; code.index++) {
		ret = v4l2_subdev_call(port->sensor, pad, enum_mbus_code,
				       NULL, &code);
		if (ret)
			break;
		if (code.code == mbus_code)
			return true;
	}
	return false;
}

static int u8500_sia_hw_power_on(struct u8500_sia *sia)
{
	int ret;

	if (sia->hw_powered)
		return 0;

	if (sia->esram12_reg) {
		ret = regulator_enable(sia->esram12_reg);
		if (ret)
			return ret;
	}
	if (sia->esram34_reg) {
		ret = regulator_enable(sia->esram34_reg);
		if (ret)
			goto err_es12;
	}
	ret = regulator_enable(sia->sia_mmdsp_reg);
	if (ret)
		goto err_es34;

	sia->hw_powered = true;
	return 0;

err_es34:
	if (sia->esram34_reg)
		regulator_disable(sia->esram34_reg);
err_es12:
	if (sia->esram12_reg)
		regulator_disable(sia->esram12_reg);
	return ret;
}

static void u8500_sia_hw_power_off(struct u8500_sia *sia)
{
	if (sia->pipe_powered) {
		clk_disable_unprepare(sia->ipi2c_clk);
		clk_disable_unprepare(sia->bml_clk);
		regulator_disable(sia->sia_pipe_reg);
		sia->pipe_powered = false;
	}
	if (!sia->hw_powered)
		return;

	regulator_disable(sia->sia_mmdsp_reg);
	if (sia->esram34_reg)
		regulator_disable(sia->esram34_reg);
	if (sia->esram12_reg)
		regulator_disable(sia->esram12_reg);
	sia->hw_powered = false;
}

static u32 u8500_sia_query_link_mbps(struct u8500_sia_port *port)
{
	if (port->sensor_pad) {
		s64 freq = v4l2_get_link_freq(port->sensor_pad, 0, 0);

		if (freq > 0)
			return (u32)div_u64((u64)freq * 2, 1000000);
	}
	return port->link_mbps ? port->link_mbps : (port->csi_port == 0 ? 480 : 178);
}

static int u8500_sia_csi_config(struct u8500_sia_port *port)
{
	struct u8500_sia *sia = port->sia;
	const struct u8500_sia_fmt *fmt = port->fmt;
	u8 csi_dt = fmt->csi_dt;
	u8 csi_pixw = fmt->csi_pixw;
	u32 link_mbps = u8500_sia_query_link_mbps(port);
	u16 ui_x4 = (u16)max_t(u32, 4u, 4000u / link_mbps);
	u16 dt01 = (0x10u << 8) | csi_dt;
	u16 pixw = (8u << 8) | (8u << 4) | (csi_pixw & 0xf);
	void __iomem *timer;
	int i, ret;

	/* Enable SIA_PIPE EPOD + BML/IPI2C clocks */
	ret = regulator_enable(sia->sia_pipe_reg);
	if (ret)
		return ret;

	ret = clk_prepare_enable(sia->bml_clk);
	if (ret) {
		regulator_disable(sia->sia_pipe_reg);
		return ret;
	}
	ret = clk_prepare_enable(sia->ipi2c_clk);
	if (ret) {
		clk_disable_unprepare(sia->bml_clk);
		regulator_disable(sia->sia_pipe_reg);
		return ret;
	}
	sia->pipe_powered = true;

	timer = ioremap(0xa025b000, 0x1000);
	if (timer) {
		writel(0, timer + 0xc00); /* SIA_TIMER_ITC = 0 */
		iounmap(timer);
	}

	/*
	 * Enable all internal SIA peripheral clocks FIRST (DSP 0xA008 = ARM
	 * 0xa0254010); accessing any other SIA/IPP/DMA register before this
	 * hangs the STBus.
	 */
	sia_write(sia, SIA_REG_CLK_EN, 0xffff);
	udelay(50);

	/* Soft-init SIA top (0xA000 = 2) and initialize STBus plug clients for DMA ch11/12 */
	sia_write(sia, SIA_REG_TOP_CTRL, 0x0002);
	udelay(100);
	sia_write(sia, 0xa32b, 0x0006);
	sia_write(sia, 0xa33b, 0x0000);
	sia_write(sia, 0xa34b, 0x0000);
	sia_write(sia, 0xa35b, 0x0053);
	sia_write(sia, 0xa32c, 0x0004);
	sia_write(sia, 0xa33c, 0x0000);
	sia_write(sia, 0xa34c, 0x0000);
	sia_write(sia, 0xa35c, 0x0053);

	/* Prepare CSI-2 interface and calibrate D-PHY while sensor holds LP-11 */
	sia_write(sia, SIA_REG_IPP_CTRL, 0x0000);
	sia_write(sia, SIA_REG_IPP_IF_CFG, 0x0002);
	sia_write(sia, SIA_REG_IPP_SD_IF_EN, 0x0001);
	sia_write(sia, SIA_REG_IPP_CTRL, 0x0001);
	sia_write(sia, SIA_REG_IPP_CSI_RST, 0x0001);

	sia_write(sia, SIA_REG_IPP_DPHY_COMP_CTRL, 0x0001);
	sia_write(sia, SIA_REG_IPP_DPHY_COMP_CTRL, 0x0003);
	for (i = 0; i < 50; i++) {
		if (sia_read(sia, SIA_REG_IPP_DPHY_COMP_STAT) & BIT(0))
			break;
		usleep_range(500, 1000);
	}
	sia_write(sia, SIA_REG_IPP_DPHY_COMP_CTRL, 0x0002);

	sia_write(sia, SIA_REG_IPP_CTRL, 0x0000);

	if (port->csi_port == 0) {
		/* Primary CSI-2 interface (CSI0, 2-lane) — matches live stock Android dump */
		u16 ana_cfg = (0x0d1u << 4) | (port->lanes & 0xf);

		sia_write(sia, SIA_REG_IPP_IF_CFG, 0x0000);
		sia_write(sia, SIA_REG_IPP_CSI_MISC, 0x0a00);
		sia_write(sia, SIA_REG_IPP_CSI0_UI_X4, 0x0100u | ui_x4);
		sia_write(sia, SIA_REG_IPP_DPHY_ANA_CFG, ana_cfg);
		sia_write(sia, SIA_REG_IPP_CSI0_DPHY_DL1, 0x0008);
		sia_write(sia, SIA_REG_IPP_CSI0_DPHY_DL2, 0x0008);
		sia_write(sia, SIA_REG_IPP_CSI0_DPHY_DL3, 0x0008);
		sia_write(sia, SIA_REG_IPP_CSI_DT01, 0x2b37);
		sia_write(sia, SIA_REG_IPP_CSI_DT2, 0x0012);
		sia_write(sia, SIA_REG_IPP_CSI_PIXW, 0x0aa8);
		sia_write(sia, SIA_REG_IPP_SD_IF_EN, 0x0001);
		sia_write(sia, SIA_REG_IPP_CSI0_IF_EN, 0x0001);
		sia_write(sia, SIA_REG_IPP_CTRL, 0x0001);
	} else {
		/* Secondary CSI-2 interface (CSI1, 1-lane) */
		sia_write(sia, SIA_REG_IPP_IF_CFG, 0x0001);
		sia_write(sia, SIA_REG_IPP_DPHY_ANA_CFG, 0x0d11);
		sia_write(sia, SIA_REG_IPP_CSI1_UI_X4, ui_x4);
		sia_write(sia, SIA_REG_IPP_CSI1_DPHY_CFG, 0x0018); /* D-PHY v0.81b */
		sia_write(sia, SIA_REG_IPP_CSI_DT01, dt01);
		sia_write(sia, SIA_REG_IPP_CSI_DT2, 0x0010);
		sia_write(sia, SIA_REG_IPP_CSI_PIXW, pixw);
		sia_write(sia, SIA_REG_IPP_SD_IF_EN, 0x0001);
		sia_write(sia, SIA_REG_IPP_CTRL, 0x0001);
	}

	dev_info(sia->dev,
		 "CSI%u (%u lanes, %u Mbps) configured: dt=0x%02x pixw=%u ui_x4=%u comp_stat=0x%04x\n",
		 port->csi_port, port->lanes, link_mbps,
		 csi_dt, csi_pixw, ui_x4,
		 sia_read(sia, SIA_REG_IPP_DPHY_COMP_STAT));
	return 0;
}

static void u8500_sia_arm_paddr(struct u8500_sia_port *port,
				dma_addr_t dma_addr)
{
	struct u8500_sia *sia = port->sia;
	const struct u8500_sia_fmt *fmt = port->fmt;
	u32 paddr = (u32)dma_addr;
	u32 sz = port->pix.sizeimage;
	u16 ch_mask = fmt->bstream_mode ? SIA_DMA_CH15 : SIA_DMA_CH11;

	/* Clear stale IPP error/EOF status */
	sia_write(sia, SIA_REG_IPP_SD_ERR_MASK, 0x07ff);
	sia_write(sia, SIA_REG_IPP_CSI_ERR_CLR, 0x71ff);
	sia_write(sia, SIA_REG_IPP_SD_ERR_CLR, 0x0003);

	/* Enable STBus plug for active DMA channel */
	sia_write(sia, SIA_REG_STBUS_PLUG_EN, ch_mask);

	/* Configure IPP Sensor Direct (SD) window */
	sia_write(sia, SIA_REG_IPP_SD_CFG0, 0x0302);
	sia_write(sia, SIA_REG_IPP_SD_CFG1, 0x0100);
	sia_write(sia, SIA_REG_IPP_SD_BSTREAM, fmt->bstream_mode ? 0x0001 : 0x0000);
	sia_write(sia, SIA_REG_IPP_SD_WIN_EN, fmt->bstream_mode ? 0x0000 : 0x0001);
	sia_write(sia, SIA_REG_IPP_SD_CROP_X, 0x0000);
	sia_write(sia, SIA_REG_IPP_SD_WIDTH, port->pix.width);
	sia_write(sia, SIA_REG_IPP_SD_CROP_Y, 0x0000);
	sia_write(sia, SIA_REG_IPP_SD_HEIGHT, port->pix.height);
	sia_write(sia, SIA_REG_IPP_SD_ERR_MASK, 0x07fe);
	sia_write(sia, SIA_REG_IPP_SD_STAT_CLR, 0x0001);
	sia_write(sia, SIA_REG_GRAB_EN, 0x0001);

	/* Program DMA_OUT channel 11 (2D raster) or channel 15 (packed byte-stream) */
	if (fmt->bstream_mode) {
		sia_write(sia, SIA_REG_DMA_BSTREAM_ADDR_LO, paddr & 0xffff);
		sia_write(sia, SIA_REG_DMA_BSTREAM_ADDR_HI, paddr >> 16);
		sia_write(sia, SIA_REG_DMA_BSTREAM_SZ_LO, sz & 0xffff);
		sia_write(sia, SIA_REG_DMA_BSTREAM_SZ_HI, sz >> 16);
	} else {
		sia_write(sia, SIA_REG_DMA_LINE_BYTES, port->pix.bytesperline);
		sia_write(sia, SIA_REG_DMA_STRIDE_BYTES, port->pix.bytesperline);
		sia_write(sia, SIA_REG_DMA_HEIGHT, port->pix.height);
		sia_write(sia, SIA_REG_DMA_BSTREAM_CTRL, 0x0000);
		sia_write(sia, SIA_REG_DMA_FMT_CTRL, fmt->dma_fmt_ctrl);
		sia_write(sia, SIA_REG_DMA_WRAP_LO, paddr & 0xffff);
		sia_write(sia, SIA_REG_DMA_WRAP_HI, paddr >> 16);
		sia_write(sia, SIA_REG_DMA_ADDR_LO, paddr & 0xffff);
		sia_write(sia, SIA_REG_DMA_ADDR_HI, paddr >> 16);
	}

	/* Clear pending EOT, enable EOT status, arm DMA & start IPP SD */
	sia_write(sia, SIA_REG_DMA_EOT_CLR, ch_mask);
	sia_write(sia, SIA_REG_DMA_EOT_MASK, ch_mask);
	sia_write(sia, SIA_REG_DMA_EN, ch_mask);
	sia_write(sia, SIA_REG_IPP_SD_EOF_EN, 0x0001);
	sia_write(sia, SIA_REG_IPP_SD_PIPE_MODE, fmt->sd_pipe_mode);
	sia_write(sia, SIA_REG_IPP_SD_START, 0x0001);
}

static void u8500_sia_arm_buffer(struct u8500_sia_port *port,
				 struct u8500_sia_buffer *buf)
{
	port->active_buf = buf;
	port->drop_active = false;
	u8500_sia_arm_paddr(port, buf->paddr);
}

static void u8500_sia_arm_drop(struct u8500_sia_port *port)
{
	port->active_buf = NULL;
	port->drop_active = true;
	u8500_sia_arm_paddr(port, port->drop_paddr);
}

static void u8500_sia_stop_hw(struct u8500_sia *sia)
{
	u16 active = sia_read(sia, SIA_REG_DMA_EN);
	int i;

	sia_write(sia, SIA_REG_IPP_SD_ABORT, 0x0001);
	if (active) {
		sia_write(sia, SIA_REG_DMA_STAT, active);
		sia_write(sia, SIA_REG_DMA_ABORT_ACK, active);
		for (i = 0; i < 40; i++) {
			if (!(sia_read(sia, SIA_REG_DMA_EN) & active))
				break;
			udelay(500);
		}
	}
	sia_write(sia, SIA_REG_STBUS_PLUG_DIS, 0xffff);
	sia_write(sia, SIA_REG_DMA_EOT_MASK, 0x0000);
	sia_write(sia, SIA_REG_DMA_EOT_CLR, 0xffff);
	sia_write(sia, SIA_REG_IPP_SD_EOF_CLR, 0x0001);
	sia_write(sia, SIA_REG_IPP_CTRL, 0x0000);
	sia_write(sia, SIA_REG_IPP_SD_IF_EN, 0x0000);
	sia_write(sia, SIA_REG_IPP_CSI0_IF_EN, 0x0000);
	sia_write(sia, SIA_REG_IPP_SD_ABORT, 0x0001);
}

static void u8500_sia_done_work(struct work_struct *work)
{
	struct u8500_sia_port *port =
		container_of(work, struct u8500_sia_port, done_work);
	struct u8500_sia *sia = port->sia;
	unsigned long flags;

	for (;;) {
		struct u8500_sia_buffer *buf;
		u32 *p;
		size_t i;

		spin_lock_irqsave(&sia->irqlock, flags);
		if (list_empty(&port->done_list)) {
			spin_unlock_irqrestore(&sia->irqlock, flags);
			break;
		}
		buf = list_first_entry(&port->done_list,
				       struct u8500_sia_buffer, list);
		list_del(&buf->list);
		spin_unlock_irqrestore(&sia->irqlock, flags);

		/*
		 * Convert Aptina 8+2 Bayer pairs [D9..D2, 000000_D1_D0] in-place
		 * to standard little-endian 16-bit V4L2_PIX_FMT_SGRBG10 (0..1023).
		 * Copy through an L1-cached stack chunk so DMA coherent memory
		 * uses burst reads/writes instead of single-beat uncached accesses.
		 */
		p = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
		if (p) {
			u32 tmp[64];
			size_t total = port->pix.sizeimage / 4;
			size_t off = 0;

			while (off < total) {
				size_t chunk = min_t(size_t, ARRAY_SIZE(tmp),
						     total - off);

				memcpy(tmp, p + off, chunk * sizeof(u32));
				for (i = 0; i < chunk; i++) {
					u32 w = tmp[i];
					u32 px0 = ((w & 0xffu) << 2) |
						  ((w >> 8) & 3u);
					u32 px1 = (((w >> 16) & 0xffu) << 2) |
						  ((w >> 24) & 3u);
					tmp[i] = px0 | (px1 << 16);
				}
				memcpy(p + off, tmp, chunk * sizeof(u32));
				off += chunk;
			}
		}

		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);
	}
}

static enum hrtimer_restart u8500_sia_poll_timer(struct hrtimer *timer)
{
	struct u8500_sia *sia = container_of(timer, struct u8500_sia, poll_timer);
	struct u8500_sia_port *port;
	unsigned long flags;
	u16 ch_mask, eot, dma_en;

	spin_lock_irqsave(&sia->irqlock, flags);
	port = sia->active_port;
	if (!port || !port->streaming) {
		spin_unlock_irqrestore(&sia->irqlock, flags);
		return HRTIMER_NORESTART;
	}

	ch_mask = port->fmt->bstream_mode ? SIA_DMA_CH15 : SIA_DMA_CH11;
	eot = sia_read(sia, SIA_REG_DMA_EOT_STAT);
	dma_en = sia_read(sia, SIA_REG_DMA_EN);

	if ((port->active_buf || port->drop_active) &&
	    ((eot & ch_mask) || !(dma_en & ch_mask))) {
		struct u8500_sia_buffer *done = port->active_buf;
		struct u8500_sia_buffer *next = NULL;

		port->active_buf = NULL;
		port->drop_active = false;
		sia_write(sia, SIA_REG_DMA_EOT_CLR, ch_mask);
		sia_write(sia, SIA_REG_DMA_EOT_MASK, 0x0000);
		sia_write(sia, SIA_REG_IPP_SD_EOF_CLR, 0x0001);

		if (done) {
			done->vb.vb2_buf.timestamp = ktime_get_ns();
			done->vb.sequence = port->sequence++;
			done->vb.field = V4L2_FIELD_NONE;
			vb2_set_plane_payload(&done->vb.vb2_buf, 0,
					      port->pix.sizeimage);
			if (port->fmt->unpack_8plus2) {
				list_add_tail(&done->list, &port->done_list);
				schedule_work(&port->done_work);
			} else {
				vb2_buffer_done(&done->vb.vb2_buf,
						VB2_BUF_STATE_DONE);
			}
		} else {
			port->sequence++;
		}

		/*
		 * Always keep DMA armed right at VBLANK: if userspace has not
		 * re-queued a buffer yet, capture into the scratch drop buffer
		 * so IPP SD never re-arms mid-frame on underrun.
		 */
		if (!list_empty(&port->buf_list)) {
			next = list_first_entry(&port->buf_list,
						struct u8500_sia_buffer, list);
			list_del(&next->list);
			u8500_sia_arm_buffer(port, next);
		} else if (port->drop_vaddr) {
			u8500_sia_arm_drop(port);
		}
	} else if (!port->active_buf && !port->drop_active &&
		   !list_empty(&port->buf_list)) {
		struct u8500_sia_buffer *next =
			list_first_entry(&port->buf_list,
					 struct u8500_sia_buffer, list);
		list_del(&next->list);
		u8500_sia_arm_buffer(port, next);
	}

	spin_unlock_irqrestore(&sia->irqlock, flags);
	hrtimer_forward_now(timer, ns_to_ktime(SIA_POLL_INTERVAL_NS));
	return HRTIMER_RESTART;
}

/* --- VB2 queue operations --- */

static int u8500_sia_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
				 unsigned int *nplanes, unsigned int sizes[],
				 struct device *alloc_devs[])
{
	struct u8500_sia_port *port = vb2_get_drv_priv(vq);
	unsigned int size = port->pix.sizeimage;

	if (*nplanes)
		return sizes[0] < size ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = size;
	return 0;
}

static int u8500_sia_buf_prepare(struct vb2_buffer *vb)
{
	struct u8500_sia_port *port = vb2_get_drv_priv(vb->vb2_queue);
	struct u8500_sia_buffer *buf =
		container_of(to_vb2_v4l2_buffer(vb), struct u8500_sia_buffer, vb);

	if (vb2_plane_size(vb, 0) < port->pix.sizeimage)
		return -EINVAL;

	buf->paddr = vb2_dma_contig_plane_dma_addr(vb, 0);
	vb2_set_plane_payload(vb, 0, port->pix.sizeimage);
	return 0;
}

static void u8500_sia_buf_queue(struct vb2_buffer *vb)
{
	struct u8500_sia_port *port = vb2_get_drv_priv(vb->vb2_queue);
	struct u8500_sia *sia = port->sia;
	struct u8500_sia_buffer *buf =
		container_of(to_vb2_v4l2_buffer(vb), struct u8500_sia_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&sia->irqlock, flags);
	list_add_tail(&buf->list, &port->buf_list);
	spin_unlock_irqrestore(&sia->irqlock, flags);
}

static void u8500_sia_return_all_buffers(struct u8500_sia_port *port,
					 enum vb2_buffer_state state)
{
	struct u8500_sia *sia = port->sia;
	struct u8500_sia_buffer *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&sia->irqlock, flags);
	if (port->active_buf) {
		vb2_buffer_done(&port->active_buf->vb.vb2_buf, state);
		port->active_buf = NULL;
	}
	list_for_each_entry_safe(buf, tmp, &port->buf_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	list_for_each_entry_safe(buf, tmp, &port->done_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&sia->irqlock, flags);
}

static int u8500_sia_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct u8500_sia_port *port = vb2_get_drv_priv(vq);
	struct u8500_sia *sia = port->sia;
	struct u8500_sia_buffer *first = NULL;
	unsigned long flags;
	int ret;

	if (!port->sensor) {
		ret = -ENODEV;
		goto err_bufs;
	}

	if (!mutex_trylock(&sia->hw_lock)) {
		ret = -EBUSY;
		goto err_bufs;
	}

	port->drop_size = port->pix.sizeimage;
	port->drop_vaddr = dma_alloc_coherent(sia->dev, port->drop_size,
					      &port->drop_paddr, GFP_KERNEL);
	if (!port->drop_vaddr)
		dev_dbg(sia->dev, "CSI%u: no spare DMA memory for drop buffer (%zu bytes)\n",
			port->csi_port, port->drop_size);

	ret = u8500_sia_hw_power_on(sia);
	if (ret)
		goto err_drop;

	/*
	 * 1. Power sensor into LP-11 idle (VANA ON, PLL locked, HS inactive).
	 * CCS/SMIA++ sensors implement pre_streamon; legacy subdevs (MT9V115)
	 * use core s_power.
	 */
	port->used_pre_streamon = false;
	ret = v4l2_subdev_call(port->sensor, video, pre_streamon, 0);
	if (ret == -ENOIOCTLCMD) {
		ret = v4l2_subdev_call(port->sensor, core, s_power, 1);
		if (ret && ret != -ENOIOCTLCMD)
			goto err_hw;
	} else if (ret) {
		goto err_hw;
	} else {
		port->used_pre_streamon = true;
	}

	/* 2. Configure DB8500 SIA CSI0/CSI1 D-PHY & IPP while sensor holds LP-11 */
	ret = u8500_sia_csi_config(port);
	if (ret)
		goto err_sensor_power;

	/* 3. Arm first buffer BEFORE sensor transitions LP-11 -> HS */
	spin_lock_irqsave(&sia->irqlock, flags);
	port->sequence = 0;
	port->drop_active = false;
	port->streaming = true;
	sia->active_port = port;
	if (!list_empty(&port->buf_list)) {
		first = list_first_entry(&port->buf_list,
					 struct u8500_sia_buffer, list);
		list_del(&first->list);
		u8500_sia_arm_buffer(port, first);
	} else if (port->drop_vaddr) {
		u8500_sia_arm_drop(port);
	}
	spin_unlock_irqrestore(&sia->irqlock, flags);

	/* 4. Start sensor MIPI CSI-2 HS stream */
	ret = v4l2_subdev_call(port->sensor, video, s_stream, 1);
	if (ret)
		goto err_stop_hw;

	hrtimer_start(&sia->poll_timer, ns_to_ktime(SIA_POLL_INTERVAL_NS),
		      HRTIMER_MODE_REL);
	return 0;

err_stop_hw:
	spin_lock_irqsave(&sia->irqlock, flags);
	port->streaming = false;
	port->drop_active = false;
	sia->active_port = NULL;
	u8500_sia_stop_hw(sia);
	spin_unlock_irqrestore(&sia->irqlock, flags);
err_sensor_power:
	if (port->used_pre_streamon)
		v4l2_subdev_call(port->sensor, video, post_streamoff);
	else
		v4l2_subdev_call(port->sensor, core, s_power, 0);
err_hw:
	u8500_sia_hw_power_off(sia);
err_drop:
	if (port->drop_vaddr) {
		dma_free_coherent(sia->dev, port->drop_size,
				  port->drop_vaddr, port->drop_paddr);
		port->drop_vaddr = NULL;
	}
	mutex_unlock(&sia->hw_lock);
err_bufs:
	u8500_sia_return_all_buffers(port, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void u8500_sia_stop_streaming(struct vb2_queue *vq)
{
	struct u8500_sia_port *port = vb2_get_drv_priv(vq);
	struct u8500_sia *sia = port->sia;
	unsigned long flags;

	spin_lock_irqsave(&sia->irqlock, flags);
	port->streaming = false;
	port->drop_active = false;
	if (sia->active_port == port)
		sia->active_port = NULL;
	spin_unlock_irqrestore(&sia->irqlock, flags);

	hrtimer_cancel(&sia->poll_timer);
	flush_work(&port->done_work);

	if (port->sensor) {
		v4l2_subdev_call(port->sensor, video, s_stream, 0);
		if (port->used_pre_streamon)
			v4l2_subdev_call(port->sensor, video, post_streamoff);
		else
			v4l2_subdev_call(port->sensor, core, s_power, 0);
	}

	dev_info(sia->dev,
		 "CSI%u stop: seq=%u err0=0x%04x err1=0x%04x dma_en=0x%04x eot=0x%04x\n",
		 port->csi_port, port->sequence,
		 sia_read(sia, SIA_REG_IPP_ERR_STAT0),
		 sia_read(sia, SIA_REG_IPP_ERR_STAT1),
		 sia_read(sia, SIA_REG_DMA_EN),
		 sia_read(sia, SIA_REG_DMA_EOT_STAT));

	u8500_sia_stop_hw(sia);
	u8500_sia_hw_power_off(sia);
	if (port->drop_vaddr) {
		dma_free_coherent(sia->dev, port->drop_size,
				  port->drop_vaddr, port->drop_paddr);
		port->drop_vaddr = NULL;
	}
	mutex_unlock(&sia->hw_lock);
	u8500_sia_return_all_buffers(port, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops u8500_sia_vb2_ops = {
	.queue_setup = u8500_sia_queue_setup,
	.buf_prepare = u8500_sia_buf_prepare,
	.buf_queue = u8500_sia_buf_queue,
	.start_streaming = u8500_sia_start_streaming,
	.stop_streaming = u8500_sia_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

/* --- V4L2 ioctl operations --- */

static void u8500_sia_fill_pix(struct v4l2_pix_format *pix,
			       const struct u8500_sia_fmt *fmt,
			       u32 width, u32 height)
{
	pix->width = width;
	pix->height = height;
	pix->pixelformat = fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = (width * fmt->bpp_num) / fmt->bpp_den;
	pix->sizeimage = pix->bytesperline * height;
	pix->colorspace = V4L2_COLORSPACE_SRGB;
	pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	pix->quantization = V4L2_QUANTIZATION_DEFAULT;
	pix->xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

static int u8500_sia_querycap(struct file *file, void *priv,
			      struct v4l2_capability *cap)
{
	struct u8500_sia_port *port = video_drvdata(file);

	strscpy(cap->driver, "u8500-sia-csi2", sizeof(cap->driver));
	snprintf(cap->card, sizeof(cap->card), "DB8500 SIA CSI%u",
		 port->csi_port);
	snprintf(cap->bus_info, sizeof(cap->bus_info),
		 "platform:u8500-sia-csi%u", port->csi_port);
	return 0;
}

static int u8500_sia_enum_fmt(struct file *file, void *priv,
			      struct v4l2_fmtdesc *f)
{
	struct u8500_sia_port *port = video_drvdata(file);
	unsigned int i, match = 0;

	for (i = 0; i < ARRAY_SIZE(u8500_sia_formats); i++) {
		if (!u8500_sia_fmt_allowed(port, &u8500_sia_formats[i]))
			continue;
		if (port->sensor &&
		    !u8500_sia_sensor_supports_mbus(port,
						    u8500_sia_formats[i].mbus_code))
			continue;
		if (match == f->index) {
			f->pixelformat = u8500_sia_formats[i].fourcc;
			return 0;
		}
		match++;
	}
	return -EINVAL;
}

static int u8500_sia_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_sia_port *port = video_drvdata(file);

	if (port->sensor) {
		struct v4l2_subdev_format sd_fmt = {
			.which = V4L2_SUBDEV_FORMAT_ACTIVE,
			.pad = port->sensor_pad ? port->sensor_pad->index : 0,
		};
		struct v4l2_subdev_state *state;

		state = v4l2_subdev_lock_and_get_active_state(port->sensor);
		if (!v4l2_subdev_call(port->sensor, pad, get_fmt, state, &sd_fmt)) {
			const struct u8500_sia_fmt *fmt =
				u8500_sia_find_mbus(port, sd_fmt.format.code);
			if (fmt) {
				port->fmt = fmt;
				u8500_sia_fill_pix(&port->pix, fmt,
						   sd_fmt.format.width,
						   sd_fmt.format.height);
			}
		}
		v4l2_subdev_unlock_state(state);
	}

	f->fmt.pix = port->pix;
	return 0;
}

static int u8500_sia_try_fmt(struct file *file, void *priv,
			     struct v4l2_format *f)
{
	struct u8500_sia_port *port = video_drvdata(file);
	const struct u8500_sia_fmt *fmt =
		u8500_sia_find_fmt(port, f->fmt.pix.pixelformat);
	struct v4l2_subdev_format sd_fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = port->sensor_pad ? port->sensor_pad->index : 0,
	};
	u32 w = f->fmt.pix.width ? f->fmt.pix.width : port->pix.width;
	u32 h = f->fmt.pix.height ? f->fmt.pix.height : port->pix.height;

	if (!fmt)
		fmt = port->fmt ? port->fmt : &u8500_sia_formats[0];

	if (port->sensor) {
		sd_fmt.format.width = w;
		sd_fmt.format.height = h;
		sd_fmt.format.code = fmt->mbus_code;
		if (!v4l2_subdev_call_state_try(port->sensor, pad, set_fmt, &sd_fmt)) {
			const struct u8500_sia_fmt *mfmt =
				u8500_sia_find_mbus(port, sd_fmt.format.code);
			if (mfmt)
				fmt = mfmt;
			w = sd_fmt.format.width;
			h = sd_fmt.format.height;
		}
	}

	u8500_sia_fill_pix(&f->fmt.pix, fmt, w, h);
	return 0;
}

static int u8500_sia_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct u8500_sia_port *port = video_drvdata(file);
	const struct u8500_sia_fmt *fmt;
	int ret;

	if (vb2_is_busy(&port->queue))
		return -EBUSY;

	ret = u8500_sia_try_fmt(file, priv, f);
	if (ret)
		return ret;

	fmt = u8500_sia_find_fmt(port, f->fmt.pix.pixelformat);
	if (!fmt)
		fmt = port->fmt;

	if (port->sensor) {
		struct v4l2_subdev_format sd_fmt = {
			.which = V4L2_SUBDEV_FORMAT_ACTIVE,
			.pad = port->sensor_pad ? port->sensor_pad->index : 0,
			.format = {
				.width = f->fmt.pix.width,
				.height = f->fmt.pix.height,
				.code = fmt->mbus_code,
			},
		};
		struct v4l2_subdev_state *state;

		state = v4l2_subdev_lock_and_get_active_state(port->sensor);
		if (!v4l2_subdev_call(port->sensor, pad, set_fmt, state, &sd_fmt)) {
			const struct u8500_sia_fmt *mfmt =
				u8500_sia_find_mbus(port, sd_fmt.format.code);
			if (mfmt)
				fmt = mfmt;
			u8500_sia_fill_pix(&f->fmt.pix, fmt,
					   sd_fmt.format.width,
					   sd_fmt.format.height);
		}
		v4l2_subdev_unlock_state(state);
	}

	port->fmt = fmt;
	port->pix = f->fmt.pix;
	return 0;
}

static int u8500_sia_enum_framesizes(struct file *file, void *priv,
				     struct v4l2_frmsizeenum *fsize)
{
	struct u8500_sia_port *port = video_drvdata(file);
	const struct u8500_sia_fmt *fmt =
		u8500_sia_find_fmt(port, fsize->pixel_format);
	struct v4l2_subdev_frame_size_enum fse = {
		.index = fsize->index,
		.pad = port->sensor_pad ? port->sensor_pad->index : 0,
		.code = fmt ? fmt->mbus_code : 0,
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};
	int ret;

	if (!fmt || !port->sensor)
		return -EINVAL;

	ret = v4l2_subdev_call(port->sensor, pad, enum_frame_size, NULL, &fse);
	if (ret)
		return ret;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = fse.max_width;
	fsize->discrete.height = fse.max_height;
	return 0;
}

static const struct v4l2_ioctl_ops u8500_sia_ioctl_ops = {
	.vidioc_querycap = u8500_sia_querycap,
	.vidioc_enum_fmt_vid_cap = u8500_sia_enum_fmt,
	.vidioc_g_fmt_vid_cap = u8500_sia_g_fmt,
	.vidioc_try_fmt_vid_cap = u8500_sia_try_fmt,
	.vidioc_s_fmt_vid_cap = u8500_sia_s_fmt,
	.vidioc_enum_framesizes = u8500_sia_enum_framesizes,

	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations u8500_sia_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.read = vb2_fop_read,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.unlocked_ioctl = video_ioctl2,
};

/* --- v4l2_async subdev binding --- */

static int u8500_sia_notify_bound(struct v4l2_async_notifier *notifier,
				  struct v4l2_subdev *subdev,
				  struct v4l2_async_connection *asc)
{
	struct u8500_sia_port *port =
		container_of(notifier, struct u8500_sia_port, notifier);
	struct u8500_sia *sia = port->sia;
	struct v4l2_subdev_format sd_fmt = {
		.which = V4L2_SUBDEV_FORMAT_ACTIVE,
	};
	struct v4l2_subdev_state *state;
	int pad;

	pad = media_entity_get_fwnode_pad(&subdev->entity, subdev->fwnode,
					  MEDIA_PAD_FL_SOURCE);
	if (pad < 0) {
		unsigned int i;

		pad = 0;
		for (i = 0; i < subdev->entity.num_pads; i++) {
			if (subdev->entity.pads[i].flags & MEDIA_PAD_FL_SOURCE) {
				pad = i;
				break;
			}
		}
	}

	port->sensor = subdev;
	port->sensor_pad = &subdev->entity.pads[pad];

	/* Sync initial format from bound sensor's active state */
	sd_fmt.pad = pad;
	state = v4l2_subdev_lock_and_get_active_state(subdev);
	if (!v4l2_subdev_call(subdev, pad, get_fmt, state, &sd_fmt)) {
		const struct u8500_sia_fmt *fmt =
			u8500_sia_find_mbus(port, sd_fmt.format.code);
		if (fmt) {
			port->fmt = fmt;
			u8500_sia_fill_pix(&port->pix, fmt,
					   sd_fmt.format.width,
					   sd_fmt.format.height);
		}
	}
	v4l2_subdev_unlock_state(state);

	dev_info(sia->dev, "CSI%u bound sensor %s (pad %d, %ux%u mbus=0x%04x)\n",
		 port->csi_port, subdev->name, pad,
		 port->pix.width, port->pix.height,
		 port->fmt ? port->fmt->mbus_code : 0);
	return 0;
}

static int u8500_sia_notify_complete(struct v4l2_async_notifier *notifier)
{
	struct u8500_sia_port *port =
		container_of(notifier, struct u8500_sia_port, notifier);
	struct u8500_sia *sia = port->sia;
	int ret;

	ret = video_register_device(&port->vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(sia->dev, "CSI%u failed to register video device: %d\n",
			port->csi_port, ret);
		return ret;
	}
	port->registered = true;

	ret = media_create_pad_link(&port->sensor->entity, port->sensor_pad->index,
				    &port->vdev.entity, 0,
				    MEDIA_LNK_FL_ENABLED | MEDIA_LNK_FL_IMMUTABLE);
	if (ret) {
		dev_err(sia->dev, "CSI%u failed to create media link: %d\n",
			port->csi_port, ret);
		video_unregister_device(&port->vdev);
		port->registered = false;
		return ret;
	}

	ret = v4l2_device_register_subdev_nodes(&sia->v4l2_dev);
	if (ret) {
		video_unregister_device(&port->vdev);
		port->registered = false;
		return ret;
	}

	dev_info(sia->dev, "CSI%u registered %s (%s)\n",
		 port->csi_port, video_device_node_name(&port->vdev),
		 port->sensor->name);
	return 0;
}

static void u8500_sia_notify_unbind(struct v4l2_async_notifier *notifier,
				    struct v4l2_subdev *subdev,
				    struct v4l2_async_connection *asc)
{
	struct u8500_sia_port *port =
		container_of(notifier, struct u8500_sia_port, notifier);

	if (port->registered) {
		video_unregister_device(&port->vdev);
		port->registered = false;
	}
	port->sensor = NULL;
	port->sensor_pad = NULL;
}

static const struct v4l2_async_notifier_operations u8500_sia_notify_ops = {
	.bound = u8500_sia_notify_bound,
	.complete = u8500_sia_notify_complete,
	.unbind = u8500_sia_notify_unbind,
};

static int u8500_sia_init_port(struct u8500_sia *sia,
			       struct u8500_sia_port *port,
			       struct fwnode_handle *ep)
{
	struct v4l2_fwnode_endpoint vep = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	struct fwnode_handle *remote;
	struct v4l2_async_connection *asc;
	int ret;

	port->sia = sia;
	port->lanes = 1;
	if (!v4l2_fwnode_endpoint_parse(ep, &vep) &&
	    vep.bus.mipi_csi2.num_data_lanes > 0)
		port->lanes = vep.bus.mipi_csi2.num_data_lanes;

	port->link_mbps = port->csi_port == 0 ? 480 : 178;
	mutex_init(&port->lock);
	INIT_LIST_HEAD(&port->buf_list);
	INIT_LIST_HEAD(&port->done_list);
	INIT_WORK(&port->done_work, u8500_sia_done_work);

	port->fmt = &u8500_sia_formats[0];
	u8500_sia_fill_pix(&port->pix, port->fmt, 640, 480);

	port->queue.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	port->queue.io_modes = VB2_MMAP | VB2_READ | VB2_DMABUF;
	port->queue.drv_priv = port;
	port->queue.buf_struct_size = sizeof(struct u8500_sia_buffer);
	port->queue.ops = &u8500_sia_vb2_ops;
	port->queue.mem_ops = &vb2_dma_contig_memops;
	port->queue.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	port->queue.lock = &port->lock;
	port->queue.dev = sia->dev;
	port->queue.min_queued_buffers = 1;

	ret = vb2_queue_init(&port->queue);
	if (ret)
		return ret;

	port->vdev.fops = &u8500_sia_fops;
	port->vdev.ioctl_ops = &u8500_sia_ioctl_ops;
	port->vdev.release = video_device_release_empty;
	port->vdev.v4l2_dev = &sia->v4l2_dev;
	port->vdev.queue = &port->queue;
	port->vdev.lock = &port->lock;
	port->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
				 V4L2_CAP_READWRITE;
	snprintf(port->vdev.name, sizeof(port->vdev.name),
		 "u8500-sia-csi%u", port->csi_port);
	video_set_drvdata(&port->vdev, port);

	port->pad.flags = MEDIA_PAD_FL_SINK;
	ret = media_entity_pads_init(&port->vdev.entity, 1, &port->pad);
	if (ret)
		return ret;

	remote = fwnode_graph_get_remote_port_parent(ep);
	if (!remote) {
		media_entity_cleanup(&port->vdev.entity);
		return -ENODEV;
	}

	v4l2_async_nf_init(&port->notifier, &sia->v4l2_dev);
	asc = v4l2_async_nf_add_fwnode(&port->notifier, remote,
				       struct v4l2_async_connection);
	fwnode_handle_put(remote);
	if (IS_ERR(asc)) {
		v4l2_async_nf_cleanup(&port->notifier);
		media_entity_cleanup(&port->vdev.entity);
		return PTR_ERR(asc);
	}

	port->notifier.ops = &u8500_sia_notify_ops;
	ret = v4l2_async_nf_register(&port->notifier);
	if (ret) {
		v4l2_async_nf_cleanup(&port->notifier);
		media_entity_cleanup(&port->vdev.entity);
		return ret;
	}

	port->present = true;
	return 0;
}

static int u8500_sia_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct u8500_sia *sia;
	struct fwnode_handle *ep = NULL;
	int ret, num_ports = 0, i;

	sia = devm_kzalloc(dev, sizeof(*sia), GFP_KERNEL);
	if (!sia)
		return -ENOMEM;

	sia->dev = dev;
	mutex_init(&sia->hw_lock);
	spin_lock_init(&sia->irqlock);
	hrtimer_setup(&sia->poll_timer, u8500_sia_poll_timer,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);

	sia->base = devm_platform_ioremap_resource_byname(pdev, "sia");
	if (IS_ERR(sia->base))
		return PTR_ERR(sia->base);

	sia->itremap = devm_platform_ioremap_resource_byname(pdev, "itremap");
	if (IS_ERR(sia->itremap))
		sia->itremap = NULL;

	sia->bml_clk = devm_clk_get(dev, "bml");
	if (IS_ERR(sia->bml_clk))
		return dev_err_probe(dev, PTR_ERR(sia->bml_clk), "missing bml clk\n");

	sia->ipi2c_clk = devm_clk_get(dev, "ipi2c");
	if (IS_ERR(sia->ipi2c_clk))
		return dev_err_probe(dev, PTR_ERR(sia->ipi2c_clk), "missing ipi2c clk\n");

	sia->sia_mmdsp_reg = devm_regulator_get(dev, "sia-mmdsp");
	if (IS_ERR(sia->sia_mmdsp_reg))
		return dev_err_probe(dev, PTR_ERR(sia->sia_mmdsp_reg), "missing sia-mmdsp supply\n");

	sia->sia_pipe_reg = devm_regulator_get(dev, "sia-pipe");
	if (IS_ERR(sia->sia_pipe_reg))
		return dev_err_probe(dev, PTR_ERR(sia->sia_pipe_reg), "missing sia-pipe supply\n");

	sia->esram12_reg = devm_regulator_get_optional(dev, "esram12");
	if (IS_ERR(sia->esram12_reg))
		sia->esram12_reg = NULL;
	sia->esram34_reg = devm_regulator_get_optional(dev, "esram34");
	if (IS_ERR(sia->esram34_reg))
		sia->esram34_reg = NULL;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = of_reserved_mem_device_init(dev);
	if (ret && ret != -ENODEV)
		return dev_err_probe(dev, ret, "failed to init reserved DMA pool\n");

	sia->mdev.dev = dev;
	strscpy(sia->mdev.model, "DB8500 SIA CSI-2", sizeof(sia->mdev.model));
	media_device_init(&sia->mdev);
	sia->v4l2_dev.mdev = &sia->mdev;

	ret = v4l2_device_register(dev, &sia->v4l2_dev);
	if (ret)
		goto err_mdev;

	ret = media_device_register(&sia->mdev);
	if (ret)
		goto err_v4l2;

	while ((ep = fwnode_graph_get_next_endpoint(dev_fwnode(dev), ep))) {
		struct fwnode_endpoint fep;
		u32 port_id;

		if (fwnode_graph_parse_endpoint(ep, &fep))
			continue;
		port_id = fep.port;
		if (port_id >= SIA_NUM_PORTS || sia->ports[port_id].present)
			continue;

		sia->ports[port_id].csi_port = port_id;
		ret = u8500_sia_init_port(sia, &sia->ports[port_id], ep);
		if (ret) {
			dev_warn(dev, "failed to init CSI%u port: %d\n",
				 port_id, ret);
			continue;
		}
		num_ports++;
	}

	if (!num_ports) {
		dev_err(dev, "no CSI-2 endpoints configured in DT\n");
		ret = -ENODEV;
		goto err_mdev_reg;
	}

	platform_set_drvdata(pdev, sia);
	return 0;

err_mdev_reg:
	for (i = 0; i < SIA_NUM_PORTS; i++) {
		if (!sia->ports[i].present)
			continue;
		v4l2_async_nf_unregister(&sia->ports[i].notifier);
		v4l2_async_nf_cleanup(&sia->ports[i].notifier);
		media_entity_cleanup(&sia->ports[i].vdev.entity);
	}
	media_device_unregister(&sia->mdev);
err_v4l2:
	v4l2_device_unregister(&sia->v4l2_dev);
err_mdev:
	media_device_cleanup(&sia->mdev);
	of_reserved_mem_device_release(dev);
	return ret;
}

static void u8500_sia_remove(struct platform_device *pdev)
{
	struct u8500_sia *sia = platform_get_drvdata(pdev);
	int i;

	hrtimer_cancel(&sia->poll_timer);
	for (i = 0; i < SIA_NUM_PORTS; i++) {
		if (!sia->ports[i].present)
			continue;
		cancel_work_sync(&sia->ports[i].done_work);
		v4l2_async_nf_unregister(&sia->ports[i].notifier);
		v4l2_async_nf_cleanup(&sia->ports[i].notifier);
		media_entity_cleanup(&sia->ports[i].vdev.entity);
	}
	media_device_unregister(&sia->mdev);
	v4l2_device_unregister(&sia->v4l2_dev);
	media_device_cleanup(&sia->mdev);
	of_reserved_mem_device_release(&pdev->dev);
}

static const struct of_device_id u8500_sia_of_match[] = {
	{ .compatible = "stericsson,db8500-sia-csi2" },
	{ }
};
MODULE_DEVICE_TABLE(of, u8500_sia_of_match);

static struct platform_driver u8500_sia_driver = {
	.probe = u8500_sia_probe,
	.remove = u8500_sia_remove,
	.driver = {
		.name = "u8500-sia-csi2",
		.of_match_table = u8500_sia_of_match,
	},
};
module_platform_driver(u8500_sia_driver);

MODULE_DESCRIPTION("ST-Ericsson DB8500 SIA MIPI CSI-2 blobless V4L2 capture driver");
MODULE_LICENSE("GPL");
