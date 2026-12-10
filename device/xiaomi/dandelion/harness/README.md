# Redmi 9A (dandelion) second-stage harness

Board data for the gki_world development bootloader on the Xiaomi Redmi 9A
(`M2006C3LG`, MT6762G, MT6765 family).  The mechanism is shared; see
[`global/harness/2ndstage/README.md`](../../../../global/harness/2ndstage/README.md).

## Status

Boots.  The secondstage is flashed to `boot` (U-Boot v28); `fastboot boot
boot-linux.img` boots mainline 6.18 to userspace and the CDC-ACM gadget.
The stock boot and recovery images remain in `evidence/raw/`.

## What is known from the live device

| Item | Value |
|------|-------|
| Model | Xiaomi Redmi 9A, `M2006C3LG` |
| Codename | `dandelion` (`ro.boot.hwname`, `ro.product.odm.device`) |
| Variant | `dandelion_eea`, EEA/Global (`ro.boot.hwc=Global`) |
| SoC | MT6762G, `ro.board.platform=mt6762`, FDT compatible `mediatek,MT6765` |
| CPU | 8x Cortex-A53, 4x 2.001 GHz + 4x 1.5 GHz |
| RAM | 2 GiB (`ro.boot.ddrsize=2`, MemTotal 1819920 kB) |
| PMIC | MT6357 |
| Charger | TI BQ2560x on I2C5 at `0x6b` |
| eMMC | 32 GB (`BJTD4R`, manfid `0x15`, HS400) |
| Display | 720x1600, panel `hx83012d_vdo_hdp_boe_tongxingda` |
| Touch | Novatek SPI (`NVTCapacitiveTouchScreen`) |
| WiFi/BT | CONNAC, `mediatek,wifi` / `mediatek,mt6765-consys` |
| GPU | PowerVR GE8320 (`pvrsrvkm`) |
| Serial | `HQ7D8HDMT4RKW8R8` |
| Unlock | `ro.boot.flash.locked=0`, `ro.boot.verifiedbootstate=orange` |

The full evidence bundle is in [`../evidence/`](../evidence/), including
`fdt.dts`, `stock-kernel.dts`, `stock-dtbo.dts`, `kernel_config.txt`, clock and
regulator summaries, partition map and the raw stock images under
`evidence/raw/`.

## What the port adds

- `soc/mediatek/mt6765/harness/patches/0100-mt6765-soc-support.patch`:
  a minimal U-Boot MT6765 target (ARM64, mach-mediatek, generic timer, MTK
  UART, MTK TOPRGU watchdog) and MUSB peripheral glue for the MT6765
  `mediatek,mt6765-usb20` controller.  The clock gates match
  `clk-mt6765.c`: UART0 is INFRA_AO bit 22, USB is INFRA_AO bit 8, the UART
  mux is `CLK_CFG_2` bit 16/update 10, and the USB mux is `CLK_CFG_5`
  bit 16/update 22.
- `device/xiaomi/dandelion/harness/patches/0101-dandelion-board.patch`:
  the minimal U-Boot devicetree, the `mt6765_dandelion_defconfig`, and the
  board string.
- `2ndstage.conf`: addresses, patch directories and host-helper defaults.

The stock first stage (MTK preloader + LK) still owns DDR, the PSCI monitor,
the UART pinmux and the USB PHY power rails.  U-Boot does not reinitialise
any of them.

## Stock boot image contract

Decoded from the live `boot` partition:

```text
kernel   0x40080000    Image.gz (9,946,296 bytes)
ramdisk  0x51b00000    gzip cpio (756,731 bytes)
second   0x40f00000    empty
tags     0x47880000
dtb      0x47880000    same 97,185-byte device DTB as appended after the gzip
pagesize 2048
header   v2
cmdline  "bootopt=64S3,32N2,64N2 buildvariant=user"
```

The DTB is the base MT6765 tree; LK applies the one-entry `dtbo` overlay
(143,001 bytes) to produce the live `MT6762G` tree with the panel, touch,
charger and pinctrl fragments.

The second-stage chainload image keeps the stock kernel address, the stock
tags address and LK's `LK_RAMDISK_BASE` (`0x51b00000`), compresses the payload
with gzip, and appends the device DTB.  The dummy ramdisk must live at
`0x51b00000`: LK's mblock allocator asserts `ramdisk_addr == LK_RAMDISK_BASE`
before it will boot.  U-Boot's fastboot buffer later reuses that RAM; the
dummy ramdisk is not needed after U-Boot starts.

## Memory map

| Region | Address | Notes |
|--------|---------|-------|
| 2ndstage image | `0x40078000` base | Android v2 header, LK loads at +0x8000 |
| 2ndstage payload | `0x40080000..0x40081000` | ARM64 Image header, branches to U-Boot |
| U-Boot | `0x40081000..~0x41000000` | text, BSS, heap slack |
| LK log/pstore | `0x47c80000..0x47dd0000` | avoid: ram_console/pstore/minirdump/ATF |
| LK boot-image scratch | `0x4e000000..0x56000000` | 128 MiB; LK loads boot.img here before decompressing |
| 2ndstage dummy ramdisk | `0x51b00000` | LK_RAMDISK_BASE; LK's mblock allocator asserts this |
| Linux kernel | `0x45000000` | `base + 0x04f88000`, up to 80 MiB |
| Linux ramdisk | `0x4a000000` | `base + 0x09f88000`, up to 80 MiB |
| Linux DTB | `0x4f000000` | `base + 0x0ef88000` |
| fastboot buffer | `0x50000000..0x58000000` | 128 MiB; overwrites the dummy ramdisk after U-Boot starts |
| Linux pstore | `0x5c000000..0x5c100000` | 1 MiB, `no-map` |
| 2ndstage log | `0x5c100000..0x5c120000` | 128 KiB, two slots |
| U-Boot malloc/stack | `0x5f000000..0x60000000` | top of the 512 MiB floor |

The Linux devicetree in `../../board.dts` and `soc/mediatek/mt6765/mt6765.dtsi`
reserves both the harness regions and the stock LK/vendor windows.

## Watchdog

The MT6765 TOPRGU is a 10-bit count of 512 ticks at 32768 Hz:
`1023 x 15.625 ms = 15.984375 s` maximum.  30 s is not possible in hardware.
`CONFIG_GKIW_WDT_TIMEOUT_MS=15984` is set in
`soc/mediatek/mt6765/harness/gkiw-mt6765.config`; the host can keep the
watchdog alive indefinitely by petting it.

For bringup the recovery watchdog is armed at the **earliest practical board C
hook**, `mach_cpu_init()`, before `initf_dm()`, serial/console and long before
USB.  It sets the MT6357 **RTC PDN1 bit 13** fastboot flag (the flag this LK
actually honors), keeps the RGU NONRST2 bit 2 as a best-effort extra, and
starts TOPRGU for 15 s.  `board_early_init_f()`, `board_debug_uart_init()` and
`board_init()` call the same idempotent helper as fallbacks;
`CONFIG_BOARD_EARLY_INIT_F=y` is set too.  `CONFIG_WATCHDOG` is left off, so
nothing pets it: a hang in UART clocks, MUSB/PHY or fastboot setup resets and
comes back to LK fastboot.  Once the MUSB gadget probes in
`board_late_init()`, U-Boot re-arms the watchdog for the full 15.984 s window
and expects the host to pet it.  If the host stops petting, the watchdog fires
and returns to LK fastboot.  `fastboot_preboot()` re-arms it before Linux.

The only uncovered window is before `mach_cpu_init()` (generic
arch/relocation code).

### Watchdog reset into LK fastboot (tested)

LK's `boot_mode_select()` checks **RTC PDN1 bit 13** (`RTC_PDN1_FAST_BOOT`)
and clears it when it enters fastboot.  This is the same flag LK's own
`fastboot reboot-bootloader` sets; it was verified on this phone and is the
one gki_world writes through the MT6357 PMIC wrapper in
`mt6765_early_recovery_init()`.

The RGU `MTK_WDT_NONRST2` bit 2 at `0x10007024` is enabled in the public
MT6765 source, so it is set too, but a direct test did not make this LK enter
fastboot.  Do not rely on it here.

`gkiw_board_preboot()` sets the RTC/RGU flags again before Linux; the default
is on.  Set `gkiw_fastboot_on_reset=0` in the U-Boot environment to clear them
and get a normal reset instead.  The full LK analysis is in
[`../evidence/lk-validation.md`](../evidence/lk-validation.md).

Hardware test: the same image was flashed to the **recovery** partition
(stock recovery dumped and verified first) and booted with
`fastboot reboot recovery`.  U-Boot enumerated as fastboot
(`product: gkiw-dandelion`, HRID serial).  The host then petted it:

```sh
global/harness/2ndstage/host/gkiw-fastboot --serial <HRID> pet --interval 5
```

U-Boot stayed alive for the full 45 s pet loop, well past the 15.984 s hardware
maximum.  When the pet loop stopped, the watchdog fired and the phone came
back to **LK fastboot**, not Android.  Stock recovery was restored and
verified identical; the `boot` partition was never written.

The stock LK fastboot rejects downloaded images (`ro.boot.bootreason=lk_crash`).
The U-Boot secondstage's `fastboot boot` works: the MT6765 board flushes and
invalidates the fastboot download buffer before `bootm`
(`0114-gkiw-fastboot-cache.patch`), so the Android image is read coherently.

A one-shot reboot into LK fastboot while U-Boot is running:

```sh
fastboot oem uboot-cmd:gkiw fastboot   # host (global 0107 gkiw uboot-cmd)
gkiw fastboot                          # U-Boot UART prompt
```

## Internal storage (eMMC)

U-Boot probes the internal eMMC through the upstream `mtk-sd` driver:

- `compatible = "mediatek,mt6765-mmc"` added to `drivers/mmc/mtk-sd.c`;
- fixed 400 MHz MSDC source clock in the U-Boot DTS;
- MSDC0 gate (`INFRA_AO + 0x8c` bit 2) enabled from `mach_cpu_init()`;
- `CONFIG_MMC`, `CONFIG_DM_MMC`, `CONFIG_MMC_MTK`, `CONFIG_CLK`,
  `CONFIG_CMD_MMC`, `CONFIG_EFI_PARTITION` enabled.

Read-only test result:

```text
mmc list             mmc@11230000: 0
mmc info             BJTD4R, 29.1 GiB, 8-bit, MMC High Speed (52 MHz)
                     eMMC 5.1, boot 4 MiB, RPMB 4 MiB
part list mmc 0      EFI GPT: boot_para, recovery, para, expdb, gsort, ...
mmc read 0x4e000000 1 1
md.b 0x4e000000 16   "EFI PART" at LBA 1
```

U-Boot's own fastboot flash backend is also enabled
(`CONFIG_FASTBOOT_FLASH`, `CONFIG_FASTBOOT_FLASH_MMC`, device 0).  The same
2ndstage image was written to `recovery` **from U-Boot**:

```text
fastboot -s <HRID> flash recovery gkiw-2ndstage-flash.img
mmc read 0x4e000000 0x840 0x2f8
md5sum 0x4e000000 0x5f000
```

The read-back MD5 matched the host image exactly
(`39e433fda6a4dd8de196fa9f87835781`).  Stock recovery was restored afterwards
and verified byte-for-byte; `boot` was never touched.

HS200/HS400 are not enabled yet; the card runs at high-speed 52 MHz.  Keep
petting the watchdog while flashing; a large image needs a running pet loop.

Host examples:

```sh
fastboot oem uboot-cmd:mmc list
fastboot oem uboot-cmd:mmc dev 0
fastboot oem uboot-cmd:mmc info
fastboot oem uboot-cmd:part list mmc 0
```

The watchdog is re-armed after USB, so keep petting while using these:

```sh
global/harness/2ndstage/host/gkiw-fastboot --serial <HRID> pet --interval 5
```

## Battery, charger and backlight

Battery data is available from fastboot and from the U-Boot prompt:

```sh
fastboot getvar battery-voltage        # mV
fastboot getvar battery-current        # mA, signed
fastboot getvar battery-current-sign   # -1 / 0 / +1
fastboot getvar battery-status         # full / charging / discharging / idle
fastboot getvar charger-online         # BQ2560x PG/VBUS
fastboot oem uboot-cmd:gkiw battery
```

- Voltage: MT6357 ISENSE divider (1/3) on PMIC AUXADC channel 1.
- Current: MT6357 fuel-gauge ADC, signed, vendor `UNIT_FGCURRENT` scaling.
- Charger: BQ2560x on I2C5 (`0x11016000`) at `0x6b`, reached through a fixed
  124.8 MHz I2C source clock and the I2C5 gates.
- Backlight: DISP_PWM0 at `0x1100e000`, using the same CON0/CON1/EN/COMMIT
  sequence as LK's `disp_pwm_set_backlight()`.  It comes up at 1023/1023
  when fastboot becomes ready.

Measured with the second stage booted from `recovery` on the host USB port:

```text
battery-voltage       4362 mV
battery-current       -15 mA (charger terminated, "full")
battery-current-sign  -1
charger-online        1
battery-status        full

gkiw backlight off    4361 mV, +6 mA  (charging)
gkiw backlight on     4361 mV, +15 mA (charging)

# restart a full charge cycle: BQ2560x REG01 0x0a -> 0x1a
gkiw battery          4367 mV, +672 mA (charging)
getvar battery-current +685 mA, sign +1, status charging
```

The backlight command is useful when the charger has already terminated:
lighting the panel moves the net battery current positive again.
`fastboot oem uboot-cmd:i2c md 0x6b 0x08 1` reads `0x5c` (charge done) or
`0x54` (fast charge).

The watchdog is still in charge; use `gkiw watchdog off` for long read-only
tests, or keep petting:

```sh
global/harness/2ndstage/host/gkiw-fastboot --serial <HRID> pet --interval 5
```

## UART

UART0 at `0x11002000`, 921600 8N1, on the phone's debug pads.  The pinmux is
inherited from LK; do not add a UART pinctrl node to the U-Boot or Linux
devicetree.  The stock cmdline also uses `console=ttyS0,921600n1`, so this is
the same console the vendor kernel uses.

## Fastboot serial

U-Boot reads the MTK efuse HRID from `/chosen/atag,devinfo` in the DTB that
LK leaves at `0x47880000` and exposes it as the fastboot `serial#`.  On this
unit that decodes to the same `cf98b0e3...` chip id reported by
`ro.boot.chipid`, not the Android `ro.serialno`.  If the property is missing
the fallback is `0123456789ABCDEF`, which `gkiw-device` treats as
non-identifying.

## Charger

The board uses a TI BQ2560x switch charger on I2C5 at `0x6b` (the DTBO calls
it `ti,bq2560x_charger`, `cx,cx7601_charger`; the live driver reports
`[bq2560x]`).  U-Boot reads its status register (`0x08`) for
`charger-online`/`battery-status`, and the MT6357 gauge/AUXADC for the
battery voltage and current; see "Battery, charger and backlight" above.

## Build

Use the repository's toolchain and host tools:

```sh
PATH=$PWD/.bootloader/toolchain/bin:$PWD/.bootloader/host/bin:$PATH \
CROSS_COMPILE=aarch64-none-linux-gnu- \
global/harness/2ndstage/scripts/build.sh \
    --soc device/xiaomi/dandelion/harness/2ndstage.conf \
    --src /tmp/opencode/u-boot-mt6765 \
    --build /tmp/opencode/build-dandelion
# -> /tmp/opencode/build-dandelion/gkiw-2ndstage-flash.img
#    /tmp/opencode/build-dandelion/u-boot.bin
```

For a real chainload image pass the stock DTB so LK gets a device tree:

```sh
GKIW_BOOTIMG_DTB=device/xiaomi/dandelion/evidence/raw/boot-dtb.dtb \
    ... build.sh ...
```

## Flash and use (not performed)

The first stage must be unlocked and accept an unsigned boot image:

```sh
# Do not run this until the build and a fastboot boot test are validated.
global/tools/gkiw-device fastboot flash boot gkiw-2ndstage-flash.img
```

After the 2ndstage enumerates:

```sh
global/harness/2ndstage/host/gkiw-fastboot boot boot.img
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0x5c000000 --size 0x100000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0x5c100000 --size 0x20000
```

The stock LK on this family rejects `fastboot boot` with a downloaded image in
some configurations; the K-Touch i9 port found that only `flash boot` works
there.  Validate on this unit before relying on either path.
