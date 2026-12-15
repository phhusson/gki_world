# Reproduction

## Boot

- Kernel image: `/tmp/opencode/b0lte-adb3.img` (header v2,
  base 0x80000000, kernel 0x80200000, ramdisk 0x88000000,
  DTB 0x89000000, tags 0x80000100). Bootargs in DTS.
  `b0lte-adb4.img` is the same with the patched s3c64xx
  4BURST/alignment-gate driver and pdma0/spi_2 DMA DT
  (see 07-differential-tests.md "RESOLVED: s3c64xx 4BURST").
- Cold boot: S-Boot → harness U-Boot (boot partition,
  `bootcmd=fastboot usb 0`) → host `fastboot boot <img>`.
- Watchdog cycle: kill host heartbeat
  (`/tmp/opencode/adb-heartbeat.py`, serial RF8M40550Q) →
  ~75 s → device in fastboot → `fastboot boot <img>`.
  (S-Boot-direct kernel boot in this path; U-Boot skipped —
  FP behaviour identical either way, itself a data point.)
- Recovery if wedged in U-Boot: phone in Odin/download mode →
  `heimdall flash --BOOT build-exynos9820/boot.img`.
- Return from stock GSI (2026-12-13): `adb reboot bootloader`
  → Odin/heimdall (verify PIT CPU tag `LSI9820` first; check
  no *other* Samsung is in download mode — heimdall targets
  the first detected device). Do NOT run `print-pit
  --no-reboot` before flashing: it leaves a session that
  wedges the following flash (`--resume` flash exits without
  uploading; plain flash then fails "Failed to reset
  device"). Flash directly in a fresh session:
  `heimdall flash --BOOT .bootloader/build-exynos9820/boot.img`
  → U-Boot fastboot (`RF8M40550Q`) → `fastboot boot` mainline.

## Stack load order (per boot)

Modules/daemons are NOT in the ramdisk; push per boot from
host (`linux-exynos9820/.../tzdev_core.ko`,
`.../scsi_srpmb-teegris.ko`, `/tmp/opencode/fpclkmod/
gkiw-fpclkhold.ko`, `gkiw-fppwr.ko`, `propshim2.so`).
Vermagic must match booted kernel.

```
insmod /tmp/tzdev_core.ko
insmod /tmp/scsi_srpmb-teegris.ko   # SRPMB + USI00 clk holds
insmod /tmp/gkiw-fpclkhold.ko       # test: USI00 clk holds + 0x202c bit21
insmod /tmp/gkiw-fppwr.ko           # test: LDO/RST/SLEEP sequence
mount -o ro /dev/sda26 /tmp/vendor  # vendor partition
mount -o ro /dev/sda25 /tmp/system  # GSI rootfs image (full root layout)
mount --bind /tmp/vendor /vendor
# sda25 is a full rootfs image whose internal symlinks assume
# it is mounted at / ; bind-mounting its root at /system
# loops (/system/bin -> /system/bin, system_ext self-loop).
# Emulate Android layout instead:
rmdir /system; ln -s /tmp/system/system /system
ln -s /tmp/system/system/system_ext/apex /apex
mount -t tmpfs tmpfs /system/bin
cp <real linker64 from system/bin/bootstrap/> /system/bin/linker64
mkdir -p /data/log /data/vendor/tee/srt /mnt/vendor/efs/tee/srt
# Daemons MUST be exec'd via /vendor/bin pathname (tzdev
# credential UUID derives from exe path; /tmp/tzdaemon gets
# "Connection reset by peer" from root task instantly):
LD_PRELOAD=/tmp/propshim2.so LD_LIBRARY_PATH=/apex/com.android.runtime/lib64/bionic:/system/lib64:/vendor/lib64 \
  setsid /vendor/bin/tzdaemon --log=file --verbose=normal &
LD_PRELOAD=/tmp/propshim2.so LD_LIBRARY_PATH=... \
  setsid /vendor/bin/tzts_daemon &
# tzdaemon log /data/log/tzdaemon.log: "Session established",
# "Root TA notified ACSD Ready" = success.
```

## FINGER test client

`/tmp/opencode/fpclient4` (static, IW protocol over
/dev/tziwsock): deploy TA from file, open session, probe
cmd17 then cmd16 with arg from argv[3]:

```
timeout 25 /tmp/fpclient4 /tmp/fp-trustlet.bin 0 <arg>
# arg2: fast -1 (~2 ms)   arg3: retry loop >70 s   arg4: type-check, "Sensor is not ready!!"
```

Clients: fpclient5 (+cmd1 Prepare first), fpclient8–12
(esecom variants), fpclient13/14 (Samsung Pay).
Test modules (host `/tmp/opencode/fpclkmod/`): gkiw-fpclkhold,
gkiw-fppwr, gkiw-fpdiag2 (CMU/sysreg dump, SW_CONF/div pokes,
pin poll), gkiw-gate (raw USI00 gate bits), gkiw-idleip (PMU),
gkiw-pl330poll, gkiw-sfr (EL3 SMC_CMD_REG probe),
gkiw-usiread, gkiw-fpread, gkiw-logread (U-Boot log @0xfdb10000).

## Key host-side artifacts

- TA disassembly: `/tmp/opencode/ta.dis` (fp-ta.elf), `fpcsmc.dis` (FP_CSMC)
- Vendor sources: `/tmp/opencode/srpmb/` (Samsung excerpts),
  `spi-s3c64xx-vendor.c`, `pl330-vendor.c`, `vendor-clk.c`,
  `usi_v2.c`, `et5xx-spi.c`, `abox_gic.c`, `linux-smc-vendor.h`
- Stock dumps: `stock-beyond0.dts`, `recovery-live.img`
  (fresh pull; startup_old.tzar carved at file offset 0x1b659d8),
  `bl-sdb.img`, `boot-stock.img`, `tas/` (all 27 trustlets)
- Snapshots: `.bootloader/tzdev-fp-wip{6,7,8,9}-20261213.tar.gz`,
  `.bootloader/tas-stock-20261213.tar.gz`
- Non-FP SPI proof: `/sys/bus/spi/devices/spi0.0` = cs47l93
  (USI01, madera bound, audio works).
