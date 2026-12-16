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
- `0019-gkiw-mt6765-front-camera.patch` — MT6765 CAM power domain, CAMSV
  direct capture driver and Hi-556 front sensor bring-up.
- `0020-gkiw-mt6765-front-camera-v4l2.patch` — V4L2 capture video node,
  multi-buffer streaming and sensor exposure/gain controls.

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

## Front camera

The Redmi 9A front camera is a Hynix Hi-556 (HI556) sensor at I2C4 address
`0x28` on CSI port 2 (`SENINF_5`), routed through CAMSV1 IMGO into memory by
`mediatek,mt6765-camera` (`drivers/media/platform/mediatek/mt6765-cam.c`,
applied by `0019` and `0020`).  The driver owns sensor power/MCLK/reset, the
CSI-2 D-PHY, SENINF crossbar and CAMSV programming.

The driver registers `/dev/video0` as a V4L2 capture device with a single
format, `V4L2_PIX_FMT_SGRBG10` (10-bit Bayer GRBG as little-endian 16-bit
samples, `0..1023`, two bytes per pixel).  It supports vb2 mmap/read/dmabuf
streaming at preview 1296x972 (~30 fps) and full 2592x1944.  V4L2 controls
expose `Exposure` (`6..2047`), `Analogue Gain` (`0..240`) and `Digital Gain`
(`0..2048`, default 256).  Full resolution uses 10 MiB per buffer, so two
buffers fit the board's 32 MiB CMA pool.

The sysfs bring-up interface remains at
`/sys/bus/platform/devices/1a040000.camera-front`:

- `capture` — write `1` to run one capture with the current mode.
- `mode` — `preview` (1296x972, default) or `full` (2592x1944).
- `test_pattern` — write `1` to enable the sensor test pattern.
- `frame` — last frame; width x height little-endian 16-bit RAW10 samples
  (`0..1023`), `2 * width` bytes per line (2,519,424 bytes preview,
  10,077,696 bytes full).
- `regs` and `info` — register snapshot and capture statistics.

## Rear camera

The rear (main) camera is a Hynix Hi-1337 (Hi1337) 13 MP sensor at I2C2
address `0x20` (8-bit write address `0x40`), on CSI port 1 (`SENINF_3`),
4-lane RAW10 at 24 MHz MCLK (GPIO99) with reset GPIO101.  Sensor registers
`0x0716`/`0x0717` read raw ID `0x1337`; the stock `hynix_hi1337_iiii` driver
reports `0x133a`, and the module EEPROM at I2C2 `0x54` reports vendor ID
`0x07` from register `0x0001`.  `patches/0024` extends
`mediatek,mt6765-camera` to drive this sensor over the Linux I2C2 adapter,
sharing the SENINF/CAMSV/MIPI/LARB3 resources and clocks with the front
camera.  The DT node is `/sys/bus/platform/devices/camera-main`.

The driver registers `/dev/video1` with the same `V4L2_PIX_FMT_SGRBG10`
format (10-bit Bayer GRBG as little-endian 16-bit samples, `0..1023`, two
bytes per pixel).  It supports vb2 mmap/read/dmabuf streaming at preview
2104x1560 and full 4208x3120.  V4L2 controls expose `Exposure` (`7..3315`)
and `Analogue Gain` (`0..240`); digital gain is accepted as a no-op for this
sensor.  Full resolution uses 25 MiB per buffer, so only one full-size buffer
fits the board's 32 MiB CMA pool.  The sysfs interface mirrors the front
camera at `/sys/bus/platform/devices/camera-main`:

- `capture` — write `1` to run one capture with the current mode.
- `mode` — `preview` (2104x1560, default) or `full` (4208x3120).
- `test_pattern` — write `1` to enable the vendor sensor test-pattern
  register sequence.
- `frame` — last frame; width x height little-endian 16-bit RAW10 samples
  (`0..1023`), `2 * width` bytes per line (6,564,480 bytes preview,
  26,257,920 bytes full).
- `regs` and `info` — register snapshot and capture statistics.

Verified on-device: Hi-1337 detection (`0x1337` raw / `0x133a` variant ID and
EEPROM vendor `0x07`), preview and full RAW captures with CAMSV `PASS1_DONE`,
V4L2 read streaming from `/dev/video1`, and front-camera preview/V4L2 capture
before and after rear captures.  Both camera nodes share one hardware pipeline
and reject concurrent captures with `-EBUSY`.

## Flash LED

The rear flash/torch LED is a GPIO-controlled Silergy SY7803 with no
register interface: GPIO150 (HWCE) enables continuous torch mode and GPIO151
(HWEN) enables the high-current flash strobe.  `patches/0021` adds a small
`leds-sy7803` driver with an automatic timeout and the board DTS exposes it
as `/sys/class/leds/white:flash`:

- `brightness` — `1` turns torch on (GPIO150 high), `0` turns it off.
- `flash_strobe` — `1` starts a flash pulse (GPIO151 high); the driver turns
  it off automatically after `flash_timeout` microseconds.
- `flash_timeout` — pulse timeout, default 250 ms, up to 1 s.

Both GPIOs are driven low at probe/remove.  On-device checks confirmed the
GPIO controls and the automatic strobe timeout.

## Rear camera autofocus

The rear camera module contains a ChipNext CN3927AF voice coil motor driver
at I2C2 address `0x0c` (8-bit write address `0x18`).  It is a registerless
10-bit DAC: positions are written as two bytes (`D9:D4`, `D3:D0 << 4`),
read back as two bytes in the same format, and require the vendor EDLC mode
sequence after power-up.  It is powered by `vldo28` (2.8 V) with the 1.8 V
camera I/O rail `vcamio`; the driver enables both on demand.

MT6765 I2C controllers use the v2 register layout and some ports (I2C2/I2C3/
I2C4/I2C6) live at channel offset `0x100` in their controller page.  The
stock tree describes this with `ch_offset_default = <0x100>`.  `patches/0022`
adds the MT6765 v2/multi-channel support and small-FIFO transfers to
`i2c-mt65xx`, and the board DTS enables I2C2 at 400 kHz with
`mediatek,ch-offset = <0x100>`.  `patches/0023` adds the minimal
`cn3927af` driver, exposing `/sys/bus/i2c/devices/3-000c/position`
(`0..1023`, read/write, readback reads the hardware DAC) and
`power_state` (`1` enables/initialises the rails and EDLC mode, `0` parks
the lens at 0 and disables the rails).

Verified on-device: writing positions 100, 200, 400, 600, 800, 1023 and 0
reads back the same values, and a power cycle leaves both regulators off.
Testing both candidate actuator protocols (with the CN3927 EDLC sequence)
confirmed CN3927AF: CN3927 position writes are accepted and read back
exactly, while the GT9769/DW9768 register protocol does not move the lens.

## Suspend-to-RAM

`patches/0025-gkiw-mt6765-spm-suspend.patch` adds `drivers/soc/mediatek/mt6765-spm.c`
(`CONFIG_MTK_MT6765_SPM=y`), matching `mediatek,mt6765-spm-suspend` in
`soc/mediatek/mt6765/mt6765.dtsi`:

- Loads the stock `spmfw` payload from `/dev/mmcblk0p23` into the reserved
  `0x5d000000` window, registers it with ATF (`SPM_ARGS_SPMFW_INIT`), selects
  `SPMFW_LP4X_2CH_3200` (`1`), and runs the `VCOREFS` SiP initialization
  (`CMD_0`/`CMD_1`).
- Registers the SPM wake IRQ (`GIC_SPI 181`) and `platform_suspend_ops`
  entering the stock ATF legacy PSCI `CPU_SUSPEND` power-state `0x01010005`.
- Sets `SPM_FLAG_DIS_SSPM_SRAM_SLEEP` (`1U << 17`) in `pcm_flags`
  (`0x000a0080`) because mainline does not run the vendor SSPM IPI
  suspend/resume handshake; leaving SSPM SRAM awake prevents an SSPM fault
  ~30 s after suspend.
- Enables MT6357 PMIC RTC alarm (`CONFIG_RTC_DRV_MT6397=y`) and power/home
  keys (`CONFIG_KEYBOARD_MTK_PMIC=y`) via EINT 144, plus the 5 s PCM wake
  timer (`MT6765_SUSPEND_TIMER_VAL`).  The 2ndstage-armed TOPRGU watchdog
  remains active (`CONFIG_MEDIATEK_WATCHDOG` unset) as the recovery path.


