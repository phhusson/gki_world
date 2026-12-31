# R36S (`noname/r36s`, Rockchip RK3326) second-stage bootloader

Development U-Boot second stage for the R36S handheld game console (Rockchip
RK3326 / K36 `rf3536k3ka` variant), running at AArch64 EL2 under upstream
open-source Trusted Firmware-A (`PLAT=px30`, PSCI 1.1, **no proprietary BL31
or OP-TEE**). Only the tiny 10 KiB DDR init blob is reused from stock.

## SD card layout

Matches the stock R36S SD card contract (decoded from `~/tmp/R36S/sdcard`):

| Region | Start sector | Byte offset | Size | Contents |
|--------|--------------|-------------|------|----------|
| Protective MBR + GPT | `0..33` | `0x000000` | 17 KiB | Valid primary GPT (and backup at end of image) |
| `idbloader.img` | `64` | `0x008000` | ~524 KiB | Stock DDR V2.08 + Rockchip miniloader |
| `uboot.img` | `16384` | `0x800000` | 4 MiB | 4× 1 MiB Rockchip `LOADER  ` slots (`gki_world` 2ndstage) |
| `trust.img` | `24576` | `0xc00000` | 4 MiB | 2× 2 MiB `BL3X` slots carrying upstream OSS TF-A BL31 (no OP-TEE) |
| Partition 1 (`boot`) | `32768` | `0x1000000` | 256 MiB | FAT32 (`GKIWBOOT`, `PARTUUID=a1b2c3d4-e5f6-4701-89ab-012345678901`) carrying `/2ndstage/` |
| Partition 2 (`rootfs`) | optional | — | remainder | ext4 (`gkiw-root`, `PARTUUID=a1b2c3d4-e5f6-4701-89ab-012345678902`) e.g. Debian 13 arm64 |

On boot, 2ndstage opens a 10 s USB fastboot window and then runs `gkiw sdboot 0:1`
to boot `/2ndstage/Image.gz`, `/2ndstage/dtbs/rockchip/rk3326-gkiw-r36s.dtb`,
and `/2ndstage/cmdline` directly from Partition 1.

## Memory map

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| BL31 + Rockchip ATAGS | `0x00000000` | 2 MiB | BL31 @ `0x00040000..0x00072000`; excluded from U-Boot DRAM |
| U-Boot (`CONFIG_TEXT_BASE`) | `0x00200000` | — | Miniloader load target; relocates near `0x1bc00000` |
| Initial stack | `0x01e00000` | — | Grows downward, safely above U-Boot |
| `gkiw sdboot` FDT | `0x01e00000` | 2 MiB | Bank 0 (`0x00200000..0x08400000`) |
| `gkiw sdboot` kernel | `0x02000000` | 64 MiB | Bank 0 |
| `gkiw sdboot` ramdisk | `0x06000000` | 32 MiB | Bank 0 (`fdt_high` / `initrd_high` = `0x08000000`) |
| Reserved gap | `0x08400000` | 32 MiB | Kept free for optional BL32/OP-TEE |
| Fastboot download buffer | `0x10000000` | 128 MiB | Inside Bank 1 (`0x0a400000..0x1c000000`) |
| Linux pstore (`ramoops`) | `0x1c000000` | 1 MiB | Reserved `no-map` in Linux DT |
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
- Configures safe charging limits on boot (`4.20 V` max charge voltage, `1.0 A` charge current, `4.5 V` / `1.5 A` USB input limits, `300 mA` analog termination, charger enabled). Charging power enters via the dedicated `DC` USB-C port (`RK817_SYS_STS` bit 6 `PLUG_IN_STS`).
- Exposes `gkiw battery`, `gkiw-fastboot battery`, and fastboot `getvar` (`battery-voltage`, `battery-current`, `battery-current-sign`, `charger-online`, `battery-status`; `battery-temp` is `unavailable` because no battery thermistor is populated on the R36S).
- Wires `gkiw_board_poweroff()` to `RK817_SYS_CFG3` `DEV_OFF` (`0xf4` bit 0).

## Building

1. Build upstream open-source TF-A BL31 (`PLAT=px30`, PSCI 1.1, no OP-TEE):

```sh
soc/rockchip/rk3326/harness/build-bl31.sh
```

2. Build the 2ndstage U-Boot and Rockchip `LOADER  ` image:

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/noname/r36s/harness/2ndstage.conf
```

3. Assemble a bootable SD card image (boot-only or dual-partition with `/2ndstage/` populated):

```sh
device/noname/r36s/harness/mksdcard.sh \
    --stock ~/tmp/R36S/sdcard \
    --boot-mb 256 --root-mb 2048 \
    --kernel .bootloader/build-r36s-linux/Image \
    --dtb .bootloader/build-r36s-linux/rk3326-noname-r36s.dtb \
    --cmdline "root=PARTUUID=a1b2c3d4-e5f6-4701-89ab-012345678902 rootfstype=ext4 rw rootwait console=tty0 loglevel=7 watchdog.open_timeout=60"
```

Or boot directly over MaskROM USB (`2207:330d`) with OSS TF-A BL31 + EL2 U-Boot:

```sh
device/noname/r36s/harness/usbboot.py
```

## Flashing & fastboot commands

- **Write to microSD**:
  ```sh
  sudo dd if=.bootloader/out/noname-r36s/r36s-2ndstage-sdcard.img \
      of=/dev/sdX bs=4M status=progress conv=fsync
  ```
- **Connect via USB-C OTG port** (`18d1:d00d` `USB download gadget`):
  ```sh
  fastboot -s 1e9d326c010be78f getvar all
  fastboot -s 1e9d326c010be78f oem uboot-cmd:"gkiw log"
  fastboot -s 1e9d326c010be78f boot boot-linux.img
  ```
- **Flash files directly into the FAT boot partition** (via `0122-gkiw-fastboot-flash-fs-file.patch`, 1-indexed partition numbers or GPT partition names, auto-creating parent directories):
  ```sh
  fastboot -s 1e9d326c010be78f flash mmc0:1:2ndstage/Image.gz Image.gz
  fastboot -s 1e9d326c010be78f flash mmc0#boot:2ndstage/dtbs/rockchip/rk3326-gkiw-r36s.dtb rk3326-noname-r36s.dtb
  ```
- **Drop to Rockchip MaskROM (`2207:330d`) over USB** (for `rkdeveloptool`):
  ```sh
  fastboot -s 1e9d326c010be78f oem uboot-cmd:"gkiw fastboot"
  ```
