# Galaxy S10e (beyond0lte) harness notes

This device has the development second stage and a mainline Linux board layer
in [`../linux`](../linux/README.md).  `bootimg.yaml` describes the boot image
wrapper; the board tree, config and bring-up notes live in that directory.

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

The second stage arms the Exynos9 watchdog at `0x10050000` for 60 s just
before booting a kernel.  There is no Linux watchdog driver for the Exynos9820
in the port tree, so the Linux userspace owner reloads `WTCNT` through
`/dev/mem` (see [`../linux`](../linux/README.md)).  It only pets while the host
keeps writing to the second USB ACM port.

This is now the normal recovery path: a hung kernel, a crashed host harness or
an unplugged cable resets the SoC, S-Boot reloads the flashed second stage and
fastboot comes back by itself.  Odin is still only the hardware key combo.

The PMU reset gate (`CLUSTER0_NONCPU_INT_EN`, `0x1244` bit 2) is unmasked by
the second stage.  Do not map the PMU page through `/dev/mem` in Linux: the
kernel already maps it Device, and the Normal-NC alias faults with `SIGBUS` on
first access.

## Linux bring-up (2026-12-08)

A mainline image now reaches Alpine userspace and exposes two USB ACM ports:
`/dev/ttyACM0` is a root shell, `/dev/ttyACM1` is the watchdog heartbeat.  See
[`../linux/README.md`](../linux/README.md) for the kernel base, the port-patch
series, the board DTS, the working command line and the host commands.

Working command line:

```text
console=tty0 earlycon keep_bootcon nokaslr clk_ignore_unused
```

`clk_ignore_unused` avoids the `clk_disable_unused` initcall hang.  All eight
cores now come up; the board tree must describe the two DRAM banks above 4 GiB
and reserve the EL2 firmware window at the top of the last bank.  With only
the low 2 GiB, the SMP kernel crashes in the SLUB/page allocator before
userspace.  Proof from the shell:

```text
~ # uname -a
Linux (none) 7.2.0-gabddec696bc3-dirty #1 SMP PREEMPT aarch64 Linux
~ # nproc
8
~ # cat /sys/devices/system/cpu/online
0-7
~ # ls /sys/class/udc
10c00000.usb
```

Stopping the host heartbeat resets the board in about 60 s plus the S-Boot
reload; measured 75 s to fastboot at `04e8:6602`.

## I2C and charger

Four USI/HSI2C buses are enabled in the board tree.  `i2c-3`
(`15d60000.i2c`) carries the MAX77705, and both the fuel gauge and charger
bind:

```text
i2c-3: max77705 @ 0x66, fuel-gauge @ 0x36, charger @ 0x69
/sys/class/power_supply/max170xx_battery
/sys/class/power_supply/max77705-charger
```

The fuel gauge reports live `VOLTAGE_NOW=4327500` and `CURRENT_NOW=-8125`;
the charger reports `ONLINE=1 STATUS=Full`.  The S10e board tree uses the
vendor's 3000 mAh / 4.35 V cell values.

The S6SY761 touchscreen is also up on `i2c-0` (`0x48`).  The main PMIC
(S2MPS19 behind ACPM) provides its rails: `tsp_io` on LDO19M at 1.8 V and
`tsp_avdd` on LDO27M at 3.0 V, both enabled.  The driver registers
`/dev/input/event0` as `s6sy761`.

The S2DOS05 display PMIC binds at `i2c-2` (`0x60`) and registers the panel
rails `panel_vddr` (1.6 V), `panel_vdd3` (1.8 V) and `panel_vci` (3.0 V).
They stay disabled until the panel/DSI driver claims them.

The BCM47752 sensor hub is up on USI16/SPI17 (`0x10970000`).  The board tree
powers its core from LDO21M (`vdd_mcu_1p8`, 1.8 V, always on) and describes
the vendor handshake lines.  The port's out-of-tree `brcm_sensorhub.ko` binds
`spi0.0` (`spi:bcm47752`), creates `/dev/ttyBCM`, `/dev/bbd_*` and the
`/sys/class/sensors` devices; the port's `hubd` daemon then loads the 486-RPC
firmware patch (445 KB in 0.9 s) and reaches `hub ready after 1.2 s`.  With
mask 513 enabled, `accel_3d` reports live samples (`x=228 y=65 z=4027`,
scale `0.002394 m/s²`).  The mainline `samsung,sensorhub-rinato/thermostat`
driver is an older protocol and does not bind; see
[`../linux/README.md`](../linux/README.md#sensor-hub-bcm47752) for the module
and daemon build/run steps.  A mainline-API replacement also exists in
`global/drivers/iio/imu/bcm47752/`: it loads the patch with
`request_firmware()` and exposes all sensors (accelerometer, gyroscope,
magnetometer, barometer, temperature, ambient light, proximity) as standard IIO
channels, with no `/dev/bbd_*`, `/dev/ttyBCM` or `sec` class.

The MAX77705 haptic block drives the vibration motor from PERIC0 PWM channel 1
(`gpp3-1`) with the `vdd_motor` boost on `gpg1-7`; the mainline
`max77693-haptic` driver registers an input/FF device.  `gkiw-vibtest` plays a
3 s effect and compares accelerometer RMS idle versus vibrating (4.24 ->
11.50, 2.7x).

Both CS35L40 amplifiers bind at `0x40`/`0x41` as CS35L41 revision A0 on the
`hsi2c38` bus.  The audio card is up: the ABOX drives the amplifiers on UAIF1
and the CS47L93 codec on UAIF0/SPI2.  Microphone capture works on PCM `00-01`
after `gkiw-mic-on` selects the internal DMICs (`AIF1TX1/2 = IN3L/IN4L`); a
30 s room capture reads RMS 60.5/52.2 with peaks around 600 and 0.07% silent
samples, i.e. broadband ambient/fan noise.  The speaker path was not
exercised on purpose.

Bluetooth (BCM4375) is also up on the PERIC1 serial port (`serial1`,
`0x10840000`).  After loading the vendor `bcm4375B1_murata.hcd` as
`/lib/firmware/brcm/BCM.hcd`, the controller reports `BCM4375B1 ... build
0157` and HCI 5.0 with BD address `43:75:b1:00:1f:ac`.  `gkiw-bt down` followed
by `gkiw-bt uscan 8` scans over the HCI user channel; the legacy raw channel
does not deliver command events on this kernel.

The front camera (S5K3J1) is identified: its I2C bus is `/dev/i2c-5` (the
vendor `hsi2c@10880000`, not the rear-camera `hsi2c3`), MCLK1 and reset
(`cam-rst`) are up, and the separate S2MPB02 camera PMIC is on `/dev/i2c-4`.
After writing the four 3J1 rails through the S2MPB02, the sensor answers at
`0x10` and register `0x0002` reads `a1 01` (ID `0xA101`).  The rails and the
full sequence are documented in
[`../linux/README.md`](../linux/README.md#front-camera-probe-s5k3j1).

The S2MPB02 rails are managed by the out-of-tree `s2mpb02` module
(`global/drivers/mfd/s2mpb02/`).  The board overlay's `/etc/gkiw/boot.sh`
loads it at boot, so the rails are already enabled before `gkiw-cam.sh` reads
the sensor.  The S5K3J1 itself is a minimal V4L2 subdev
(`global/drivers/media/i2c/s5k3j1/`); the same boot hook loads it and
`gkiw-cam.sh` reads `/sys/bus/i2c/devices/5-0010/chip_id`.

The capture stack is also started: the boot hook loads `exynos-csis.ko`,
which powers `PD_ISPPRE` and reports `CSIS version 0x05020000 (v5.2.0)`.
The D-PHY and VCDMA/DMAOUT path are the next steps; see
[`../linux/README.md`](../linux/README.md#capture-stack-csis).

The S6E3FA7 panel/DSI path is also blocked.  The port's DECON/DSIM source is
not hardware-tested; on this S10e the debug bring-up found: `samsung,pll-clock-
frequency` is required in `&dsim0`; with `CONFIG_EXYNOS_IOMMU` off the DECON
`iommus` property defers the probe (remove it); the DRM master bind then hangs
in `drm_vblank_init()`'s kthread worker, and with that skipped the card's
`renderD128` device_add queues a devtmpfs request that the devtmpfsd never
dequeues, while the panel DSI `device_add()` hangs at `bus_probe`.  These are
kthread/scheduler/device-core problems, not Exynos display register code.  The
ordering is timing-sensitive: extra devtmpfsd instrumentation moves the hang
earlier into the DSI probe/master bind, so this needs a dedicated stable
device-core/component/PM bring-up.
The console remains the S-Boot `simple-framebuffer` through simpledrm; the
S2DOS05 rails are registered.

The embedded UFS storage also comes up.  The SoC tree already has the host
(`13d60000.ufs`), its PHY (`13d64000`) and the reset/reference pins, so the
board only enables `&ufs_0`; the boot loader leaves the storage rail on, so no
regulator is switched.  The link trains at `FAST series_B G_3 L_2` (HS-G3, two
lanes) and the device is a Samsung `KLUDG4U1EA-B0C1` (~128 GB) on `host0`,
exposed as `/dev/sda` with the stock GPT and its 31 partitions
(`bota0/1/2/3`, `efs`, `steady`, `uhcfg`, `dtb`, `dtbo`, `boot`, `recovery`,
`radio`, `persistent`, `misc`, `keyrefuge`, `keydata`, `vbmeta`, `system`,
`vendor`, `product`, `userdata`).  Reading and writing through the block layer
works.

## Still missing

- No panel, touch, PMIC, modem or high-DRAM-bank support in the second stage.
- No mainline Linux watchdog driver for the Exynos9820; userspace owns the
  timer via `/dev/mem` for now.
- The `clk_disable_unused` hang still needs a real fix instead of the
  `clk_ignore_unused` workaround.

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
- Idle and panic recovery: no fastboot command for 120 s, or a panic/hang,
  clears the boot-mode word and resets normally, so the loader comes back on
  its own.  Odin is only the hardware key combo now.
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
