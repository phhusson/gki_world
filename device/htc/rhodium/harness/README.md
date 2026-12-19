# HTC Touch Pro2 (Rhodium) second-stage bootloader

Development-only second stage for the HTC Touch Pro2 (`rhodium`, Qualcomm
MSM7200A), chainloaded from Windows Mobile 6.5 (CE 5.2) using **HaRET**.

## Memory map

EBI1 RAM spans two disjoint banks (verified from WinCE `mmu_l1.bin` and live
U-Boot probing):

- **Bank 0 (`EBI1_CS0`)**: `0x10000000..0x16c00000` (108 MiB usable; `0x17000000..0x18000000` is MPU-protected and `0x18000000..0x20000000` aliases Bank 0)
- **Bank 1 (`EBI1_CS1`)**: `0x20000000..0x28000000` (128 MiB distinct; `0x20000000..0x27e00000` exposed to U-Boot)

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| SMEM / HTC DEX | `0x01f00000` | 1 MiB | HTC DEX mailbox at `0x01ffc100`, reboot ack at `0x01ffc0a0` |
| U-Boot (`CONFIG_TEXT_BASE`) | `0x10008000` | — | HaRET loads `KERNEL` at `RAMADDR + 0x8000`; relocates near `0x16ba1000` |
| Initial stack (`SYS_INIT_SP_ADDR`) | `0x10200000` | — | Grows downward |
| `sdboot` raw `zImage` | `0x11000000` | 14 MiB | Above decompressed `Image` (`0x10008000..0x10d00000`) |
| `sdboot` raw DTB | `0x11e00000` | 2 MiB | `GKIW_SDBOOT_FDT_ADDR` |
| `sdboot` raw initramfs | `0x12000000` | 47 MiB | `GKIW_SDBOOT_RAMDISK_ADDR` |
| `initrd_high` / `fdt_high` | `0x14f00000` | — | Keeps relocated initrd + FDT below `framebuffer@15100000` |
| WinCE framebuffer | `0x15100000` | 1 MiB | 480x800 RGB565 live display at `0x15100780` |
| Fastboot / `sdboot` `boot.img` buffer | `0x20000000` | 64 MiB | `0x20000000..0x24000000` in Bank 1 (zero overlap with Bank 0) |
| Linux pstore (`ramoops`) | `0x27e00000` | 1 MiB | Reserve with `no-map` in Linux DT |
| 2ndstage console log (`gkiw_log`) | `0x27f00000` | 128 KiB | Two 64 KiB slots at top of Bank 1 |

## Building

Requires a 32-bit ARM cross-compiler (`arm-none-eabi-` or `arm-linux-gnueabi-`):

```sh
CROSS_COMPILE=arm-none-eabi- \
global/harness/2ndstage/scripts/build.sh \
    --soc device/htc/rhodium/harness/2ndstage.conf
```

This produces `.bootloader/build-msm7200a/u-boot-dtb.bin`.

## Booting via HaRET from Windows Mobile

1. Push `haret.exe` (with ARMv6 `Z`/prefetch-flush + headless CLI script
   support), [`haret/default.txt`](haret/default.txt), and
   `.bootloader/build-msm7200a/u-boot-dtb.bin` to the root of Windows Mobile
   internal storage over ActiveSync / SynCE (`pcp` requires `prm` before
   overwriting):

```sh
prm :/u-boot-dtb.bin
pcp .bootloader/build-msm7200a/u-boot-dtb.bin :/u-boot-dtb.bin
prun /haret.exe /default.txt
```

   ActiveSync (RNDIS) mode in Windows Mobile keeps the ChipIdea USB HS OTG
   controller (`0xa0800000`) and ULPI PHY powered and clocked.

2. Connect with `fastboot` and `gkiw-fastboot`:

```sh
fastboot devices
global/harness/2ndstage/host/gkiw-fastboot --serial rhodium-4117b362 log
global/harness/2ndstage/host/gkiw-fastboot --serial rhodium-4117b362 battery
fastboot -s rhodium-4117b362 reboot
```

## Hardware hooks (verified from WinCE `nk.exe` & `battery.dll`)

- **Reboot (`reset_cpu` / `fastboot reboot`)**: sends HTC DEX `0x8e`
  (`0x01ffc100`, doorbell `0xc0100418 = 1`), waits for ARM9 ack bit 4 at
  `0x01ffc0a0`, takes ownership of GPIO 25 (`0xa9100504 |= BIT(9)`), sets func 0
  (`0xa9100410 = 25`, `0xa9100414 = 0`), and drives `PS_HOLD` (GPIO 25) low
  (`0xa9300c00` / `0xa9300c08`). Cleanly reboots back into Windows Mobile.
- **Battery & USB charging**:
  - `board_late_init()` enables 500 mA USB charging (`GPIO 32 = 0`,
    `GPIO 88 = 1`, `GPIO 44 = 0` active-low charger enable). `GPIO 28` reports
    VBUS (`charger-online`).
  - HTC DEX `0x8a` refreshes 5 `u16` ADC words at `0x01ffc110`. Calibration
    scales from WinCE `battery.dll`:
    - `battery-voltage`: `raw_v * 1370.51669 / 1250` (mV)
    - `battery-current`: `raw_c * 306.7901 / 1250 - raw_dc * 811.68831 / 1250`
      (signed mA, positive while charging)
    - `battery-temp`: Beta=4360 NTC curve in deci-°C
- **microSD (`gkiw sdboot 0:1`)**: `board_init()` enables `vreg_gp6` (2.85 V)
  via HTC DEX `0x15` (`BIT(23)`), muxes TLMM GPIOs `62..67` to SDCC2 ALT2
  (`cfg=0x48`, `OE2` bits `19..24`), and configures GPIO `38` as active-low
  card-detect. The `msm7k_sdcc` PIO `DM_MMC` driver drives SDCC2 (`0xa0500000`)
  at up to 25 MHz 4-bit (~1 MiB/s FAT32 reads). Default `bootcmd` is
  `gkiw sdboot 0:1; fastboot usb 0`, probing the FAT32 microSD partition 1 in
  order:
  1. `/2ndstage-<serial>/boot.img` or `/2ndstage-<serial>/{zImage,dtb,initramfs,cmdline}`
  2. `/2ndstage/boot.img` (Android v0 image via `bootm`)
  3. `/2ndstage/zImage` + `/2ndstage/dtbs/msm7200a-htc-rhodium.dtb` (+ optional
     `/2ndstage/initramfs`, `/2ndstage/cmdline`) via `bootz`
  4. Falls back to `fastboot usb 0` when no card or no `/2ndstage` payload is
     present.
- **Watchdog**: none available on MSM7200A/PM7540. `0xc0100020..0xc01000ff` are
  RAZ/WI (no APPS WDT0 on MSM7200A), PM7540 (PMIC3) has no internal programmable
  watchdog register and ARM9 owns SSBI (`0xa8100000`) exclusively, and ARM9's
  `RPCCALL` server table on radio `61.27t.25.23U` does not expose `DOG_KEEPALIVE`
  (`0x30000015`).

## Verified on hardware

- Headless `prm` + `pcp` + `prun /haret.exe /default.txt` boots into fastboot
  (`rhodium-4117b362`) in ~2 s when no `/2ndstage` payload is on the microSD.
- `mmc info` and `fatls mmc 0:1` enumerate a 58.2 GiB SDXC card at 25 MHz 4-bit
  and read FAT32 at ~1 MiB/s.
- Automatic `gkiw sdboot 0:1` boots both `/2ndstage/boot.img` (`bootm`) and raw
  ARM32 `/2ndstage/{zImage,initramfs,cmdline,dtbs/msm7200a-htc-rhodium.dtb}`
  (`bootz`) straight into mainline Linux 6.18.65 USB ADB without fastboot.
- `gkiw-fastboot log` returns a clean boot log at `0x27f00000` with
  `max-download-size: 0x04000000` and no LMB warnings.
- `gkiw-fastboot battery` and `fastboot getvar all` report live calibrated
  pack readings (`~4168 mV`, `+61 mA` charging, `33.4 °C`, `online: 1`).
- `fastboot boot` boots mainline Linux 6.18.65 (`armv6l`) to live USB ADB
  (`rhodium-4117b362`).
- `fastboot reboot` returns `OKAY` and cleanly reboots back into Windows Mobile
  (`0bb4:0b2f`).
