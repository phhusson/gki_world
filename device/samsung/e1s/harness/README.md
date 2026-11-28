# Samsung Galaxy S24 (SM-S921B) second-stage harness

This is the board data for the gki_world development bootloader on the Samsung
Galaxy S24, model SM-S921B, codename `e1s`, SoC Exynos 2400 (`S5E9945`).

The mechanism is shared: see
[`global/harness/2ndstage/README.md`](../../../../global/harness/2ndstage/README.md).
This directory only carries what is specific to this phone.

**Status: scaffolded, not hardware-tested.** The addresses below come from the
vendor kernel devicetree and from the stock S24 boot image layout. The first
`fastboot devices` on real hardware is still the bringup milestone.

## What the port adds

- `soc/samsung/exynos2400/harness/patches/0100-exynos2400-soc-support.patch`:
  a minimal U-Boot Exynos 2400 target, the 512 MiB MMU map, a DM watchdog
  driver (S3C2410-compatible block plus the PMU reset mask) and the DWC3 glue
  compatible string.
- `patches/0101-e1s-board.patch`: the `e1s_defconfig`, the minimal U-Boot
  devicetree and the board hooks.
- `2ndstage.conf`: addresses, patch directories, the v4 boot image contract
  and host-helper defaults.
- `bootimg.yaml`: the sboot and Linux boot image layouts.

The stock first stage (`sboot`) still owns DDR, the PSCI monitor, the UART
pinmux and the USB PHY power rails. U-Boot does not reinitialise any of them.

## Build

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/samsung/e1s/harness/2ndstage.conf
# -> .bootloader/build-e1s/gkiw-2ndstage-flash.img
#    .bootloader/build-e1s/u-boot.bin
```

The image is Android boot header v4, page size 4096, with the raw ARM64 Image
at file offset `0x1000`. sboot loads the Image at `0x80000000`, executes its
4 KiB ARM64 header and branches to U-Boot at `0x80001000`.

## Flash and use

The bootloader must be unlocked and must accept an unsigned boot image. The
stock Samsung AVB/vbmeta state has to allow it; flashing a Magisk-patched
`boot.img` is the usual proof that it does.

```sh
fastboot flash boot gkiw-2ndstage-flash.img
# or, if the first stage implements it:
fastboot boot gkiw-2ndstage-flash.img
```

After the 2ndstage enumerates:

```sh
global/harness/2ndstage/host/gkiw-fastboot boot boot.img

# after a crash or watchdog reset
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0x98000000 --size 0x100000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0x98100000 --size 0x20000
```

The UART console is `USI_PERIC0_DBG_UART` at `0x10840000`, 115200 8N1, on the
phone's debug pads. The pinmux and the 200 MHz source clock are inherited from
sboot; do not add a UART pinctrl node to the U-Boot or Linux devicetree.

The USB gadget is `USB32DRD` (DWC3) at `0x17900000`. The PHY at
`0x178a0000` is left configured by sboot; the U-Boot DWC3 node deliberately
has no `phys` property.

## Boot image contract

The stock S24 firmware uses Android boot header **v4**:

```text
header v4, page size 4096, signature_size 0
kernel_size at offset 0x08, raw ARM64 Image at file offset 0x1000
kernel text_offset 0, sboot jumps to 0x80000000 + text_offset
/chosen linux,initrd-start = 0x84000000
```

`GKIW_BOOTIMG_HEADER_VERSION=4` and `GKIW_BOOTIMG_SIGNATURE_SIZE=0` select that
layout. The 2ndstage image also carries a tiny dummy ramdisk because the stock
image has a non-empty ramdisk section and some first stages validate it.

For Linux images loaded by the 2ndstage, a v0 image with explicit addresses is
used during bringup (see `bootimg.yaml`). For v4 images, U-Boot takes the load
addresses from `kernel_addr_r`, `ramdisk_addr_r` and `fdt_addr_r`, which the
board environment sets to `0x80000000`, `0x84000000` and `0x88000000`.

## Memory map

The phone has 8 GiB of RAM; the development bootloader keeps the same 512 MiB
floor as the other gki_world targets. U-Boot is position independent and
relocates to the top of that window before fastboot, so Linux can use the
stock `0x80000000` kernel address.

| Region | Address | Notes |
|--------|---------|-------|
| 2ndstage image | `0x80000000` | Android v4 header, Image at +0x1000 |
| U-Boot linked | `0x80001000` | text starts after the ARM64 Image header |
| Linux kernel | `0x80000000` | up to 64 MiB |
| ramdisk | `0x84000000` | up to 64 MiB |
| Linux DTB | `0x88000000` | |
| fastboot buffer | `0x90000000..0x98000000` | 128 MiB |
| Linux pstore | `0x98000000..0x98100000` | 1 MiB, `no-map` |
| 2ndstage log | `0x98100000..0x98120000` | 128 KiB, two slots |
| relocated U-Boot | around `0x9f000000` | top of the 512 MiB window |

The Linux devicetree must reserve both `0x98000000..0x98100000` as `ramoops`
and `0x98100000..0x98120000` as the 2ndstage log, and must keep CMA away from
them:

```dts
reserved-memory {
    ramoops@98000000 {
        compatible = "ramoops";
        reg = <0x0 0x98000000 0x0 0x00100000>;
        record-size = <0x20000>;
        console-size = <0x80000>;
        pmsg-size = <0x10000>;
        ftrace-size = <0x10000>;
        no-map;
    };

    gkiw-log@98100000 {
        reg = <0x0 0x98100000 0x0 0x00020000>;
        no-map;
    };
};
```

## Watchdog

The cluster-0 watchdog is at `0x10040000`, compatible
`samsung,s5e9945-v1-wdt`. It is register-compatible with the S3C2410 block, but
the SoC reset path also needs `CLUSTER0_NONCPU_INT_EN` (PMU `0x12860000` +
`0x1244`) bit 2 set. The U-Boot driver does that in `wdt_start()`.

The watchdog source is `OSCCLK2`, assumed to be 26 MHz. With the fixed 1/128
divider and the 8-bit prescaler the usable maximum is about 82 s;
`CONFIG_GKIW_WDT_TIMEOUT_MS=30000` is deliberately conservative.

During bringup, **U-Boot must not service the watchdog**. The fragment
therefore has:

```text
# CONFIG_WATCHDOG is not set
CONFIG_WATCHDOG_AUTOSTART=y
CONFIG_WATCHDOG_TIMEOUT_MSECS=30000
```

U-Boot starts the timer at init but never pets it, so a hang in DWC3/fastboot
initialisation resets the phone instead of hanging silently. Once
`fastboot devices` shows the phone, `CONFIG_WATCHDOG=y` lets U-Boot service it
while sitting in fastboot.

Linux must not take over the watchdog until the USB ACM shell is reachable;
the device `config.fragment` keeps `CONFIG_S3C2410_WATCHDOG` off.

## Fastboot serial

U-Boot reads the Exynos chip-id block at `0x10000000` and exposes it as
`GKIW<id0><id1>`. `board` is set to `gkiw-e1s`, which becomes the fastboot
product.

## Limitations and next steps

- **First-stage signature checks.** This port assumes an unlocked bootloader
  that accepts an unsigned `boot` partition. If sboot verifies AVB even when
  unlocked, the 2ndstage cannot be flashed without disabling verification.
- **Boot image contract.** The v4 offsets above are taken from the stock S24
  boot image layout (kernel_size at `0x08`, payload at `0x1000`, physical load
  `0x80000000`). Decode the exact firmware's `boot.img` before flashing; a
  different header version or a non-zero signature section changes the payload
  offset and reproduces "bootlogo then nothing".
- **USB PHY.** U-Boot does not reinitialise the Exynos 2400 DWC3/PHY clocks or
  power domain. If fastboot does not enumerate, the next step is an SoC-scoped
  clock/PHY patch, not a board patch.
- **No MMC/SD, network or display.** This is a development payload, not a
  bootloader: it cannot flash itself or restore the stock image.
- **Linux side.** The mainline Exynos 2400 devicetree, clock and pinctrl
  support are not part of this harness change. The 2ndstage can boot a kernel
  image, but the kernel needs its own DTB, and that DTB must reserve the
  pstore/log regions above.
