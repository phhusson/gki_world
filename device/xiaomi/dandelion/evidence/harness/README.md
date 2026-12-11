# Dandelion 2nd-stage / fastboot harness

Scripts used to boot the mainline image through the second-stage U-Boot and
capture the initramfs USB console.

- `tty-run.py` — connect to the mainline CDC-ACM tty (USB vid `0525`),
  run `mdk` then `dmesg`, and finally `reset`.
- `full.sh` — from LK fastboot: restore U-Boot to `boot`, reboot into
  U-Boot, boot the mainline image, run the reader.
- `ub-boot.sh` — from U-Boot fastboot: boot the mainline image and run the
  reader.

## U-Boot watchdog fix

`board/mediatek/mt6765/board.c` defines `mt6765_wdt_stop_early()` but never
called it.  The early TOPRGU watchdog therefore kept resetting the fastboot
session every ~16 s, which wedged the MUSB gadget (it enumerates but stops
answering commands).  It is now called from `gkiw_usb_stage(5)` (the fastboot
loop) so fastboot stays alive.  `fastboot_preboot()` re-arms the watchdog
before booting Linux, so a hung kernel still recovers to LK fastboot.

Rebuild the second stage with the repo host tools:

```sh
export PATH=$PWD/.bootloader/host/usr/bin:$PWD/.bootloader/toolchain/bin:$PWD/.bootloader/host/bin:$PATH
export BISON_PKGDATADIR=$PWD/.bootloader/host/usr/share/bison
export M4=$PWD/.bootloader/host/usr/bin/m4
export CROSS_COMPILE=aarch64-none-linux-gnu-
export GKIW_BOOTIMG_DTB=$PWD/device/xiaomi/dandelion/evidence/raw/boot-dtb.dtb
global/harness/2ndstage/scripts/build.sh \
    --soc device/xiaomi/dandelion/harness/2ndstage.conf \
    --build "$PWD/.bootloader/build-dandelion-uboot"
```

Then flash `.bootloader/build-dandelion-uboot/gkiw-2ndstage-flash.img` to the
`boot` partition from LK fastboot.

Note: the `boot` partition must keep U-Boot.  Do not flash the mainline image
there; use `fastboot boot` so the watchdog/2nd-stage remains the recovery
path.
