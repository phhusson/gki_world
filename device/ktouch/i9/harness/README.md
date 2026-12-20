# K-Touch i9 second-stage harness

This is the board data for the gki_world development bootloader on the
K-Touch i9 (also sold as Anica i9), a MediaTek MT6739 phone.

The mechanism is shared: see
[`global/harness/2ndstage/README.md`](../../../../global/harness/2ndstage/README.md).
This directory only carries what is specific to this phone.

## What the port adds

- `soc/mediatek/mt6739/harness/patches/0100-mt6739-soc-support.patch`:
  a minimal U-Boot MT6739 target (ARM64, mach-mediatek, generic timer, MTK
  UART, MTK TOPRGU watchdog) and a MUSB peripheral glue for the MT6739
  `mediatek,mt6739-usb20` controller.
- `patches/0101-ktouch-i9-board.patch`: the minimal U-Boot devicetree, the
  defconfig and the board hooks.
- `2ndstage.conf`: addresses, patch directories and host-helper defaults.

The stock first stage (MTK preloader + LK) still owns DDR, the PSCI monitor,
the UART pinmux and the USB PHY power rails. U-Boot does not reinitialise any
of them.

## Build

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/ktouch/i9/harness/2ndstage.conf
# -> .bootloader/build-ktouch-i9/gkiw-2ndstage-flash.img
#    .bootloader/build-ktouch-i9/u-boot.bin
```

## Flash and use

The first stage must be unlocked and must accept an unsigned boot image. On
most MTK phones that means an unlocked bootloader and either:

```sh
fastboot flash boot gkiw-2ndstage-flash.img
```

Do **not** use `fastboot boot` on this LK: it rejects the image with
`invalid ramdisk address: not lie in memory` because its fastboot download
buffer overlaps the stock ramdisk address. The same image flashes and boots
through the `boot` partition.

After the 2ndstage enumerates:

```sh
global/harness/2ndstage/host/gkiw-fastboot boot boot.img

# after a crash or watchdog reset
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0x5c000000 --size 0x100000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0x5c100000 --size 0x20000
```

The UART console is UART0 at `0x11002000`, 921600 8N1, on the phone's debug
pads. The pinmux is inherited from LK; do not add a UART pinctrl node to the
U-Boot or Linux devicetree.

## Charging

The board uses a Halo HL7005D switch charger on i2c1 at `0x6a`.  LK writes
`REG 0x06 = 0x77` (1450 mA / 4.34 V safety); the second stage repeats that
as its first charger write after power-up, then sets a 500 mA input limit,
4.34 V termination and clears high-Z mode.  `battery-voltage`,
`charger-online` and `battery-current-sign` are available over fastboot.

VBUS must actually reach the phone.  The stock kernel has no Type-C CC
driver (`CONFIG_TCPC_CLASS` is not set and there is no FUSB300/TCPCI
driver), so CC handling is hardware-only.  A USB-C to USB-C cable only
works when the cable and host provide CC and the host then applies VBUS;
a USB-A to USB-C cable (VBUS always present) or a wall charger is
reliable.  With VBUS present the HL7005 reports `STAT=01` (charging) and
`VUSB_VALID=1`.

The mainline Linux image uses the in-tree `hl7005_charger` (I2C) and
`mt6357_battery` (MT6357 AUXADC VBAT + OCV table) drivers added by
`global/harness/linux/patches/0004-mt6739-power.patch`.
`/sys/class/power_supply/hl7005-charger` exposes status, health, online,
charge type, charge behaviour and writable input/charge limit properties;
the driver resets the HL7005 32 s host watchdog every 5 s.
`/sys/class/power_supply/mt6357-battery` reports status, voltage_now,
temp, capacity and capacity_level.  Battery state is only reported to
userspace; no userspace low-battery protection is installed.

Battery temperature is read from the MT6357 AUXADC BAT_TEMP channel (channel 3)
through the battery pack NTC, using the stock 10 kOhm NTC table with a 16.9 kOhm
pull-up, instead of assuming 25 C for OCV compensation.  This is added by
`global/harness/linux/patches/0006-mt6739-battery-temp.patch`;
`POWER_SUPPLY_PROP_TEMP` (`temp` in tenths of a degree Celsius) reports the
measured pack temperature.

## Headset jack and audio

The board uses the MT6357 ACCDET block, added by
`global/harness/linux/patches/0005-mt6739-headset.patch`.  Plug/unplug is
signalled by the AP GPIO11 EINT line (`mt-eint 11`), while the PMIC ACCDET
interrupt (`mt6358-irq 133`) drives the headset microphone/button FSM.  The
minimal `pinctrl-mt6739` driver models only GPIO11/EINT11 on top of the
mainline `mtk-eint` controller.  Do not enable the MT6357 PMIC EINT0/EINT1
PWM logic: it interferes with the ACCDET FSM and makes `CON14` report a bogus
`AB=2` state.

The stock overlay adds:

- the `mt6357-accdet` child on the PMIC with the stock thresholds, press/release
  settings, 2.7 V MICBIAS1 and `deb-gpios = <&pio 11 0>`, `interrupts = <11 8>`;
- the MT6739 pinctrl/EINT node over `pio` (GIC SPI 167);
- `mediatek,accdet = <&mt6357_accdet>` on the sound card, so the machine
  driver creates the `Headset Jack` and wires the `Headphone` / `Headset Mic`
  DAPM pins.

The relevant config fragment options are `CONFIG_SND_SOC_MT6357_ACCDET=y` and
`CONFIG_PINCTRL_MT6739=y`.

Verified behavior:

- Plugging the headset at boot is detected immediately and the jack reports
  `headphone=1 microphone=0`.  The connected headset's mic contact classifies
  as `AB=00` (3-pole / hook-switch range), most likely because it is CTIA rather
  than OMTP or has a low-impedance capsule; the driver deliberately reports it
  as a 3-pole headphone only and does not misreport a microphone.  Genuine
  4-pole headsets reporting `AB=01` take the `SND_JACK_HEADSET` path, with the
  headset mic routed through AIN1/MICBIAS1.
- Unplug and replug toggles the jack state `headphone=1 -> 0 -> 1` and increments
  both the AP EINT and PMIC ACCDET IRQ counters.
- Headphone playback works through the codec DAC path, for example:

  ```sh
  gkiw-amixer set "ADDA_DL_CH1 DL1_CH1" 1
  gkiw-amixer set "ADDA_DL_CH2 DL1_CH1" 1
  gkiw-amixer set "ADDA_DL_CH2 DL1_CH2" 1
  gkiw-amixer set "Headphone Left Source" 2
  gkiw-amixer set "Headphone Right Source" 2
  gkiw-amixer set "Headphone Volume" 12
  gkiw-aplay 4 440 segment
  ```

  Stereo 48 kHz playback runs with zero underruns and is audible on the
  headphones.  The jack's `Headphone` pin is also exposed as an ALSA DAPM pin
  so userspace can gate the output on jack state.

## Front camera

The front camera is a GalaxyCore GC2385 (2 MP, 1600x1200 RAW10, one MIPI
lane, I2C address `0x37` on i2c3, 24 MHz MCLK).  The in-tree
`mt6739-camera` driver, added by
`global/harness/linux/patches/0007-mt6739-front-camera.patch`, powers the
sensor rails and clocks, loads the GC2385 1600x1200 register table, routes CSI
port 1 through SENINF2/NCSI2 and the SENINF muxes to CAMSV0, and captures
frames direct-to-memory through CAMSV IMGO into a coherent DMA buffer.

The overlay adds the `camera-front` node (reset/pwdn/vcamd GPIOs, PMIC rails,
MCLK/SENIF/SCAM and IMGSYS gates, ISP power domain and LARB2), enables i2c3
and exposes the camera clock muxes/gates in `clk-mt6739`/`mtk-scpsys`.  LARB2
non-secure MMU translation is bypassed for the physical-address CAMSV DMA.
The required CAMSV values are `TG_PATH_CFG=0x1000`, `TG_SEN_MODE=0x5`,
`FMT_SEL=0x01000001`, `PAK=0x2`, `INT_EN=0x80000481`,
`MODULE_EN=0x40000015`; `SENINF_MUX_CTRL=0xa6df8000` and
`SENINF_TOP_MUX=0x101`.

Sysfs interface at `/sys/devices/platform/camera-front`:

- `chip_id`, `info`, `power_state` (read/write power on/off);
- `capture` (write `1` to run one capture);
- `capture_stats` (status, TG interrupt state, frame size and byte stats);
- `frame_raw` (binary, exactly 2,400,000 bytes).

The frame is 1600x1200 RAW10, 2,000 bytes per line.  CAMSV writes MediaTek
packed RAW10, which is **not** the MIPI CSI-2 5-byte/4-pixel wire packing:
each line is a little-endian bit stream of 10-bit pixels (pixel `N` is bits
`10*N .. 10*N+9`, LSB first).  To decode pixel `N`:

```c
unsigned bit = x * 10;
unsigned off = bit / 8, shift = bit % 8;
/* 10 bits starting at bit offset; little-endian byte order */
```

Verified behavior:

- GC2385 responds with chip ID `0x2385` at I2C address `0x37`; MCLK is
  24 MHz;
- consecutive captures complete with `status=0x481` (PASS1_DON), decoding to
  1600x1200 valid 10-bit frames (`frame_raw` size 2,400,000 bytes);
- the GC2385 sensor is live: decoded black-level/noise pixels respond to
  sensor gain writes.

## Back camera

The back camera is a GalaxyCore GC5025 (5 MP, 2592x1944 RAW10, two MIPI
lanes, I2C address `0x37` on i2c2, 24 MHz MCLK).  It is handled by a separate
in-tree `mt6739-camera-gc5025` driver in
`global/harness/linux/patches/0008-mt6739-back-camera-flash.patch`.  That
driver powers the sensor through the shared MT6357 VCAMA/VCAMD/VCAMIO rails,
controls reset on cam0 GPIO27 and power-down on GPIO7, uses the cam0 MCLK pin
(`0x7e01` / CMMCLK0), loads the GC5025 global initialization table with the
double-reset-on sequence, and streams VC0 RAW10 over CSI port 0 (SENINF1 /
NCSI0, 2 lanes).

CSI port 0 uses the SENINF1 receiver block, `NCSI0_*` registers at
`0x150083a0..`, CSI0 calibration at `0x15008338`, and the CSI0 MIPI analog
block at `0x11c10000`.  Both `SENINF1_MUX` and `SENINF3_MUX` are enabled with
source 8 (MIPI sensor), and the top mux selects port 0 for TG1/SV1.  The
capture path reuses CAMSV0 with the same `FMT_SEL=0x01000001`, `PAK=0x2`,
`TG_SEN_MODE=0x5`, `TG_PATH_CFG=0x1000`, `INT_EN=0x80000481` and
`MODULE_EN=0x40000015` register values as the front camera.  The overlay
enables i2c2 (GPIO132/133 function 1) and adds `CLK_INFRA_I2C2` to the
MT6739 clock provider/header.  The back camera frame is 2592x1944 RAW10,
3,240 bytes per line (6,298,560 bytes total), using the same little-endian
packed-10-bit layout as the front camera.

Sysfs interface at `/sys/devices/platform/camera-back`:

- `chip_id`, `info`, `power_state` (read/write power on/off);
- `capture` (write `1` to run one capture);
- `capture_stats` (status, TG interrupt state, frame size and byte stats);
- `frame_raw` (binary, exactly 6,298,560 bytes).

Verified behavior:

- GC5025 responds with chip ID `0x5025` at I2C address `0x37` on i2c2; MCLK is
  24 MHz;
- consecutive captures complete with `status=0x481` (PASS1_DON) and decode to
  2592x1944 RAW10 frames (`frame_raw` size 6,298,560 bytes);
- frames contain live sensor data (nonzero pixels, values spanning the full
  8-bit byte range, varying between captures).

## Camera flash (LED191)

The camera flash/torch circuit is an LED191 controlled by `flash_en` on GPIO10
and `flash_mode` on GPIO13, with an optional `af_en` on GPIO109.  The driver in
`drivers/leds/leds-mt6739-led191.c` (added by the same 0008 patch) also adds
the overlay node `led191` / pinctrl state `led191_pins`, and exposes the sysfs
interface at `/sys/devices/platform/led191`:

- `state` (read-only): `off`, `channel0` or `channel1`;
- `info` (read-only): current state and raw GPIO levels for `flash_en`,
  `flash_mode` and `af_en`;
- `torch` (read/write): `1` enables channel 1 (`flash_en=1`, `flash_mode=0`),
  `0` turns it off if active;
- `flash` (read/write): `1` enables channel 0 (`flash_en=1`, `flash_mode=1`),
  `0` turns it off if active;
- `af_en` (read/write): optional GPIO109 autofocus rail enable level.

With no LED active, `flash_en` and `flash_mode` are both driven low.  Verified
on hardware that `torch=1`, `flash=1` and `af_en=1` each drive the expected
GPIO levels and that clearing them returns the circuit to the off state.

## GPU (PowerVR GE8100)

The GPU is an Imagination PowerVR GE8100 (Rogue Series8XE) at
`0x13000000..0x13080000` with SPI IRQ 226.  The live register decode reports
BVNC `22.49.21.16` (B=22, V=49, N=21, C=16).  The GPU clock comes from
topckgen `mfg_sel` (`CLK_CFG_1` bits 24:25, gate bit 31); the bootloader has
MFGPLL enabled at 570 MHz and selects parent 1 (`mmpll_ck`).  The MFG power
domains are SCPSYS MFG0 (status bit 4, control `0x338`) and MFG1/core0
(status bit 31, control `0x33C`), both with SRAM power-down bits 5/6.  Kernel
changes for this bring-up are in
`global/harness/linux/patches/0009-mt6739-gpu-bringup.patch`.

Initial mainline bring-up adds:

- `CLK_MT6739_TOP_MFG_SEL` (topckgen local ID 25) in `clk-mt6739.c` with its
  parents (26 MHz, MFGPLL 570 MHz, SYSPLL/3 364 MHz, SYSPLL/5 218.4 MHz);
- MT6739 SCPSYS domains 3/4 (`MFG0`/`MFG1`) in `mtk-scpsys.c`;
- overlay `fragment@43` repointing `/mfg_auckland@13000000` to
  `compatible = "img,img-rogue"`, `clocks = <&topckgen 25>`,
  `clock-names = "core"`, `power-domains = <&scpsys 3>, <&scpsys 4>` with
  `power-domain-names = "a", "b"` as required by the PowerVR DRM driver;
- `CONFIG_DRM=y`, `CONFIG_DRM_POWERVR=y` and `CONFIG_POWER_SEQUENCING=y` in
  `config.fragment` (the base arm64 defconfig enables ATH11K/ATH12K, which
  select `PCI_PWRCTRL_PWRSEQ=m` and otherwise cap `DRM_POWERVR` at `=m`;
  the initramfs does not load modules);
- `build-linux.sh` packages `powervr/rogue_22.49.21.16_v1.fw` from
  `POWERVR_FW` (default `/usr/lib/firmware/powervr`) when present.

Verified on hardware:

- both MFG power domains probe and power on cleanly (`SPM_PWR_STATUS`/
  `SPM_PWR_STATUS_2ND` bit 4 and bit 31 set; `MFG_PWR_CON`/`MFG_CORE0_PWR_CON`
  both `0xd`);
- the `powervr` driver binds at `13000000.mfg_auckland`, reads the GPU ID and
  deterministically requests `powervr/rogue_22.49.21.16_v1.fw`.

**Firmware blocker:** the upstream Imagination `powervr` linux-firmware
branch currently ships firmware for AXE/BXS/BXM/GE8300/GE8320 variants, but
not BVNC `22.49.21.16`.  Without that exact open-source firmware image the
probe fails with `-ENOENT` before DRM device registration, so no
`/dev/dri/renderD128` exists yet.  The stock `/vendor/firmware/rgx.fw.signed`
is a proprietary DDK 1.9ED MIPS image with an incompatible firmware interface
and signature trailer, so it cannot be substituted for the mainline
`pvr_fw_info` image.  Next step is to obtain/build a `rogue_22.49.21.16_v1.fw`
(Imagination firmware request or matching release), drop it in the firmware
path above, and continue with firmware boot and rendering validation.

## Memory map

The phone has at least 2 GiB of RAM, but the development bootloader keeps the
same 512 MiB floor as the other gki_world targets.

| Region | Address | Notes |
|--------|---------|-------|
| 2ndstage image | `0x40078000` base | Android v0 header, LK loads at +0x8000 |
| 2ndstage payload | `0x40080000..0x40081000` | ARM64 Image header, branches to U-Boot |
| U-Boot | `0x40081000..~0x41000000` | text, BSS, heap slack |
| vendor LK reserved | `0x44400000..0x44500000` | avoid: ram_console/pstore/minirdump |
| Linux kernel | `0x45000000` | `base + 0x05000000`, up to 80 MiB |
| ramdisk | `0x4a000000` | `base + 0x0a000000`, up to 80 MiB |
| Linux DTB | `0x4f000000` | `base + 0x0f000000` |
| tags | `0x44000000` | stock tags address |
| fastboot buffer | `0x50000000..0x58000000` | 128 MiB |
| Linux pstore | `0x5c000000..0x5c100000` | 1 MiB, `no-map` |
| 2ndstage log | `0x5c100000..0x5c120000` | 128 KiB, two slots |
| U-Boot malloc/stack | `0x5f000000..0x60000000` | top of the 512 MiB floor |

The Linux devicetree must reserve both `0x5c000000..0x5c100000` as `ramoops`
and `0x5c100000..0x5c120000` as the 2ndstage log, and must keep CMA away from
them:

```dts
reserved-memory {
    ramoops@5c000000 {
        compatible = "ramoops";
        reg = <0x0 0x5c000000 0x0 0x00100000>;
        record-size = <0x20000>;
        console-size = <0x80000>;
        pmsg-size = <0x10000>;
        ftrace-size = <0x10000>;
        no-map;
    };

    gkiw-log@5c100000 {
        reg = <0x0 0x5c100000 0x0 0x00020000>;
        no-map;
    };
};
```

## Watchdog

The MT6739 TOPRGU is a 16-bit counter at 32768 Hz, so the maximum timeout is
about 16 seconds. `CONFIG_GKIW_WDT_TIMEOUT_MS=15000` is set in
`soc/mediatek/mt6739/harness/gkiw-mt6739.config`; do not reuse the G12A 60 s
value. Linux must take over the watchdog within that window or the phone
resets, which is the intended recovery path.

During bringup, **U-Boot must not service the watchdog**. The MT6739 fragment
therefore has:

```text
# CONFIG_WATCHDOG is not set
CONFIG_WATCHDOG_AUTOSTART=y
CONFIG_WATCHDOG_TIMEOUT_MSECS=15000
```

U-Boot starts the timer at init but never pets it, so a hang in MUSB/PHY or
fastboot initialization resets the phone instead of hanging silently. Once
`fastboot devices` shows the phone, `CONFIG_WATCHDOG=y` lets U-Boot service it
while sitting in fastboot.

The fastboot override takes **decimal milliseconds** and is clamped to the
15 s hardware maximum:

```sh
fastboot oem board:gkiw watchdog 15000
fastboot oem board:gkiw watchdog auto
fastboot oem board:gkiw watchdog off
```

`off` is one-shot: it disarms the timer for the next `fastboot boot` and is
cleared afterwards. A kernel that hangs in that boot will not self-reset and
needs a power-cycle.

### Fastboot serial and backlight

U-Boot reads the MTK efuse **HRID** from the DTB that LK leaves at
`tags_addr` (`0x44000000`) under `/chosen/atag,devinfo` and exposes it as the
fastboot `serial#`. If the property is missing it falls back to
`0123456789ABCDEF`.

Once the fastboot receive loop is reached, U-Boot disables `DISP_PWM0`
(`0x1100e000`) to turn the backlight off while waiting.

### Booting recovery

`fastboot reboot recovery` sends the `reboot-recovery` command.  The 2ndstage
implements it by setting the MT6356/MT6357 RTC `PDN1.FAC_RESET` bit through the
PMIC wrapper, exactly like LK's own `reboot-recovery`.  On the next reset LK
selects `RECOVERY_BOOT` and boots the `recovery` partition, so no `bootm`
address or appended-DTB patching is involved.

The recovery partition must contain a TWRP build with working USB (the generic
internet builds do not have the USB fix):

```sh
fastboot flash recovery /path/to/patched-recovery.img
```

The patched image used during bringup is
`~/tmp/android_device_ktouch_i9/recovery.img`.

### Blind boot progress

`CONFIG_GKIW_BRINGUP_BEACONS=y` encodes progress in the watchdog timeout, since
the phone has no console. The reset interval is roughly the first-stage time
(~12 s) plus one of:

| Timeout | Meaning |
|---------|---------|
| 4 s | reached `board_late_init`, hung before the USB probe |
| 8 s | hung inside MUSB/PHY initialization |
| 10 s | USB probe returned an error |
| 12 s | USB probe succeeded and U-Boot reached the fastboot loop |
| 15 s | hung before `board_late_init`, or LK never started U-Boot |

A 27 s loop with the 15 s timeout is therefore "U-Boot not reached (or failed
before late init)", while ~24 s means the MUSB driver probed but the host still
does not enumerate it.

## Limitations and next steps

- **First-stage signature checks.** If the stock preloader/LK verifies the
  `boot` partition, the 2ndstage cannot be flashed without an unlock exploit.
  This port assumes an unlocked bootloader, like the other gki_world harnesses.
- **Boot image contract.** The layout is copied from the Lineage/TWRP
  `recovery.img`, not guessed: base `0x40078000`, kernel `0x40080000`,
  gzip-compressed `Image.gz`, `bootopt=64S3,32N2,64N2`, tags `0x44000000`,
  `second` empty. Stock `Image.gz` carries the DTB **after** the gzip stream;
  the 2ndstage appends the **device DTB** the same way, sets a small dummy
  ramdisk (address `0x45000000`) and a non-zero `second_addr` (`0x40f00000`)
  because this LK validates those fields. Use the stock/Lineage DTB, not
  `u-boot.dtb`: LK applies dconfig/DTBO overlays to it before jumping. Keep the
  kernel at `0x40080000` and link U-Boot at `0x40081000`. Changing any of these
  without checking the stock image reproduces "bootlogo then nothing".

  Extract the DTB and build with it:

  ```sh
  global/harness/2ndstage/scripts/extract-dtb.sh recovery.img stock.dtb
  GKIW_BOOTIMG_DTB=$PWD/stock.dtb \
      global/harness/2ndstage/scripts/build.sh \
      --soc device/ktouch/i9/harness/2ndstage.conf
  ```

  ### Why the kernel section is padded

  This LK resets during `md1img` modem verification when the boot image loads
  too quickly. The expdb shows the normal small boot image reaching `md1img`
  at ~6.3 s and hitting the watchdog, while a 22 MiB recovery image reaches it
  at ~16.5 s and gets through. `GKIW_BOOTIMG_KERNEL_PAD_SIZE` pads the kernel
  section with zeros after the gzip stream (before the appended DTB) so the
  eMMC read takes the same time as the recovery image. The ramdisk stays tiny,
  so the mblock layout does not change and does not trigger
  `reserved_memory_conflict_check`.

  Use `fastboot flash boot`, not `fastboot boot`, for this padded image.
- **USB clocks and UDC mode.** The glue enables the INFRA_AO `infra_icusb`
  gate and selects `univpll3_d4` on `usb_top_sel` directly, because U-Boot has
  no MT6739 clock driver yet. `CONFIG_DM_USB_GADGET` must stay **off**: the
  MUSB gadget core uses its legacy registration path, and `musb_register()`
  returns `-EINVAL` when the DM UDC core is enabled. The PHY/PMIC rails are
  still inherited from LK. The PHY port is at block base + `0x800`
  (`0x11cc0800`), matching the mainline `usb-phy@800` child node.
- **No MMC/SD, network or display.** This is a development payload, not a
  bootloader: it cannot flash itself or restore the stock image.
- **Linux device tree.** The Linux side is built separately; see the
  mainline Linux section below. The `bootimg.yaml` here fixes the image layout
  the kernel must use.

## Mainline Linux bring-up

The mainline 6.18 image is built with the stock vendor DTB plus a small
overlay. The overlay adds the mainline eMMC, i2c and PMIC-wrapper descriptions
to the stock DTB; the first stage still owns the DRAM, pinctrl and rails.

```sh
device/ktouch/i9/build-linux.sh \
    --dtb /path/to/i9-stock-dtb.dtb \
    --dtb-overlay device/ktouch/i9/stock-msdc-overlay.dts
# -> .bootloader/build-ktouch-i9/boot-linux.img
```

Working on this image (`global/harness/linux/patches/0001`..`0033`):

- **IOMMU (M4U)**: `m4u@10205000` + Gen2 SMI LARB0/1/2 (`mediatek,mt6739-smi-larb`) translating IOVAs for all 6 multimedia clients: `disp_ovl0` (LARB0 p0), `mt6739-mdp` (LARB0 p3/p5), `mtk-jpeg` (LARB1 p5/p6), `mt6739-venc` (LARB1 p0–4/p7–10), and front/back cameras (LARB2 p8 `CAM_SV0`). `mt6739-vdec` stays physical (not behind M4U in silicon).
- **Storage**: eMMC (`mmcblk0`, HS200) and microSD (`mmcblk1`, SDR104) via mainline `mtk-sd`.
- **Display & GPU**: `mt6739-ovl-kms` (4 OVL0 planes + DSI PHY/panel init + `DISP_PWM0` backlight), `mt6739-mdp` (RDMA0 → WROT0 CSC/MM21 detiler), and Imagination PowerVR GE8100 (`powervr`, BVNC `22.49.21.16`) with devfreq + thermal cooling.
- **Media codecs**:
  - **VDEC** (`/dev/video1`, `mt6739-vdec`): V4L2 stateless H.264 and HEVC (8-bit 4:2:0) hardware decode to MM21. *MT6739 silicon has no hardware VP9 VLD block (stock vendor uses software `libvp9dec_sa.ca7.so`); VP9 advertisement is disabled in `0031-mt6739-vdec-drop-vp9.patch`.*
  - **JPEG encoder** (`/dev/video0`, `mtk-jpeg`): hardware NV12M → JPEG encode (`venc_jpg@17030000`).
  - **H.264 encoder** (`/dev/video2`, `mt6739-venc`): hardware NV12M → H.264 Baseline CAVLC encode (`venc@17020000`, zero external firmware).
- **Cameras & flash**: front (GC2385) and rear (GC5025, fixed-focus — no VCM actuator on hardware) V4L2/vb2 streaming cameras, plus LED191 rear flash/torch (`led_classdev`).
- **Audio & FM**: MT6739 AFE + MT6357 codec (speaker, earpiece, headset, mic, ACCDET jack detection) and CONSYS FM radio.
- **Connectivity**: CONSYS Wi-Fi (`mt6739-wifi`, 2.4/5 GHz), Bluetooth HCI (`mt6739-consys`), GNSS transport (`/dev/stpgps` + open-source `mtk-gnss` engine), and CCCI LTE modem (`mt6739-ccci`).
- **USB**: dual-role MUSB OTG (`usb0@11200000`) — FunctionFS `adbd`/ACM gadget and USB 2.0 High-Speed Host with HL7005 5V VBUS boost (`hl7005-otg-vbus`).
- **Input, sensors & haptics**: Hynitron CSTxxx touchscreen (`i2c-0`), physical keys (`mtk-pmic-keys` + GPIO volume), MC34x3 accelerometer (`i2c-1`), EPL259x ALS/proximity (`i2c-1`), and MT6357 vibrator (`mt6357-vibrator`).
- **Power, thermal & crypto**: HL7005 charger, MT6357 battery/fuel-gauge/RTC/regulators (including `vsram_proc` VOSEL mask fix), SPM deep suspend-to-RAM (`mem_sleep_default=deep`) with RTC/key wakeup, `mediatek-cpufreq` (`vproc` + `vsram-proc` tracking), MT6739 DVFSRC/VcoreFS (`dvfsrc-vcore` over SPM+PMIC-WRAP) coupled to PowerVR GPU devfreq (380–570 MHz, 1.11875–1.150 V), thermal zones, EMI bandwidth monitor, TRNG, and HACC crypto.

The mainline `mt6739.dtsi`/board DTS is still WIP; the stock DTB + overlay is
the reliable path until the mainline DTB boot is made robust.

`2ndstage` notes on K-Touch i9 (`0119-mt6739-reserved-memory-and-reboot.patch`):

- `ft_board_setup()` dynamically forwards all runtime `mblock-1..10`
  `/reserved-memory` nodes from LK's FDT at `0x44000000` (forcing `no-map` on
  `mblock-*-ccci` to prevent speculative accesses into EMI-MPU RO modem windows),
  so the Linux DTS only keeps `lk-fdt@44000000`.
- `MTK_RTC_BASE` is `0x500` (MT6357, `RTC_PDN1 = 0x5b4`, not `0x980`). Setting
  `MTK_WDT_NONRST2` bit 2 and `MT6357_RTC_PDN1` bit 13 makes
  `fastboot reboot-bootloader` land directly in stock LK fastboot
  (`0123456789ABCDEF`).
