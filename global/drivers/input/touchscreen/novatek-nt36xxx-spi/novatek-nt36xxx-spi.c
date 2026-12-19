// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal Novatek NT36xxx SPI touchscreen driver (NT36525 / NT36525B / NT36672A)
 * for mainline bring-up (derived from the vendor nt36xxx_spi protocol).
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#define NVT_SPI_WRITE_MASK(a)		((a) | 0x80)
#define NVT_SPI_READ_MASK(a)		((a) & 0x7F)
#define NVT_DUMMY_BYTES			1
#define NVT_TRANSFER_LEN		4096
#define NVT_POINT_DATA_LEN		65
#define NVT_MAX_TOUCHES			10
#define NVT_TOUCH_FORCE_MAX		1000
#define NVT_ENG_RST_ADDR		0x7FFF80

#define EVENT_MAP_HOST_CMD		0x50
#define EVENT_MAP_RESET_COMPLETE	0x60
#define EVENT_MAP_FWINFO		0x78
#define EVENT_MAP_PROJECTID		0x9A

#define RESET_STATE_INIT		0xA0
#define RESET_STATE_MAX			0xAF

#define NVT_FW_RETRY_DELAY_MS		500
#define NVT_FW_MAX_RETRIES		40

struct nvt_mem_map {
	u32 event_buf_addr;
	u32 boot_rdy_addr;
	u32 por_cd_addr;
	u32 ilm_length_addr;
	u32 dlm_length_addr;
	u32 ilm_des_addr;
	u32 dlm_des_addr;
	u32 g_ilm_checksum_addr;
	u32 g_dlm_checksum_addr;
	u32 r_ilm_checksum_addr;
	u32 bld_crc_en_addr;
};

struct nvt_bin_map {
	u32 bin_addr;
	u32 sram_addr;
	u32 size;
	u32 crc;
};

struct nvt_spi_ts {
	struct spi_device *spi;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct mutex xbuf_lock;
	struct delayed_work fwu_work;
	const struct nvt_mem_map *mmap;
	const char *fw_name;
	u32 swrst_n8_addr;
	u32 spi_rd_fast_addr;
	u32 abs_x_max;
	u32 abs_y_max;
	u8 hw_crc;
	u8 fw_retries;
	bool fw_loaded;
	bool irq_enabled;
	u8 *xbuf;
	u8 *rbuf;
};

static const struct nvt_mem_map nt36525_mmap = {
	.event_buf_addr		= 0x11A00,
	.boot_rdy_addr		= 0x1F141,
	.por_cd_addr		= 0x1F61C,
	.r_ilm_checksum_addr	= 0x1BF00,
};

static const struct nvt_mem_map nt36672a_mmap = {
	.event_buf_addr		= 0x21C00,
	.boot_rdy_addr		= 0x3F10D,
	.ilm_length_addr	= 0x3F118,
	.dlm_length_addr	= 0x3F130,
	.ilm_des_addr		= 0x3F128,
	.dlm_des_addr		= 0x3F12C,
	.g_ilm_checksum_addr	= 0x3F100,
	.g_dlm_checksum_addr	= 0x3F104,
	.r_ilm_checksum_addr	= 0x3F120,
	.bld_crc_en_addr	= 0x3F30E,
};

static int nvt_spi_read(struct nvt_spi_ts *ts, u8 *buf, size_t len)
{
	struct spi_transfer t = {};
	struct spi_message m;
	int ret, retry;

	mutex_lock(&ts->xbuf_lock);
	buf[0] = NVT_SPI_READ_MASK(buf[0]);
	ts->xbuf[0] = buf[0];
	memset(ts->xbuf + 1, 0, len - 1 + NVT_DUMMY_BYTES);

	t.tx_buf = ts->xbuf;
	t.rx_buf = ts->rbuf;
	t.len = len + NVT_DUMMY_BYTES;
	spi_message_init(&m);
	spi_message_add_tail(&t, &m);

	for (retry = 0; retry < 5; retry++) {
		ret = spi_sync(ts->spi, &m);
		if (!ret)
			break;
	}
	if (!ret)
		memcpy(buf + 1, ts->rbuf + 2, len - 1);

	mutex_unlock(&ts->xbuf_lock);
	return ret;
}

static int nvt_spi_write(struct nvt_spi_ts *ts, u8 *buf, size_t len)
{
	struct spi_transfer t = {};
	struct spi_message m;
	int ret, retry;

	mutex_lock(&ts->xbuf_lock);
	buf[0] = NVT_SPI_WRITE_MASK(buf[0]);
	memcpy(ts->xbuf, buf, len);

	t.tx_buf = ts->xbuf;
	t.len = len;
	spi_message_init(&m);
	spi_message_add_tail(&t, &m);

	for (retry = 0; retry < 5; retry++) {
		ret = spi_sync(ts->spi, &m);
		if (!ret)
			break;
	}

	mutex_unlock(&ts->xbuf_lock);
	return ret;
}

static int nvt_set_page(struct nvt_spi_ts *ts, u32 addr)
{
	u8 buf[3] = {
		0xFF,
		(addr >> 15) & 0xFF,
		(addr >> 7) & 0xFF,
	};

	return nvt_spi_write(ts, buf, sizeof(buf));
}

static int nvt_write_addr(struct nvt_spi_ts *ts, u32 addr, u8 data)
{
	u8 buf[2];
	int ret;

	ret = nvt_set_page(ts, addr);
	if (ret)
		return ret;

	buf[0] = addr & 0x7F;
	buf[1] = data;
	return nvt_spi_write(ts, buf, sizeof(buf));
}

static void nvt_eng_reset(struct nvt_spi_ts *ts)
{
	nvt_write_addr(ts, NVT_ENG_RST_ADDR, 0x5A);
	mdelay(1);
}

static void nvt_bootloader_reset(struct nvt_spi_ts *ts)
{
	nvt_write_addr(ts, ts->swrst_n8_addr, 0x69);
	mdelay(5);
	if (ts->spi_rd_fast_addr)
		nvt_write_addr(ts, ts->spi_rd_fast_addr, 0x00);
}

static void nvt_boot_ready(struct nvt_spi_ts *ts)
{
	nvt_write_addr(ts, ts->mmap->boot_rdy_addr, 1);
	mdelay(5);
	if (!ts->hw_crc) {
		nvt_write_addr(ts, ts->mmap->boot_rdy_addr, 0);
		nvt_write_addr(ts, ts->mmap->por_cd_addr, 0xA0);
	}
}

static u32 nvt_checksum(const u8 *data, size_t len)
{
	u32 sum = 0;
	size_t i;

	for (i = 0; i < len + 1; i++)
		sum += data[i];
	sum += len;
	return ~sum + 1;
}

static int nvt_check_chip_id(struct nvt_spi_ts *ts)
{
	u8 buf[7] = {};
	int retry;

	for (retry = 0; retry < 5; retry++) {
		if (retry > 0)
			nvt_bootloader_reset(ts);
		nvt_set_page(ts, 0x1F64E);
		memset(buf, 0, sizeof(buf));
		buf[0] = 0x4E;
		if (nvt_spi_read(ts, buf, sizeof(buf)))
			continue;

		dev_info(&ts->spi->dev,
			 "chip id bytes: %02x %02x %02x %02x %02x %02x (raw: %02x %02x)\n",
			 buf[1], buf[2], buf[3], buf[4], buf[5], buf[6],
			 ts->rbuf[0], ts->rbuf[1]);

		if (buf[4] == 0x25 && buf[5] == 0x65 && buf[6] == 0x03) {
			if (buf[1] == 0x0B) {
				ts->mmap = &nt36672a_mmap;
				ts->hw_crc = 1;
			} else {
				ts->mmap = &nt36525_mmap;
				ts->hw_crc = 0;
			}
			return 0;
		}
		if (buf[4] == 0x72 && buf[5] == 0x66 && buf[6] == 0x03) {
			ts->mmap = &nt36672a_mmap;
			ts->hw_crc = 1;
			return 0;
		}
	}

	return -ENODEV;
}

static int nvt_check_fw_reset_state(struct nvt_spi_ts *ts)
{
	u8 buf[6];
	int retry;

	for (retry = 0; retry < 50; retry++) {
		nvt_set_page(ts, ts->mmap->event_buf_addr | EVENT_MAP_RESET_COMPLETE);
		memset(buf, 0, sizeof(buf));
		buf[0] = EVENT_MAP_RESET_COMPLETE;
		if (!nvt_spi_read(ts, buf, sizeof(buf))) {
			if (buf[1] >= RESET_STATE_INIT && buf[1] <= RESET_STATE_MAX)
				return 0;
		}
		usleep_range(10000, 11000);
	}

	dev_err(&ts->spi->dev, "reset state timeout (last=0x%02x)\n", buf[1]);
	return -ETIMEDOUT;
}

static int nvt_parse_bin_header(struct nvt_spi_ts *ts, const u8 *fw, size_t fwsize,
				struct nvt_bin_map **out_map, u32 *out_part)
{
	u32 end, pos, i, part;
	u8 info_sec = 0, ovly_info, ovly_sec;
	struct nvt_bin_map *map;

	if (fwsize < 0x40)
		return -EINVAL;

	end = get_unaligned_le32(fw);
	for (pos = 0x30; pos < end; pos += 0x10)
		info_sec++;

	ovly_info = (fw[0x28] & 0x10) >> 4;
	ovly_sec = ovly_info ? (fw[0x28] & 0x0F) : 0;
	part = 2 + ovly_sec + info_sec;

	map = kcalloc(part + 1, sizeof(*map), GFP_KERNEL);
	if (!map)
		return -ENOMEM;

	for (i = 0; i < part; i++) {
		if (i < 2) {
			map[i].bin_addr = get_unaligned_le32(fw + i * 12);
			map[i].sram_addr = get_unaligned_le32(fw + 4 + i * 12);
			map[i].size = get_unaligned_le32(fw + 8 + i * 12);
			if (ts->hw_crc) {
				map[i].crc = get_unaligned_le32(fw + 0x18 + i * 4);
			} else if (map[i].bin_addr + map[i].size < fwsize) {
				map[i].crc = nvt_checksum(fw + map[i].bin_addr, map[i].size);
			} else {
				kfree(map);
				return -EINVAL;
			}
		} else if (i < 2 + info_sec) {
			pos = 0x30 + 0x10 * (i - 2);
			if (pos + 16 > fwsize) {
				kfree(map);
				return -EINVAL;
			}
			map[i].sram_addr = get_unaligned_le32(fw + pos);
			map[i].size = get_unaligned_le32(fw + pos + 4);
			map[i].bin_addr = get_unaligned_le32(fw + pos + 8);
			if (ts->hw_crc) {
				map[i].crc = get_unaligned_le32(fw + pos + 12);
			} else if (map[i].bin_addr + map[i].size < fwsize) {
				map[i].crc = nvt_checksum(fw + map[i].bin_addr, map[i].size);
			} else {
				kfree(map);
				return -EINVAL;
			}
		} else {
			pos = map[1].bin_addr + 0x10 * (i - 2 - info_sec);
			if (pos + 16 > fwsize) {
				kfree(map);
				return -EINVAL;
			}
			map[i].sram_addr = get_unaligned_le32(fw + pos);
			map[i].size = get_unaligned_le32(fw + pos + 4);
			map[i].bin_addr = get_unaligned_le32(fw + pos + 8);
			if (ts->hw_crc) {
				map[i].crc = get_unaligned_le32(fw + pos + 12);
			} else if (map[i].bin_addr + map[i].size < fwsize) {
				map[i].crc = nvt_checksum(fw + map[i].bin_addr, map[i].size);
			} else {
				kfree(map);
				return -EINVAL;
			}
		}
	}

	*out_map = map;
	*out_part = part;
	return 0;
}

static int nvt_write_sram(struct nvt_spi_ts *ts, const u8 *fw,
			  u32 sram_addr, u32 size, u32 bin_addr)
{
	u8 *chunk;
	int ret = 0;

	chunk = kmalloc(NVT_TRANSFER_LEN + 1, GFP_KERNEL);
	if (!chunk)
		return -ENOMEM;

	while (size) {
		u32 len = min_t(u32, size, NVT_TRANSFER_LEN);

		ret = nvt_set_page(ts, sram_addr);
		if (ret)
			break;
		chunk[0] = sram_addr & 0x7F;
		memcpy(chunk + 1, fw + bin_addr, len);
		ret = nvt_spi_write(ts, chunk, len + 1);
		if (ret)
			break;

		sram_addr += len;
		bin_addr += len;
		size -= len;
	}

	kfree(chunk);
	return ret;
}

static int nvt_check_fw_checksum(struct nvt_spi_ts *ts,
				 const struct nvt_bin_map *map, u32 part)
{
	u32 len = part * 4, i;
	u8 *buf;
	int ret;

	buf = kzalloc(len + 1, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	nvt_set_page(ts, ts->mmap->r_ilm_checksum_addr);
	buf[0] = ts->mmap->r_ilm_checksum_addr & 0x7F;
	ret = nvt_spi_read(ts, buf, len + 1);
	if (ret) {
		kfree(buf);
		return ret;
	}

	for (i = 0; i < part; i++) {
		u32 fw_crc;

		if (!map[i].size)
			continue;
		fw_crc = get_unaligned_le32(buf + 1 + i * 4);
		if (map[i].crc != fw_crc) {
			dev_err(&ts->spi->dev,
				"fw crc mismatch [%u]: bin=0x%08x fw=0x%08x\n",
				i, map[i].crc, fw_crc);
			kfree(buf);
			return -EILSEQ;
		}
	}

	kfree(buf);
	return 0;
}

static void nvt_set_bld_crc_bank(struct nvt_spi_ts *ts,
				 u32 des_addr, u32 sram_addr,
				 u32 len_addr, u32 size,
				 u32 g_csum_addr, u32 crc)
{
	u8 buf[5];

	nvt_set_page(ts, des_addr);
	buf[0] = des_addr & 0x7F;
	buf[1] = sram_addr & 0xFF;
	buf[2] = (sram_addr >> 8) & 0xFF;
	buf[3] = (sram_addr >> 16) & 0xFF;
	nvt_spi_write(ts, buf, 4);

	buf[0] = len_addr & 0x7F;
	buf[1] = size & 0xFF;
	buf[2] = (size >> 8) & 0xFF;
	nvt_spi_write(ts, buf, 3);

	buf[0] = g_csum_addr & 0x7F;
	buf[1] = crc & 0xFF;
	buf[2] = (crc >> 8) & 0xFF;
	buf[3] = (crc >> 16) & 0xFF;
	buf[4] = (crc >> 24) & 0xFF;
	nvt_spi_write(ts, buf, 5);
}

static void nvt_bld_crc_enable(struct nvt_spi_ts *ts)
{
	u8 buf[2];

	nvt_set_page(ts, ts->mmap->bld_crc_en_addr);
	buf[0] = ts->mmap->bld_crc_en_addr & 0x7F;
	buf[1] = 0xFF;
	nvt_spi_read(ts, buf, 2);

	buf[0] = ts->mmap->bld_crc_en_addr & 0x7F;
	buf[1] |= BIT(7);
	nvt_spi_write(ts, buf, 2);
}

static void nvt_fw_crc_enable(struct nvt_spi_ts *ts)
{
	u8 buf[2];

	nvt_set_page(ts, ts->mmap->event_buf_addr);
	buf[0] = EVENT_MAP_RESET_COMPLETE & 0x7F;
	buf[1] = 0x00;
	nvt_spi_write(ts, buf, 2);

	buf[0] = EVENT_MAP_HOST_CMD & 0x7F;
	buf[1] = 0xAE;
	nvt_spi_write(ts, buf, 2);
}

static int nvt_download_firmware(struct nvt_spi_ts *ts, const struct firmware *fw)
{
	struct nvt_bin_map *map = NULL;
	u32 part = 0, i;
	int ret, retry;

	ret = nvt_parse_bin_header(ts, fw->data, fw->size, &map, &part);
	if (ret)
		return ret;

	for (retry = 0; retry < 3; retry++) {
		if (!ts->hw_crc) {
			if (ts->reset_gpio) {
				gpiod_set_value_cansleep(ts->reset_gpio, 1);
				msleep(1);
			}
			nvt_eng_reset(ts);
			if (ts->reset_gpio) {
				gpiod_set_value_cansleep(ts->reset_gpio, 0);
				msleep(10);
			} else {
				msleep(10);
			}
		}
		nvt_bootloader_reset(ts);
		if (!ts->hw_crc)
			nvt_write_addr(ts, ts->mmap->event_buf_addr | EVENT_MAP_RESET_COMPLETE, 0x00);

		ret = 0;
		for (i = 0; i < part; i++) {
			if (!map[i].size)
				continue;
			if (map[i].bin_addr + map[i].size + 1 > fw->size) {
				ret = -EINVAL;
				break;
			}
			ret = nvt_write_sram(ts, fw->data, map[i].sram_addr,
					     map[i].size + 1, map[i].bin_addr);
			if (ret)
				break;
		}
		if (ret)
			continue;

		if (ts->hw_crc) {
			nvt_set_bld_crc_bank(ts, ts->mmap->ilm_des_addr, map[0].sram_addr,
					     ts->mmap->ilm_length_addr, map[0].size,
					     ts->mmap->g_ilm_checksum_addr, map[0].crc);
			nvt_set_bld_crc_bank(ts, ts->mmap->dlm_des_addr, map[1].sram_addr,
					     ts->mmap->dlm_length_addr, map[1].size,
					     ts->mmap->g_dlm_checksum_addr, map[1].crc);
			nvt_bld_crc_enable(ts);
			nvt_fw_crc_enable(ts);
		}

		nvt_boot_ready(ts);
		ret = nvt_check_fw_reset_state(ts);
		if (ret)
			continue;

		if (!ts->hw_crc) {
			ret = nvt_check_fw_checksum(ts, map, part);
			if (ret)
				continue;
		}
		break;
	}

	kfree(map);
	return ret;
}

static void nvt_log_fw_info(struct nvt_spi_ts *ts)
{
	u8 buf[17] = {};
	u16 pid;

	nvt_set_page(ts, ts->mmap->event_buf_addr | EVENT_MAP_FWINFO);
	buf[0] = EVENT_MAP_FWINFO;
	if (!nvt_spi_read(ts, buf, sizeof(buf))) {
		dev_info(&ts->spi->dev, "fw_ver=0x%02x x_max=%u y_max=%u\n",
			 buf[1], (buf[5] << 8) | buf[6], (buf[7] << 8) | buf[8]);
	}

	nvt_set_page(ts, ts->mmap->event_buf_addr | EVENT_MAP_PROJECTID);
	buf[0] = EVENT_MAP_PROJECTID;
	buf[1] = 0;
	buf[2] = 0;
	if (!nvt_spi_read(ts, buf, 3)) {
		pid = (buf[2] << 8) | buf[1];
		dev_info(&ts->spi->dev, "PID=%04X\n", pid);
	}
	nvt_set_page(ts, ts->mmap->event_buf_addr);
}

static void nvt_fwu_work_fn(struct work_struct *work)
{
	struct nvt_spi_ts *ts = container_of(work, struct nvt_spi_ts, fwu_work.work);
	const struct firmware *fw = NULL;
	int ret;

	if (!ts->mmap) {
		if (ts->reset_gpio) {
			gpiod_set_value_cansleep(ts->reset_gpio, 1);
			msleep(20);
		}
		nvt_eng_reset(ts);
		if (ts->reset_gpio) {
			gpiod_set_value_cansleep(ts->reset_gpio, 0);
			msleep(20);
		} else {
			msleep(10);
		}
		ret = nvt_check_chip_id(ts);
		if (ret) {
			if (ts->fw_retries++ < NVT_FW_MAX_RETRIES) {
				schedule_delayed_work(&ts->fwu_work,
						      msecs_to_jiffies(NVT_FW_RETRY_DELAY_MS));
			} else {
				dev_err(&ts->spi->dev,
					"NT36xxx chip not identified (%d)\n", ret);
			}
			return;
		}
	}

	ret = request_firmware_direct(&fw, ts->fw_name, &ts->spi->dev);
	if (ret) {
		if (ts->fw_retries++ < NVT_FW_MAX_RETRIES) {
			schedule_delayed_work(&ts->fwu_work,
					      msecs_to_jiffies(NVT_FW_RETRY_DELAY_MS));
		} else {
			dev_err(&ts->spi->dev, "failed to load %s: %d\n",
				ts->fw_name, ret);
		}
		return;
	}

	ret = nvt_download_firmware(ts, fw);
	release_firmware(fw);
	if (ret) {
		dev_err(&ts->spi->dev, "firmware download failed: %d\n", ret);
		return;
	}

	ts->fw_loaded = true;
	nvt_log_fw_info(ts);
	if (!ts->irq_enabled) {
		enable_irq(ts->spi->irq);
		ts->irq_enabled = true;
	}
	dev_info(&ts->spi->dev, "firmware %s loaded and ready\n", ts->fw_name);
}

static irqreturn_t nvt_spi_irq_handler(int irq, void *dev_id)
{
	struct nvt_spi_ts *ts = dev_id;
	u8 data[NVT_POINT_DATA_LEN + 1] = {};
	bool pressed[NVT_MAX_TOUCHES] = {};
	int i, finger_cnt = 0;

	if (!ts->fw_loaded)
		return IRQ_HANDLED;

	if (nvt_spi_read(ts, data, sizeof(data)))
		return IRQ_HANDLED;

	for (i = 0; i < NVT_MAX_TOUCHES; i++) {
		int pos = 1 + 6 * i;
		u8 id = data[pos] >> 3;
		u8 state = data[pos] & 0x07;
		u32 x, y, w, p;

		if (id == 0 || id > NVT_MAX_TOUCHES)
			continue;
		if (state != 1 && state != 2)
			continue;

		x = (data[pos + 1] << 4) | (data[pos + 3] >> 4);
		y = (data[pos + 2] << 4) | (data[pos + 3] & 0x0F);
		if (x > ts->abs_x_max || y > ts->abs_y_max)
			continue;

		w = data[pos + 4] ? data[pos + 4] : 1;
		if (i < 2)
			p = data[pos + 5] + (data[63 + i] << 8);
		else
			p = data[pos + 5];
		p = clamp_t(u32, p ? p : 1, 1, NVT_TOUCH_FORCE_MAX);

		pressed[id - 1] = true;
		input_mt_slot(ts->input, id - 1);
		input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, true);
		input_report_abs(ts->input, ABS_MT_POSITION_X, x);
		input_report_abs(ts->input, ABS_MT_POSITION_Y, y);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, w);
		input_report_abs(ts->input, ABS_MT_PRESSURE, p);
		finger_cnt++;
	}

	for (i = 0; i < NVT_MAX_TOUCHES; i++) {
		if (!pressed[i]) {
			input_mt_slot(ts->input, i);
			input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(ts->input, MT_TOOL_FINGER, false);
		}
	}

	input_report_key(ts->input, BTN_TOUCH, finger_cnt > 0);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

static int nvt_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct nvt_spi_ts *ts;
	int ret;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	ts->xbuf = devm_kzalloc(dev, NVT_TRANSFER_LEN + 1 + NVT_DUMMY_BYTES, GFP_KERNEL);
	ts->rbuf = devm_kzalloc(dev, NVT_TRANSFER_LEN + 1 + NVT_DUMMY_BYTES, GFP_KERNEL);
	if (!ts->xbuf || !ts->rbuf)
		return -ENOMEM;

	ts->spi = spi;
	mutex_init(&ts->xbuf_lock);
	INIT_DELAYED_WORK(&ts->fwu_work, nvt_fwu_work_fn);
	spi_set_drvdata(spi, ts);

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	ts->swrst_n8_addr = 0x3F0FE;
	ts->spi_rd_fast_addr = 0x3F310;
	ts->fw_name = "novatek_ts_truly_fw.bin";
	ts->abs_x_max = 720;
	ts->abs_y_max = 1600;

	device_property_read_u32(dev, "novatek,swrst-n8-addr", &ts->swrst_n8_addr);
	device_property_read_u32(dev, "novatek,spi-rd-fast-addr", &ts->spi_rd_fast_addr);
	device_property_read_string(dev, "firmware-name", &ts->fw_name);
	device_property_read_u32(dev, "touchscreen-size-x", &ts->abs_x_max);
	device_property_read_u32(dev, "touchscreen-size-y", &ts->abs_y_max);

	ts->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(ts->reset_gpio))
		return PTR_ERR(ts->reset_gpio);

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;

	ts->input->name = "NVTCapacitiveTouchScreen";
	ts->input->id.bustype = BUS_SPI;
	ts->input->dev.parent = dev;

	input_set_capability(ts->input, EV_KEY, BTN_TOUCH);
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, ts->abs_x_max, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, ts->abs_y_max, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_PRESSURE, 0, NVT_TOUCH_FORCE_MAX, 0, 0);
	__set_bit(INPUT_PROP_DIRECT, ts->input->propbit);

	ret = input_mt_init_slots(ts->input, NVT_MAX_TOUCHES, INPUT_MT_DIRECT);
	if (ret)
		return ret;

	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, spi->irq, NULL, nvt_spi_irq_handler,
					IRQF_ONESHOT | IRQF_NO_AUTOEN,
					"NVT-ts", ts);
	if (ret)
		return ret;

	schedule_delayed_work(&ts->fwu_work, msecs_to_jiffies(NVT_FW_RETRY_DELAY_MS));
	return 0;
}

static void nvt_spi_remove(struct spi_device *spi)
{
	struct nvt_spi_ts *ts = spi_get_drvdata(spi);

	cancel_delayed_work_sync(&ts->fwu_work);
}

static const struct spi_device_id nvt_spi_id_table[] = {
	{ "nt36xxx-spi", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, nvt_spi_id_table);

static const struct of_device_id nvt_spi_of_match[] = {
	{ .compatible = "novatek,nt36xxx-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, nvt_spi_of_match);

static struct spi_driver nvt_spi_driver = {
	.driver = {
		.name = "novatek-nt36xxx-spi",
		.of_match_table = nvt_spi_of_match,
	},
	.id_table = nvt_spi_id_table,
	.probe = nvt_spi_probe,
	.remove = nvt_spi_remove,
};
module_spi_driver(nvt_spi_driver);

MODULE_DESCRIPTION("Novatek NT36xxx SPI touchscreen driver");
MODULE_LICENSE("GPL");
