# Dandelion 2nd-stage / fastboot harness

Scripts used to boot the mainline image through the second-stage U-Boot and
capture the initramfs USB console.

- `adb-run.sh` — primary transport: the initramfs gadget is now a
  configfs composite with FunctionFS `ffs.adb` (gkiw-adbd, Google
  18d1:4ee7) plus ACM fallback.  Triggers the modem boot over
  `adb exec-out`, pets the watchdog via `exec-out pet-wdt`, and polls
  `adb exec-out dmesg` until HS2 resolves.  Never use `adb shell`
  (pty service): it hangs on exit with busybox sh and wedges adbd.
  Device commands are /init dispatch symlinks in /bin (mdk, mdstate,
  …, plus `/init reset`).
- `tty-run.py` — fallback for ACM-only boots (adbd failed to come
  up): connect to the mainline CDC-ACM tty (USB vid `0525`),
  run `mdk` then `dmesg`, and finally `reset`.
- `full.sh` — from LK fastboot: restore U-Boot to `boot`, reboot into
  U-Boot, boot the mainline image, run the reader.
- `ub-boot.sh` — from U-Boot fastboot: boot the mainline image and run the
  reader.

## U-Boot watchdog: pet on USB activity

The TOPRGU watchdog is armed with the hardware maximum window (~16 s) and
stays armed in the fastboot loop.  `gkiw_fastboot_poll()` (called every
fastboot USB poll) pets it **only when the MUSB interrupt handler saw new
USB activity** (`gkiw_usb_activity` counter in `mt6765_musb_interrupt()`),
and `gkiw_board_pet()` pets it on an explicit host request
(`fastboot getvar gkiw-pet`).  A progressing download therefore keeps the
board alive indefinitely, while a stalled transfer, a vanished host or a
wedged gadget lets the watchdog expire and reset into LK fastboot instead
of hanging forever with the watchdog stopped.  Note there is no background
petted idle state: at an idle fastboot prompt the board resets to LK after
~16 s unless the host pets it.

`fastboot_preboot()` re-arms the watchdog before booting Linux.  The
initramfs init and the CCCI HS1/HS2 wait loops pet the same TOPRGU from
Linux, so a healthy kernel session is not cut at 16 s, while a hung kernel
still recovers to LK fastboot.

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
