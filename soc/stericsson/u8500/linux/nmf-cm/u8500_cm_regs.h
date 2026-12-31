/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef U8500_CM_REGS_H
#define U8500_CM_REGS_H

#define U8500_ESRAM_BASE		0x40000000
#define U8500_ESRAM_BANK_SIZE		0x00020000
#define U8500_ESRAM_BANK0		U8500_ESRAM_BASE
#define U8500_ESRAM_BANK1		(U8500_ESRAM_BASE + U8500_ESRAM_BANK_SIZE)
#define U8500_ESRAM_DMA_LCPA_OFFSET	0x00010000

#define U8500_HSEM_BASE			0x80140000
#define U8500_PER4_BASE			0x80150000
#define U8500_PRCMU_BASE		(U8500_PER4_BASE + 0x07000)
#define U8500_PRCMU_TCDM_BASE		(U8500_PER4_BASE + 0x68000)
#define U8500_DMA_BASE			0x801c0000

#define U8500_SVA_BASE			0xa0100000
#define U8500_SIA_BASE			0xa0200000
#define U8500_PER6_BASE			0xa03c0000
#define U8500_CR_BASE			(U8500_PER6_BASE + 0x8000)

/*
 * MMDSP external SDRAM base alignment requirement (SDRAM_DATA_SPACE_SPLIT).
 * NMF SDRAM code/data segments are allocated dynamically from CMA via
 * dma_alloc_wc() instead of a fixed physical carveout.
 */
#define U8500_CM_SDRAM_ALIGN		0x40000

#endif /* U8500_CM_REGS_H */
