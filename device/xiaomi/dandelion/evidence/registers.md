# dandelion register notes

These are the registers the gki_world second stage touches, plus the base
addresses the Linux tree will need.  They were cross-checked against the live
`/proc/iomem`, the live FDT and the Xiaomi MT6765 vendor tree
(`clk-mt6765.c`, `usb20/mt6765/*`).

## Clock and gate registers

| Register | Address | Field used |
|----------|---------|------------|
| TOPCKGEN CLK_CFG_UPDATE | `0x10000004` | bit 10 = UART mux update; bit 22 = USB mux update |
| TOPCKGEN CLK_CFG_2_CLR | `0x10000068` | bit 16 = UART_SEL parent (0 = clk26m) |
| TOPCKGEN CLK_CFG_5_SET | `0x10000094` | bit 16 = USB_TOP_SEL parent (1 = univpll3_d4) |
| INFRA_AO MODULE_SW_CG_0_CLR | `0x10001084` | bit 22 = `ifr_uart0`; bit 8 = `ifr_icusb` |

Live rates: `clk26m` 26 MHz, `univpll` 1248 MHz, `univpll_d5` 249.6 MHz,
`univpll3_d4` 62.4 MHz, `usb_top_sel` 62.4 MHz, `uart_sel` 26 MHz,
`msdcpll` 383.999878 MHz, `syspll_d2` 546 MHz, `axi_sel` 156 MHz.

## TOPRGU watchdog

| Register | Offset | Value |
|----------|--------|-------|
| MODE | `+0x00` | key `0x22 << 24`, EN bit 0, EXTEN bit 2 |
| LENGTH | `+0x04` | count << 5, key `0x8` |
| RESTART | `+0x08` | key `0x1971` |
| SWRST | `+0x14` | key `0x1209` |

Base `0x10007000`, 16-bit counter at 32768 Hz (about 16 s maximum).

## UART0

Base `0x11002000`, GIC SPI 91, 921600 8N1.  The first stage owns the pinmux;
the second stage only re-enables the `ifr_uart0` gate and selects `clk26m`.

## MUSB / USB PHY

| Block | Address |
|-------|---------|
| MUSB controller | `0x11200000`, 64 KiB, GIC SPI 73 |
| USB PHY block | `0x11cc0000`, port registers at `+0x800` |

PHY registers used during recovery: `0x18` (PHY_REV, VBUS comparator, disc
threshold), `0x1c`, `0x20` (GPIO control), `0x68` (USB control), `0x6c`
(misc / forced device mode).  The vendor sequence is
`usb_phy_recover()` in `drivers/misc/mediatek/usb20/mt6765/usb20_phy.c`.

## Other bases from the live map

| Block | Address |
|-------|---------|
| GICD | `0x0c000000` |
| GICR | `0x0c100000` |
| sysirq | `0x10200a80` |
| PMIC wrapper | `0x1000d000` |
| pinctrl | `0x1000b000` |
| GPIO | `0x10005000` |
| eMMC (MSDC0) | `0x11230000`, GIC SPI 79 |
| I2C0..6 | `0x11007000`, `0x11008000`, `0x11009000`, `0x1100f000`, `0x11011000`, `0x11016000`, `0x1100d000` |
| SPI0 | `0x1100a000` |
| DISP_PWM0 | `0x1100e000` |
| CONNAC / WiFi | `0x18000000` / `0x18002000` |
| GPU (PowerVR) | `0x13000000` |
| Charger BQ2560x | I2C5 `0x6b` |
| MT6357 RTC/PMIC | behind `0x1000d000` |

The full address map is in `iomem.txt`; the full clock tree is in
`clk-clk_summary.txt`; the regulator tree is in
`regulator-regulator_summary.txt`.
