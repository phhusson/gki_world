# Samsung Exynos9820 ISP / FIMC-IS path

This is the work-in-progress driver for the S10e camera **ISP** path
(CSIS -> 3AA -> ISP -> DMA), after the CSIS receiver-only work in
`../exynos-csis/`.

## Why the ISP, not the CSIS VCDMA

The CSIS VCDMA works but its DMA master stays in the secure-camera TZPC
group; the receiver-only CSIS driver counts frames but cannot store
them.  S-Boot only *protects* the camera on the secure-camera path, and
the normal camera is meant to run through the ISP.  So the target is:

```text
S5K3J1 -> CSI2 D-PHY -> CSIS2 (OTF, no VCDMA) -> 3AA0 -> ISP0 -> DMA
```

## Hardware map (vendor S10e DT)

```text
fimc-is@17190000
  reg 0x170e0000 (CSIS shared DMA, 0x100)
      0x17190000 (3AA,  0x10000)
      0x172a0000 (ISP,  0x10000)
      0x17430000 (ISPLP, 0x10000)
      0x17730000 (ISPHQ, 0x10000)
      0x17440000 (ISPLP, 0x10000)
      0x17630000 (VRA2,  0x10000)
      0x17140000 (0x100)
  irqs SPI 319-322 (3AA/ISP), 296-300, 294/295, 299/300, 429
  power domains: ISPPRE, ISPHQ, ISPLP (TZPC/QCH need_smc 0x17710204,
                 0x17410204)
  SMMUs: 0x17750000 "ISPHQ", 0x17450000 "GDC, ISPLP, VRA",
         0x17210000 "3AA0, 3AA1, CSIS, PDP_STAT"
```

## The 3AA/ISP is firmware-driven

`fimc-is-hw-3aa.c` / `fimc-is-hw-isp.c` contain **no direct register
writes**.  They create a library object (`fimc_is_lib_isp_object_create`)
and push `param_set` / `is_shot` structures into shared memory.  The
**RTA firmware** (`/vendor/firmware/fimc_is_rta.bin`, 3.9 MB, plus
`fimc_is_lib.bin` 4.4 MB) runs on the ISP MCU and programs the 3AA/ISP
registers.  The kernel side is the FIMC-IS stack
(`drivers/media/platform/exynos/fimc-is2`, ~736k lines including the
sensor/CIS tables), which is ION/V4L2/Exynos-media based.

The RTA loader (`fimc-is-interface-library.c`) copies the RTA to
`RTA_LIB_ADDR` (2 MB code region), flushes the cache, changes the
mapping attributes, and talks to it through `is_region`.  There is no
small register-only bypass in the vendor code.

## Status so far

- CSIS `otf=1` mode is implemented and verified on the phone:
  `ISP_CONFIG_CH0` reads back `0x18ac` (POTF_ONLY bit 11 set), the
  VCDMA `CTRL` is 0, and the CSIS still counts frames (`hw` advances).
- `SMC_CMD_PREAPRE_PD_ONOFF(1, 0x17710204/0x17410204, 2)` returns 0 for
  ISPHQ and ISPLP, and the 3AA (`0x17190000`) and ISP (`0x172a0000`)
  registers are readable afterwards without a bus stall.  So the
  PD/QCH power-on works.
- The 3AA/ISP version register is not in the kernel SFR tables (they
  only map ISP BCROP at `0x4104`); the RTA owns the register map, so
  "block alive" is proven by the readable/deadbeef-free register space,
  not by a version ID.

## Staged plan

1. **Power/clocks/SMMU groundwork** - add ISPPRE/ISPHQ/ISPLP power
   domains and the 3AA/ISP DT nodes; reuse the mainline `exynos-iommu`
   QCH fix (SET_SEH_ADDRESS + PREAPRE_PD_ONOFF) for the 3AA/ISP SMMUs;
   read the 3AA/ISP version registers to prove the blocks are alive.
2. **CSIS OTF output** - switch CSIS2 from VCDMA to OTF
   (`CSIS_R_ISP_CONFIG_CH0`, `POTF_ONLY`) so the RAW10 stream feeds
   3AA0 without the secure VCDMA.
3. **RTA / interface** - port the minimal FIMC-IS interface library and
   RTA loader (firmware request, `RTA_LIB_ADDR`, `is_region`, MCU
   release), then the 3AA/ISP object create + shot path.
4. **Capture** - DMA output (3AA VDMA / PDP) into a normal CMA buffer
   through the non-secure SMMU; expose a sysfs trigger and a frame
   counter, like the CSIS receiver.

Steps 1-2 are independent kernel work; step 3 is the large FIMC-IS port
(or running the vendor stack) and is where the real cost is.

## References

- `fimc-is2/hardware/fimc-is-hw-3aa.c`, `.../fimc-is-hw-isp.c`
- `fimc-is2/interface/fimc-is-interface-library.c` (RTA load, `is_region`)
- `fimc-is2/ischain/fimc-is-v7_0_0/fimc-is-subdev-3aa.c`, `-isp.c`
- `sensor/csi2/fimc-is-hw-csi-v5_2.c` (OTF: `CSIS_F_POTF_ONLY`,
  `CSIS_R_ISP_CONFIG_CH0`)
- `fimc_is_rta.bin`, `fimc_is_lib.bin`, `fimc_is_fw_mcu.bin`
