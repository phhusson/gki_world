// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal MediaTek MT8163 IMGSYS / SENINF / MIPI CSI-2 / IMGO capture
 * bring-up driver for OV2680 (front camera, CSI1/SENINF2) and OV5670.
 *
 * Exposes debugfs under /sys/kernel/debug/mt8163-cam/:
 *   - regs:        dump key IMG_CG, SENINF1/2, MIPI_CSI0/1, ISP, LARB2 regs
 *   - capture:     clear DMA buf with 0xaa, run CSI1+SENINF2+TG1+IMGO capture
 *                  for timeout_ms, print stats & status registers
 *   - frame:       raw captured DMA buffer (stride * height bytes)
 *   - dma_addr:    physical DMA address of the coherent capture buffer
 *   - seninf_init: write 1 to run exact libcam.halsensor CSI0/1+NCSI2 init
 *   - width/height/stride/fmt/mux_ctrl/top_mux/timeout_ms: runtime tunables
 *   - reg_bank/reg_off/reg_val: direct register peek/poke into mapped blocks
 */

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>

#define IMGSYS_BASE		0x15000000
#define IMGSYS_SIZE		0x1000
#define LARB2_BASE		0x15001000
#define LARB2_SIZE		0x1000
#define ISP_BASE		0x15004000
#define ISP_SIZE		0x4000
#define SENINF_BASE		0x15008000
#define SENINF_SIZE		0x1000
#define CSI0_BASE		0x10217000
#define CSI1_BASE		0x10218000
#define CSI_SIZE		0x100

/* IMGSYS CG */
#define IMG_CG_CON		0x000
#define IMG_CG_CLR		0x008

/* ISP / CAM offsets */
#define CAM_CTL_START		0x000
#define CAM_CTL_EN1		0x004
#define CAM_CTL_EN2		0x008
#define CAM_CTL_DMA_EN		0x00c
#define CAM_CTL_FMT_SEL		0x010
#define CAM_CTL_INT_EN		0x020
#define CAM_CTL_INT_STATUS	0x024
#define CAM_CTL_DMA_INT		0x028
#define CAM_CTL_SW_CTL		0x05c
#define CAM_CTL_TCM_EN		0x06c
#define IMGO_FBC		0x0f4
#define CAM_CTL_CLK_EN		0x150
#define IMGO_BASE_ADDR		0x300
#define IMGO_OFST_ADDR		0x304
#define IMGO_XSIZE		0x308
#define IMGO_YSIZE		0x30c
#define IMGO_STRIDE		0x310
#define IMGO_CON		0x314
#define IMGO_CON2		0x318
#define IMGO_CROP		0x31c
#define IMGO_ERR_STAT		0x3c4
#define TG1_SEN_MODE		0x410
#define TG1_VF_CON		0x414
#define TG1_SEN_GRAB_PXL	0x418
#define TG1_SEN_GRAB_LIN	0x41c
#define TG1_INTER_ST		0x44c

/* CAM_CTL_SW_CTL bits */
#define ISP_SW_RST_TRIG		BIT(0)
#define ISP_SW_RST_STATUS	BIT(1)
#define ISP_HW_RST		BIT(2)

/* CAM_CTL_INT_STATUS bits */
#define ISP_INT_PASS1_TG1_DON	BIT(10)
#define ISP_INT_FBC_IMGO_DONE	BIT(28)

/* SENINF offsets */
#define SENINF_TOP_CTRL		0x000
#define SENINF_TOP_MUX_CTRL	0x008
#define SENINF1_CTRL		0x100
#define SENINF1_MUX_CTRL	0x120
#define SENINF1_MUX_SIZE	0x134
#define SENINF2_CTRL		0x500
#define SENINF2_MUX_CTRL	0x520

#define DMA_BUF_SIZE		(4 * 1024 * 1024)
#define SENTINEL_BYTE		0xaa

struct mt8163_cam {
	struct device *dev;
	void __iomem *imgsys;
	void __iomem *larb2;
	void __iomem *isp;
	void __iomem *seninf;
	void __iomem *csi0;
	void __iomem *csi1;
	void *dma_cpu;
	dma_addr_t dma_addr;
	u32 dma_size;
	struct dentry *dbg;

	/* Runtime tunables */
	u32 width;
	u32 height;
	u32 stride;
	u32 fmt;
	u32 mux_ctrl;
	u32 top_mux;
	u32 csi0_lanes;
	u32 csi1_lanes;
	u32 timeout_ms;
	u32 reg_bank;
	u32 reg_off;
};

static void __iomem *cam_bank_base(struct mt8163_cam *cam, u32 bank, u32 *max_sz)
{
	switch (bank) {
	case 0:
		*max_sz = ISP_SIZE;
		return cam->isp;
	case 1:
		*max_sz = SENINF_SIZE;
		return cam->seninf;
	case 2:
		*max_sz = IMGSYS_SIZE;
		return cam->imgsys;
	case 3:
		*max_sz = LARB2_SIZE;
		return cam->larb2;
	case 4:
		*max_sz = CSI_SIZE;
		return cam->csi0;
	case 5:
		*max_sz = CSI_SIZE;
		return cam->csi1;
	default:
		*max_sz = 0;
		return NULL;
	}
}

static void mt8163_cam_init_csi(struct mt8163_cam *cam,
				void __iomem *ana, u32 sen_off, u32 lanes)
{
	u32 v, r, lane_mask;

	if (lanes < 1)
		lanes = 1;
	if (lanes > 4)
		lanes = 4;
	lane_mask = (1u << lanes) - 1u;

	/* Exact sequence from stock libcam.halsensor.so setSeninf{1,2}NCSI2 */
	v = readl(ana + 0x4c);
	writel(v & 0xfefbefbe, ana + 0x4c);
	v = readl(ana + 0x50);
	writel(v & 0xfefbefbe, ana + 0x50);

	for (r = 0x00; r <= 0x10; r += 4)
		writel(readl(ana + r) | 0x8, ana + r);

	writel(readl(ana + 0x24) | 0x1, ana + 0x24);
	udelay(30);
	writel(readl(ana + 0x20) | 0x3, ana + 0x20);
	udelay(1);

	for (r = 0x00; r <= 0x10; r += 4)
		writel(readl(ana + r) | 0x1, ana + r);

	writel(readl(cam->seninf + sen_off + 0x3d8) | 0x1f,
	       cam->seninf + sen_off + 0x3d8);
	writel(readl(cam->seninf + sen_off + 0x338) | 0x1,
	       cam->seninf + sen_off + 0x338);
	writel(0x1541, cam->seninf + sen_off + 0x33c);
	writel(readl(cam->seninf + sen_off + 0x338) | 0x4,
	       cam->seninf + sen_off + 0x338);
	msleep(5);

	writel(readl(cam->seninf + sen_off + 0x338) & ~0x1,
	       cam->seninf + sen_off + 0x338);
	writel(readl(cam->seninf + sen_off + 0x3d8) & ~0x1f,
	       cam->seninf + sen_off + 0x3d8);

	/* Select CSI2 source (SRC_SEL = 0) and enable N-lane CSI2, settle=10 */
	writel(0x00000001, cam->seninf + sen_off + 0x100);
	writel(0x00002d30 | lane_mask, cam->seninf + sen_off + 0x360);
	writel(0x000a0000, cam->seninf + sen_off + 0x364);
	writel(0x0000000f, cam->seninf + sen_off + 0x368);
	writel(0x018861e1, cam->seninf + sen_off + 0x3a0);
	writel(0x00000000, cam->seninf + sen_off + 0x3dc);
	writel(0x00000001, cam->seninf + sen_off + 0x3e4);
}

static int mt8163_cam_regs_show(struct seq_file *m, void *v)
{
	struct mt8163_cam *cam = m->private;

	seq_printf(m, "dma_addr   = %pad (size 0x%x)\n", &cam->dma_addr, cam->dma_size);
	seq_printf(m, "IMG_CG     = 0x%08x\n", readl(cam->imgsys + IMG_CG_CON));
	seq_printf(m, "TOP_CTRL   = 0x%08x  TOP_MUX = 0x%08x\n",
		   readl(cam->seninf + SENINF_TOP_CTRL),
		   readl(cam->seninf + SENINF_TOP_MUX_CTRL));
	seq_printf(m, "S1_CTRL    = 0x%08x  S1_MUX  = 0x%08x\n",
		   readl(cam->seninf + SENINF1_CTRL),
		   readl(cam->seninf + SENINF1_MUX_CTRL));
	seq_printf(m, "S2_CTRL    = 0x%08x  S2_MUX  = 0x%08x\n",
		   readl(cam->seninf + SENINF2_CTRL),
		   readl(cam->seninf + SENINF2_MUX_CTRL));
	seq_printf(m, "S1_NCSI2   : 360=%08x 368=%08x 36c=%08x 370=%08x 378=%08x\n",
		   readl(cam->seninf + 0x360), readl(cam->seninf + 0x368),
		   readl(cam->seninf + 0x36c), readl(cam->seninf + 0x370),
		   readl(cam->seninf + 0x378));
	seq_printf(m, "S2_NCSI2   : 760=%08x 768=%08x 76c=%08x 770=%08x 778=%08x\n",
		   readl(cam->seninf + 0x760), readl(cam->seninf + 0x768),
		   readl(cam->seninf + 0x76c), readl(cam->seninf + 0x770),
		   readl(cam->seninf + 0x778));
	seq_printf(m, "CSI0+0x30  = 0x%08x  CSI1+0x30 = 0x%08x\n",
		   readl(cam->csi0 + 0x30), readl(cam->csi1 + 0x30));
	seq_printf(m, "ISP_EN1    = 0x%08x  EN2     = 0x%08x  DMA_EN = 0x%08x\n",
		   readl(cam->isp + CAM_CTL_EN1), readl(cam->isp + CAM_CTL_EN2),
		   readl(cam->isp + CAM_CTL_DMA_EN));
	seq_printf(m, "ISP_FMT    = 0x%08x  INT_EN  = 0x%08x  INT_ST = 0x%08x  DMA_INT = 0x%08x\n",
		   readl(cam->isp + CAM_CTL_FMT_SEL), readl(cam->isp + CAM_CTL_INT_EN),
		   readl(cam->isp + CAM_CTL_INT_STATUS), readl(cam->isp + CAM_CTL_DMA_INT));
	seq_printf(m, "IMGO_FBC   = 0x%08x  BASE    = 0x%08x  X=%08x Y=%08x S=%08x\n",
		   readl(cam->isp + IMGO_FBC), readl(cam->isp + IMGO_BASE_ADDR),
		   readl(cam->isp + IMGO_XSIZE), readl(cam->isp + IMGO_YSIZE),
		   readl(cam->isp + IMGO_STRIDE));
	seq_printf(m, "TG1_MODE   = 0x%08x  VF_CON  = 0x%08x  PXL=%08x LIN=%08x\n",
		   readl(cam->isp + TG1_SEN_MODE), readl(cam->isp + TG1_VF_CON),
		   readl(cam->isp + TG1_SEN_GRAB_PXL), readl(cam->isp + TG1_SEN_GRAB_LIN));
	seq_printf(m, "LARB2_000  = 0x%08x  LARB2_380=%08x 384=%08x 388=%08x\n",
		   readl(cam->larb2 + 0x000), readl(cam->larb2 + 0x380),
		   readl(cam->larb2 + 0x384), readl(cam->larb2 + 0x388));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_cam_regs);

static int mt8163_cam_capture_show(struct seq_file *m, void *v)
{
	struct mt8163_cam *cam = m->private;
	u32 bytes = cam->stride * cam->height;
	u32 changed = 0, i;
	u32 int_st = 0, dma_int = 0;
	u8 *buf = cam->dma_cpu;
	unsigned long deadline;

	if (!cam->dma_cpu || bytes == 0 || bytes > cam->dma_size)
		return -EINVAL;

	/* Ungate IMGSYS and ISP internal clocks */
	writel(0xffffffff, cam->imgsys + IMG_CG_CLR);

	/* Soft-reset ISP so back-to-back IMGO captures always arm cleanly */
	writel(ISP_SW_RST_TRIG, cam->isp + CAM_CTL_SW_CTL);
	for (i = 0; i < 100; i++) {
		if (readl(cam->isp + CAM_CTL_SW_CTL) & ISP_SW_RST_STATUS)
			break;
		udelay(10);
	}
	writel(ISP_HW_RST, cam->isp + CAM_CTL_SW_CTL);
	writel(0, cam->isp + CAM_CTL_SW_CTL);

	writel(0x00000080, cam->isp + CAM_CTL_TCM_EN);
	writel(0x0001ffff, cam->isp + CAM_CTL_CLK_EN);

	/* Ensure coherent buffer is filled with sentinel */
	memset(buf, SENTINEL_BYTE, bytes);
	wmb();

	/* Configure SENINF1/2 (CSI2 SRC_SEL=0) -> SENINF1_MUX -> TG1 */
	writel(0x00000001, cam->seninf + SENINF1_CTRL);
	writel(0x00000001, cam->seninf + SENINF2_CTRL);
	writel(cam->mux_ctrl, cam->seninf + SENINF1_MUX_CTRL);
	writel(cam->top_mux, cam->seninf + SENINF_TOP_MUX_CTRL);

	/* Configure IMGO DMA to coherent physical address */
	writel(0, cam->isp + TG1_VF_CON);
	writel(0, cam->isp + CAM_CTL_DMA_EN);
	writel(0, cam->isp + CAM_CTL_EN1);
	writel(0, cam->isp + IMGO_FBC);

	writel(cam->fmt, cam->isp + CAM_CTL_FMT_SEL);
	writel((u32)cam->dma_addr, cam->isp + IMGO_BASE_ADDR);
	writel(0, cam->isp + IMGO_OFST_ADDR);
	writel(cam->stride - 1, cam->isp + IMGO_XSIZE);
	writel(cam->height - 1, cam->isp + IMGO_YSIZE);
	/* BUS_SIZE_EN=1 (bit 19), BUS_SIZE=1 (16-bit, bit 16) + byte stride */
	writel(0x00090000 | (cam->stride & 0x3fff), cam->isp + IMGO_STRIDE);
	writel(0x08000080, cam->isp + IMGO_CON);
	writel(0x00400040, cam->isp + IMGO_CON2);
	writel(0, cam->isp + IMGO_CROP);

	writel(cam->width << 16, cam->isp + TG1_SEN_GRAB_PXL);
	writel(cam->height << 16, cam->isp + TG1_SEN_GRAB_LIN);
	writel(0x00000005, cam->isp + TG1_SEN_MODE);
	writel(0xffffffff, cam->isp + CAM_CTL_INT_EN);
	/* Clear pending read-to-clear status */
	(void)readl(cam->isp + CAM_CTL_INT_STATUS);
	(void)readl(cam->isp + CAM_CTL_DMA_INT);

	/* Start IMGO DMA + TG1/PAK + VF */
	writel(0x00000001, cam->isp + CAM_CTL_DMA_EN);
	writel(0x00001001, cam->isp + CAM_CTL_EN1);
	writel(0x00001001, cam->isp + TG1_VF_CON);

	deadline = jiffies + msecs_to_jiffies(cam->timeout_ms);
	while (time_before(jiffies, deadline)) {
		int_st |= readl(cam->isp + CAM_CTL_INT_STATUS);
		dma_int |= readl(cam->isp + CAM_CTL_DMA_INT);
		if (int_st & (ISP_INT_PASS1_TG1_DON | ISP_INT_FBC_IMGO_DONE))
			break;
		msleep(10);
	}

	/* Stop VF / DMA */
	writel(0, cam->isp + TG1_VF_CON);
	writel(0, cam->isp + CAM_CTL_DMA_EN);
	writel(0, cam->isp + CAM_CTL_EN1);
	rmb();

	for (i = 0; i < bytes; i++) {
		if (buf[i] != SENTINEL_BYTE)
			changed++;
	}

	seq_printf(m, "bytes=%u changed=%u dma_addr=%pad\n",
		   bytes, changed, &cam->dma_addr);
	seq_printf(m, "INT_STATUS=0x%08x DMA_INT=0x%08x IMGO_ERR=0x%08x TG_ST=0x%08x\n",
		   int_st, dma_int, readl(cam->isp + IMGO_ERR_STAT),
		   readl(cam->isp + TG1_INTER_ST));
	seq_printf(m, "S1_368=0x%08x S2_768=0x%08x S1_120=0x%08x S1_SIZE=0x%08x TOP_MUX=0x%08x\n",
		   readl(cam->seninf + 0x368), readl(cam->seninf + 0x768),
		   readl(cam->seninf + SENINF1_MUX_CTRL),
		   readl(cam->seninf + SENINF1_MUX_SIZE),
		   readl(cam->seninf + SENINF_TOP_MUX_CTRL));
	seq_printf(m, "first16: %16ph\n", buf);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt8163_cam_capture);

static ssize_t mt8163_cam_frame_read(struct file *file, char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct mt8163_cam *cam = file->private_data;
	u32 bytes = min_t(u32, cam->stride * cam->height, cam->dma_size);

	if (!cam->dma_cpu)
		return -ENOMEM;

	return simple_read_from_buffer(ubuf, count, ppos, cam->dma_cpu, bytes);
}

static const struct file_operations mt8163_cam_frame_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = mt8163_cam_frame_read,
	.llseek = default_llseek,
};

static int seninf_init_set(void *data, u64 val)
{
	struct mt8163_cam *cam = data;

	if (val) {
		writel(0xffffffff, cam->imgsys + IMG_CG_CLR);
		mt8163_cam_init_csi(cam, cam->csi0, 0x000, cam->csi0_lanes);
		mt8163_cam_init_csi(cam, cam->csi1, 0x400, cam->csi1_lanes);
	}
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(seninf_init_fops, NULL, seninf_init_set, "%llu\n");

static int reg_val_get(void *data, u64 *val)
{
	struct mt8163_cam *cam = data;
	u32 max_sz;
	void __iomem *base = cam_bank_base(cam, cam->reg_bank, &max_sz);

	if (!base || (cam->reg_off & 3) || cam->reg_off >= max_sz)
		return -EINVAL;
	*val = readl(base + cam->reg_off);
	return 0;
}

static int reg_val_set(void *data, u64 val)
{
	struct mt8163_cam *cam = data;
	u32 max_sz;
	void __iomem *base = cam_bank_base(cam, cam->reg_bank, &max_sz);

	if (!base || (cam->reg_off & 3) || cam->reg_off >= max_sz)
		return -EINVAL;
	writel((u32)val, base + cam->reg_off);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(reg_val_fops, reg_val_get, reg_val_set, "0x%08llx\n");

static int mt8163_cam_probe(struct platform_device *pdev)
{
	struct mt8163_cam *cam;
	int ret;

	cam = devm_kzalloc(&pdev->dev, sizeof(*cam), GFP_KERNEL);
	if (!cam)
		return -ENOMEM;

	cam->dev = &pdev->dev;
	cam->width = 1600;
	cam->height = 1200;
	cam->stride = 3200;
	cam->fmt = 0x00000001;
	cam->mux_ctrl = 0x9eff0080;
	cam->top_mux = 0x00003201;
	cam->csi0_lanes = 2;
	cam->csi1_lanes = 1;
	cam->timeout_ms = 1000;

	cam->imgsys = devm_ioremap(&pdev->dev, IMGSYS_BASE, IMGSYS_SIZE);
	cam->larb2 = devm_ioremap(&pdev->dev, LARB2_BASE, LARB2_SIZE);
	cam->isp = devm_ioremap(&pdev->dev, ISP_BASE, ISP_SIZE);
	cam->seninf = devm_ioremap(&pdev->dev, SENINF_BASE, SENINF_SIZE);
	cam->csi0 = devm_ioremap(&pdev->dev, CSI0_BASE, CSI_SIZE);
	cam->csi1 = devm_ioremap(&pdev->dev, CSI1_BASE, CSI_SIZE);
	if (!cam->imgsys || !cam->larb2 || !cam->isp ||
	    !cam->seninf || !cam->csi0 || !cam->csi1)
		return -ENOMEM;

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	{
		static const u32 try_sizes[] = {
			DMA_BUF_SIZE, 2 * 1024 * 1024, 1 * 1024 * 1024, 512 * 1024
		};
		int i;

		for (i = 0; i < ARRAY_SIZE(try_sizes); i++) {
			cam->dma_cpu = dmam_alloc_coherent(&pdev->dev,
							   try_sizes[i],
							   &cam->dma_addr,
							   GFP_KERNEL);
			if (cam->dma_cpu) {
				cam->dma_size = try_sizes[i];
				break;
			}
		}
		if (!cam->dma_cpu)
			dev_warn(&pdev->dev, "dma coherent alloc failed; capture disabled\n");
	}

	cam->dbg = debugfs_create_dir("mt8163-cam", NULL);
	debugfs_create_file("regs", 0444, cam->dbg, cam, &mt8163_cam_regs_fops);
	debugfs_create_file("capture", 0444, cam->dbg, cam, &mt8163_cam_capture_fops);
	debugfs_create_file("frame", 0444, cam->dbg, cam, &mt8163_cam_frame_fops);
	debugfs_create_file("seninf_init", 0200, cam->dbg, cam, &seninf_init_fops);
	debugfs_create_file("reg_val", 0644, cam->dbg, cam, &reg_val_fops);
	debugfs_create_x32("reg_bank", 0644, cam->dbg, &cam->reg_bank);
	debugfs_create_x32("reg_off", 0644, cam->dbg, &cam->reg_off);
	debugfs_create_u32("width", 0644, cam->dbg, &cam->width);
	debugfs_create_u32("height", 0644, cam->dbg, &cam->height);
	debugfs_create_u32("stride", 0644, cam->dbg, &cam->stride);
	debugfs_create_x32("fmt", 0644, cam->dbg, &cam->fmt);
	debugfs_create_x32("mux_ctrl", 0644, cam->dbg, &cam->mux_ctrl);
	debugfs_create_x32("top_mux", 0644, cam->dbg, &cam->top_mux);
	debugfs_create_u32("csi0_lanes", 0644, cam->dbg, &cam->csi0_lanes);
	debugfs_create_u32("csi1_lanes", 0644, cam->dbg, &cam->csi1_lanes);
	debugfs_create_u32("timeout_ms", 0644, cam->dbg, &cam->timeout_ms);

	platform_set_drvdata(pdev, cam);
	dev_info(&pdev->dev, "mt8163-cam debugfs ready, dma_addr=%pad\n",
		 &cam->dma_addr);
	return 0;
}

static void mt8163_cam_remove(struct platform_device *pdev)
{
	struct mt8163_cam *cam = platform_get_drvdata(pdev);

	debugfs_remove_recursive(cam->dbg);
}

static const struct of_device_id mt8163_cam_of_match[] = {
	{ .compatible = "mediatek,mt8163-cam-debug" },
	{}
};
MODULE_DEVICE_TABLE(of, mt8163_cam_of_match);

static struct platform_driver mt8163_cam_driver = {
	.probe = mt8163_cam_probe,
	.remove = mt8163_cam_remove,
	.driver = {
		.name = "mt8163-cam",
		.of_match_table = mt8163_cam_of_match,
	},
};
module_platform_driver(mt8163_cam_driver);

MODULE_DESCRIPTION("Minimal MediaTek MT8163 camera/SENINF/IMGO bring-up driver");
MODULE_LICENSE("GPL");
