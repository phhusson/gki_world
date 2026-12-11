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
- `drivers/ufs/ufs-hisi.c`: the Kirin UFS host glue (same patch).  It opens
  the UFSIO_REF/UFS_SUBSYS/TCXO clocks, pulses the CRG reset, runs the
  HiSilicon PSW/PHY sequence and hooks the generic UFS core into the SCSI
  block layer.  The BKL's main Android GPT is on UFS LUN 3.
- `gkiw-hi3670.config`: fastboot, the serviced SP805 watchdog, UFS/SCSI/GPT
  storage, board sysreset and the gkiw pstore/log commands.

The UART is a PL011 at `0xfdf02000` (UART0).  The board devicetree sets
`skip-init`, because the vendor kernel uses HiSilicon 8x oversampling and the
stock PL011 baud-divider calculation does not match it.  The first stage's
pinmux and baud rate are inherited; U-Boot never reprograms them.

## UFS

The Kirin 970 UFS host is at `0xff3c0000` and its sysctrl/PHY block at
`0xff3e0000`.  The first stage boots from UFS but gates the UFSIO_REF,
UFS_SUBSYS and TCXO clocks before handoff.  `drivers/ufs/ufs-hisi.c` re-opens
those gates (SCTRL PEREN1 bits 12/14 and PCTRL 0x10), pulses the CRG UFS reset
(`0x84`/`0x88` bit 12), runs the HiSilicon PSW/PHY sequence and then hands the
controller to U-Boot's generic UFS core.

The BKL exposes four SCSI LUNs; the main Android GPT (`kernel_a`, `system_a`,
`userdata`, `bootfail_info`, ...) is on LUN 3.  Fastboot therefore uses
`CONFIG_FASTBOOT_FLASH_BLOCK_INTERFACE_NAME="scsi"` and
`CONFIG_FASTBOOT_FLASH_BLOCK_DEVICE_ID=3`.  `scsi_scan()` runs from
`board_late_init()` so partition lookup works before fastboot starts.

The AP watchdog is the standard ARM SP805 at `0xe8a06000`, clocked from the
32.768 kHz oscillator.  U-Boot's `sp805_wdt` driver only needs a fixed-clock
node; the board devicetree provides one.  U-Boot autostarts it with
`CONFIG_WATCHDOG_AUTOSTART`, but deliberately does **not** enable
`CONFIG_WATCHDOG`'s cyclic servicing: the host must run

```sh
global/harness/2ndstage/host/gkiw-fastboot pet
```

which sends `getvar gkiw-pet` every few seconds.  If the host stops, or a
wedged fastboot handler stops answering, the SP805 resets the phone after
60 s.  The SP805 ping reloads `WDTLOAD` (the soc patch fixes the stock driver,
which only cleared the interrupt).

The battery gauge is read directly over the Kirin SPMI controller at
`0xfff24000` (channel 2, SID 0): the Hi6421v600 exposes current at `0x382`
and voltage at `0x384`.  The board code in the device layer converts those to
the fastboot battery variables and drives the LM36923 backlight over i2c3.

The reset provider is board-specific: HHEE's PSCI SYSTEM_RESET over HVC
returns without cycling the AP, so the Honor View 10 board writes the
HiSilicon soft-reset magic to `SCTRL_SCSYSSTAT`.

## Not in this layer

- DDR, PSCI and the secure monitor: owned by the stock first stage/ATF.
- UART pinmux and the debug baud: inherited from the first stage.
- USB PHY, clocks and power rails: the board layer ports the vendor
  `feb_usb3phy_init()` register sequence; the first stage gates them before
  handoff, so they are not inherited.
- SD, display and networking: deliberately absent from the development
  payload.  UFS is provided by this layer for fastboot flashing.

A second Kirin 970 phone should reuse this layer and add only a device layer
with its own boot image contract, memory window and U-Boot board tree.
