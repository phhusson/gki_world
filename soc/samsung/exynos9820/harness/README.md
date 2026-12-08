# Exynos 9820 second-stage bootloader

Development-only second stage for the Samsung Exynos 9820 family.  The first
board is the Galaxy S10e (`beyond0lte`, SM-G970F); the S10 and S10+ are
`beyond1lte` and `beyond2lte`.

The mechanism is the shared one in `global/harness/2ndstage/`.  This directory
adds the Exynos 9820 board data and the U-Boot patches that upstream does not
have.

## Provenance

Upstream U-Boot at the pinned commit has no Exynos 9820 support: no pinctrl,
clock, USB PHY or device tree for the SoC.  The patches here are taken from
the independent S10+ port in `gangg111/S10Plus_Linux`, branch
`port-2026-09-28`, and renumbered into this layer.  Their original commit
messages, authors and dates are kept verbatim so the provenance stays visible.

| Here | Original | What it adds |
|------|----------|--------------|
| `0001` | `0001` | Exynos 9820 pin controller |
| `0002` | `0002` | `PLL_0817X`, `PLL_0818X`, `PLL_1018X` types |
| `0003` | `0003` | CMU_TOP, CMU_PERIC0 and CMU_FSYS1 clock driver |
| `0004` | `0006` | Let the Exynos mobile board build without eMMC |
| `0005` | `0007` | Exynos 9820 SoC tree and the Galaxy S10 board tree |
| `0006` | `0008` | Galaxy S10+ board code, defconfig and U-Boot-only tree bits |
| `0007` | `0009` | Sync the 9820 trees with the kernel series; adds USB nodes |
| `0008` | `0010` | Remaining CMU blocks, including CMU_FSYS0A for USB |
| `0009` | `0011` | Register CMU_PERIC0 dividers after their gates |
| `0010` | `0014` | Serial: keep S-Boot's divider when the rate makes no sense |
| `0011` | `0019` | Exynos 9820 variant of the USB DRD PHY |
| `0012` | new | Galaxy S10e dev second stage: tree, defconfig and board hooks |
| `0018` | new | UFS host, PHY and block-device fastboot flashing |

Deliberately **not** imported:

- `0015`-`0018` (display font, framebuffer takeover, board menu): the console
  is UART and there is no menu.
- `0020` (fastboot over the cable) as a whole: its board changes are mixed
  with the menu work.  `0012` carries the parts this loader needs, namely the
  fixed buffer below 4 GiB and `board_get_usable_ram_top()`.
- `0021` (128 MiB heap for sparse flashing): the download buffer is 128 MiB,
  but only whole boot images have been written so far; a full sparse image
  may still need that heap.
- Most of `0022`-`0041`: panel, PMIC, thermal, modem and reboot-mode work that
  belongs to a Linux bringup.  Two ideas from that range are carried in `0012`
  instead: the reserved-window ceiling from `0029` and the LMB limit from
  `0030`, both reduced to what a loader with no Linux port needs.

`0018` takes the S10+ port's UFS pieces (`0004`, `0005`, `0012` and `0013`
there) and adjusts them to the kernel-synced tree: the node carries the
I/O-coherency window the driver reads, the driver accepts the tree's
`sclk_unipro_main` clock name, and upstream's `fastboot_block_get_part_info()`
NULL check is fixed so a missing device returns `FAILED` instead of aborting.

The S10+ board and defconfig still arrive with `0006`; `0012` adds the
`beyond0lte` ones next to them.  Building the S10+ target is not part of this
layer's verification.

## Build

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc soc/samsung/exynos9820/harness/2ndstage.conf
# -> .bootloader/build-exynos9820/boot.img
#    .bootloader/build-exynos9820/u-boot.bin
```

The source tree (`.bootloader/u-boot`) is reset to the commit in
`global/harness/2ndstage/uboot.conf` and all global patches and then the SoC
patches above are applied.  Requirements are the usual U-Boot host tools plus
`aarch64-linux-gnu-gcc` and `mkbootimg`.

The default environment does not come from `CONFIG_BOOTCOMMAND` on this
board: `board/samsung/exynos-mobile/gkiw-exynos9820.env` is selected by the
defconfig and sets `bootcmd=fastboot usb 0` with a serial-only console.  It
also keeps the S10+ environment's `bootefi`/bootmenu path out of this loader.

Verified in this repository with a locally installed `aarch64-linux-gnu-gcc`
15.2 and `mkbootimg` 34: the defconfig and fragment resolve, the DTB builds,
and `u-boot.bin` links.  No S10e hardware was available, so **nothing here has
been booted**.

## Packaging

`boot.img` is a raw `u-boot.bin` payload in an Android boot header v1, page
size 2048, with S-Boot's offsets and the `SEANDROIDENFORCE` trailer.  S-Boot
ignores the cmdline and most offsets; it recognises the header and loads the
payload itself.

Odin needs a ustar tar containing a file named `boot.img`, with the MD5
appended to the tar (not a separate checksum file):

```sh
cd .bootloader/build-exynos9820
tar --format=ustar -cf uboot.tar boot.img
md5sum -t uboot.tar >> uboot.tar
mv uboot.tar uboot.tar.md5
```

Flash `uboot.tar.md5` to the `boot` partition in download mode.  Keep a copy of
the stock `boot.img` first; this loader cannot restore it.

## Memory map

The lower three DRAM banks are common to the 6 GiB and 8 GiB S10e variants.
The banks above 4 GiB are left out of the U-Boot tree on purpose: U-Boot picks
the largest bank for itself, and the DWC3 controller cannot address memory
above 4 GiB.  Linux gets the full map from the device tree in the boot image,
not from this tree.

| Region | Address | Size | Notes |
|--------|---------|------|-------|
| secure firmware / first stage | below `0x80000000` | — | never used |
| secure gap | `0xbab00000`..`0xbfffffff` | — | absent from the tree |
| secure gap | `0xe0000000`..`0xe18fffff` | — | absent from the tree |
| fastboot buffer | `0xe1900000`..`0xe9900000` | 128 MiB | reserved in LMB |
| Linux pstore (ramoops) | `0xfd910000`..`0xfdb10000` | 2 MiB | `no-map` |
| 2ndstage console log | `0xfdb10000`..`0xfdb30000` | 128 KiB | two 64 KiB slots |
| DRAM window U-Boot may use | ends at `0xfd910000` | — | pulled below pstore |

`board_get_usable_ram_top()` walks `/reserved-memory` and stops the loader
below any window it would otherwise overwrite.  Without that, U-Boot relocates
itself, its heap and its stack downwards from the 4 GiB line and erases the
ramoops buffer and its own log.  This is the same failure the S10+ port found
and fixed; the implementation here is a reduced form of its patch 0029.

The board also makes `LMB_LIMIT_DMA_BELOW_RAM_TOP` default to yes, so the
kernel and ramdisk that `bootm` allocates stay below the same line.  This is
not just about pstore: an entry point above 4 GiB cannot be started by the
firmware, and the S10+ port measured that bringing up a secondary core there
resets the whole SoC.

The fastboot buffer is reserved with `lmb_alloc_mem(LMB_MEM_ALLOC_ADDR)`, so
`bootm` cannot hand the downloaded image's memory to the kernel it is
unpacking.

## Hardware

| Item | Value |
|------|-------|
| SoC | Exynos 9820 |
| debug UART | `0x10440000`, 115200 |
| USB controller | DWC3 at `0x10c00000` |
| USB PHY | Exynos USB DRD at `0x10b00000` |
| USB mode | peripheral only, high speed |
| USB IDs | `04e8:6602` |
| watchdog | `watchdog_cl0@10050000`, `watchdog_cl2@10060000` |

The UART pinmux is configured by S-Boot before this loader runs.  Do **not**
add a UART pinctrl node to the bootloader or Linux tree: re-applying the
reference board's pins changes the RX pad and leaves TX-only output.

The USB port is wired as dual-role, but the Type-C controller sits behind the
PMIC/ACPM mailbox that this loader cannot reach.  It is therefore described as
peripheral only, which is the direction a plain cable to a PC needs.

## Watchdog

There is no Exynos 9820 watchdog driver in this U-Boot yet.  The build enables
`CONFIG_WDT` so `gkiw watchdog` links, but `fastboot_preboot()` reports
`cannot arm watchdog` and booting is not protected by a reset timer.  S-Boot
may leave its own watchdog running; if it does, a hang resets the phone, but
that has not been measured.

Do not enable an Exynos watchdog in Linux until the USB ACM shell is reliable;
the same rule as the Amlogic second stage applies.  A watchdog that Linux pets
before there is a way back in turns a hung boot into a phone that only a
physical power cycle recovers.

## Linux device-tree contract

The boot image's DT must reserve the pstore and 2ndstage log regions, or the
next boot has nothing to read and Linux may allocate over them:

```dts
reserved-memory {
    ramoops@fd910000 {
        compatible = "ramoops";
        reg = <0x0 0xfd910000 0x200000>;
        console-size = <0x100000>;
        record-size = <0x20000>;
        pmsg-size = <0x20000>;
        no-map;
    };

    gkiw_log: gkiw-log@fdb10000 {
        reg = <0x0 0xfdb10000 0x20000>;
        no-map;
    };
};
```

The `CONFIG_CMD_PSTORE_*` sizes in `gkiw-exynos9820.config` must match the
ramoops node.  They do in this layer.

Extract pstore with the address explicit; the host helper's built-in default is
the Amlogic G12A map:

```sh
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0xfd910000 --size 0x200000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0xfdb10000 --size 0x20000
```

## Use

S-Boot has no fastboot interface of its own, so the first write goes through
download mode and Odin/heimdall, not through the second stage.  Once the
second stage enumerates:

```sh
# boot a kernel + DT + initramfs packed as an Android boot image
global/harness/2ndstage/host/gkiw-fastboot boot boot.img

# after a crash/reset:
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0xfd910000 --size 0x200000 -o pstore.bin
```

`fastboot reboot-bootloader` resets.  S-Boot then reloads the flashed
`boot.img`, which is this loader again, so the loader can update itself:

```sh
fastboot flash boot boot.img
```

`partition-size:boot` reports the 55 MiB window and the write goes through
the UFS block device, so Odin is only needed when USB or fastboot itself is
broken.

### Storage

The phone has no eMMC: its storage is a UFS 2.1 device behind the Exynos 9820
host controller, reached through U-Boot's SCSI uclass.

- The host driver and PHY arrive with `0018`.  The host node in the SoC tree
  must carry five windows (`hci`, `vs_hci`, `unipro`, `ufsp`, `iocc`); the
  last one is the register that says whether the controller snoops caches,
  and the driver clears those bits because the loader maps memory uncached.
- The kernel trees spell the UniPro clock `sclk_unipro_main`; the driver
  accepts both that and the port's older `unipro` name.
- `exynos_blk_env_setup()` scans the SCSI bus before walking partitions, so
  the block device exists when fastboot is set up.
- Fastboot uses `CONFIG_FASTBOOT_FLASH_BLOCK` on interface `scsi`, device 0;
  `exynos_fastboot_setup()` builds the partition aliases from that device.

Observed on the S10e: `SAMSUNG KLUDG4U1EA-B0C1`, 119.1 GB, 4096-byte blocks,
link `gear=[3, 3], lane[2, 2]`, FAST mode both ways, and
`fastboot flash boot boot.img` reports `Writing 'boot' OKAY`.

### Watchdog

The cluster-0 WDT at `0x10050000` (`samsung,exynos9-v1-wdt`) is driven by a
small DM driver in `0019`.  Two details matter on this SoC:

- The node's `reg` must carry the SoC tree's two address cells:
  `<0x0 0x10050000 0x100>`, not `<0x10050000 0x100>`.  The latter makes the
  driver compute a base of `0x10050000_00000100` and abort on the first WTCON
  write (ESR `0x96000044`, FAR the shifted address).
- The reset output is gated by the PMU: `CLUSTER0_NONCPU_INT_EN` (PMU offset
  `0x1244`) bit 2 has to be set.  The driver does that before starting the
  counter.

Autostart is off: the WDT is armed only by `fastboot_preboot()` before a
kernel boot, at 60 s.  The fastboot loop therefore has no hardware watchdog,
so an idle host never resets the loader.  Once a kernel is started, a hang
(the kernel or `bootm`) resets the SoC and S-Boot reloads this loader.

Measured: a hanging vendor-kernel boot returns to fastboot in 60 s with no
cable or key interaction.

## Blocked and unverified

- **No hardware run.**  UART output, USB enumeration, fastboot and pstore have
  not been tried on an S10e.
- **No Exynos 9820 watchdog driver.**  The 60 s reset is not armed.
- **S-Boot acceptance.**  Some S10 units verify the boot chain or reject an
  unsigned image; the `SEANDROIDENFORCE` trailer is present, but whether every
  S10e S-Boot accepts it is unknown.
- **High DRAM banks.**  Only the three lower banks are described.  Linux gets
  the rest from the boot image's DT, so this loader does not depend on the
  6 GiB/8 GiB layout, but it also cannot use that memory itself.
- **Reserved windows.**  Only ramoops and the 2ndstage log are in the U-Boot
  tree's `/reserved-memory`.  The modem and secure windows are not listed, so
  the loader may overwrite modem debug memory below pstore; it does not touch
  pstore or its own log.
- **Display.**  No framebuffer or sign-of-life band is described.  The S10e
  panel geometry and framebuffer address have not been measured.
- **UART access.**  The debug UART pads have not been located on the S10e
  board.  USB is the only planned evidence path.
- **No Linux port.**  There is no mainline S10e DT yet; the Linux side of this
  device is out of scope here.

## Bringup notes from the S10e run

### MUIC / Type-C chip access

The MAX77705 sits on the CMGP3 USI block:

- USI mode register `0x15c22030` (write `0x4` for I2C), `USI_CON` at
  `0x15d600c4` (clear bit 0), `USI_OPTION` at `0x15d600c8` (clkreq on);
- I2C pins `gpm12-0`/`gpm13-0`, function 2, in the CMGP pinctrl at
  `0x15c30000` (banks at `+0x180`/`+0x1a0`);
- the functional clock is 200 MHz (`default-clk = <0xbebc200>` in the vendor
  tree); the CMU gate reports 50 MHz here, and using that makes the bus four
  times too fast.

The controller is the newer USI-v2 I2C, whose register offsets differ from
U-Boot's old Exynos5 driver: `CONF 0x40`, `AUTO_CONF 0x44`, `TRANS_STATUS
0x50`, `ADDR 0x70`, `TX_DATA 0x34`, `RX_DATA 0x38`.  Driving the old driver at
this node writes the slave address into the transmit FIFO.  The board instead
uses a small polled transfer in `exynos-mobile.c`; completion is INT_STATUS
bit 7, not the `TRANS_STATUS` error bits, which on this variant are the master
state machine (0x2 is "restart", not "abort").

The MUIC switch is `CTRL1_W` (opcode `0x06`) with `COM_USB` (`0x09`), sent as
`[0x21][0x02][0x06][0x09]`, then `[0x41][0x00]`.  Reading the switch back
needs the chip's opcode command queue; a plain read of `0x51` returns a stale
response.

### Console, panic and download mode

- The board DTS carries the boot-logo framebuffer as `simple-framebuffer`
  (`0xca000000`, 32 bpp BGRX) and the console is `serial,vidconsole` with
  `SYS_CONSOLE_IS_IN_ENV`.  Without the latter, the other `console_init_r()`
  path writes through a NULL `console_devices[]` entry.
- `board_panic_display()` draws the console record directly into the
  framebuffer and triggers the DECON, so a synchronous abort leaves ESR, ELR
  and the register dump on the panel.
- `0x1586080c = 0x12345671` asks S-Boot for Odin mode on the next reset, but
  the loader no longer uses it automatically.  The 120 s idle watchdog and the
  panic/hang path both clear that word and reset normally, so S-Boot reloads
  the loader and fastboot comes back after a 20 s pause.  Odin is left to the
  hardware key combo, for a loader too broken to get back here.

### USB attach

Status: working deterministically; fastboot comes up 20-30 s after the
loader starts, with no replug and either cable orientation.

Four things had to be fixed, and all four were recovered from S-Boot's
own binary (`sdb.bin`, AArch64, linked near `0x02000000`):

- **PHY reset ordering.** S-Boot asserts `GUSB2PHYCFG.PHYSOFTRST`
  (bit 31) on `0x10c0c200` and `0x10c0c2c0`, runs the PHY register init
  while it is asserted, then releases it before the core init.  U-Boot's
  dwc3 core never touches the bit.  The board asserts it before the UDC
  probe and releases it at fastboot stage 1.
- **MUIC opcode protocol.** The MAX77705 opcode interface is byte-wise:
  write `0x21` = opcode, `0x22` = data, `0x41` = 0.  The vendor kernel's
  SMBus block write to `0x21` ACKs but the chip does not act on it, which
  is why `COM_USB` never took.
- **No stage-3 register clone.** Rewriting `DCFG/DCTL/DEVTEN` after the
  gadget was registered desynced the composite and produced the
  `request ... was not queued to ep1in-bulk` flood, which also overwrote
  the 128 KiB RAM log.  The clone is gone and the `dev_err` is demoted to
  debug (0022), so the log survives.
- **MUIC data-switch latch.**  The data switch can still be closed where
  S-Boot left it, so the host keeps the previous Odin enumeration: D+
  never visibly drops and it sees no connect event.  At fastboot stage 5
  the board opens the switch (`CONTROL1 = 0x3f`) for 100 ms and routes it
  back to the AP (`0x09`).  That is the electrical equivalent of a
  replug and only touches D+/D-, so VBUS and charging are unaffected.

The clocks are healthy and explicitly enabled: `bus_early` 133.333 MHz,
DWC3 `ref` 66.666 MHz, PHY 133.333 MHz, PHY `ref` 26.000 MHz.

Verified in the boot log (read over fastboot with `--current`):

```
gkiw: USB path to AP ok (ret 0)
gkiw: usbc status1 rd 0 val 27      (VBUS 4.5-5.5 V)
gkiw: cc status1 rd 0 val 08        (NO_DETERMINATION)
gkiw: usb stage 3 ... dctl 80000000
```

Note that `CC_STATUS1` stays at `NO_DETERMINATION` even when USB works:
the Type-C/CC block is not on the USB 2.0 device path, which is what the
S10+ port's notes say as well.  Forcing a CC re-detect in software
(`CCCTRL2 = 0x84`, clear, plus a `CCDetEn` toggle) changed nothing: the
replug requirement came from the PHY reset ordering and the latched data
switch, not from CC.
