# dandelion Linux bringup

The second stage is independent of the Linux image, but the next step is a
mainline kernel built from this repository's layers.

## Vendor reference tree (already pulled)

```sh
git clone --depth 1 --branch dandelion-q-oss --single-branch \
    https://github.com/MiCode/Xiaomi_Kernel_OpenSource.git \
    .kernel/vendor-dandelion
```

Commit `8974b9164af90d94603900b229264ae879a83a83` (Xiaomi kernel changes for
Redmi 9C / POCO C3 / Redmi 9A, Android Q).  Use it for register maps, clock
tables, pinctrl and driver behaviour; do not build it as the gki_world kernel.

The extracted reference files live in `evidence/`:

- `stock-kernel.dts` — base MT6765 tree from the stock boot image.
- `stock-dtbo.dts` — dandelion overlay (panel, touch, charger, pinctrl).
- `kernel_config.txt` — stock 4.9.190 config.

## Status and build

Mainline 6.18.y boots on the Redmi 9A from the U-Boot secondstage, to
userspace in the initramfs, with a CDC-ACM USB gadget, a small command
console on `/dev/ttyGS0`, eMMC (MSDC0) at HS200 (`/dev/mmcblk0`, 29.1 GiB,
stock partition table), and the I2C5 BQ25601 charger plus the MT6357 PMIC
regulators.

The board tree is `soc/mediatek/mt6765/mt6765.dtsi` plus
`linux/mt6765-dandelion.dts` (kept in sync with `../board.dts` for the generic
layer).  `patches/` carries the Linux-side bringup changes:

- `0001-gkiw-preserved-markers.patch` — preserved-RAM markers/earlycon.
- `0002-gkiw-musb-session.patch` — MediaTek MUSB peripheral session.
- `0003-gkiw-mt6765-mmc.patch` — MT6765 MSDC compatible (HS200; HS400
  DS tuning still pending).
- `0004-gkiw-mt6357-optional-irq.patch` — keep the MT6357 MFD usable when
  the pwrap owns the IRQ line.
- `0005-gkiw-pwrap-optional-reset.patch` — tolerate the missing pwrap reset.

Build the image with:

```sh
device/xiaomi/dandelion/build-linux.sh
```

This applies the generic arm64 instrumentation patch and the device patches,
merges the config fragments, builds `Image` and the DTB, and packages
`.bootloader/build-dandelion-linux/boot-linux.img` with the kernel at
`0x48000000`, the initramfs at `0x45000000` and the DTB at `0x47880000`.

## Boot

From the secondstage fastboot:

```sh
fastboot boot .bootloader/build-dandelion-linux/boot-linux.img
```

The host enumerates `0525:a4a7` (CDC ACM).  Open the matching
`/dev/ttyACM*` and use the `help`, `udc`, `deferred` and `reset` commands.
The memory earlycon is at `0x47d64000` and the boot markers at `0x47d60000`;
`device/xiaomi/dandelion/harness/README.md` has the full memory map.
