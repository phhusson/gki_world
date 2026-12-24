# ST-Ericsson NovaThor U8500 (DB8500) second-stage harness

Shared U-Boot second-stage configuration and SoC patches for ST-Ericsson
NovaThor U8500 (DB8500, dual-core ARM Cortex-A9 + AB8500 PMIC) smartphones.

## Upstream U-Boot support

The pinned U-Boot tree (`global/harness/2ndstage/uboot.conf`) already provides
most of the U8500 platform stack via `CONFIG_ARCH_U8500`:

- `arch/arm/mach-u8500/` — Cortex-A9 + PL310 L2 cache way-lockdown before
  booting Linux (`v7_outer_cache_disable()`), ASIC ID reporting.
- `drivers/timer/nomadik-mtu-timer.c` — Nomadik MTU0 (`0xa03c6000`) system timer.
- `drivers/serial/serial_pl01x.c` — ARM PL011 UART (`serial2` at `0x80007000`).
- `drivers/power/pmic/ab8500.c` — AB8500 PMIC register access over PRCMU
  mailbox 5 (`0x80157000` / TCDM `0x801b8000`).
- `drivers/phy/phy-ab8500-usb.c` — AB8500 USB PHY device-mode enable
  (`AB8500_USB_PHY_CTRL_REG` `0x058a` bit 1).
- `drivers/usb/musb-new/ux500.c` — DB8500 MUSB peripheral gadget (`0xa03e0000`,
  PIO mode).
- `drivers/sysreset/sysreset_syscon.c` — PRCMU APE software reset
  (`PRCM_APE_SOFTRST` at `0x80157228`).
- `drivers/video/mcde_simple.c` — Live MCDE framebuffer console (`0xa0350000`).

## SoC patches

- `0100-wdt-add-db8500-prcmu-a9-watchdog.patch` — Adds a U-Boot `UCLASS_WDT`
  driver (`stericsson,db8500-prcmu-wdt`) controlling the PRCMU-managed A9
  watchdog over mailbox 4 (28-bit millisecond timeout).  Used for bringup
  beacons, `gkiw watchdog`, and `fastboot_preboot()` recovery.
- `0101-video-mcde-simple-guard-gated-clock.patch` — Checks `PRCM_MCDECLK_MGT`
  (`0x80157064` bit 8) before probing MCDE registers so headless `fastboot boot`
  sessions where the first stage left the display off do not hang on a gated
  bus.

## Watchdog state

`gkiw-u8500.config` enables `CONFIG_WDT_DB8500=y` with `CONFIG_WATCHDOG=y`,
`CONFIG_WATCHDOG_AUTOSTART=y`, and a 15 s timeout (`1000 ms` cyclic servicing
while idle in fastboot; automatic 15 s recovery if U-Boot or a `fastboot boot`
kernel hangs).  Verified on Sony Xperia U (`kumquat`).
