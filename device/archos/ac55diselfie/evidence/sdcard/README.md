# microSD bring-up (SDCC2 → mmc1)

New storage block after the battery/charge-control passes.  The kernel
side needed nothing (CONFIG_MMC/SDHCI/SDHCI_MSM were already =y for the
eMMC); this is a pure device-tree change in `linux/board.dts`, mirroring
the stock QRD wiring and the mainline `msm8937-xiaomi-land` board:

| item | value | source |
|---|---|---|
| controller | SDCC2 @ 0x7864900 (`sdhc_2`, qcom,sdhci-msm-v4) | mainline msm8937.dtsi |
| VDD (card power) | pm8937_l11, 2.95 V fixed | stock DTB + land |
| VDD-IO (signalling) | pm8937_l12, 1.8–2.95 V | stock DTB + land |
| card detect | TLMM GPIO67, active low, pull-up | stock DTB (`cd-gpios = <0xa7 0x43 0x01>`, phandle 0xa7 = TLMM) |
| alias | mmc1 = &sdhc_2 | land pattern |

## The card-detect switch does not actuate

With the stock GPIO wiring in place the controller probed cleanly
(`Got CD GPIO`, edge IRQ registered on `msmgpio 67`), but GPIO67 stayed
**high** through its pull-up with a card seated — the slot's mechanical
switch never pulls it low, so GPIO detection would report "slot empty"
forever.  The card itself is provably fully seated: with the CD bypassed
it initializes at **SDR104** (UHS-I, 1.8 V signalling — solid high-speed
contacts).  The CD GPIO/pinctrl/IRQ path is verified working; the switch
is the faulty element (stuck open or damaged slot).

Device policy: **`broken-cd`** (cd-gpios commented out in board.dts).
The sdhci-msm `BROKEN_CARD_DETECTION` quirk then makes the core assume a
card may be present and poll (`MMC_CAP_NEEDS_POLL`, ~1 s rescan), so
boot detection and hotplug (≤1 s latency) still work; removal is handled
by the same rescan.  The stock `cd-gpios` line is kept commented in the
DT for when a repaired slot's switch can be trusted again.

## Verified (readings.txt)

- `mmc1: new UHS-I speed SDR104 SDXC card` — NCard, 58.2 GiB, 09/2025,
  serial 0x05939c15, FAT32 p1
- read test: 16 MiB @ 23.4 MB/s (read-only)
- `mount -t vfat /dev/mmcblk1p1` → mounted, unmounted cleanly (no writes
  performed on the user's card)
- eMMC regression: mmc0 HS400 still fine; board stable under the
  watchdog loop; zero mmc1 errors during ~1 s polling

## Notes / future work

- The kernel has FAT/VFAT/EXT4 but **no exFAT** (CONFIG_EXFAT_FS); this
  card is FAT32 so it mounts, but an exFAT-formatted card (>32 GB is
  usually exFAT by spec) would need that config enabled first.
- Hotplug latency (insert-then-detect ≤1 s) is implied by the polling
  path but not yet physically verified (would need a remove/reinsert
  cycle); boot detection is verified.
- Mounting/using the card from userspace (fstab-style automation) is
  beyond this bring-up step.