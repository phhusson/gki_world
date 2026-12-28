// SPDX-License-Identifier: GPL-2.0-only
/*
 * Interrupt-driven MediaTek MT8163 keypad controller driver.
 *
 * Reads active-low key states from KP_MEM1..KP_MEM5 (72-bit bitmap, 9 cols
 * per register across 8 rows) on edge IRQ and reports keys from the DT
 * matrix-keypad `linux,keymap` property. Zero polling when idle.
 */

#include <linux/input.h>
#include <linux/input/matrix_keypad.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define KP_STA			0x00
#define KP_MEM1			0x04
#define KP_MEM_REGS		5
#define KP_DEBOUNCE		0x18
#define KP_EN			0x24

#define KP_DEFAULT_ROWS		8
#define KP_DEFAULT_COLS		9
#define KP_ROW_SHIFT		4 /* get_count_order(KP_DEFAULT_COLS) */
#define KP_MAX_KEYS		(KP_DEFAULT_ROWS << KP_ROW_SHIFT)

struct mt8163_kpd {
	struct device *dev;
	void __iomem *base;
	struct input_dev *input;
	u16 mem_state[KP_MEM_REGS];
	unsigned short keycodes[KP_MAX_KEYS];
};

static irqreturn_t mt8163_kpd_irq(int irq, void *data)
{
	struct mt8163_kpd *kpd = data;
	bool changed = false;
	int i, bit;

	(void)readl_relaxed(kpd->base + KP_STA);

	for (i = 0; i < KP_MEM_REGS; i++) {
		u16 cur = readl_relaxed(kpd->base + KP_MEM1 + i * 4) & 0xffff;
		u16 prev = kpd->mem_state[i];
		u16 diff = cur ^ prev;

		if (!diff)
			continue;

		kpd->mem_state[i] = cur;
		for (bit = 0; bit < 16; bit++) {
			int kidx = i * 16 + bit;
			int row, col, code_idx;

			if (!(diff & BIT(bit)) ||
			    kidx >= KP_DEFAULT_ROWS * KP_DEFAULT_COLS)
				continue;

			row = kidx / KP_DEFAULT_COLS;
			col = kidx % KP_DEFAULT_COLS;
			code_idx = MATRIX_SCAN_CODE(row, col, KP_ROW_SHIFT);
			if (!kpd->keycodes[code_idx])
				continue;

			input_report_key(kpd->input, kpd->keycodes[code_idx],
					 !(cur & BIT(bit)));
			changed = true;
		}
	}

	if (changed)
		input_sync(kpd->input);

	return IRQ_HANDLED;
}

static int mt8163_kpd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt8163_kpd *kpd;
	u32 debounce = 0;
	int irq, i, ret;

	kpd = devm_kzalloc(dev, sizeof(*kpd), GFP_KERNEL);
	if (!kpd)
		return -ENOMEM;

	kpd->dev = dev;
	kpd->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(kpd->base))
		return PTR_ERR(kpd->base);

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	kpd->input = devm_input_allocate_device(dev);
	if (!kpd->input)
		return -ENOMEM;

	kpd->input->name = "mt8163-kpd";
	kpd->input->phys = "mt8163-kpd/input0";
	kpd->input->id.bustype = BUS_HOST;
	kpd->input->keycode = kpd->keycodes;
	kpd->input->keycodesize = sizeof(kpd->keycodes[0]);
	kpd->input->keycodemax = KP_MAX_KEYS;

	ret = matrix_keypad_build_keymap(NULL, NULL,
					 KP_DEFAULT_ROWS, KP_DEFAULT_COLS,
					 kpd->keycodes, kpd->input);
	if (ret)
		return ret;

	if (!of_property_read_u32(dev->of_node, "mediatek,kpd-key-debounce",
				  &debounce))
		writel_relaxed(debounce, kpd->base + KP_DEBOUNCE);

	for (i = 0; i < KP_MEM_REGS; i++)
		kpd->mem_state[i] = readl_relaxed(kpd->base + KP_MEM1 + i * 4) & 0xffff;

	ret = devm_request_irq(dev, irq, mt8163_kpd_irq, 0,
			       dev_name(dev), kpd);
	if (ret)
		return ret;

	ret = input_register_device(kpd->input);
	if (ret)
		return ret;

	writel_relaxed(1, kpd->base + KP_EN);
	return 0;
}

static const struct of_device_id mt8163_kpd_of_match[] = {
	{ .compatible = "mediatek,mt8163-keypad" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt8163_kpd_of_match);

static struct platform_driver mt8163_kpd_driver = {
	.probe = mt8163_kpd_probe,
	.driver = {
		.name = "mt8163-kpd",
		.of_match_table = mt8163_kpd_of_match,
	},
};
module_platform_driver(mt8163_kpd_driver);

MODULE_DESCRIPTION("MediaTek MT8163 keypad driver");
MODULE_LICENSE("GPL");
