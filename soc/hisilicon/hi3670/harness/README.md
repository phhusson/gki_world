# HiSilicon Kirin 970 (hi3670) second-stage bootloader data

The development second stage for Kirin 970 phones.  The first target is the
Honor View 10 (`BKL`, `device/honor/berkeley`); the shared mechanism is in
[`global/harness/2ndstage/`](../../../../global/harness/2ndstage/README.md).

## What the SoC layer adds

- `patches/0100-hi3670-soc-support.patch`: the `hisilicon,hi3670-dwc3` glue
  compatible for U-Boot's generic DWC3 driver, plus `DWC3_IP_IS` /
  `DWC3_VER_IS_PRIOR` guards on `dwc->revision` checks in
  `drivers/usb/dwc3/{core,gadget}.c` so DWC31 (`0x3136302a`, rev 1.60a on
  Kirin 970) is not misclassified as a pre-2.20a DWC3 core and forced into
  SuperSpeed mode.  It also makes the SP805 `reset` op rewrite `WDTLOAD`;
  clearing the interrupt alone does not reload the counter, so a serviced
  watchdog would still expire.
- `gkiw-hi3670.config`: fastboot, the serviced SP805 watchdog, board sysreset
  and the gkiw pstore/log commands.

The UART is a PL011 at `0xfdf02000` (UART0).  The board devicetree sets
`skip-init`, because the vendor kernel uses HiSilicon 8x oversampling and the
stock PL011 baud-divider calculation does not match it.  The first stage's
pinmux and baud rate are inherited; U-Boot never reprograms them.

The AP watchdog is the standard ARM SP805 at `0xe8a06000`, clocked from the
32.768 kHz oscillator.  U-Boot's `sp805_wdt` driver only needs a fixed-clock
node; the board devicetree provides one.  `CONFIG_WATCHDOG` autostarts it and
services it from the cyclic framework, so a hang that stops `schedule()`
resets the phone after 30 s.  The SP805 ping reloads `WDTLOAD` (the soc patch
fixes the stock driver, which only cleared the interrupt).

The reset provider is board-specific: HHEE's PSCI SYSTEM_RESET over HVC
returns without cycling the AP, so the Honor View 10 board writes the
HiSilicon soft-reset magic to `SCTRL_SCSYSSTAT`.

## Not in this layer

- DDR, PSCI and the secure monitor: owned by the stock first stage/ATF.
- UART pinmux and the debug baud: inherited from the first stage.
- USB PHY, clocks and power rails: the board layer ports the vendor
  `feb_usb3phy_init()` register sequence; the first stage gates them before
  handoff, so they are not inherited.
- Storage, display, networking: deliberately absent from the development
  payload.

A second Kirin 970 phone should reuse this layer and add only a device layer
with its own boot image contract, memory window and U-Boot board tree.
