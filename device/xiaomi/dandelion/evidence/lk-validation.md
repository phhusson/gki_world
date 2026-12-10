# LK validation for dandelion

The stock `lk.img` was pulled from `/dev/block/by-name/lk` and compared both
against its bytes and against the matching MediaTek LK source tree
(`svoboda18/lk`, `platform/mt6765`, commit `37ec8bcb…`).  The source tree is a
public MTK LK fork and contains the same strings and register layout as the
binary (`mt6765`, `Set_RTC_Fastboot_Mode`, `boot-fastboot`, `REBOOT_META_FLAG`).

## Image format

```text
file 0x000  header magic 0x58881688, size 0x00132040, name "lk"
file 0x030  second header 0x58891689, size 0x200
file 0x200  entry/vector code, mapped to VA 0x48000000
```

LK is **ARM32** (Thumb-2 for C code), not AArch64.  It is linked at
`0x48000000`; early literals in the reset path contain `0x48000000`,
`0x48000020`, `0x48000080` and `0x48132040`, which confirms the base and the
image end (`0x48000000 + 0x132040`).  `platform/mt6765/include/platform/memory_layout.h`
and `platform/mt6765/include/platform/mt_reg_base.h` give the full map:

| Symbol | Address | Meaning |
|--------|---------|---------|
| `LK_KERNEL_64_BASE` | `0x40080000` | final 64-bit kernel decompression target |
| `LK_DT_BASE` | `0x47880000` | final device tree |
| `LK_LK_BASE` | `0x48000000` | LK itself |
| `LK_DL_BASE` | `0x48b00000` | download buffer |
| `LK_RAMDISK_BASE` | `0x51b00000` | final ramdisk |
| `PL_BOOTARG_BASE` | `0x47dd0000` | boot arguments |
| `CFG_BOOTIMG_LOAD_ADDR` | `0x40008000` | header/temp load address |
| `SCRATCH_ADDR` (k62 target) | `0x48b00000` | boot image scratch (the binary also references `0x4e000000`) |

## Boot image parser

Relevant source:

- `platform/mt6765/load_image.c`: `mboot_android_check_bootimg_hdr()`,
  `mboot_android_load_bootimg()`
- `platform/common/boot/boot_info.c`: `get_kernel_addr()`,
  `get_ramdisk_addr()`, `get_tags_addr()`, `get_kernel_target_addr()`
- `platform/common/boot/avb20/load_vfy_boot.c` and
  `platform/common/boot/legacy/load_vfy_boot.c`
- `app/mt_boot/mt_boot.c`: `boot_linux_from_storage()`,
  `boot_linux_fdt()`, `mboot_allocate_bootimg_from_mblock()`
- `platform/mt6765/memory_layout.h`

What it does for our header:

1. It validates `ANDROID!`, reads page size and sizes.
2. `platform_parse_bootopt()` reads `bootopt=64S3,32N2,64N2` and sets
   `g_is_64bit_kernel`.
3. For header v2 it reads the dtb section at
   `page_sz + ROUNDUP(kernel_sz) + ROUNDUP(ramdisk_sz) + ROUNDUP(second_sz) + ROUNDUP(recovery_dtbo_size)`,
   and copies it to **`tags_addr`** (`0x47880000`).  The appended DTB after
   Image.gz is not used for v2; it is only scanned for v0 64-bit images.
4. The final kernel address is `kernel_addr` from the header; it must be
   2 MiB aligned.  Our `0x40080000` passes.
5. The ramdisk is read from the scratch copy and copied to `ramdisk_addr`.

### The important assert

`platform/mt6765/rules.mk` sets both `MBLOCK_LIB_SUPPORT := yes` and
`MTK_3LEVEL_PAGETABLE := yes`, which enables `ALLOCATE_FROM_MBLOCK` and
therefore `mboot_allocate_bootimg_from_mblock()`.  That function asserts:

```text
kernel_addr  == reserved kernel address
tags_addr    == LK_DT_BASE        (0x47880000)
ramdisk_addr == LK_RAMDISK_BASE   (0x51b00000)
```

So the earlier draft of the second-stage image was **not bootable**: it had
`ramdisk_addr = 0x4a000000`.  `2ndstage.conf` now uses the stock
`0x51b00000`.  The dummy 48-byte ramdisk is still only there to keep LK's
section logic happy; U-Boot's fastboot buffer later reuses that RAM.

### Verified final image

```text
kernel  0x40080000  Image.gz + appended stock DTB
ramdisk 0x51b00000  dummy 48-byte gzip cpio
second  0x40f00000  empty
tags    0x47880000
dtb     0x47880000  97185 bytes, sha256 d92e918a… (exact stock DTB)
page    2048
header  2
cmdline bootopt=64S3,32N2,64N2 androidboot.selinux=permissive
```

The v2 dtb section offset in the final image is `0x3e000`, which is exactly
`page + ROUNDUP(kernel) + ROUNDUP(ramdisk) + ROUNDUP(second) + ROUNDUP(dtbo)`.

### AVB caveat

`load_vfy_boot()` runs AVB on `boot` even when unlocked.  The device is
currently `verifiedbootstate=orange` / `flash.locked=0`, so verification
errors are expected to be tolerated, but this is unverified on hardware.  A
flash test must use the same vbmeta flags as an unlocked stock device
(`fastboot --disable-verity --disable-verification` or an equivalent vbmeta
write) and be prepared for LK to reject an unsigned boot image.

## U-Boot USB init vs LK

LK source: `platform/mt6765/mt_musb/mt_musbphy.c` (`mt_usb_phy_poweron`,
`mt_usb_phy_recover`), `platform/common/mt_musb/mt_musb.c`
(`board_usb_init`, endpoint setup), and `platform/mt6765/include/platform/mt_reg_base.h`.

Matches:

- MUSB base `0x11200000`, PHY `USBSIF_BASE + 0x800 = 0x11cc0800`.
- The PHY recovery writes are the same: clear `0x1c/12`, `0x68/26`, `0x6c/16`,
  `0x20/9,8`, `0x68/18,6,7,4:5,2,10:13,17,19,20,21,23`, clear `0x18/23`,
  set `0x18/20`, clear/set `0x18/24:31` to `0x40`, wait 800 us, then
  `0x6c = (0x10 clear, 0x2f set, 0x3f<<8 set)` for forced device mode.
- Our U-Boot glue additionally performs the power-on `dp_100k_mode` writes
  (LK does them in `mt_usb_phy_poweron`) and sets the vendor kernel's
  disconnect threshold `0x18/0xf0`; both are safe additions.
- Clock gates were checked against `clk-mt6765.c`: UART0 gate INFRA_AO
  `+0x84` bit 22, USB gate bit 8, UART mux `CLK_CFG_2` bit 16/update 10, USB
  mux `CLK_CFG_5` bit 16/update 22.  LK does not explicitly re-enable these
  on the normal-boot path (the preloader owns them), so U-Boot does it.
- The MUSB FIFO layout was corrected to the vendor layout: EP1-4 bulk
  double-buffered 512, EP5-6 interrupt single 512, EP7 bulk single 512, EP0
  64.  The previous draft used single-buffered EP1-7, copied from MT6739.

Caveats:

- LK/vendor use the MTK QMU DMA engine.  U-Boot's musb-new uses PIO.  PIO is
  sufficient for fastboot but is not hardware-tested on this phone.
- The musb session patch (`0102-mt6765-musb-session.patch`) is still required
  to force the peripheral session/pull-up, same as MT6739.

## Entering LK fastboot from U-Boot (tested)

LK checks two persistent flags in `platform/mt6765/boot_mode.c`
`boot_mode_select()`:

1. **RTC PDN1 bit 13** (`RTC_PDN1_FAST_BOOT`).  This is the one that works on
   this phone.  LK's own `fastboot reboot-bootloader` sets it and the next
   boot returns to LK fastboot.  `Check_RTC_PDN1_bit13()` sets
   `g_boot_mode = FASTBOOT` and clears the bit.
2. **RGU `MTK_WDT_NONRST_REG2` bit 2** at `0x10007024`, guarded by
   `MTK_ENTER_FASTBOOT_VIA_RGU`.  The public MT6765 rules.mk enables it, so it
   is set as a best-effort extra, but a direct payload test (set bit 2, arm
   watchdog, hang) came back to Android, not LK fastboot.  Do not rely on it
   for this LK build.

The RTC sequence used by U-Boot is the same one LK uses:
unlock `RTC_PROT` with `0x586a`/`0x9136`, set `RTC_PDN1` bit 13, then write
`RTC_WRTGR` and wait for `RTC_BBPU.CBUSY` to clear.  The address is the MT6357
PMIC register `0x5b4`, accessed through the PMIC wrapper WACS2 registers at
`0x1000dc20/24/28`.  The early code also sets RGU NONRST2 bit 2 as a harmless
extra.

`cmd/gkiw.c` gained a `gkiw fastboot` subcommand (global patch
`0025-gkiw-fastboot-reset.patch`): it calls the board hook and resets.  The
board hook sets both RTC bit 13 and the RGU bit.  The host can trigger it with:

```sh
fastboot oem uboot-cmd:gkiw fastboot
# or at the U-Boot UART prompt:
gkiw fastboot
```

### Early U-Boot recovery watchdog

The recovery setup runs at the first practical board C hook, before
serial/console and long before USB:

```text
mach_cpu_init()
  -> mt6765_early_recovery_init()
       -> set RGU NONRST2 bit 2 (best-effort)
       -> set MT6357 RTC PDN1 bit 13 (the proven flag)
       -> start TOPRGU with CONFIG_GKIW_WDT_TIMEOUT_MS (15 s)
```

It is idempotent and is also called from `board_early_init_f()`,
`board_debug_uart_init()` and `board_init()` as fallbacks.
`CONFIG_BOARD_EARLY_INIT_F=y` is set as well, but `mach_cpu_init()` runs even
earlier, before `initf_dm()` and serial.  `CONFIG_WATCHDOG` is deliberately
**off**, so nothing pets it: a hang anywhere from the first board C hook
through UART, clocks, MUSB/PHY and fastboot setup resets into LK fastboot.
(U-Boot's `initr_watchdog()` probes the WDT and autostart re-arms it; this
happens before `board_late_init()`.)

Once the MUSB gadget probes successfully in `board_late_init()`, U-Boot
re-arms the watchdog for the full 15.984 s window and the host must keep it
alive.  The hardware maximum is `1023 x 15.625 ms = 15.984 s`; 30 s is not
possible without host petting.  `fastboot_preboot()` re-arms it before Linux
and `gkiw_board_preboot()` sets the RTC/RGU fastboot flags again.

The only uncovered window is before `mach_cpu_init()` (generic arch/relocation
code and the first few instructions of U-Boot).

### Hardware proof

The same image was written to the **recovery** partition (after dumping and
verifying the stock recovery), then booted with `fastboot reboot recovery`.
This exercises the real LK storage-boot path, DTBO/dconfig overlay,
decompression and jump, without touching `boot`.

- U-Boot enumerated as fastboot: VID/PID `0e8d:201c`, product
  `gkiw-dandelion`, serial `e3b098cfa8e9bc7d10b62e0988a08a89`.
- `fastboot oem uboot-cmd:gkiw log` returned the U-Boot boot log.
- The host petted the watchdog with
  `gkiw-fastboot --serial <HRID> pet --interval 5`; U-Boot stayed alive for
  the full 45 s pet loop, well past the 15.984 s hardware maximum.
- When petting stopped, the watchdog fired and the phone came back as **LK
  fastboot** (serial `HQ7D8HDMT4RKW8R8`), not Android.
- Stock recovery was restored and is byte-for-byte identical
  (`sha256 4f5f3c89…`).  The `boot` partition was never written; its hash is
  still `02b67d0c…`.

This proves the early RTC flag persists across the watchdog reset and that
LK honors it.  The early watchdog placement itself is the same code path that
was reached before USB in that boot; it was not separately tested by hanging
before USB.

### `fastboot boot` is not usable on this LK

`fastboot boot <image>` is accepted, but the next Android boot reports
`ro.boot.bootreason=lk_crash`.  LK crashes before jumping to the payload,
very likely in the `cmd_boot` path's dconfig/DTBO handling (it does not run the
normal `bldr_load_dtb`/`dtb_overlay` sequence).  This is why the recovery
partition was used for the real test.  Do not use `fastboot boot` as a
pre-flash validation of a 2ndstage image on this device.

### Confidence after the test

The storage-boot path, U-Boot USB enumeration and watchdog-to-LK-fastboot
recovery are now demonstrated on hardware.  For flashing the `boot` partition,
the remaining differences are the partition name, AVB handling (verification
is disabled in the stock vbmeta: flags `0x2`) and the normal-boot DTBO path.
The image is the same, and the storage-boot path already applied DTBO/dconfig.
The main residual risk is the very early window before `mach_cpu_init()`; if
U-Boot fails there, the RTC bit is not set and a reset returns to a normal
Android boot, not fastboot.

## Misc notes

- `fastboot reboot-fastboot` is an LK fastboot command that writes
  `boot-fastboot` to the `misc` partition (`platform/common/recovery.c`,
  `recovery_set_fastboot_cmd`).  U-Boot does not have MMC enabled, so it cannot
  write `misc`; the persistent RTC bit avoids that dependency.
- LK's `misc` command page is at offset 0 in a 4096-byte buffer on eMMC
  (`MISC_PAGES` × 2048); useful if MMC is enabled later.
- LK's boot reason strings confirm watchdog resets are reported as
  `androidboot.bootreason=wdt*`.
