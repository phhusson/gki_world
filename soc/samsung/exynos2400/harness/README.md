# Exynos 2400 (S5E9945) second-stage harness

SoC-scoped data for the gki_world development bootloader on Samsung Exynos 2400
phones. The board-specific data lives in
[`device/samsung/e1s/harness/`](../../../../device/samsung/e1s/harness/README.md);
the shared mechanism lives in
[`global/harness/2ndstage/`](../../../../global/harness/2ndstage/README.md).

## What the SoC patch adds

`patches/0100-exynos2400-soc-support.patch` adds only what upstream U-Boot does
not already have:

- `CONFIG_TARGET_E1S` / `CONFIG_EXYNOS2400` and the 512 MiB MMU map;
- a DM watchdog driver for the S3C2410-compatible block at `0x10040000`,
  including the PMU `CLUSTER0_NONCPU_INT_EN` reset mask at `0x12860000+0x1244`;
- an Exynos 2400 DWC3 glue compatible string (`samsung,exynos2400-dwusb3`);
- a fixed UART clock path for the S5P serial driver, because U-Boot has no
  Exynos 2400 CMU driver and sboot has already configured the USI mux.

Everything else is reused from upstream: the S5P UART driver, the generic DWC3
controller and gadget, the fastboot gadget and the Android boot image parser.

## Addresses

| Block | Address |
|-------|---------|
| USI_PERIC0_DBG_UART | `0x10840000` |
| Watchdog cluster 0 | `0x10040000` |
| PMU | `0x12860000` |
| USB32DRD (DWC3) | `0x17900000` |
| USB PHY | `0x178a0000` |
| GIC | `0x10200000` |
| DRAM base | `0x80000000` |

## Clocking and power

The stock first stage leaves the debug UART, its 200 MHz source clock and the
USB PHY configured. U-Boot does not program CMU or PMU power domains. If
fastboot does not enumerate on hardware, that inherited state is the first
thing to check; add a clock/power driver as a separate SoC patch rather than
growing the board file.
