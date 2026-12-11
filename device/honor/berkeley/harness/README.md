# Honor View 10 (BKL) second-stage harness

This is the board data for the gki_world development bootloader on the Honor
View 10, models BKL-AL00/BKL-AL10/BKL-AL20/BKL-L09/BKL-TL10/BKL-TL20, codename
`berkeley`, SoC HiSilicon Kirin 970 (`hi3670`).

The mechanism is shared: see
[`global/harness/2ndstage/README.md`](../../../../global/harness/2ndstage/README.md).
This directory only carries what is specific to this phone.

**Status: hardware-verified on Honor View 10 (BKL-L09, EMUI 9).** U-Boot runs
at EL1 under Huawei's HHEE hypervisor with MMU/caches enabled, renders a live
1080x2160 `vidconsole` on the inherited `logo-buffer`, enumerates DWC31 USB
fastboot (`12d1:107e`, real serial from the first stage, `getvar all`
verified), resets through the board sysreset driver for `fastboot
reboot`/`reboot-bootloader`, and brings up the Kirin UFS controller (HS-Gear3,
2 lanes, rate B).  It reads the Hi6421v600 PMIC coulomb counter for battery
voltage/current, controls the LM36923 backlight, and autostarts a 60 s SP805
that is petted by the host, not by U-Boot itself.

U-Boot reads the UFS GPT and can flash partitions itself:
`fastboot flash kernel_a ...` over the 2ndstage's own USB fastboot was verified
on hardware, including a reboot from the newly written image.

## What the port adds

- `soc/hisilicon/hi3670/harness/patches/0100-hi3670-soc-support.patch`:
  the `hisilicon,hi3670-dwc3` glue and DWC3 revision guards, the SP805 ping
  fix, and the `hisilicon,hi3670-ufs` host driver for U-Boot's UFS/SCSI
  stack.
- `patches/0101-berkeley-board.patch`: the `berkeley_defconfig`, the minimal
  U-Boot devicetree (UFS, i2c3 and sysreset nodes), the USB PHY bring-up, the
  board reset driver, the PMIC coulomb-counter readout, the LM36923 backlight
  control and the watchdog hooks.
- `global/harness/2ndstage/patches/0108-gkiw-wdt-getvar.patch`: the
  `getvar gkiw-pet` host hook used by `gkiw-fastboot pet`.
- `2ndstage.conf`: addresses, patch directories and host-helper defaults.
- `bootimg.yaml`: the stock Huawei kernel image and Linux boot image layouts.

The stock first stage (Huawei `fastboot` + ATF) still owns DDR, the PSCI
monitor and the UART pinmux/baud.  U-Boot reinitialises USB (the first stage
gates it) and UFS (the first stage gates its clocks before handoff).

## Build

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/honor/berkeley/harness/2ndstage.conf
# -> .bootloader/build-berkeley/gkiw-2ndstage-berkeley.img
#    .bootloader/build-berkeley/u-boot.bin
```

## Flash and use

The bootloader must be unlocked and must accept an unsigned image.

On EMUI 9 the kernel and the ramdisk are split into separate partitions.  The
2ndstage replaces the **kernel** image; the stock ramdisk stays in place and is
ignored by U-Boot:

```sh
fastboot flash kernel gkiw-2ndstage-berkeley.img
```

The image is padded to the 24 MiB `kernel` partition (the size of the stock
`kernel_a` dump) so it overwrites the stock AVB footer.  For flashing over the
stock first stage's USB, an unpadded image (`GKIW_BOOTIMG_IMAGE_PAD_SIZE=0`)
is more reliable; from the 2ndstage itself either form works.  The stock
device is A/B (`androidboot.slot_suffix=_a`); if your fastboot does not resolve
`kernel` to the active slot, flash `kernel_a` (or `kernel_b`) explicitly.  If
the bootloader still enforces AVB, disable verification on the `vbmeta`
partition before flashing:

```sh
fastboot --disable-verity --disable-verification flash vbmeta vbmeta.img
```

On an older layout that still has a combined `boot` partition, use:

```sh
fastboot flash boot gkiw-2ndstage-berkeley.img
```

Do **not** flash this image to `recovery_ramdisk`.  TWRP uses that partition as
a ramdisk-only image with a dummy kernel; the first stage does not execute a
kernel from it, so a chainload payload there would never run.

The stock first stage still loads the stock `ramdisk` (normal boot) or
`recovery_ramdisk` (recovery boot) and then jumps to the 2ndstage kernel.  Both
are fine: U-Boot ignores the incoming ramdisk and DTB pointer.

Once the 2ndstage enumerates, it can re-flash itself from its own fastboot
without returning to the stock LK fastboot:

```sh
fastboot flash kernel_a gkiw-2ndstage-berkeley.img
fastboot reboot
```

After the 2ndstage enumerates:

```sh
global/harness/2ndstage/host/gkiw-fastboot boot boot.img

# after a crash or watchdog reset
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0x21000000 --size 0x100000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0x21100000 --size 0x20000
```

`fastboot reboot-bootloader` resets through the first stage, which reloads the
flashed `kernel` image and comes back here.  To restore the stock OS, reflash
the stock `KERNEL.img` (and the stock ramdisk if it was replaced).

## Console

U-Boot uses two consoles: the inherited UART and, once the video driver probes,
the bootloader framebuffer.  Both receive the same output.

The Kirin debug UART is UART0 at `0xfdf02000`, 115200 8N1, on the phone's test
pads.  U-Boot's devicetree sets `skip-init`, so the pinmux and the baud divider
programmed by the first stage are inherited.  This matters: the vendor kernel
uses HiSilicon 8x oversampling, and the stock PL011 divider calculation does
not reproduce its baud rate.

If UART0 stays silent, UART6 at `0xfff32000` is the other Kirin debug port; it
is not wired to test pads on every BKL variant.  With no console at all, use
the persistent 2ndstage log and the watchdog beacons like the other blind
ports.

## Display / vidconsole

The stock first stage leaves the Kirin display controller scanning the 48 MiB
`logo-buffer` reserved region at `0x10600000`.  The U-Boot devicetree describes
the first frame as a `simple-framebuffer`:

```dts
framebuffer@10600000 {
    compatible = "simple-framebuffer";
    reg = <0x0 0x10600000 0x0 0x008e6000>;
    width = <1080>;
    height = <2160>;
    stride = <((1080) * 4)>;
    format = "a8r8g8b8";
};
```

That is a 1080x2160 BGRA8888 frame, the same 32bpp layout the vendor `hisifb`
driver uses for its fastboot-to-kernel transition.  `CONFIG_VIDEO_SIMPLE` maps
that region and writes the U-Boot console over the boot logo; no panel, DSI,
DSS clock or backlight driver is added.  Only the 16x32 console font is built,
so the 1080x2160 panel shows about 67x67 readable characters.

This only works while the first stage's display controller is still running.
If the screen stays dark or the image is skewed, the panel was not left in
video mode (or the frame is not the first one in the region); that needs a
Kirin 970 DSS/DSI patch, not a different framebuffer address.

The fastboot download buffer starts at `0x22000000`, in the second DRAM bank
above the framebuffer and the reserved firmware island, so `fastboot boot` does
not erase the console while it receives an image.

## USB

The DWC3 core is at `0xff100000`, inside the Huawei wrapper at `0xff200000`.
The first stage uses the same port for its own fastboot but gates the USB
clocks and re-muxes the combo PHY before handoff.  `berkeley.c` therefore
ports the vendor `feb_usb3phy_init()` sequence (CRG/PCTRL/SCTRL clocks, PHY
resets and HS-only mode) before the generic DWC3 gadget binds.  The SoC patch
also guards DWC3 revision comparisons so DWC31 rev 1.60a is not mistaken for a
pre-2.20a DWC3 and forced into SuperSpeed.

## Internal storage (UFS)

The BKL has a Toshiba `THGAF4T0N8LBAIRB0` UFS 2.1 device, not eMMC.  The Kirin
UFS host is at `0xff3c0000`, with its PHY/power sysctrl at `0xff3e0000`.
`drivers/ufs/ufs-hisi.c` re-opens the UFSIO_REF/UFS_SUBSYS/TCXO clocks, pulses
the CRG UFS reset, runs the HiSilicon PSW/PHY sequence, and then lets U-Boot's
generic UFS core train the link.  Hardware reports HS-Gear3, 2 lanes, rate B.

`scsi_scan()` runs at the end of `board_late_init()`.  The device exposes four
SCSI LUNs:

| SCSI dev | Size | Contents |
|----------|------|----------|
| `scsi 0` | 4 MiB | bootloader LUN (no GPT) |
| `scsi 1` | 4 MiB | bootloader/vrl LUN |
| `scsi 2` | 8 MiB | frp/persist/reserved1 GPT |
| `scsi 3` | ~119 GiB | main Android GPT: `kernel_a`, `system_a`, `userdata`, `bootfail_info`, ... |

Fastboot's block backend is therefore configured for LUN 3:

```text
CONFIG_FASTBOOT_FLASH_BLOCK_INTERFACE_NAME="scsi"
CONFIG_FASTBOOT_FLASH_BLOCK_DEVICE_ID=3
```

From the 2ndstage's own fastboot:

```sh
fastboot getvar partition-size:kernel_a      # 0x1800000
fastboot getvar partition-size:system_a      # 0x13b000000
fastboot flash kernel_a gkiw-2ndstage-berkeley.img
fastboot reboot
```

That self-flash path was verified on hardware.  The bootloader LUNs
(`scsi 0..2`) are deliberately not exposed to fastboot; keep flashing them
from the stock first stage.

`fastboot oem uboot-cmd:` is also available for U-Boot commands such as
`part list scsi 3`, `part number scsi 3 kernel_a pnum`, or `scsi info`.

## Boot image contract

The stock Huawei kernel image is an Android **v1** image with these fields
(decoded from the stock BKL `KERNEL.img`):

```text
base        0x00078000
kernel      0x00080000   (offset 0x00008000)
ramdisk     0x07c00000   (offset 0x07b88000, size 0)
second      0x00f00000   (offset 0x00e88000, size 0)
tags        0x07a00000   (offset 0x07988000)
pagesize    2048
header      v1, header_size 0x670, os 9.0.0 / 2018-11
cmdline     loglevel=4 ... androidboot.selinux=enforcing buildvariant=user
kernel      Image.gz (gzip), no ramdisk section
```

U-Boot is linked at `0x00081000`; the image carries a 4 KiB ARM64 Image header
at `0x00080000` whose `code0` branches over it.  The ARM64 header keeps the
stock `text_offset 0x80000` and `flags 0xa`, so a first stage that uses
`text_offset` places the payload at the same address as `kernel_addr`.  The
first stage decompresses the gzip stream, executes the header and lands in
U-Boot.  The kernel image is ramdisk-less like the stock split layout; the
first stage loads the real ramdisk from the `ramdisk`/`recovery_ramdisk`
partition and U-Boot ignores it.

The Huawei first stage uses its own `dts` partition, not an appended devicetree
in the kernel image, so the chainload image has an empty `second` section and
U-Boot uses its own appended tree.  If a firmware variant insists on finding a
DTB after the gzip stream, set `GKIW_BOOTIMG_APPEND_DTB=1` and pass
`GKIW_BOOTIMG_DTB=$PWD/u-boot.dtb`; do not pass a vendor phone DTB, because
U-Boot cannot use the full vendor hardware description.

## Memory map

The phone has at least 4 GiB, but the development bootloader keeps a 256 MiB
low window for U-Boot and Linux, and uses a second DRAM bank higher up for
fastboot downloads.

| Region | Address | Notes |
|--------|---------|-------|
| 2ndstage image | `0x00078000` base | Android v0 header, first stage loads at +0x8000 |
| 2ndstage payload | `0x00080000..0x00081000` | ARM64 Image header, branches to U-Boot |
| U-Boot | `0x00081000..~0x00200000` | text, BSS; initial SP at `0x0f000000` |
| stock ramdisk | `0x07c00000` | first stage; ignored by U-Boot |
| Linux kernel | `0x04000000..0x08000000` | up to 64 MiB |
| Linux ramdisk | `0x08000000..0x0c000000` | up to 64 MiB |
| Linux DTB | `0x0c000000` | `second` section of the fastboot image |
| tags | `0x0d000000` | |
| U-Boot relocated/heap/stack/TLB | around `0x0d000000..0x10000000` | top of the 256 MiB low window, below `logo-buffer` |
| bootloader framebuffer | `0x10600000..0x13600000` | 48 MiB vendor `logo-buffer`; first 1080x2160x4 frame is the U-Boot video console |
| reserved firmware island | `0x13600000..0x20c00000` | unmapped: `supersonic`, `iommu_pgtable` (`0x14000000`), `hhee` (`0x14200000..0x14800000`), `ivp`, `secos` (`0x1ce00000..0x1fe00000`), `bl31` (`0x1fe00000..0x20200000`), `sensorhub` (`0x20200000..0x20a00000`), stock `ramoops` (`0x20a00000`), `dp-dhcp` (`0x20b00000`) |
| Linux pstore | `0x21000000..0x21100000` | 1 MiB, `no-map` |
| 2ndstage log | `0x21100000..0x21120000` | 128 KiB, two slots |
| fastboot buffer | `0x22000000..0x2a000000` | 128 MiB, second DRAM bank |

The framebuffer sits just above the 256 MiB low window, in the gap before the
reserved firmware island.  The fastboot buffer lives in the second DRAM bank at
`0x22000000`, past the reserved island, so downloads neither blank the screen
nor touch firmware memory.

The pstore and log regions are deliberately outside U-Boot's 256 MiB window and
above the stock firmware island, so U-Boot's heap and relocation cannot
overwrite them.  They also sit above the stock devicetree's `pstore-mem`
(0x20a00000) and `dp-dhcp` (0x20b00000) reservations, in the free gap before
`modem-sa`.  The Linux devicetree must reserve both and keep CMA away from
them.  It must also keep the bootloader framebuffer reserved if Linux does not
take over the display:

```dts
reserved-memory {
    ramoops@21000000 {
        compatible = "ramoops";
        reg = <0x0 0x21000000 0x0 0x00100000>;
        record-size = <0x20000>;
        console-size = <0x80000>;
        pmsg-size = <0x10000>;
        ftrace-size = <0x10000>;
        no-map;
    };

    gkiw-log@21100000 {
        reg = <0x0 0x21100000 0x0 0x00020000>;
        no-map;
    };

    bootloader-framebuffer@10600000 {
        reg = <0x0 0x10600000 0x0 0x03000000>;
        no-map;
    };
};
```

## Battery, charger and display

The fuel gauge is inside the Hi6421v600 PMIC on SPMI.  U-Boot reads the
coulomb-counter registers `0x382` (current) and `0x384` (voltage) through the
Kirin SPMI controller at `0xfff24000` (channel 2, SID 0), using the vendor
conversion constants (v_offset_a 1.014, r_coul 10 mohm).

Fastboot exposes:

- `battery-voltage` in mV
- `battery-current` in mA, positive while charging
- `battery-current-sign` (+1 charging, -1 discharging, 0 idle)
- `battery-status` (`charging`, `discharging`, `idle`)
- `charger-online` (derived from the current sign)

If the pack is discharging and below 4.2 V at boot, U-Boot turns the LM36923
backlight off (`i2c3`, address `0x36`) to save power.  The current sign alone
is not used near full because a topped-off pack can show a small discharge
current from AP load.  `gkiw backlight on|off|<0-1023>` restores or changes
the brightness.

## Reset and watchdog

`fastboot reboot`, `fastboot reboot-bootloader` and U-Boot's `reset` command
go through the board sysreset driver `gkiw,berkeley-reboot`.  It writes the
HiSilicon soft-reset magic to `SCTRL_SCSYSSTAT` (`0xfff0a004`, after setting
the DDR bypass in `SCPEREN1`).

HHEE advertises PSCI 0.2 over HVC, but on this phone its SYSTEM_RESET returns
without cycling the AP.  The board driver uses the SCTRL register instead.
`fastboot_set_reboot_flag()` is a no-op because there is no BCB/misc partition
in the development image; accepting the flag lets `reboot-bootloader` reach the
same reset.

The AP watchdog is an ARM SP805 at `0xe8a06000`, clocked from the 32.768 kHz
oscillator.  U-Boot autostarts it but **does not service it from its own
cyclic framework**; the host must pet it.  Run:

```sh
global/harness/2ndstage/host/gkiw-fastboot pet
```

The tool calls `fastboot getvar gkiw-pet` every few seconds (default 5 s).
The board hook rewrites the SP805 `WDTLOAD`; clearing the interrupt alone does
not reload the counter (the soc patch fixes that).  If the host stops petting,
or a wedged fastboot command handler stops answering, the phone resets after
60 s.  `hang()` additionally resets immediately through the SP805.

A dedicated `getvar gkiw-pet` is used instead of `oem uboot-cmd:gkiw pet`
because the `oem` multiresponse path can wedge the gadget after a few calls.

The first stage keeps a boot-failure counter in the `bootfail_info` partition
and enters eRecovery after several boots that never reach Android.  A
U-Boot-only chainload never sets that counter's success state, so after a few
reset/boot cycles the phone can come up in eRecovery instead of U-Boot.
Power-cycle into LK fastboot and reflash to continue; booting the stock
Android kernel once also clears it.  Now that UFS flashing works from the
2ndstage, the stock `kernel_a`/`vbmeta_a` can be flashed there too before
rebooting to Android.

## Fastboot serial

The stock first stage leaves its kernel bootargs containing
`androidboot.serialno=...` in the boot image window at `0x07988000`.  U-Boot
scans the previous FDT/tags windows and sets the write-once `serial#` to the
real phone serial, so `fastboot devices` shows e.g. `M2HDU17B12000282`
instead of the `GKIWBERKELEY` placeholder.  If the scan fails it falls back to
`GKIWBERKELEY`; `board` is still `gkiw-berkeley`.

## Limitations and next steps

- **First-stage signature checks.** The BKL bootloader must be unlocked and
  must accept an unsigned kernel image.  This port does not bypass a locked
  bootloader or AVB.
- **Partition names.** EMUI 8/9/10 layouts differ.  Confirm whether the device
  exposes `kernel` or `boot`, and do not touch `xloader` or `fastboot`.
- **Boot image contract.** The base/offsets above are taken from the
  LineageOS Android 9 device tree.  A different firmware generation can move
  the ramdisk/tags fields; decode the exact stock `KERNEL.img` before blaming
  U-Boot.  A mismatch usually shows as "boot logo, then nothing".
- **USB clocks and PHY.** U-Boot re-runs the vendor `feb_usb3phy_init()`
  sequence before binding DWC3; it no longer relies on the first stage
  leaving the PHY clocked.
- **Storage.** UFS is supported and fastboot flashes the main Android GPT on
  LUN 3.  SD, network and a panel/DSI driver are still absent; the video
  console only reuses the inherited `logo-buffer`.
- **Linux side.** The mainline `hi3670.dtsi` and `hi3670-hikey970.dts` are the
  starting point, but the BKL board tree, its regulators, pinctrl and the
  pstore/log reservations still have to be added.  The 2ndstage can boot a
  kernel image; it does not provide a working phone userspace by itself.
