# Reproduction

## Boot

- Kernel image: `/tmp/opencode/b0lte-adb3.img` (header v2,
  base 0x80000000, kernel 0x80200000, ramdisk 0x88000000,
  DTB 0x89000000, tags 0x80000100). Bootargs in DTS.
- Cold boot: S-Boot → harness U-Boot (boot partition,
  `bootcmd=fastboot usb 0`) → host `fastboot boot <img>`.
- Watchdog cycle: kill host heartbeat
  (`/tmp/opencode/adb-heartbeat.py`, serial RF8M40550Q) →
  ~75 s → device in fastboot → `fastboot boot <img>`.
  (S-Boot-direct kernel boot in this path; U-Boot skipped —
  FP behaviour identical either way, itself a data point.)
- Recovery if wedged in U-Boot: phone in Odin/download mode →
  `heimdall flash --BOOT build-exynos9820/boot.img`.

## Stack load order (per boot)

```
insmod tzdev_core.ko
insmod scsi_srpmb-teegris.ko        # SRPMB + USI00 clk holds
insmod gkiw-fpclkhold.ko            # test: USI00 clk holds + 0x202c bit21
insmod gkiw-fppwr.ko                # test: LDO/RST/SLEEP sequence
mount ro sda26→/tmp/vendor, sda25→/tmp/system; bind to /vendor,/system
cp linker64 → /system/bin (tmpfs)
LD_PRELOAD=/tmp/propshim.so (propshim2.so) 
tzdaemon --log=file --verbose=normal &
tzts_daemon &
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
