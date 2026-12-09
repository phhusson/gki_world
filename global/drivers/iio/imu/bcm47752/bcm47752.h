/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Broadcom BCM47752 GNSS receiver with sensor hub.
 *
 * The hub speaks the Broadcom Bridge Driver (BBD) transport over SPI: an SSI
 * frame carries a byte stream of Transport Layer (TL) packets, and a TL
 * packet carries a list of RPCs.  The host uploads a firmware patch as
 * MemoryWrite RPCs, starts the application, then exchanges SSP sensor
 * messages with it.
 *
 * The driver owns the whole stack in the kernel and exposes standard IIO;
 * there is no vendor character device or sysfs class.
 */

#ifndef __BCM47752_H
#define __BCM47752_H

#include <linux/iio/iio.h>
#include <linux/kfifo.h>
#include <linux/mutex.h>
#include <linux/spi/spi.h>
#include <linux/workqueue.h>

#define BCM47752_SPI_FRAME_MAX	8192
#define BCM47752_TL_MAX_PAYLOAD	2048
#define BCM47752_TL_MAX_FRAME	(BCM47752_TL_MAX_PAYLOAD + 32)
#define BCM47752_TX_FIFO	32768
#define BCM47752_MAX_INFLIGHT	150
#define BCM47752_FW_NAME	"brcm/bcm47752_beyond.bin"

/* TL flags. */
#define BCM_TL_ACK		BIT(0)
#define BCM_TL_RELIABLE		BIT(1)
#define BCM_TL_RELIABLE_ACK	BIT(2)
#define BCM_TL_RELIABLE_NACK	BIT(3)
#define BCM_TL_MSG_LOST		BIT(4)
#define BCM_TL_MSG_GARBAGE	BIT(5)
#define BCM_TL_SIZE_EXT		BIT(6)
#define BCM_TL_EXT		BIT(7)
#define BCM_TL_INTERNAL		BIT(8)
#define BCM_TL_IGNORE_SEQID	BIT(9)
#define BCM_TL_KNOWN_FLAGS	0x3ff

/* RPC ids. */
#define BCM_RPC_GET_VERSION	0x00
#define BCM_RPC_VERSION		0x03
#define BCM_RPC_MEMORY_WRITE	0x05
#define BCM_RPC_MEMORY_MASKED	0x06
#define BCM_RPC_SENSOR_REQ	0x20
#define BCM_RPC_SENSOR_RESP	0x21
#define BCM_RPC_START_SCRATCH	0x2e
#define BCM_RPC_MEMORY_CRC8	0x31
#define BCM_RPC_SERVICE_START	0x37

/* Sensor ids used by the SSP layer. */
#define BCM_SSP_ACCEL		0
#define BCM_SSP_GYRO		1
#define BCM_SSP_MAG		4
#define BCM_SSP_PRESSURE	5
#define BCM_SSP_PROX		7
#define BCM_SSP_LIGHT		9
#define BCM_SSP_SENSOR_MAX	50

/* SSP command bytes. */
#define BCM_SSP_SENSOR_ADD	0xa1
#define BCM_SSP_SENSOR_REMOVE	0xa2
#define BCM_SSP_CHANGE_DELAY	0xa4
#define BCM_SSP_AP_STATUS_WAKEUP 0xd1

struct bcm47752;

struct bcm_tl_inflight {
	struct list_head list;
	struct bcm47752 *priv;
	u8 seq;
	u16 len;
	unsigned long sent;
	unsigned int retries;
	u8 data[];
};

struct bcm_tl {
	struct bcm47752 *priv;
	/* TX state. */
	u8 tx_seq;
	u8 tx_rel;
	struct list_head inflight;
	unsigned int inflight_bytes;
	unsigned int inflight_count;
	/* RX state. */
	u8 rx_seq;
	u8 rx_rel;
	bool have_rx;
	bool have_rx_rel;
	u8 rx_rel_key[3];	/* rel seq, crc, length */
	bool ack_pending;
	/* Sync state. */
	u8 sync_counter;
	bool syncing;
	unsigned int sync_tries;
	unsigned long sync_deadline;
	void (*sync_done)(struct bcm47752 *, bool);
	void (*link_error)(struct bcm47752 *);
	/* DE codec. */
	u8 body[BCM47752_TL_MAX_FRAME];
	u8 rxbuf[BCM47752_TL_MAX_FRAME];
	unsigned int rxlen;
	unsigned int esclen;
	u32 state;
};

/* Firmware metadata, parsed from the binary file. */
struct bcm_fw_image {
	u32 asic;
	u32 crc;
	u32 patch_level;
	u32 post_patch_level;
	u32 patch_addr;
	u32 change_list;
	u8 type;
	u8 customer_version[32];
	u8 name[32];
	const u8 *blob;
	u32 blob_len;
	u32 nrecords;
};

struct bcm_fw {
	struct bcm47752 *priv;
	struct bcm_fw_image img;
	const struct firmware *fw;
	unsigned int next_off;
	unsigned int state;
	unsigned int tries;
	unsigned int resets;
	bool cell_app;
	bool reset_done;
	bool ssp_started;
	unsigned long deadline;
	bool ready;
};

struct bcm47752 {
	struct device *dev;
	struct spi_device *spi;

	struct gpio_desc *host_req;
	struct gpio_desc *mcu_req;
	struct gpio_desc *mcu_resp;
	struct gpio_desc *gps_pwr_en;
	struct gpio_desc *batch_wake;

	struct regulator *vdd;

	struct workqueue_struct *wq;
	struct work_struct rx_work;
	struct delayed_work timer_work;

	struct mutex lock;		/* serializes TL state */
	struct kfifo tx_fifo;
	spinlock_t tx_lock;

	u8 *tx_frame;
	u8 *rx_frame;
	u8 *tx_chunk;

	atomic_t irq_enabled;
	spinlock_t irq_lock;
	bool suspended;

	struct bcm_tl tl;
	struct bcm_fw fw;
	struct {
		bool ready;
		bool init_done;
		bool wakeup_pending;
		u8 phase;
		u8 cmd_idx;
		u8 cmd_wait;
		unsigned long cmd_next;
		unsigned long deadline;
		u8 head, tail;
		u8 pending_len[12];
		u8 pending_buf[12][32];
		u8 rxstate;
		u8 rx_type;
		u16 rxlen;
		u16 rx_required;
		u8 rxbuf[512];
	} ssp;

	struct iio_dev *indio;
	/* board data from DT */
	u8 ap_info[2];		/* ap-type, ap-rev */
	u8 formation[3];	/* accel x/y, mag */
	u8 glass;
	u8 mag_array[27];

	/* latest sensor samples */
	s16 accel[3];
	s32 gyro[3];
	s16 mag[3];
	u8 mag_accuracy;
	s32 pressure;
	s16 temperature;
	u32 lux;
	u8 prox;
	u16 prox_adc;
	u16 prox_near;
	u64 accel_ts;
	u64 gyro_ts;
	u64 mag_ts;
	u64 pressure_ts;
	u64 light_ts;
	u64 prox_ts;
	bool accel_valid;
	bool gyro_valid;
	bool mag_valid;
	bool pressure_valid;
	bool light_valid;
	bool prox_valid;
	unsigned int dbg_tx;
	unsigned int dbg_rx;
	unsigned int dbg_ssp;
	bool sensors_on;
	struct completion fw_ready;
};

/* bcm47752-spi.c */
void bcm47752_tl_write(struct bcm47752 *priv, const u8 *buf, size_t len);
void bcm47752_queue_rx(struct bcm47752 *priv);

/* bcm47752-tl.c */
void bcm47752_tl_init(struct bcm47752 *priv);
void bcm47752_tl_reset(struct bcm47752 *priv);
int bcm47752_tl_send(struct bcm47752 *priv, const u8 *payload, size_t len,
		     bool reliable);
int bcm47752_rpc_encode(u8 *buf, size_t bufsz, u16 id, const u8 *data,
			size_t len);
void bcm47752_tl_rx_byte(struct bcm47752 *priv, u8 byte);
void bcm47752_tl_tick(struct bcm47752 *priv);
void bcm47752_tl_sync(struct bcm47752 *priv,
		      void (*done)(struct bcm47752 *, bool));

/* bcm47752-fw.c */
int bcm47752_fw_load(struct bcm47752 *priv);
void bcm47752_fw_rpc(struct bcm47752 *priv, u16 id, const u8 *data, u16 len);
void bcm47752_fw_tick(struct bcm47752 *priv);
void bcm47752_fw_stop(struct bcm47752 *priv);

/* bcm47752-iio.c */
int bcm47752_iio_register(struct bcm47752 *priv);

/* bcm47752-ssp.c */
int bcm47752_ssp_start(struct bcm47752 *priv);
void bcm47752_ssp_stop(struct bcm47752 *priv);
void bcm47752_ssp_rpc(struct bcm47752 *priv, const u8 *data, u16 len);
void bcm47752_ssp_enable(struct bcm47752 *priv, bool on);
void bcm47752_ssp_tick(struct bcm47752 *priv);

#endif /* __BCM47752_H */
