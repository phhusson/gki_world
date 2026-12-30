/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * ugnss - userspace virtual GNSS device driver (/dev/ugnss -> /dev/gnssN).
 *
 * Allows a userspace GNSS daemon (e.g. raw-correlator solver emitting NMEA)
 * to register a standard Linux GNSS receiver node (/dev/gnssN) with
 * /sys/class/gnss/gnssN/type and receive open/close/write_raw notifications.
 */
#ifndef _GKIW_UGNSS_H
#define _GKIW_UGNSS_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* Matches enum gnss_type in <linux/gnss.h>. */
#define UGNSS_TYPE_NMEA		0
#define UGNSS_TYPE_SIRF		1
#define UGNSS_TYPE_UBX		2
#define UGNSS_TYPE_MTK		3

#define UGNSS_EV_OPEN		1
#define UGNSS_EV_CLOSE		2
#define UGNSS_EV_WRITE		3

/* Matches GNSS_WRITE_BUF_SIZE in drivers/gnss/core.c. */
#define UGNSS_WRITE_MAX		1024

struct ugnss_create {
	__u32 type;		/* UGNSS_TYPE_* */
	__u32 flags;		/* reserved, must be 0 */
};

struct ugnss_event {
	__u32 type;		/* UGNSS_EV_* */
	__u32 len;		/* valid bytes in data[] (for UGNSS_EV_WRITE) */
	__u8  data[UGNSS_WRITE_MAX];
};

#define UGNSS_IOCTL_MAGIC	'G'
#define UGNSS_IOCTL_CREATE	_IOW(UGNSS_IOCTL_MAGIC, 0x01, struct ugnss_create)
#define UGNSS_IOCTL_GET_ID	_IOR(UGNSS_IOCTL_MAGIC, 0x02, __u32)

#endif /* _GKIW_UGNSS_H */
