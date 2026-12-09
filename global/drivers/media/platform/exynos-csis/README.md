# Exynos9820 CSIS2 capture bring-up

The front S5K3J1 is wired to **CSIS2**, not CSIS0: the vendor tree's front
sensor module (`id = 1`) uses `csi_ch = 2`, the `m0s4s4s4-mod` D-PHY at
`0x19162300`, and the VCDMA at `0x170c0000`.  This driver powers the ISPPRE
domain, brings that D-PHY out of isolation/reset, programs the v5.2 receiver
for 4-lane RAW10, drives the VCDMA into a contiguous buffer, and registers a
V4L2 subdev with a sink and a source pad.

## Hardware map

| Block | Address |
|---|---|
| CSIS2 core | `0x17050000` |
| D-PHY (m0s4s4s4-mod) | `0x19162300` |
| VCDMA VC0 / common | `0x170c0000` / `0x170c0400` |
| shared CSIS DMA | `0x170e0000` |
| IRQ | GIC SPI 311 |
| PMU isolation | `0x730` bit 0 |
| ISPPRE reset | `0x17020500` bit 1 |
| ISPPRE power | `0x15862500` bit 0 |

`PD_ISPPRE` is the domain the vendor calls `pd-isppre`; the vendor's CAL-IF
does an extra EL3 TZPC restore (`SMC_CMD_PREAPRE_PD_ONOFF`,
`need_smc = 0x17010204`).  That SMC **hangs** without the ACPM/secure
firmware, so the board DT uses the plain PMU power bit and keeps the domain
on.  Do not power-cycle it: the vendor power-off also needs the QCH
save/restore sequence, and losing it wedges the CSIS register block.

## What works

The receiver locks and counts frames.  With the sensor streaming:

```text
version=0x05020000 cmn=0x00004301 phy=0x0000001f
phy_status=0x00000000 config=0x000010ac resol=0x0ab00e40
vcdma_fmt=0x00000000 ctrl=0x00000001 stat=0x00000101
dma_ctrl=0x00000006 split=0x04800480
irq=0 hw=<frames> dma=0x00000101
```

`phy_status = 0` means every lane, including the clock lane, is in HS:
the D-PHY is receiving the S5K3J1's 4-lane RAW10 stream.  The CSIS frame
counter and the VCDMA frame-start/frame-end source (`DMA_INT_SRC = 0x110`)
both advance.  The interrupt sources are masked and the frame counter is
polled: with only VC0 configured, the unconfigured VCs raise resolution
errors continuously and would otherwise storm the IRQ line.

## Blocker: the camera SMMU

The VCDMA is enabled and accepts the buffer address, but the buffer stays
untouched.  The CSIS DMA is behind the camera SMMU at `0x17210000`
(`sysmmu@17210000`, port name `3AA0, 3AA1, CSIS, PDP_STAT`, secure base
`0x17200000`).  In this boot:

- reading the SMMU registers returns an external abort (TZPC-protected);
- the ISPPRE QCH/CMU block at `0x17003000` hangs the bus on access;
- power-cycling `PD_ISPPRE` loses the QCH gates and wedges the CSIS block.

The vendor kernel configures the SMMU through ACPM/secure firmware, which is
not running here, so the DMA cannot be pointed at a buffer or put into
bypass.  Moving the capture buffer into the vendor's non-secure camera heap
(`0x98200000`) and into the top-of-RAM CMA both stay untouched, confirming
that the writes are dropped by the SMMU rather than a stale cache or a bad
address.

Raw capture therefore stops at the receiver for now: the CSIS sees the
frames, but the VCDMA cannot store them until the camera SMMU can be
configured (a vendor IOMMU/ACPM port is the next project).

## Sysfs bring-up interface

The device is at `/sys/devices/platform/soc@0/17050000.csi/`:

```sh
echo 1 > stream          # program D-PHY/CSIS/VCDMA and enable RX
cat frames               # irq=... hw=<CSIS frame count> dma=<VCDMA stat>
cat regs                 # CSIS/PHY/VCDMA/DMA register dump
cat buf                  # nonzero/min/max and a hex dump of the buffer
echo 0xAA > fill         # pre-fill the capture buffer
```

`fill` + `buf` are how the SMMU blocker was isolated: the buffer keeps the
fill pattern across a full frame, so the DMA write never reaches memory.

## Kernel config and build

```text
CONFIG_MEDIA_SUPPORT=y
CONFIG_VIDEO_DEV=y
CONFIG_V4L2_FWNODE=y
CONFIG_V4L2_ASYNC=y
```

```sh
make -C .bootloader/linux-exynos9820 ARCH=arm64 \
     CROSS_COMPILE=aarch64-none-linux-gnu- KBUILD_MODPOST_WARN=1 \
     M=$PWD/global/drivers/media/platform/exynos-csis modules
```

The board boot hook (`harness/overlay/etc/gkiw/boot.sh`) loads the module.

## Vendor references

- `fimc-is2/sensor/csi2/fimc-is-hw-csi-v5_2.{c,h}`: CSIS v5.2 registers,
  D-PHY and VCDMA/DMAOUT programming.
- `drivers/phy/samsung/phy-exynos-mipi.c`: the m4s4/m0s4s4s4 D-PHY tables
  (the driver reproduces the `0502_0002` function for the 1807 Mbps mode).
- `fimc-is-device-csi_v4.c`: power/PHY/V4L2 glue and the DMA frame-pointer
  update sequence.
- `flexpmu_cal_local_exynos9820.h`: `isppre_on/off/save` and the QCH list.
