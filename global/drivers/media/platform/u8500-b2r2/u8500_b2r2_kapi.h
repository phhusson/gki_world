/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * In-kernel API for ST-Ericsson DB8500 B2R2 2D blitter (u8500-b2r2.ko).
 *
 * Allows u8500-vdec.ko to hardware-detile/convert internal ST12 (YUV420MB)
 * DPB reference frames directly into linear V4L2 CAPTURE DMABUF buffers
 * (UYVY, XBGR32/XR24, RGB565) with zero CPU copy.
 */
#ifndef __U8500_B2R2_KAPI_H__
#define __U8500_B2R2_KAPI_H__

#include <linux/types.h>

/**
 * u8500_b2r2_available - return true if u8500-b2r2 hardware is bound
 */
bool u8500_b2r2_available(void);

/**
 * u8500_b2r2_convert_st12 - hardware-convert an ST12 frame into a linear buffer
 * @src_dma:    DMA address of ST12 frame (Y plane followed immediately by UV)
 * @src_w:      coded source width (multiple of 16)
 * @src_h:      coded source height (used to locate UV plane at src_dma + src_w * src_h)
 * @crop_w:     cropped source width to convert (<= src_w)
 * @crop_h:     cropped source height to convert (<= src_h)
 * @dst_dma:    DMA address of linear destination buffer
 * @dst_w:      destination width
 * @dst_h:      destination height
 * @dst_fourcc: destination V4L2 pixel format (UYVY, VYUY, XRGB32, RGB565, ...)
 *
 * Returns 0 on success or a negative errno on failure.
 */
int u8500_b2r2_convert_st12(dma_addr_t src_dma, u32 src_w, u32 src_h,
			    u32 crop_w, u32 crop_h,
			    dma_addr_t dst_dma, u32 dst_w, u32 dst_h,
			    u32 dst_fourcc);

#endif /* __U8500_B2R2_KAPI_H__ */
