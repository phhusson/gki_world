# R36S (`gameconsole/r36s`, Rockchip RK3326) second-stage bootloader

Development U-Boot second stage for the R36S handheld game console (Rockchip
RK3326 / K36 `rf3536k3ka` variant), loaded from microSD by Rockchip's stock
first stage (`idbloader.img` DDR V2.08 + miniloader + `trust.img` BL31 v2.3 /
OP-TEE) at `0x00200000` in AArch64 EL2.

## SD card layout

Matches the stock R36S SD card contract (decoded from `~/tmp/R36S/sdcard`):

| Region | Start sector | Byte offset | Size | Contents |
|--------|--------------|-------------|------|----------|
| Protective MBR + GPT | `0..33` | `0x000000` | 17 KiB | Valid primary GPT (and backup at end of image) |
| `idbloader.img` | `64` | `0x008000` | ~524 KiB | Stock DDR V2.08 + Rockchip miniloader |
| `uboot.img` | `16384` | `0x800000` | 4 MiB | 4× 1 MiB Rockchip `LOADER  ` slots (`gki_world` 2ndstage) |
| `trust.img` | `24576` | `0xc00000` | 4 MiB | 2× 2 MiB stock `BL3X` slots (BL31 v2.3 + OP-TEE) |
| Partition 1 (`boot`) | `32768` | `0x1000000` | 64 MiB | FAT32 partition (`BOOT`) for `/2ndstage/` payloads |

## Memory map

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| BL31 + Rockchip ATAGS | `0x00000000` | 2 MiB | BL31 @ `0x00040000..0x00072000`; excluded from U-Boot DRAM |
| U-Boot (`CONFIG_TEXT_BASE`) | `0x00200000` | — | Miniloader load target; relocates near `0x1bc00000` |
| Initial stack | `0x01e00000` | — | Grows downward, safely above U-Boot |
| `gkiw sdboot` FDT | `0x01e00000` | 2 MiB | Bank 0 (`0x00200000..0x08400000`) |
| `gkiw sdboot` kernel | `0x02000000` | 64 MiB | Bank 0 |
| `gkiw sdboot` ramdisk | `0x06000000` | 32 MiB | Bank 0 (`fdt_high` / `initrd_high` = `0x08000000`) |
| Stock OP-TEE (BL32) | `0x08400000` | 32 MiB | Excluded from U-Boot DRAM banks |
| Fastboot download buffer | `0x10000000` | 128 MiB | Inside Bank 1 (`0x0a400000..0x1c000000`) |
| Linux pstore (`ramoops`) | `0x1c000000` | 1 MiB | Reserve with `no-map` in Linux DT |
| 2ndstage console log (`gkiw_log`) | `0x1c100000` | 128 KiB | Two 64 KiB slots |
| Framebuffer (`simplefb` / `vidconsole`) | `0x1d000000` | 2 MiB | 640×480 32 bpp `XRGB8888` (`stride=2560`) |

## Display & backlight

2ndstage brings up the stock 3.5" 640×480 MIPI-DSI LCD (NV3051D / K36
`rf3536k3ka`) directly from VOP-big (`0xff460000`), DW-MIPI-DSI (`0xff450000`),
and INNO DSI D-PHY (`0xff2e0000`):

- **Panel power / reset:** `GPIO0_B5` active-high (`vcc18_lcd_n`), `GPIO3_B7` active-low reset.
- **Mode:** 640×480 @ 30 MHz pixel clock (`DCLK_VOPB`), 4-lane RGB888 burst mode (228 Mbps/lane).
- **Console:** `stdout=serial,vidconsole` / `stderr=serial,vidconsole` with 8×16 font (80×30 text) mirrored alongside `gkiw_log`.
- **Backlight:** `PWM1` (`0xff200010`, `GPIO0_C0` func 1, 40 kHz / 25000 ns period, default 800/1023), controllable via `fastboot oem uboot-cmd:"gkiw backlight <on|off|0-1023>"`.

## Battery, charger & poweroff

2ndstage probes the RK817 PMIC on `i2c0` (`0xff180000`, addr `0x20`, 10 mΩ sense resistor):

- Enables the RK817 gas-gauge ADCs (`ADC_CONFIG0 = 0xfc`, average mode `GG_CON = 0x04`) with factory `VCALIB0`/`VCALIB1` voltage calibration and `IOFFSET` current calibration.
- Configures safe charging limits on boot (`4.20 V` max charge voltage, `1.0 A` charge current, `4.5 V` / `1.5 A` USB input limits, `300 mA` analog termination, charger enabled). Note that the R36S `OTG` USB-C port is data-only; charging power enters via the dedicated `DC` USB-C port (`RK817_SYS_STS` bit 6 `PLUG_IN_STS`).
- Exposes `gkiw battery`, `gkiw-fastboot battery`, and fastboot `getvar` (`battery-voltage`, `battery-current`, `battery-current-sign`, `charger-online`, `battery-status`; `battery-temp` is `unavailable` because no battery thermistor is populated on the R36S).
- Wires `gkiw_board_poweroff()` to `RK817_SYS_CFG3` `DEV_OFF` (`0xf4` bit 0).

## Building

1. Build the 2ndstage U-Boot and Rockchip `LOADER  ` image:

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/gameconsole/r36s/harness/2ndstage.conf
```

2. Assemble the bootable SD card image (combining stock `idbloader.img` and
   `trust.img` from a stock dump with the newly built `gkiw-2ndstage-r36s-uboot.img`):

```sh
device/gameconsole/r36s/harness/mksdcard.sh \
    --stock ~/tmp/R36S/sdcard
```

This writes `.bootloader/out/gameconsole-r36s/r36s-2ndstage-sdcard.img`.

## Flashing & testing

- **Write to microSD**:
  ```sh
  sudo dd if=.bootloader/out/gameconsole-r36s/r36s-2ndstage-sdcard.img \
      of=/dev/sdX bs=4M status=progress conv=fsync
  ```
- **Boot & connect via USB-C OTG port** (not the DC charging port):
  Console output uses `nulldev` (never blocks on unclocked UART pads) and is
  recorded continuously to `gkiw_log` (`0x1c100000`). U-Boot enumerates as
  `18d1:d00d` (`USB download gadget`):
  ```sh
  fastboot devices -l
  fastboot getvar all
  fastboot oem uboot-cmd:"gkiw log"
  fastboot boot boot.img
  ```
- **Drop to Rockchip MaskROM (`2207:330d`) over USB** (for `rkdeveloptool`):
  ```sh
  fastboot oem uboot-cmd:"gkiw fastboot"
  ```
