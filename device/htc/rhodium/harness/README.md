# HTC Touch Pro2 (Rhodium) second-stage bootloader

Development-only second stage for the HTC Touch Pro2 (`rhodium`, Qualcomm
MSM7200A), chainloaded from Windows Mobile 6.5 (CE 5.2) using **HaRET**.

## Memory map

EBI1 RAM starts at `0x10000000` (256 MiB total across two 128 MiB banks
`0x10000000..0x18000000` and `0x20000000..0x28000000`; HaRET autodetects
`0x0d000000` = 208 MiB).

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| SMEM / HTC DEX | `0x01f00000` | 1 MiB | HTC DEX mailbox at `0x01ffc100`, reboot ack at `0x01ffc0a0` |
| U-Boot (`CONFIG_TEXT_BASE`) | `0x10008000` | — | HaRET loads `KERNEL` at `RAMADDR + 0x8000` |
| Initial stack (`SYS_INIT_SP_ADDR`) | `0x10200000` | — | Grows downward |
| WinCE framebuffer | `0x15100780` | 750 KiB | 480x800 RGB565 |
| Fastboot buffer | `0x16000000` | 40 MiB | `0x16000000..0x18800000` (below relocated U-Boot LMB) |
| Linux pstore (`ramoops`) | `0x1a000000` | 1 MiB | Reserve with `no-map` in Linux DT |
| 2ndstage console log (`gkiw_log`) | `0x1a100000` | 128 KiB | Two 64 KiB slots |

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
- **Watchdog**: none available on MSM7200A/PM7540. `0xc0100020..0xc01000ff` are
  RAZ/WI (no APPS WDT0 on MSM7200A), PM7540 (PMIC3) has no internal programmable
  watchdog register and ARM9 owns SSBI (`0xa8100000`) exclusively, and ARM9's
  `RPCCALL` server table on radio `61.27t.25.23U` does not expose `DOG_KEEPALIVE`
  (`0x30000015`).

## Verified on hardware

- Headless `prm` + `pcp` + `prun /haret.exe /default.txt` boots into fastboot
  (`rhodium-4117b362`) in ~2 s.
- `gkiw-fastboot log` returns a clean boot log at `0x1a100000` with
  `max-download-size: 0x02800000` and no LMB warnings.
- `gkiw-fastboot battery` and `fastboot getvar all` report live calibrated
  pack readings (`~4166 mV`, `+76 mA` charging, `38.0 °C`, `online: 1`).
- `fastboot reboot` returns `OKAY` and cleanly reboots back into Windows Mobile
  (`0bb4:0b2f`).
