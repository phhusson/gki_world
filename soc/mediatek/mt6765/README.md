# MediaTek MT6765 family

MT6765 is the SoC family behind the Helio P22 / G25 and the Redmi 9A.  The
family id in the vendor tree is `mt6765`; the live Redmi 9A reports
`ro.board.platform=mt6762`, `ro.hardware=mt6762` and
`/proc/device-tree/model = "MT6762G"`.

This layer started as a **skeleton**.  There is still no upstream
`mt6765.dtsi`, but mainline has the MT6765 clock and pinctrl drivers; the SoC
dtsi uses them for eMMC and keeps fixed-clock placeholders only for the
remaining consumers.

## Status

Mainline 6.18 boots to userspace on the Redmi 9A from the U-Boot
secondstage, with a working CDC-ACM gadget on the MUSB controller and the
T-PHY v1.  The GIC/sysirq hierarchy, MUSB peripheral session handling and
the fastboot download-buffer cache maintenance are fixed.  The mainline
topckgen/infracfg/apmixedsys and pinctrl drivers are enabled; eMMC (MSDC0)
comes up at HS200 with `/dev/mmcblk0` and the stock partition table.  I2C5
and the BQ25601 charger register `bq256xx-charger`/`bq256xx-battery`
(status Full/online), and the MT6357 PMIC regulators probe through the
pwrap.  The Hynix Hi-556 front camera is brought up through the MT6765
CSI-2/SENINF and CAMSV direct capture path: `/dev/video0` is a V4L2 streaming
device for `V4L2_PIX_FMT_SGRBG10` (1296x972 preview and 2592x1944 full RAW10
frames, unpacked in 16-bit little-endian words) with exposure and analog/
digital gain controls.  The rear Hynix Hi-1337 13 MP sensor is brought up on
CSI port 1 (`SENINF_3`) through the same driver as `/dev/video1`, with
2104x1560 preview and 4208x3120 full RAW10 frames.  The SY7803 rear
flash/torch LED is exposed through the standard LED flash class
(`white:flash`), and the rear module's ChipNext CN3927AF autofocus VCM is
driven over I2C2 (after adding MT6765 v2 multi-channel support to
`i2c-mt65xx`) with a sysfs position interface.  HS400 DS tuning, a real UART
console, PMIC RTC/keys IRQs and clean battery telemetry remain.

## Hardware inventory

Recovered from the live Redmi 9A (`device/xiaomi/dandelion`), the stock boot
image and the vendor kernel source:

| Block | Address | Notes |
|-------|---------|-------|
| CPUs | — | 8x Cortex-A53, 4x up to 2.001 GHz + 4x up to 1.5 GHz |
| GICv3 | `0x0c000000` GICD, `0x0c100000` GICR | `#redistributor-regions = <1>` |
| sysirq | `0x10200a80` | `mediatek,mt6577-sysirq` |
| UART0 | `0x11002000` | `mediatek,mt6577-uart`, 921600 8N1, GIC SPI 91 |
| TOPRGU | `0x10007000` | `mediatek,mt6765-toprgu`, 16-bit @ 32.768 kHz |
| TOPCKGEN | `0x10000000` | clock muxes, `CLK_CFG_UPDATE` at `+0x004` |
| INFRA_AO | `0x10001000` | gates, `MODULE_SW_CG_0_CLR` at `+0x084` |
| MUSB | `0x11200000` | `mediatek,mt6765-usb20`, GIC SPI 73 |
| USB PHY | `0x11cc0000` | T-PHY, port registers at `+0x800` |
| eMMC | `0x11230000` | MSDC0, 8-bit, HS400, GIC SPI 79 |
| PMIC | PMIC wrapper `0x1000d000` | MT6357 |
| Charger | I2C5 `0x6b` | TI BQ25601/BQ2560x |
| WiFi/BT | `0x18000000`/`0x18002000` | CONNAC (MT7668-class) |
| GPU | `0x13000000` | Imagination PowerVR GE8320 |
| Front camera | I2C4 `0x28`, CSI2 port 2 | Hynix Hi-556 (HI556), RAW10, 2-lane, 26 MHz MCLK; SENINF_5 -> CAMSV1 IMGO |
| Rear camera | I2C2 `0x20`, CSI1 port 1 | Hynix Hi-1337 (Hi1337), RAW10, 4-lane, 24 MHz MCLK (GPIO99), reset GPIO101; SENINF_3 -> CAMSV1 IMGO; EEPROM at I2C2 `0x54` |
| Rear flash | GPIO150 (torch), GPIO151 (flash) | Silergy SY7803 GPIO flash/torch controller (no I2C) |
| Rear AF | I2C2 `0x0c` | ChipNext CN3927AF 10-bit VCM DAC, `vldo28`/`vcamio`; 2-byte EDLC protocol |

## Firmware and clock facts needed by U-Boot

The development second stage does not initialise DDR, PSCI, the UART pinmux
or the USB PHY rails; the stock preloader/LK owns them.  It does re-enable
two gates that LK may leave closed:

- UART0 gate: INFRA_AO `+0x084` bit 22.
- UART mux: TOPCKGEN `CLK_CFG_2` (`+0x60`), parent field bit 16, update bit 10.
- USB gate: INFRA_AO `+0x084` bit 8 (`CLK_IFR_ICUSB`).
- USB top mux: TOPCKGEN `CLK_CFG_5` (`+0x90`), parent field bit 16, update bit 22.

These were cross-checked against
`drivers/clk/mediatek/clk-mt6765.c` in the vendor tree.

## Source provenance

The vendor reference tree is the Xiaomi open-source kernel:

- repository: `https://github.com/MiCode/Xiaomi_Kernel_OpenSource`
- branch: `dandelion-q-oss`
- commit: `8974b9164af90d94603900b229264ae879a83a83`
- description: "Kernel: Xiaomi kernel changes for Redmi 9C, Redmi POCO C3
  and Redmi 9A Android Q"

The checkout used during bringup lives at
`.kernel/vendor-dandelion/` (ignored by git).  Relevant files:

- `arch/arm64/boot/dts/mediatek/mt6765.dts` — base SoC tree
- `arch/arm64/boot/dts/mediatek/dandelion.dts` — board DTBO
- `arch/arm64/configs/dandelion_defconfig` — stock config
- `drivers/clk/mediatek/clk-mt6765.c` — clock gates and muxes
- `drivers/misc/mediatek/usb20/mt6765/` — MUSB glue and PHY
