# Sony Xperia U (`kumquat`, ST25i) second-stage bootloader

Hardware-verified development U-Boot second stage for the Sony Xperia U
(`kumquat`, ST-Ericsson NovaThor U8500 / DB8500 v2.2 + AB8500 rev 3.3),
chainloaded from unlocked Sony **S1Boot** (`CRH1099189_R10E010`) as a native
Sony ELF32 image (`gkiw-2ndstage-kumquat.elf`, `PH[0]` at `0x00008000`, dummy
`PH[1]` at `0x01000000`, inside S1Boot's verified `0x00000000..0x05efffff`
range).

## Memory map

The Xperia U has 512 MiB of DRAM (`0x00000000..0x20000000`) with Rio Grande
firmware/modem/hwmem carveouts verified from Sony's stock `6.1.1.B.1.10` kernel
command line and `arch/arm/mach-ux500/board-rio-grande.c`:

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| S1Boot ATAGS | `0x00000100` | — | Inherited via `r2` (`mach=420`, `androidboot.serialno`) |
| U-Boot (`CONFIG_TEXT_BASE`) | `0x00008000` | — | S1Boot loads ELF `PH[0]` here; relocates near `0x05eb7000` |
| Initial stack (`SYS_INIT_SP_ADDR`) | `0x00800000` | — | Grows downward, safely above U-Boot and ATAGS |
| Dummy ramdisk (`PH[1]`) | `0x01000000` | ~50 B | Satisfies S1Boot ELF loader |
| `fdt_high` / `initrd_high` | `0x05800000` | — | Keeps Linux DTB & initrd in Bank 0 below relocated U-Boot |
| Modem (`mtrace` + `mshared` + `modem`) | `0x06000000` | 32 MiB | Excluded from U-Boot DRAM banks |
| RAM gap | `0x08000000` | 32 MiB | Between modem and ISSW; excluded from U-Boot DRAM banks |
| `mem_issw` (secure world) | `0x0a000000` | 1 MiB | Excluded from U-Boot DRAM banks |
| `hwmem` (display / GPU pool) | `0x0a100000` | 71 MiB | Excluded from U-Boot DRAM banks; MCDE scanout lives here |
| Fastboot download buffer | `0x10000000` | 128 MiB | Inside Bank 1 (`0x0e800000..0x1fe00000`) |
| Linux pstore (`ramoops`) | `0x1fe00000` | 1 MiB | Reserve with `no-map` in Linux DT (matches `KEXEC_HARDBOOT_START`) |
| 2ndstage console log (`gkiw_log`) | `0x1ff00000` | 128 KiB | Two 64 KiB slots at Sony `CRASH_LOGS_START`, warm-reset preserved |

U-Boot exposes only Bank 0 (`0x00000000..0x05f00000`) and Bank 1
(`0x0e800000..0x1fe00000`), so U-Boot relocation and LMB never touch modem,
ISSW, hwmem/framebuffer, ramoops, or `gkiw_log`.

## Building

Requires a 32-bit ARM cross-compiler (`arm-none-eabi-` or
`arm-linux-gnueabihf-`), `bison`, `flex`, and `dtc`:

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/sony/kumquat/harness/2ndstage.conf
```

This produces:

- `.bootloader/build-u8500-kumquat/u-boot-dtb.bin`
- `.bootloader/build-u8500-kumquat/gkiw-2ndstage-kumquat.elf` (Sony ELF32 for `fastboot flash boot`)

## Flashing & booting via Sony S1Boot fastboot

> **Important (Sony S1Boot `fastboot boot` bug):** S1Boot `CRH1099189_R10E010`
> cannot run `fastboot boot` on any image — `fastboot_emulation()` places the
> download buffer at fixed `hwmem` `0x0a100000`, and `plf_boot_elf()`
> unconditionally calls `dlfree(0x0a100000)`, faulting into ISSW secure RAM at
> `0x0a0ffffc`. Always install the 2ndstage with `fastboot flash boot` using the
> Sony ELF32 image (`gkiw-2ndstage-kumquat.elf`). Keep a stock Sony ELF32 kernel
> backup (`stock-kernel-b10.elf`) handy to restore Android at any time.

1. Enter Sony S1Boot fastboot mode (`0fce:0dde`): power off the Xperia U, hold
   **Volume Up**, and connect USB until the notification LED lights **blue**
   (cold Vol+ fastboot times out in ~5 s unless a host command connects; arm
   `fastboot flash boot` first).

2. Flash the 2ndstage and reboot:

```sh
fastboot flash boot .bootloader/build-u8500-kumquat/gkiw-2ndstage-kumquat.elf
fastboot reboot
```

3. U-Boot enumerates over High-Speed USB as `18d1:d00d` (`USB download gadget`)
   with the device's real serial number from S1Boot ATAGS (`BX9030V0CX` on the
   bringup unit; falls back to `kumquat-<uid>` from DB8500 BackupRAM1):

```sh
fastboot devices -l
fastboot getvar all
fastboot oem uboot-cmd:"gkiw log"
fastboot oem uboot-cmd:"wdt list"
fastboot oem pstore:1ff10000:80
```

4. Boot a Linux kernel (Android v0 ATAGS or Android v2 DTB `boot.img`) directly
   over High-Speed USB (~5.6 MB/s PIO; `fastboot_preboot()` arms `db8500_wdt`
   for 15 s so any hung kernel automatically resets back into U-Boot):

```sh
fastboot boot boot.img
```

5. Drop cleanly back to Sony S1Boot fastboot (`0fce:0dde`, stays open
   indefinitely on warm reset) at any time without touching buttons:

```sh
fastboot oem uboot-cmd:"gkiw fastboot"
```

   (On Windows hosts, bind WinUSB with Google's Android Bootloader
   `DeviceInterfaceGUIDs` `{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}` to
   `VID_18D1&PID_D00D` so `fastboot.exe` recognizes the device.)

## Hardware notes (verified on Xperia U `ST25i`)

- **S1Boot teardown quirks**: Right before jumping to `0x00008000`, S1Boot
  writes `PRCM_TCR = 0x00020000` (`TENSEL=0`, stopping all MTU timer clocks),
  gates all `CLKRST5` peripheral clocks (`0x7fff`), leaves `GPIO8` (ULPI pins
  256–267) in plain GPIO mode on normal boot, and leaves `AB8500_MAIN_WDOG`
  (`0x0201 = 0x11`, `0x0202 = 0x7f`) armed at 127 s.
- **Timer (`MTU0`)**: `board_early_init_f()` writes `PRCM_TCR = 0x000200ff`
  (`DOZE_MODE | TENSEL_MASK`, 2.4 MHz `timclk`), and
  `arch/arm/dts/u8500-sony-kumquat-u-boot.dtsi` overrides `u8500-u-boot.dtsi`'s
  133 MHz `clock-frequency` back to `<2400000>` so U-Boot timers run at 1:1
  wall-clock speed.
- **USB gadget**: `board_late_init()` un-gates `PRCM_PER5CLK_MGT` and
  `CLKRST5` bits 0–1 (USBOTG + GPIO8), muxes `GPIO8` bits 0–11 (GPIO 256–267)
  to `ALT_A` (ULPI), requests 38.4 MHz `PRCMU SYSCLK` via PRCMU mailbox 3
  (`MB3H_SYSCLK = 0x0e`), disables S1Boot's 127 s `AB8500_MAIN_WDOG` (`0x0201`),
  raises `VINTCORE12` (`0x0380`) to 1.30 V normal mode and `VUSB` (`0x0382`) to
  3.3 V, and toggles `AB8500_USB_PHY_CTRL` (`0x058a`) cleanly into `DEVICE_EN`
  before probing `ux500-musb` (`0xa03e0000`, PIO).
- **Watchdog & reset**: DB8500 PRCMU A9 watchdog via mailbox 4 (`db8500_wdt`,
  15 s timeout, serviced every 1000 ms while idle in fastboot) and
  `PRCM_APE_SOFTRST` (`0x80157228`) with 16-bit (`strh` / `writew`) TCDM reset
  reason at `0x801b8ff8` (`0x5500` S1Boot fastboot, `0x5501` normal).
- **Console**: `nulldev` serial console (`CONFIG_CONSOLE_RECORD=y`) feeding
  `gkiw_log` at `0x1ff00000` (read over USB via `gkiw log` / `oem pstore`).
  MCDE video is disabled during headless fastboot (`S1Boot` leaves
  `PRCM_MCDECLK_MGT` gated off).
- **Battery & USB charger**: `0106-kumquat-ab8500-battery-charger.patch` adds
  AB8500 GPADC OTP-calibrated battery voltage (`MAIN_BAT_V`, ch 8), signed
  instantaneous battery current from the AB8500 coulomb counter (bank `0x0C`,
  4 Hz, 10 mOhm sense resistor), battery temperature via `BAT_CTRL` (ch 1 with
  7 uA current source and Sony SEMC Type 1/2 NTC curves), Sony BA600
  temperature-dependent impedance compensation (`V_ocv = V_term - I * R(T)`
  with `120..595 mOhm` cell ESR + 34 mOhm PCB ground lift + 10 mOhm FG shunt,
  matching Linux `ab8500_fg`), and 4.20 V / 500 mA stepped USB charging with
  periodic 4-minute charger watchdog kicks from `gkiw_fastboot_poll()` and
  `gkiw_board_pet()`. Exposed through `fastboot getvar` (`battery-voltage`,
  `battery-current`, `battery-temp`, `charger-online`, `battery-status`,
  `battery-current-sign`, `gkiw-pet`) and `gkiw battery`.
- **Internal eMMC & ext4 `gkiw sdboot` (`0107-kumquat-emmc-sdboot.patch` + global `0119-gkiw-sdboot-ext4.patch`)**:
  - `board_init()` enables `PRCM_PER2CLK_MGT`, programs `PRCM_SDMMCCLK_MGT` to
    `99.84 MHz` (`PLLDDR / 8`), un-gates `CLKRST2` `SDI4` + `GPIO6` clocks, and
    muxes `GPIO 197..207` (`mc4_a_1`) to `ALT_A` before `initr_mmc()`, bringing
    up `sdi4: mmc@80114000` (`arm_pl180_mmci`, `UX500V2_MMCI_ID = 0x10480180`)
    at full 8-bit `49.92 MHz` High-Speed (`7.1 MiB/s` PIO ext4 reads).
  - `CONFIG_BOOTCOMMAND="gkiw sdboot 0:b; fastboot usb 0"` probes `userdata`
    (`mmcblk0p11`, DOS partition `0:b`, `ext4` or `FAT`) via `FS_TYPE_ANY`:
    - When no `/2ndstage-<serial>` or `/2ndstage` payload is present, falls
      through immediately to permanent `fastboot usb 0`.
    - When a payload is present, opens a **10 s fastboot window**
      (`GKIW_SDBOOT_FASTBOOT_WAIT_MS = 10000`, ignoring passive `fwupd` hotplug
      `getvar` probes; any active fastboot command aborts sdboot and keeps
      fastboot open), then loads and boots `/2ndstage/boot.img` (`bootm` at
      `0x10000000`) or raw `zImage` + DTB (`bootz` in Bank 0 `0x00800000`).
  - Verified live on `BX9030V0CX`: `M8G2FB` 7.3 GiB eMMC at 8-bit `49.92 MHz`,
    `ext4load` `20,168,704 B` in `2.7 s` (`7.1 MiB/s`), untouched 10 s fastboot
    expiry auto-booting `/2ndstage/boot.img` into mainline Linux 6.18 ADB in
    23 s, active fastboot command cleanly cancelling the countdown, and clean
    no-payload fallback straight to fastboot.
- **Fastboot flashing with sparse support (`0108-kumquat-fastboot-internal-rootfs.patch`)**:
  - Enables `CONFIG_FASTBOOT_FLASH=y`, `CONFIG_FASTBOOT_FLASH_MMC=y`,
    `CONFIG_FASTBOOT_FLASH_MMC_DEV=0`, and `CONFIG_IMAGE_SPARSE=y` in
    `soc/stericsson/u8500/harness/gkiw-u8500.config` (128 MiB download buffer,
    so host `fastboot` splits sparse images automatically).
  - Sets `fastboot_partition_alias_internal_rootfs=0:b` and
    `fastboot_partition_alias_userdata=0:b` in `gkiw-kumquat.env` (using
    U-Boot's built-in `part_get_info_by_name_or_alias()`), so
    `fastboot flash internal_rootfs <img.simg>` (or `userdata`, `erase`, and
    `getvar partition-{size,type}:internal_rootfs`) target `mmcblk0p11` on MBR.
