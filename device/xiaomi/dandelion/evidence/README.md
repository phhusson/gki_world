# dandelion evidence bundle

Read-only capture from the live Xiaomi Redmi 9A (`dandelion`), claimed as
`dandelion` on USB port `1-2` and reached over `adb root`.  Nothing was flashed
or written to the device.

## Identity

- `identity.json` — machine-readable summary: claim, serials, chip id, stock
  fingerprints, partition hashes and kernel-source reference.
- `props.txt` — full `getprop` output.
- `cmdline.txt`, `version.txt`, `boot-identity.txt`, `compatible.txt`.
- `partitions.txt` — GPT partition map and `/dev/block/by-name` links.
- `mounts.txt`, `devices.txt`.

## Hardware

- `cpu-mem.txt` — CPU features, `/proc/meminfo` (2 GiB model).
- `cpufreq.txt` — the two A53 clusters and their OPP tables.
- `clk-clk_summary.txt` — live clock tree from debugfs.
- `regulator-regulator_summary.txt` — live regulator tree from debugfs.
- `iomem.txt`, `interrupts.txt`, `gpio.txt` — physical address map, IRQs and
  GPIO state.
- `i2c.txt`, `spi.txt`, `input.txt`, `mmc.txt`, `power_supply.txt`,
  `thermal.txt`, `drm.txt`, `net-usb.txt`, `gpu.txt` — peripheral inventory.
- `dmesg.txt` — live kernel log (ring buffer is dominated by later
  suspend/resume traffic; the earliest boot lines have rolled over).

## Device tree and boot image

- `lk-validation.md` — LK image format, boot-image parser, mblock address
  asserts, USB PHY comparison and the RGU fastboot flag.
- `lk-bootimg-check.txt` — automated check of the final second-stage image
  against LK's expected offsets and addresses.
- `lk-strings.txt`, `proinfo-strings.txt` — bootloader/product strings.
- `2ndstage-build.txt` — reproducible build record, image hash and the
  recovery-partition hardware test.
- `uboot-getvar.txt`, `uboot-log.txt` — U-Boot fastboot identity and boot log
  captured while the 2ndstage was booted from the `recovery` partition.
- `uboot-mmc.txt` — read-only eMMC probe: `mmc list`, `mmc info`, GPT
  partitions and an LBA-1 read showing `EFI PART`.
- `uboot-fastboot-flash.txt` — `fastboot flash recovery` issued from U-Boot,
  plus the read-back MD5 that matches the host image.
- `uboot-battery.txt` — v17 battery/charger/backlight test: voltage, signed
  current, charger status, backlight off/on and a restarted charge cycle.
- `raw/recovery-stock.img` — verified stock recovery dump used as the restore
  point for that test (git-ignored).
- `2ndstage-build.txt` — reproducible build record and image hash.
- `fdt.dtb` / `fdt.dts` — live FDT (`MT6762G`, after LK applied the DTBO).
- `stock-kernel.dts` — DTB appended to the stock Image.gz (base MT6765 tree).
- `stock-boot.dtb.dts` — v2 dtb section of the stock boot image (identical to
  the appended tree).
- `stock-dtbo.dts` — decoded single-entry DTBO overlay (panel, touch, charger,
  pinctrl, camera fragments).
- `kernel_config.txt` — `zcat /proc/config.gz` (4.9.190 vendor config).
- `raw/` — stock partition images and extracted kernel/ramdisk/DTB.  This
  directory is git-ignored; reproduce with the commands below.

## Reproduce

```sh
adb root
adb exec-out 'dd if=/dev/block/by-name/boot bs=4096' > raw/boot.img
adb exec-out 'cat /sys/firmware/fdt' > fdt.dtb
adb shell 'zcat /proc/config.gz' > kernel_config.txt
adb shell dmesg > dmesg.txt
```
