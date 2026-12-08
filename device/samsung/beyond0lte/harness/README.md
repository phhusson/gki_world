# Galaxy S10e (beyond0lte) harness notes

This device currently has only the development second stage.  There is no
mainline Linux device tree or kernel config for the S10e in this repository
yet, so `bootimg.yaml` describes the boot image wrapper, not a full Linux
port.

## First stage

S-Boot is the first stage.  It does not accept a mainline device tree and
ignores the boot image cmdline and most offsets; it loads the kernel payload
from a Samsung/Android boot image.  The second stage is that payload: a raw
`u-boot.bin` in header v1, page size 2048, with `SEANDROIDENFORCE` appended.

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc soc/samsung/exynos9820/harness/2ndstage.conf
# .bootloader/build-exynos9820/boot.img
```

Keep a copy of the stock `boot.img` before flashing.  The loader cannot
restore the stock boot chain by itself.

## Flash

Put the phone in download mode and write `boot.img` to the `boot` partition
with Odin or heimdall.  For Odin, the file must be inside a ustar tar whose MD5
is appended to the tar:

```sh
cd .bootloader/build-exynos9820
tar --format=ustar -cf uboot.tar boot.img
md5sum -t uboot.tar >> uboot.tar
mv uboot.tar uboot.tar.md5
```

Some S10 units verify the boot chain and reject an unsigned image.  The
`SEANDROIDENFORCE` trailer is present, but whether every S10e S-Boot accepts it
is not known.

## Get back into the second stage

After a Linux test or a crash, `fastboot reboot-bootloader` resets.  S-Boot
reloads the flashed `boot.img`, which is this loader again.  If the phone does
not enumerate, use the stock key combination for download mode and flash a
known image; do not rely on the second stage to recover itself.

## UART

The debug UART is at `0x10440000`, 115200.  Its pinmux is configured by S-Boot
before the second stage runs, so neither the bootloader nor Linux should add a
UART pinctrl node.  The physical test points on the S10e board have not been
located; USB is the planned evidence path.

## Pstore and console log

The second stage reserves and uses:

| Region | Address | Size |
|--------|---------|------|
| Linux pstore (ramoops) | `0xfd910000` | 2 MiB |
| 2ndstage console log | `0xfdb10000` | 128 KiB |
| fastboot download buffer | `0xe1900000` | 128 MiB |

The Linux device tree in the boot image must reserve the pstore and log
regions with `no-map`, and its ramoops sizes must match
`soc/samsung/exynos9820/harness/gkiw-exynos9820.config`.  The host helper's
default addresses are the Amlogic ones, so pass the Exynos addresses
explicitly:

```sh
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0xfd910000 --size 0x200000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0xfdb10000 --size 0x20000
```

The U-Boot hook that places the loader below 4 GiB also pulls it below the
pstore and log windows, so a reset does not erase the data it is meant to
leave for the next boot.

## Watchdog

There is no Exynos 9820 watchdog driver in this U-Boot yet.  A hung Linux boot
is not guaranteed to reset.  S-Boot may leave a watchdog running, but that has
not been measured.  Do not enable an Exynos watchdog in Linux until the USB
ACM shell is reliable; a watchdog that Linux pets with no way back in turns a
hung boot into a phone that needs a physical power cycle.

## Still missing

- No hardware run of any kind; see `soc/samsung/exynos9820/harness/README.md`.
- No Linux device tree for `beyond0lte`.
- No panel, touch, PMIC, modem or high-DRAM-bank support in the second stage.
- No Exynos 9820 watchdog driver.

## Bringup log (2026-12-02/03, SM-G970F)

The loader now boots on hardware and gives evidence without a UART.

### What works

- Video console: S-Boot's boot-logo framebuffer (`s3cfb.bootloaderfb`,
  `0xca000000`, 1080x2280, stride 4320, BGRX) is described as a
  `simple-framebuffer`, and `stdout`/`stderr` are `serial,vidconsole`.  The
  16x32 bitmap font gives 67x71 characters.
- Panic evidence: `CONFIG_PANIC_HANG` with a flush, plus `board_panic_display()`
  that draws the console record straight into the framebuffer (no stdio, no
  DM) and pushes it with the DECON trigger.  This is what found the
  `console_devices[]` NULL write: `CONSOLE_MUX` without
  `SYS_CONSOLE_IS_IN_ENV` takes the "scan the stdio list" `console_init_r()`
  path, whose `console_devices_set()` writes through the never-allocated
  `console_devices[file]` pointer.
- Idle watchdog: no fastboot command for 120 s clears the boot-mode word and
  resets normally, so S-Boot reloads the loader and fastboot returns.  Panics
  and hangs still write `0x12345671` and return to Odin after a 20 s pause,
  which keeps a loader whose USB is broken flashable.
- Kernel boot watchdog: the Exynos9 hardware WDT at `0x10050000` is armed for
  60 s by `fastboot_preboot()` before a kernel boot.  If the kernel (or
  `bootm`) hangs, the SoC resets and S-Boot reloads this loader; measured at
  60 s with no cable or key interaction.
- MAX77705 MUIC I2C: the Type-C/charger chip is on the CMGP3 USI block
  (`0x15d60000`, MUIC half at 7-bit `0x25`).  A small polled driver using the
  vendor register map reads and writes it; `USB path to AP ok` means the
  `CTRL1_W` `COM_USB` switch was committed.

### Flashing workflow

The loader brings up the UFS device and exposes its GPT over fastboot, so it
can write its own boot partition:

```sh
fastboot flash boot boot.img
```

`getvar partition-size:boot` reports the 55 MiB window and the write goes
through the SCSI block device.  Odin is now only the recovery path, needed
when USB or fastboot itself is broken.

- From download mode, `heimdall flash --BOOT boot.img` is that recovery path.
  The Odin session is one-shot per cable event: after a failed attempt,
  replug before retrying.
- The loader's own USB now enumerates without a replug: at fastboot stage 5
  the board opens and re-closes the MUIC data switch so the host sees the
  disconnect it needs to re-enumerate.
- If the loader is instead written from Android (`su -c dd .../sda14` then
  `adb reboot`), fastboot comes up at `04e8:6602` within seconds.
- `adb shell su -c "reboot download"` goes straight to Odin mode, which is
  still the scriptable way into recovery.

### USB fastboot

Working deterministically: after a download-mode flash the loader starts,
sets up the USB clocks and PHY, and fastboot enumerates at `04e8:6602`
within 20-30 s (no cable replug, either orientation).

The boot log is readable over fastboot:

```sh
gkiw-fastboot --serial RF8M40550Q log --addr 0xfdb10000 --size 0x20000 --current
```

It shows the four USB clocks (133.3/66.7/133.3/26 MHz), the PHY reset
ordering, `USB path to AP ok`, and the gadget stages.  The MAX77705
`CC_STATUS1` stays at `NO_DETERMINATION` even when USB works, so the
Type-C/CC block is not on the device-mode path.

The `bota*` partitions read as all zeros from Android, but the `sdb` LUN
contains S-Boot itself (AArch64, linked near `0x02000000`).  Its
disassembly is where the PHY reset ordering and the MAX77705 byte-wise
opcode protocol were recovered.
