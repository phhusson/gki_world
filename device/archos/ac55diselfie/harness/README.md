# Archos 55 Diamond Selfie (AC55DISELFIE / MSM8937) harness notes

This is the 5.5" Archos 55 Diamond Selfie, codename `ac55diselfie`
(`QCAC55DISELFIE`), on Qualcomm **MSM8937** (Snapdragon 430, eight Cortex-A53,
Adreno 505, 4 GiB RAM). Stock is Android 6.0.1 (MMB29M, 20160906).

**Status: working 2ndstage U-Boot with eMMC flashing and PMIC battery/charger.**
Verified on hardware (2026-12-18): chainloaded from stock LK via `fastboot boot`,
enumerates U-Boot 2027.01-rc3 fastboot (`version: 0.4`) with the factory serial
(`341a366c`) from LK's FDT, parses both SMEM DRAM banks (3.75 GiB), brings up the
58.2 GiB SK Hynix eMMC (`sdhci@7824900`, 8-bit DDR52, GPT partition table +
`fastboot flash`), reports live PM8937/PMI8950 battery/charger telemetry
(`gkiw-fastboot battery`, `battery-temp`, `gkiw battery`) and WLED4 backlight
control (`gkiw backlight`, turned off at boot), and serves `gkiw-pet`,
`gkiw-fastboot log` (persistent across warm resets), `oem uboot-cmd`, and clean
`fastboot reboot` / `fastboot reboot bootloader` via IMEM `0x0860065c` + APCS
`wdt_reboot`.

## First stage

The stock bootloader is Qualcomm **LK** (`fastboot getvar kernel: lk`), variant
`QRD eMMC`, and critically **`secure: no`** — it accepts unsigned images, so the
chainload approach applies. `adb reboot bootloader` reaches it; `fastboot reboot`
returns to Android.

Board info from `fastboot oem log`:

```
chenfei board info 0x00000126,0x00010000,0x0000000b,0x0000000,0x0002000b
Qseecom Init Done in Appsbl; secure app region addr=0x85b00000 size=0x800000
Not able to search the panel      <- LK does not drive this panel
udc_start()
```

## Boot image contract

Decoded from `~/tmp/Archos55DiamondSelfie/work/boot.img` (Android boot header v0,
kernel gzip with the DTB appended, `second_size` 0):

| Field | Value |
|---|---|
| base | `0x80000000` |
| kernel | `0x80008000` (offset `0x8000`) |
| ramdisk | `0x81000000` (offset `0x01000000`) |
| second | `0x80f00000` (size 0) |
| tags | `0x80000100` |
| page size | 2048 |
| header | v0 |
| kernel | gzip, DTB appended after the gzip stream |

Stock cmdline: `console=ttyHSL0,115200,n8 androidboot.console=ttyHSL0
androidboot.hardware=qcom ... androidboot.bootdevice=7824900.sdhci
earlycon=msm_hsl_uart,0x78B0000`.

Open question: whether MSM8937 LK honours the header addresses or forces fixed
ones (MSM8909 LK ignored them). The stock image uses `0x80008000`, the standard
Qualcomm kernel load address, so matching it is safe either way. The DTB channel
for the 2ndstage (embedded in `u-boot-dtb.bin` vs QCDT vs `dt` partition) is also
to be confirmed at bringup.

## Memory map

Verified live from SMEM (`bdinfo` in U-Boot):

| Bank | Range | Size |
|---|---|---|
| DRAM bank 0 | `0x10000000`–`0x80000000` | 1.75 GiB |
| DRAM bank 1 | `0x80000000`–`0x100000000` | 2.00 GiB |

Stock reserved windows (from live `/proc/device-tree/reserved-memory`):

| Region | Address | Size |
|---|---|---|
| TZ / other_ext (secure) | `0x85b00000` | 13 MiB (SMEM @ `0x86300000`, 1 MiB) |
| modem | `0x86800000` | 80 MiB |
| reloc | `0x8b800000` | 24 MiB |
| splash | `0x90000000` | 20 MiB |

2ndstage layout (verified in `bdinfo`):

| Region | Address | Size |
|---|---|---|
| U-Boot load / entry | `0x80008000` | ~480 KiB (early SP at `0x80400000`) |
| U-Boot relocated + heap/stack/TLB | `0x9ae89380`–`0x9d000000` | ~33.5 MiB (`board_get_usable_ram_top` = `0x9d000000`) |
| Linux pstore/ramoops | `0x9d000000` | 1 MiB (`no-map`, `ramoops`) |
| 2ndstage console log | `0x9f100000` | 128 KiB (2×64 KiB, `gkiw,console-log`) |
| fastboot download buffer | LMB (`0xe3600000`) | 128 MiB |

## Peripherals (from the boot image DTB / mainline msm8937.dtsi)

| Block | Node | Compatible | Address |
|---|---|---|---|
| GCC clocks | `clock-controller@1800000` | `qcom,gcc-msm8937` | `0x1800000` (Alpha PLL GPLL0 @ `0x21000`) |
| SPMI arbiter | `spmi@200f000` | `qcom,spmi-pmic-arb` | `0x200f000` (PM8937 USID 0/1, PMI8950 USID 2/3) |
| SDCC1 (eMMC) | `sdhci@7824900` | `qcom,sdhci-msm-v4` | `0x7824900` (hc) / `0x7824000` (core), 58.2 GiB 8-bit DDR52 |
| Console UART | `serial@78b0000` (blsp1_uart2) | `qcom,msm-uartdm-v1.4` | `0x78b0000` (disabled; no wired UART) |
| USB OTG | `usb@78db000` | `qcom,ci-hdrc` (+ `qcom,usb-hs-phy-msm8916`) | `0x78db000` |
| Watchdog | `watchdog@b017000` | `qcom,kpss-wdt` | `0xb017000` (30 s APCS watchdog) |

## eMMC storage and flashing

The `sdhci@7824900` node stays `status = "disabled"` in the DTS so boot-time DM
never risks wedging fastboot. At the end of `qcom_late_init()` (after the APCS
watchdog is armed and USB clocks are up), U-Boot runs `gkiw_mmc_init` non-fatally:
it enables SDCC1 GCC clocks (GPLL0 / 8 = 100 MHz), binds `qcom,sdhci-msm-v4` via
`lists_bind_fdt()`, probes `UCLASS_MMC`, and selects `mmc dev 0`. Plain
`fastboot flash <part> <img>`, `fastboot getvar partition-type:<part>`,
`partition-size:<part>`, `mmc info`, and `part list mmc 0` work out of the box.

## Battery, charger, and backlight

SPMI (`spmi@200f000`) drives PM8937 (USID 0/1) and PMI8950 (USID 2/3). Note that
upstream U-Boot's `spmi-msm.c` encoded 1-byte transactions with `bc = 1` (writing
2 bytes and clobbering `off + 1` with `0x00`); `0106-spmi-msm-timeout.patch` fixes
`bc = 0`, adds PMIC arbiter v3 handling, and bounds the status poll.

`drivers/power/pmi8950_battery.c` (`0107-pmi8950-battery.patch`) provides:
- **Voltage**: PMI8950 FG Gen2 SRAM `0x5cc[1..2]` via IMA (`0x4400`), with PM8937
  legacy VADC (`0x3100`, `VBAT_SNS`/`VPH_PWR` calibrated against `REF_625MV`/
  `REF_1250MV`) as fallback.
- **Current**: PMI8950 FG Gen2 SRAM `0x5cc[3]`/`0x5d0[0]`, sign-flipped so
  charging is positive (`gkiw-fastboot battery`, `gkiw battery`).
- **Temperature**: PMI8950 FG Gen2 SRAM `0x550[2..3]` (`0.0625 K/LSB`, reported in
  decidegrees C via `fastboot getvar battery-temp`).
- **Charger state**: PMI8950 SMBCHG `USB_CHGPTH` (`0x1310`) and `CHGR_STS`
  (`0x100e`) for `charger-online` and `battery-status`.
- **Backlight**: PMI8950 WLED4 (`0xd900` on USID 3) via `gkiw backlight`, turned
  off in `qcom_late_init()`.

## Recovery

Stock LK fastboot is reachable with `adb reboot bootloader` (Android installed)
or the hardware key combo (Volume Down + Power on Archos). A full stock firmware
backup is in `~/tmp/Archos55DiamondSelfie/backup/` (incl. `boot.img`, `aboot.img`,
GPT), verified by `device_md5.txt` / `local_md5.txt`.