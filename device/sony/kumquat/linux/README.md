# Sony Xperia U (ST25i / kumquat) Mainline Linux Bringup

Minimal mainline Linux (`v6.18.67`) loop for the Sony Xperia U (`kumquat`,
ST-Ericsson NovaThor U8500 / DB8500 v2.2 + AB8500 rev 3.3), booted over
`fastboot boot` from the U-Boot 2ndstage.

## Build

```sh
./global/harness/linux/scripts/fetch-kernel.sh
./device/sony/kumquat/linux/build-linux.sh
```

Produces `.bootloader/build-u8500-kumquat-linux/gkiw-linux-kumquat.img`
(Android v0 boot image with uncompressed ARM32 `Image` at `0x00008000`,
`ste-ux500-sony-kumquat.dtb` in `second` at `0x02000000`, and an ARMv7
FunctionFS `adbd` + Alpine musl busybox initramfs at `0x02200000`).

Uncompressed `Image` is used because U-Boot runs with `CONFIG_SYS_DCACHE_OFF=y`
(stubbing `invalidate_dcache_all()`), and `arch/arm/kernel/head.S` invokes
`v7_invalidate_l1` before enabling MMU/D-cache whereas `zImage`'s
`__armv7_mmu_cache_on` does not.

## Boot & ADB Shell

The initramfs exposes FunctionFS `adbd` directly (skipping ACM) and defaults
to `gkiw.usb_vid=0x18d1 gkiw.usb_pid=0xd00d` (`USB_VID`/`USB_PID` env vars)
so Windows hosts reuse the existing WinUSB `{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}`
driver binding from 2ndstage fastboot without installing an extra driver.

```sh
fastboot -s BX9030V0CX boot .bootloader/build-u8500-kumquat-linux/gkiw-linux-kumquat.img
adb -s BX9030V0CX shell
```

Keep the DB8500 PRCMU A9 watchdog (`/dev/watchdog`, owned by `/init`) alive
from the host:

```sh
while true; do adb -s BX9030V0CX shell "touch /gkiw-heartbeat" >/dev/null 2>&1; sleep 3; done
```

Stopping the heartbeat causes `/init` to log `host lost` to `ramoops` and
reboot cleanly back into the U-Boot 2ndstage (`fastboot -s BX9030V0CX oem
uboot-cmd:"pstore set 0x1fe00000 0x100000 0x20000 0x60000 0x20000 0x20000 0"`
followed by `pstore display console` / `pstore display user`).

## AB8500 Battery, USB Charger & 4-Minute Charger Watchdog

`CONFIG_AB8500_BM=y`, `CONFIG_AB8500_GPADC=y`, and `CONFIG_GENERIC_ADC_THERMAL=y`
bring up the full AB8500 battery management stack (`ab8500_charger`, `ab8500_fg`,
`ab8500_btemp`, `ab8500_chargalg`):

- `device/sony/kumquat/linux/board.dts` defines the Sony Xperia U BA600 Li-Po
  pack (`1290 mAh`, `3.35..4.20 V`, `903 mA` max charge, `64 mA` termination,
  Sony SEMC Type 1 Laurel 25-point OCV curve, `165 mOhm` @ 20 C cell impedance
  with temperature table `120..595 mOhm`, and `line-impedance-micro-ohms =
  <34000>` on `ab8500_fg`, matching 2ndstage U-Boot) and a `generic-adc-thermal`
  `battery-thermal` zone on `BAT_CTRL` (`<&gpadc 0x01>`) mapped from Sony's
  SEMC Type 1 NTC curve under AB8500's internal 80 kOhm pull-up to 1.8 V.
- `ab8500_chargalg` automatically takes over USB charging (4.20 V, 450/500 mA
  VBUS input limit on warm-booted USB hosts) and kicks AB8500's 4-minute
  hardware charger watchdog (`AB8500_CHARG_WD_CTRL`) every 6 s.
- Verified live for 277 s (4m 37s, past the 4-minute hardware charger watchdog
  timeout) in `device/sony/kumquat/evidence/linux-6.18-ab8500-charger.txt`:
  continuous `POWER_SUPPLY_STATUS=Charging`, `CH_WD_EXP=0`, `+258..+275 mA`
  net battery charge (`4180 -> 4197 mV`, `91% -> 93%`, `32.0 C`), followed by
  clean 10 s watchdog recovery back to 2ndstage (`4183 -> 4202 mV`).
- **USB charge inhibit & live power measurement**
  (`0015-power-supply-ab8500-chargalg-add-charge-behaviour-inhibit.patch`,
  verified in `device/sony/kumquat/evidence/linux-6.18-power.txt`):
  writing `inhibit-charge` to
  `/sys/class/power_supply/ab8500_chargalg/charge_behaviour` disables
  `USB_CH_ENA` (`status=Not charging`, `ab8500_usb/online=0`) so 100% of
  system current flows through `ab8500_fg` while USB ADB remains connected
  (measured awake over USB ADB: `899 mW` display ON @ 180/255, `435 mW`
  display OFF @ 200 MHz before modem init, `1131 mW` 2x1 GHz CPU load,
  `590 mW` 3G active -> **`377 mW` (`-91 mA`)** 3G registered & idle;
  GPU devfreq idle `433 mW` [runtime-PM already gates `sgclk`/EPOD off],
  GPU active idle `433 mW` @ 50 MHz vs `441 mW` @ 400 MHz;
  experimental `APE_50_OPP` [`VAPE` `1125 -> 950 mV`, `ACLK`/`DMACLK`
  `200 -> 100 MHz`] saves `~26 mW` [`441 -> 415 mW`] and `DDR_25_OPP` saves
  `~10 mW` [`441 -> 431 mW`] with USB/ADB staying up);
  writing `auto` resumes charging immediately.

## Internal eMMC (`SDI4` / `mmc@80114000`)

- `device/sony/kumquat/linux/board.dts` enables `mmc@80114000` (`SDI4`, PL180
  rev4 `arm,primecell-periphid = <0x10480180>`, 8-bit High-Speed up to 50 MHz,
  STE DMA40, `mc4_a_1` pinctrl, `vmmc-supply = <&ab8500_ldo_aux2_reg>`).
- `soc/stericsson/u8500/config.fragment` sets `CONFIG_MMC_BLOCK_MINORS=32` so
  all 14 partitions (`mmcblk0p1..p14`) plus `mmcblk0boot0`/`mmcblk0boot1` and
  `mmcblk0rpmb` enumerate.
- Verified live in `device/sony/kumquat/evidence/linux-6.18-emmc.txt`: Samsung
  `M8G2FB` (`7.28 GiB`) at 49.92 MHz 8-bit High-Speed over DMA40 (`32.4 MB/s`
  sequential read), bit-exact `mmcblk0boot0` SHA-256 match, clean read-only
  `ext4` mount of `/dev/mmcblk0p10` (`/system`), zero MMC errors.

## Display (`MCDE` + `DSI0` + Renesas R61408 Seiko RB443 + AS3676 Backlight)

- `device/sony/kumquat/linux/patches/0001-drm-panel-renesas-r61408-seiko-rb443.patch`
  adds a mainline DRM MIPI-DSI panel driver (`drivers/gpu/drm/panel/panel-renesas-r61408.c`)
  for the 480x854 FWVGA command-mode Renesas R61408 panels (Seiko RB443,
  Sony L5F31178, Samsung LMS347TF01, auto-selected via MIPI DCS `0xA1` DDB
  read; 2 lanes, RGB888, 420.16 MHz HS / 19.2 MHz LP, `GPIO16` active-low
  reset, `V-DISPLAY` 2.8 V on `ab8500_ldo_aux1_reg`, external TE on
  `GPIO68_LCD_VSI0`).
- `device/sony/kumquat/linux/patches/0002-backlight-as3676-lcd-backlight.patch`
  adds an I2C backlight + 12-channel RGB LED driver (`drivers/video/backlight/as3676_bl.c`)
  for the ams AS3676 on I2C2 (`0x80128000`) at `0x40` (`ID1=0xae ID2=0x52`,
  `CURR6` + step-up DCDC configured with `DCDC_CTRL1=0xc2` / `DCDC_CTRL2=0x8c`
  matching Sony's `leds-as3676.c`, `20 mA` max).
- `device/sony/kumquat/linux/board.dts` sets `assigned-clocks` on `mcde@a0350000`
  (`PRCMU_TVCLK=38.4 MHz`, `PRCMU_HDMICLK=33.28 MHz`, `PRCMU_PLLDSI=840.32 MHz`)
  since S1Boot leaves `TVCLK` at 19.2 MHz in fastboot mode.
- Visually and hardware verified live in `device/sony/kumquat/evidence/linux-6.18-display.txt`:
  panel DDB reads `93 87 01 01` (Seiko RB443), post-init DCS reads
  `pwr=0x1c pix=0x77 sig=0x80 diag=0x40 err=0`, `fb0: mcdedrmfb` (`480x854`,
  32 bpp) renders visibly to the screen at boot with `as3676-backlight`
  automatically lit (`0x21=0xc2`, `0x22=0x8c`, `0x2a=0x00` zero low-voltage
  starvation across `64 -> 180 -> 255 -> 0 -> 180` sweep), exact DSI0 LP/HS
  clocks (`19.2 MHz` / `420.16 MHz`), and `413` MCDE TE/VSYNC interrupts.
- **Multi-plane atomic KMS (`0018-drm-mcde-multi-plane-atomic-kms.patch`)**:
  replaces upstream `drm_simple_display_pipe` with a full atomic CRTC/encoder
  and **2 hardware planes** on channel 0 (`OVERLAY 0` primary + `OVERLAY 1`
  overlay, matching vendor `mcde_hw.c`'s `ovly0`/`ovly1` per-channel limit;
  using ST-Ericsson default watermarks `48/64/96` px inside DB8500's
  `128 x 256`-bit input FIFO) exposing `zpos` (`0..1`, `normalize_zpos`),
  `alpha`, and `pixel_blend_mode` (`PIXEL_NONE` / `PREMULTI`), per-plane
  positioning, source cropping, arbitrary pitch/stride (`MCDE_OVLxLJINC`), all
  15 MCDE formats including `YUV422`, and zero-modeset atomic plane updates.
  Verified live in `device/sony/kumquat/evidence/linux-6.18-mcde-kms.txt`
  (`2x 480x854` 32bpp overlapping + `10x` move/blend, `RISERR=0x00000000`,
  `fails=0`, `323` MCDE IRQs, zero timeouts/stray IRQs).

## Sensors (`I2C2` / `i2c@80128000`)

All four Xperia U sensors on `I2C2` (`0x80128000`) are enabled under IIO:

- **ams AS3676 Ambient Light Sensor (ALS)** (`2-0040`,
  `device/sony/kumquat/linux/patches/0002-backlight-as3676-lcd-backlight.patch`,
  `ams,als-enabled`, `ams,als-ldo-microvolt = <2800000>`): exposes `as3676-als`
  (`IIO_LIGHT`: `in_illuminance_raw` 10-bit `0..1023` on `GPIO2/LIGHT` ADC
  channel 0, `in_illuminance_scale = 1.437500` lux/LSB matching Sony's stock
  `libals.so`). Powers the internal 2.8 V LDO on demand (`25 ms` settling) and
  powers it down with a dummy ADC conversion after each read for zero idle
  current. Verified live: ambient `raw = 40..42` (~`58 lux`) -> covered dark
  `raw = 0` (`0 lux`) -> bright light `raw = 329` (~`473 lux`) -> clean return
  to `raw = 40`.
- **ST LSM303DLHC 3-axis Accelerometer** (`2-0019`, `"st,lsm303dlhc-accel"`,
  mainline `CONFIG_IIO_ST_ACCEL_I2C_3AXIS=y`, `vdd` = `ab8500_ldo_aux1_reg`,
  `vddio` = `db8500_vsmps2_reg`): exposes `iio:device0` (`lsm303dlhc_accel`,
  scale `0.009806 m/s^2/LSB`, live resting readings `x=-8..-16, y=-60..-64,
  z=1044..1056` ≈ `10.2 m/s^2`).
- **ST LSM303DLHC 3-axis Magnetometer** (`2-001e`, `"st,lsm303dlhc-magn"`,
  mainline `CONFIG_IIO_ST_MAGN_I2C_3AXIS=y`, `vdd` = `ab8500_ldo_aux1_reg`,
  `vddio` = `db8500_vsmps2_reg`): exposes `iio:device2` (`lsm303dlhc_magn`,
  scale `0.000909 / 0.001020 G/LSB`, live indoor Earth field `x=-411..-418,
  y=-80..-111, z=543..546` ≈ `0.68 G`).
- **Avago APDS-9702 IR Proximity Sensor** (`2-0054`, `"avago,apds9702"`,
  `device/sony/kumquat/linux/patches/0003-iio-proximity-add-avago-apds9702.patch`,
  active-low `DOUT` on `GPIO89_E6`, `ctl=0xdfbc`): exposes `iio:device3`
  (`apds9702`, `in_proximity_raw=0`).
- Verified live alongside `ab8500-gpadc` (20 ADC channels), `thermistor`,
  `cpu-thermal`, `battery-thermal` (`26.6 C`), and `ab8500_btemp` (`26.0 C`)
  in `device/sony/kumquat/evidence/linux-6.18-sensors.txt` (`nmk-i2c` IRQs
  `44 -> 194`, zero errors, clean 12 s watchdog recovery to 2ndstage).

## GPU (`Mali-400` / `lima`), CPUFreq, Hardware Crypto & RTC

- **ARM Mali-400 GPU (`CONFIG_DRM_LIMA=y`) + `devfreq` (`lima_devfreq` + `devfreq_cooling`)**:
  `gpu@a0300000` probes as `lima 1.1.0` (`gp` + `pp0` r1p0, 32 KiB 4-way L2
  cache, boot `mod rate = 399.36 MHz`), exposing `/dev/dri/card0` and
  `/dev/dri/renderD128` alongside `mcde` (`/dev/dri/card1`) with
  `gp`/`gpmmu`/`pp0`/`ppmmu0` interrupts registered. With `PRCMU_SGACLK`
  (`sgclk`) made scalable (`0016`), its `/2.5` divider 32-bit overflow fixed
  (`0016`), and `lima_devfreq` skipping OPP voltage binding for DB8500's
  switch-only SGA EPOD regulator (`0017`), `/sys/class/devfreq/a0300000.gpu`
  scales live and glitch-free under `simple_ondemand` across all 6 integer
  `PLLSOC0` (`798.72 MHz`) dividers: **`49.92`, `99.84`, `133.12`, `199.68`,
  `266.24`, and `399.36 MHz`** (note `319.488 MHz` / `SGACLKDIV_BY_2_5_EN` with
  `CLKPLLDIV=0` is omitted from `board.dts` because toggling `BIT(12)` live
  under active GPU load glitches the SGA clock tree and hangs `gp`/`pp0`/
  `l2_cache0`; all 6 integer dividers pass 240/240 live transitions at 20 Hz
  under continuous 3D load with zero faults). Registers `cooling_device0`
  (`devfreq-a0300000.gpu`, states `0..5`), binds both `cpufreq-cpu0` and
  `devfreq-a0300000.gpu` to `cpu-thermal`'s 70 C passive trip (`board.dts` fixes
  upstream `ste-dbx5x0.dtsi`'s missing child node under `cooling-maps`), and
  drops to `49.92 MHz` + runtime-PM `suspended` when idle (verified live against
  `PRCM_SGACLK_MGT`, `thermal_zone0/cdev{0,1}`, and Mali-400 GP/PP0 registers
  in `device/sony/kumquat/evidence/linux-6.18-gpu-devfreq.txt`).
- **Standalone Debian 13 (`trixie` `armhf`) + Weston 14.0.2 Wayland + Lima**:
  Booted standalone directly off `userdata` (`/dev/mmcblk0p11`, ext4) via
  `gkiw sdboot` (`/2ndstage/boot.img` with `root=/dev/mmcblk0p11 rw`, systemd
  PID 1 with `RuntimeWatchdogSec=60s`, `seatd` 0.9.1, 256 MiB LZ4 `zram0`
  swap, and `kumquat-usb-gadget.service` exposing USB FunctionFS `gkiw-adbd`;
  ~70 MiB RAM used / 0 swap at desktop idle). Weston 14.0.2 runs natively on
  split KMS (`/dev/dri/card1` `mcde` atomic modesetting + GBM modifiers,
  `480x854@60.7 Hz`) with GL compositing on `/dev/dri/renderD128` (`lima`,
  `OpenGL ES 2.0 Mesa 25.0.7`, `GL_RENDERER=Mali400`, `EGL 1.5`,
  `zwp_linux_dmabuf_v1`, Cypress TrueTouch Gen3 `libinput` touchscreen).
  Live Wayland benchmarks on `BX9030V0CX` (default `simple_ondemand` across
  the 6 integer OPPs `49.92..399.36 MHz` + dynamic `auto` APE/DDR OPP + `0028`
  deferring `APE_50` `PRCMU_SGACLK` writes; `89` dynamic devfreq transitions,
  `49.92 MHz` + `suspended` at idle, **zero** GPU faults/timeouts):
  - `weston-simple-egl -f`: **54.8 fps** (vsync'd; 56.8 fps pinned at 399 MHz).
  - `es2gears_wayland -fullscreen`: clean 3D hardware-accelerated gears in
    Weston (`weston-screenshooter` verified).
  - `glmark2-es2-wayland --size 480x800` (6-scene suite, **Score 112**; 113
    pinned): `build` **211 fps**, `texture` **148 fps**, `shading=gouraud`
    **167 fps**, `shading=phong` **59 fps**, `bump (high-poly)` **65 fps**,
    `jellyfish` **30 fps**.
  - `soc/stericsson/u8500/linux/gpu/lima-wayland-demo.c`: custom touch-reactive
    two-pass GLES2 Wayland `xdg_toplevel` demo (3,840-tri Phong + Fresnel
    rim-lit 3D trefoil torus knot drawn first for early-Z + procedural plasma
    grid with `wl_touch` concentric ripples & touch-drag spin), **12.1–12.4 fps**
    at full `480x854` fullscreen on Mali-400 MP1.
- **CPUFreq (`cpufreq-dt` + `operating-points-v2` + Energy Model + Thermal AVS + IPA)**:
  All 6 DB8500 CPU OPPs (**`199.68`, `399.36`, `599.04`, `798.72`, `998.40`, and
  cool-gated `1075.20 MHz`**) scale live under hardware PLL control (`0040`),
  paired with 1 °C binary-search `db8500_thermal` tracking + `95 °C` PRCMU
  `hotdog` cutoff, temperature-compensated AB8500 `VARM`/`VAPE` AVS (`-50/-25 mV`
  when `<= 45 °C`, half `46..60 °C`, full factory fused voltage `> 60 °C` and
  across `ApDeepSleep` STR), `ab8500_fg`-calibrated `opp-microwatt` Energy Models
  for both `cpu0` and `a0300000.gpu` (`0041`), and `CONFIG_THERMAL_GOV_POWER_ALLOCATOR`
  (IPA) managing shared `750 mW` (`cpu-thermal` `55 °C / 70 °C`) and `500 mW`
  (`battery-thermal` `40 °C / 45 °C`) thermal budgets. Verified live on
  `BX9030V0CX`: 16 MiB `sha256sum` scales `1832 ms` @ 199.68 MHz -> `1026 ms` @
  399.36 MHz -> `723 ms` @ 599.04 MHz (`APE 50/DDR 50`) -> `459 ms` @ 798.72 MHz
  -> `365 ms` @ 998.40 MHz -> **`325 ms` @ 1075.20 MHz** (`+12.3%` over 998.4 MHz;
  16/16 dual-core 1 GiB SHA-256 passes with 0 errors, 50/50 rapid full-range OPP
  transitions, live IPA throttle/release, and `ApDeepSleep` `target=0x04 status=0xf6`).
- **Hardware Crypto & Hash (`HASH1` + `CRYP1` + `AF_ALG`)**: `stm32-hash`
  (`a03c2000.hash`, fixed in `0033` from wrong `prcc_pclk 6 2` Secure `HASH0`
  to `prcc_pclk 6 4` Non-Secure `HASH1`) and `stm32-cryp` (`a03cb000.cryp`,
  synchronized in `0033` against ISSW SMC `PRCC6 BIT(1)` clock gating and
  guarded against zero-length `memcpy_to_scatterwalk`) pass full NIST KAT
  self-tests (`sha1`, `hmac(sha1)`, `sha256`, `hmac(sha256)`, `ecb/cbc/ctr(aes)`,
  `gcm(aes)`, `ecb/cbc(des)`, `ecb/cbc(des3_ede)`) and 1,000-op concurrent
  stress alongside `/dev/hwrng` and `trusted_ux500_tee` (84,901 `a03cb000.cryp`
  IRQs, 0 errors). `AF_ALG` userspace throughput (1 MiB, 4 KiB chunks):
  **4.44 MiB/s** `stm32-cbc-aes`, **3.42 MiB/s** `stm32-sha256`.
- **RTCs**: `ab8500-rtc` (`rtc0`) and `rtc-pl031` (`rtc1`) both probe cleanly.
- Verified live in `device/sony/kumquat/evidence/linux-6.18-gpu-cpufreq.txt`.

## Bluetooth & Wi-Fi (`UART0` CG2900 PG2 + `SDI1` CW1200 Combo)

On Sony Xperia U, Bluetooth (`CG2900 PG2` over `UART0`) and Wi-Fi (`CW1200`
Cut 2.2 over `SDI1`) share a combo module:

- **32.768 kHz clock (`CLK32KOUT2`)**: AB8500 supplies the 32.768 kHz clock to
  the combo module on `CLK32KOUT2`. Mainline `ab8500-codec` erroneously set
  `AB8500_STW4500CTRL3_CLK32KOUT2DIS = 1` on probe, gating off both Bluetooth
  and Wi-Fi as soon as audio probed; `0012-asoc-ab8500-codec-keep-clk32kout2-enabled.patch`
  clears `CLK32KOUT2DIS = 0` (matching Sony's `ab8500_audio.c`).
- **Shared 26 MHz RF clock (`SYS_CLK_OUT`)**: CG2900 drives the shared 26 MHz
  reference clock feeding CW1200's RF synthesizer (`clock-cg2900.c` registers
  `sys_clk_out` for `cw1200_wlan` by booting CG2900 over `UART0`). Bringing
  `hci0` up powers on and boots CG2900, unblocking CW1200 RF channel switching
  and active scanning.
- **Factory MAC & BD_ADDR Provisioning (Sony Trim Area NVMEM)**:
  - `device/sony/kumquat/linux/patches/0007-nvmem-add-sony-trim-area-ro-provider.patch`
    (`drivers/nvmem/sony-trim-area.c`, `CONFIG_NVMEM_SONY_TRIM_AREA=y`) reads
    `/dev/mmcblk0p2` strictly read-only (`BLK_OPEN_READ`), parses valid Sony
    Trim Area units (`magic 0x3bf8e9c1`, `flags 0xffffffff`), and exposes
    factory WLAN MAC (unit `50000` / `0xc350`, byte-reversed to IEEE 802
    MSB-first) and Bluetooth BD_ADDR (unit `50006` / `0xc356`, LSB-first
    `bdaddr_t`) as root-only (`0400`) fixed NVMEM cells (`sony_ta`).
  - `0034` wires `of_get_mac_address()` into `cw1200_sdio_probe()` and
    `global/drivers/bluetooth/btcg2900/btcg2900.c` reads `nvmem-cells`
    `"bd-address"` (both with `-EPROBE_DEFER` and fallback if TA is absent),
    so `wlan0`/`phy*` and `hci0` boot directly with the device's factory Sony
    addresses without userspace scripts.
- **Bluetooth (`UART0` / `serial@80120000`, `btcg2900`)**:
  - `soc/stericsson/u8500/linux/patches/0011-bluetooth-add-stericsson-cg2900-serdev-driver.patch`
    adds a mainline `serdev` Bluetooth HCI H:4 driver (`drivers/bluetooth/btcg2900.c`)
    for ST-Ericsson CG2900/CG2905/CG2910 controllers (`compatible = "stericsson,cg2900-bt"`).
  - `device/sony/kumquat/linux/board.dts` wires `serial@80120000` (`u0_a_1_default`
    on `GPIO0..3`, PIO mode), `enable-gpios = <&gpio0 22 GPIO_ACTIVE_HIGH>`
    (`GPIO22_AA3` `GBF_ENA_RESET`), `vbat-supply = <&wlan_vbat_reg>` (shared
    `GPIO86_C6` `WLAN_PMU_EN`), and `vdd-supply = <&db8500_vsmps2_reg>`.
  - On `HCIDEVUP`, `btcg2900` runs the 100 ms `GBF_ENA_RESET` power-on sequence,
    autobauds at 115200 bps via `HCI_OP_RESET`, reads chip revision
    (`mfr=0x0030`, `hci_rev=0x0200`, `lmp_subver=0x0000`), uploads
    `CG29XX_0200_0000_patch.fw` (21560 B) + `CG29XX_0200_0000_settings.fw`
    (1352 B) via `0xFC2E` (`CmdStatus` + `CmdComplete`), stores BD_ADDR via
    `0xFC22`, activates via `0xFF12`, and polls selftest `0xFC10` (passes on
    poll 0 in ~2.9 s total).
- **Wi-Fi (`SDI1` / `mmc@80118000`, `cw1200_wlan_sdio`)**:
  - `device/sony/kumquat/linux/board.dts` enables `sdi1: mmc@80118000` (PL180
    rev4 `0x10480180`, DMA40, `mc1_a_2` pinctrl, `wlan_vbat_reg` on `GPIO86_C6`
    `WLAN_PMU_EN`, `wlan_pwrseq` on `GPIO20_AB4` `WRESETN`, and `wifi@1` using
    out-of-band rising-edge IRQ `GPIO169_D22`, `st,ref-clk = <26000>`,
    `st,sdd-file = "sdd_22.bin"`). Explicit `aliases` pin `mmc0 = &sdi4` (eMMC)
    and `mmc1 = &sdi1` (WLAN).
  - `soc/stericsson/u8500/linux/patches/0007-wifi-cw1200-sdio-add-of-support-and-request-fw-before-reset.patch`
    adds DT parsing, `CONFIG_VMAP_STACK` bounce buffering, Nomadik edge-rising
    GPIO IRQ, U8500 32-byte `align_size` rounding, 4-byte direct-mode APB
    firmware upload chunks, and pre-reset `request_firmware()`.
- **Live verification (`device/sony/kumquat/evidence/linux-6.18-bt-wifi.txt`)**
  using stock firmware mounted read-only from `/dev/mmcblk0p10`
  (`/system/etc/firmware/`):
  - **Bluetooth (`hci0`)**: CG2900 PG2 patches & settings downloaded and
    selftest passed (`2912 ms`); live BR/EDR inquiry discovered **3 nearby
    Bluetooth Classic devices**, and a 4 s passive BLE scan captured **17 live
    BLE advertising reports** (`-34..-88 dBm`).
  - **Wi-Fi (`wlan0`)**: With CG2900 active and `CLK32KOUT2` preserved,
    `cw1200_wlan_sdio` (`WSM_A30.02.0395_PTA4W`) probed `phy1`/`wlan0` cleanly
    and an active `nl80211` scan discovered **6 live 2.4 GHz Wi-Fi APs** across
    `2412`, `2437`, and `2452 MHz` (`-46.0..-85.0 dBm`) with zero WSM timeouts
    or kernel warnings. For full WPA2 association + DHCP/TCP data path (e.g.
    wireless `gkiw-adbd --tcp 5555`), set `cw1200_power_mode=1`,
    `cw1200_ba_rx_tids=0`, and `cw1200_ba_tx_tids=0` under
    `/sys/module/cw1200_core/parameters/` **before** binding `mmc1:0001:1`
    (do not `unbind` `cw1200_wlan_sdio` after `wlan0` is up — that resets the
    board). Verified with `udhcpc` lease + `0%` ping loss (`4.5–11.7 ms` RTT)
    and live Wi-Fi ADB.

## GNSS / GPS (`CG2900` H:4 channel `0x09` -> `/dev/cg2900_gnss`)

- **Kernel driver (`global/drivers/bluetooth/btcg2900/btcg2900_core.c`)**:
  - Multiplexes CG2900 H:4 packet type `0x09` (`[0x09][opcode][len_le16][payload]`,
    matching `HALGPS9_11HciSendPacket` / `HALGPS9_08HciReadAndProcess` in stock
    `/system/bin/lbsd`) as misc device `/dev/cg2900_gnss` (`read`/`write`/`poll`,
    optional `debug_gnss=1` module parameter for TX/RX hex dumps).
- **Standalone tool (`soc/stericsson/u8500/linux/gps/cg2900-gnss-ctl.c`)**:
  - Sends `ENABLE_REQ` (`fe 01 00 00` -> `fd 02 00 00 00` + `ACK=1` +
    `#STAT 0009 748 &08`), uploads the `ROM 748` (`G6_20_C1`) patch extracted
    from `/system/bin/lbsd` (`155/155` lines ACKed with `status=1`), and decodes
    live GloNav `STE-U` 6-bit frames (`ch - 0x30`, MSB-first, 8-bit additive
    checksum): `{R}` (`DBTT` epoch), `{T}` (trailer + ROM `0x02ec`), `{H}`
    (`RHHC` raw correlator bank, 47 channels), `{M}` (`RMCH`), `{F}` (`SFCH`),
    and `#INFO` telemetry.
  - Supports `{E...}` (`SIND`) PRN enable masks, `{N...}` (`NEXT`) relative
    epoch delta control, and `{A...}`/`{V...}` (`DBAA`/`AASV`) acquisition
    assistance.
  - Clear-sky verification over Wi-Fi ADB (`192.168.1.224:5555`):
    - 120 s unrestricted capture: `120/120` `{R}`/`{T}` epochs, `0` checksum
      errors, `19` live `{H}` correlator peaks across 14 PRNs (`info=5012` /
      `7012` / `8012`).
    - 90 s `{A}/{V}` assisted capture (`28:0:138:1000:100`, `auto_next=1`):
      `90/90` epochs, `0` checksum errors, `1,884` live `{H}` hits (`~21/s`),
      `24` with non-zero `cn0` (`11..14`, earlier peak `16` on PRN 28).
    - **Hex `#COMD` fix & live lock / subframe decode (`SFCH` 1–5)**:
      - Double-checking board-level RF rails confirmed no missing AB8500/DB8500
        GPS LNA rail (`LDO-AUX3` is the unused `V-MMC-SD` rail in stock
        `dmesg.txt`; `ab8500-ext-supply1/2/3`, `V-DISPLAY`, `V-eMMC1`, and
        `LDO-ANA` already match stock).
      - Disassembling `/system/bin/lbsd` (`0x04a6b6..0x04a894`) revealed that
        `COMD 30` and `COMD 41` use `0x04a844` (`0x55f10` = **hex** args), so
        `ext_lna_mode=2` (`19`) is sent as `"13"` (not decimal `"19"`), and
        removing the bogus `{A}/{V}` assist (`dopp=0`) lets CG2900 acquire
        normally.
      - Sending `"COMD 4 0;COMD 5 0;COMD 8 60;COMD 11 0;COMD 30 0 0;COMD 41 1 13;COMD 43 0 0 0"`
        with no dummy `{A}/{V}` (60 s clear-sky capture) produced **`39` live
        `RMCH` tracking measurements** on **PRN 28** (Doppler smoothly
        tracking `179703 -> 174118`, `PRN 1` and `PRN 12` also acquiring) and
        **`5` consecutive valid `SFCH` subframes (SFIDs 3, 4, 5, 1, 2)** with
        preamble `0x8b`, `health=0`, GPS week `2451` (`week10=403`), and exact
        live UTC (`2026-12-28T22:47:18Z`).
      - Note: CG2900 is L1-only (`1575.42 MHz`) supporting GPS C/A and SBAS
        (`120..138`); GLONASS and Galileo E1 are not supported in hardware.
- **Userspace virtual GNSS + PVT daemon (`global/drivers/gnss/ugnss` + `global/tools/gnss/gkiw_gnss_pvt.{c,h}` + `soc/stericsson/u8500/linux/gps/cg2900-gnss.c`)**:
  - `ugnss.ko` (`/dev/ugnss` -> `/dev/gnssN`, `type=NMEA`) exposes a standard
    Linux GNSS device node with non-blocking `UGNSS_EV_OPEN`/`UGNSS_EV_CLOSE`
    power-gating notifications back to userspace.
  - `cg2900-gnss` shares the zero-dependency Gauss-Newton WLS PVT + Doppler
    velocity solver and NMEA-0183 formatter factored out of `mtk-gnss.c`.
  - Per `lbsd` disassembly (`GPS_ME_dec_RMCH_U` `0x480f0`, `RHHC` `0x487da`,
    `NKSVRT_JNR` `0x73442`, `0x4a5f2..0x4b666`), it decodes true `raw[2]=SNR`
    / `raw[3]=JNR`, filters `snr >= 15 && jnr < snr`, verifies `|dopp| <= 6 kHz`
    and `|dt_mod| <= 40 ms` plus `HOW_TOW` continuity, sends `COMD 4 1 4`
    (High Sensitivity, ColdTTFF=4; transitioning to `COMD 4 0 4` at `>= 6` SVs),
    and sends single batched `<= 1024 B` `{N}` + `{A}`/`{V}`/`{Z 'G'}`/`{Z 'S'}`
    Doppler & coarse-position assistance bursts from preloaded RINEX 3.05
    (`BRDC00WRD_S`) or live `SFCH` ephemeris.
  - Live outdoor verification on `BX9030V0CX` (unplugged, `ugnss` -> `/dev/gnss0`):
    - **Cold-start 3D GPS fix in ~85 s** (`5` clean SVs `PRN 3/14/17/19/22`,
      SNR `30..35 dB-Hz`, `0` `hardware error 0x20` resets).
    - Streamed valid 1 Hz NMEA-0183 straight out of `/dev/gnss0`, settling
      rock-steady to `~4 m` horizontal and `37.0..47.0 m` MSL:
      `$GNGGA,220710.000,4845.6724,N,00218.4365,E,1,04,6.49,39.0,M,56.6,M,,*41`
      ..
      `$GNGGA,220714.000,4845.6722,N,00218.4458,E,1,04,6.50,37.0,M,56.6,M,,*4C`.

## FM Radio (V4L2 `/dev/radio0` + raw `/dev/cg2900_fm` + `AB8500 IF1`)

- **Standard V4L2 Radio driver (`global/drivers/bluetooth/btcg2900/btcg2900_radio.c`)**:
  - Built into `btcg2900.ko` when `CONFIG_VIDEO_DEV` is enabled; registers
    `/dev/radio0` (`VFL_TYPE_RADIO`) with `V4L2_CAP_RADIO | V4L2_CAP_TUNER |
    V4L2_CAP_HW_FREQ_SEEK | V4L2_CAP_RDS_CAPTURE | V4L2_CAP_READWRITE`.
  - On first `open("/dev/radio0")`, enables the CG2900 FM IP, uploads the 4 PG2
    Cobra FM firmware/coefficient blobs via `request_firmware()`, powers up RX
    on the wired 3.5 mm headset antenna, and starts the CG2900 PG2
    `FM_RX_1 -> PORT_0_I2S` 48 kHz slave stream over HCI VS (`0xFD64`/`0xFD66`/
    `0xFD68`, toggleable via `fm_i2s_enable=0`); cleanly stops the stream and
    disables the FM IP on last `close()`.
  - Supports `VIDIOC_ENUM_FREQ_BANDS` (EU/US `87.5–108 MHz`, Japan `76–90 MHz`,
    wide `70–108 MHz`), `VIDIOC_G/S_FREQUENCY` (62.5 Hz units, 50 kHz step),
    `VIDIOC_G/S_TUNER` (RSSI + stereo/mono), `VIDIOC_S_HW_FREQ_SEEK`
    (bounded/wrap/programmable limits, threshold via `fm_seek_rssi`), V4L2
    controls (`mute`, `volume`, `de_emphasis`, `rds_reception`), and standard
    `read()`/`poll()` of 3-byte `struct v4l2_rds_data` blocks.
  - Verified live on `BX9030V0CX`: **`v4l2-compliance -d /dev/radio0` passes
    49/49 tests (0 failed, 0 warnings)**; `v4l2-ctl --freq-seek` locks onto
    live stations; `rds-ctl -d /dev/radio0 --set-freq=104.7 --read-rds` decodes
    live RDS (`PI: f213`, `PS: EUROPE 1`, `Area Coverage: National`, `TP/DI`).
- **Raw H:4 channel `0x08` transport (`/dev/cg2900_fm`, `btcg2900_core.c`)**:
  - Kept alongside `/dev/radio0` for raw Cobra FM VLIW / SDR experiments
    (`cg2900-sdr`) and `cg2900-fm-ctl`, with strict open-time mutual exclusion
    (`-EBUSY` in both directions while the other interface is open; optional
    `debug_fm=1`).
- **Hardware I2S audio routing (`0025-asoc-ab8500-codec-add-if1-i2s-fm-radio-support.patch`)**:
  - On Xperia U, CG2900's `PORT_0_I2S` FM audio output is wired directly to
    **`AB8500 IF1`** (`DA_DATA1`, `SLOT24`/`SLOT25`). `ab8500-codec` exposes
    `IF1 Headset Playback Switch` (`DA_IN1`/`DA_IN2`) and
    `IF1 Speaker Playback Switch` (`DA_IN3`/`DA_IN4`), configuring AB8500 `IF1`
    as a 16-bit I2S master (`IF1MASTER=1`, `DIGIFCONF4=0x18`,
    `ENMASTGEN | ENFSBITCLK1`, 32 BCLK/frame = 1.536 MHz @ 48 kHz) on PMU and
    gating `ENFSBITCLK1` off on PMD for zero-CPU hardware FM playback.
- **Standalone tool (`soc/stericsson/u8500/linux/fm/cg2900-fm-ctl.c`)**:
  - Legacy raw `/dev/cg2900_fm` tuner/RDS/AB8500 IF1 helper (still works when
    `/dev/radio0` is closed); verified live on `BX9030V0CX` with 21 live
    stations across `89.90..106.70 MHz`, live RDS (`PI=0xF213`, `PS="EUROPE 1"`),
    and audible 3.5 mm headset playback.

## Cellular Modem (`DB8500` SHRM + Phonet + `pep-gprs` + ISSW TEE)

The integrated ST-Ericsson/Renesas DB8500 cellular modem (loaded by S1Boot from
`mmcblk0p5` into reserved RAM at `0x06000000`) is brought up on mainline Linux
6.18 via three pieces:

- **PRCMU MB0 / Hostaccess fixes (`0013-mfd-db8500-prcmu-fix-mb0-prekernel-ack-and-ac-sleep-wake-req.patch`)**:
  - `db8500_prcmu_probe()` acknowledges any stale pre-kernel MB0 wakeup
    (such as modem `CA_WAKE` posted while sitting in 2ndstage) via
    `ack_dbb_wakeup()` before clearing `PRCM_ARM_IT1_CLR`, and programs wakeup
    masks immediately after `db8500_irq_init()`, preventing PRCMU MB0 stalls.
  - `prcmu_ac_sleep_req()` clears both `PRCM_HOSTACCESS_REQ_HOSTACCESS_REQ`
    and `PRCM_HOSTACCESS_REQ_WAKE_REQ` (bit 16) and reinitializes
    `mb0_transfer.ac_wake_work` so subsequent `prcmu_ac_wake_req()` calls wake
    the modem reliably with zero timeouts.
- **SHRM Modem IPC (`0014-soc-ux500-add-u8500-shrm-driver.patch`, `CONFIG_UX500_SHRM=y`)**:
  - `device/sony/kumquat/linux/board.dts` defines `shrm@b7c00040`
    (`compatible = "stericsson,u8500-shrm"`, GOP regs `0xb7c00040`, 512 KiB SHM
    FIFO window `0x06f80000`, 5 GIC SPIs `83/78/76/79/77`, 3 PRCMU IRQs
    `5/20/10`, `stericsson,prcmu = <&prcmu>`).
  - Completes the `L1_BOOT_INFO_REQ`/`RESP` `IPC_ISA BOOT_DONE` handshake in
    ~1.3 ms at boot, exposes `shrm0` (`ARPHRD_PHONET`, `SIOCPNGAUTOCONF` ->
    `0x00`, including the U8500 `PN_PIPE` `SRC_OBJ_IDX = PIPE_HDL_IDX` rewrite
    for mainline `pep-gprs`), packet-oriented `/dev/rpc`, `/dev/modemaudio`,
    and `/dev/sec` char devices, and `NETLINK_SHRM` (protocol 20).
- **ISSW TrustZone TEE Subsystem, Hardware RNG & OTP-HUK Trusted Keys (`0030`–`0032`)**:
  - `drivers/tee/ux500/` (`CONFIG_UX500_TEE=y`, `TEE_IMPL_ID_UX500=5`, `/dev/tee0`):
    standard Linux TEE subsystem driver bridging userspace `TEE_IOC_*` clients
    and in-kernel `tee_client_*` consumers to the DB8500 Public Boot ROM ISSW
    SMC bridge at `0x90017300`, exposing `BASS_APP` hardware fuse metadata under
    `/sys/class/tee/tee0/{product_id,product_config,avs_fuses}` and loading
    signed TAs from `/lib/firmware/tee/<uuid>.ssw` or `MEMREF_INPUT`.
  - `drivers/char/hw_random/ux500-tee-rng.c` (`CONFIG_HW_RANDOM_UX500_TEE=y`):
    exposes DB8500 TrustZone hardware RNG via `COPS_TA` (`COPS_SERVICE_GET_CHALLENGE`)
    as `/dev/hwrng` (~10.3 KiB/s, verified concurrently with modem boot and
    hardware crypto).
  - `security/keys/trusted-keys/trusted_ux500_tee.c` (`CONFIG_TRUSTED_KEYS_UX500_TEE=y`,
    `CONFIG_ENCRYPTED_KEYS=y`): implements hardware-backed Linux `trusted` keys
    (`"ux500-tee"`, `migratable=0`) deriving per-blob 256-bit KEKs inside
    TrustZone via `COPS_SERVICE_BIND_DATA` (persistent silicon OTP HUK slot 2)
    and wrapping keys with authenticated AES-256-GCM (`"UXT1"` format); verified
    across 32/64/128 B keys, `encrypted` key chaining, tamper rejection, and
    cross-reboot persistence.
- **Open-Source Modem Daemons & Firmware Manifest**:
  - `device/sony/kumquat/modem_daemons/` provides clean-room open-source
    replacements for `tad`/`msa`/`copsdaemon` (`u8500-msa`, `u8500-copsd`,
    `u8500-modem-boot`) bundled into the initramfs by `build-linux.sh`.
  - `device/sony/kumquat/firmware.yaml` lists all 36 SHA-256 verified firmware
    and TA blobs extractable directly from stock `/system` and `/modemfs` via
    `gkiw-install`.
- **Live mobile data verification (`device/sony/kumquat/evidence/linux-6.18-modem.txt`)**:
  authenticating over `/dev/sec` + `/dev/tee0` with RAM-copied `/modemfs` and
  read-only Trim Area (zero eMMC writes), the modem reported baseband
  `MB10A_12w22_2_240812_2 (ste8500)`, powered RF on, registered on 3G/HSPA
  (`PLMN 208-01`, `NET_REG_STATUS_HOME`), activated a live IPv4 PDP context
  over `PN_GPDS` (`0x31`) + `AF_PHONET` `PN_PROTO_PIPE` / mainline `pep-gprs`
  (`gprs0`), and passed end-to-end live cellular internet tests:
  - **ICMP**: `ping -c 4 -I gprs0 1.1.1.1` -> 4/4 received, **0% loss** (`289.9..771.7 ms`).
  - **DNS**: `nslookup connectivitycheck.gstatic.com 212.27.40.190` -> live `A`/`AAAA` resolution.
  - **TCP/HTTP**: `GET /generate_204 HTTP/1.1` -> **`HTTP/1.1 204 No Content`** (`gprs0`: 15 RX / 16 TX packets, 0 errors/drops), followed by clean PDP deactivation and return to 2ndstage fastboot.
- **Built-in Userspace Helpers** (compiled into the initramfs by `build-linux.sh`):
  - `soc/stericsson/u8500/linux/modem/u8500-modem-data.c` (`/bin/u8500-modem-data`):
    `AF_PHONET` ISI + `PN_GPDS` + `PN_PROTO_PIPE` (`pep-gprs`) bringup helper
    (baseband query, RF power-on, registration + automatic PLMN re-selection,
    `gprs0` attach/enable, IPv4/IPv6 + DNS extraction, and clean PDP teardown).
  - `device/sony/kumquat/linux/initramfs/bin/modem-up` (`/bin/modem-up`):
    one-command bringup script that starts the open-source `u8500-msa` +
    `u8500-copsd` daemons (zero proprietary Android binaries, zero eMMC writes)
    and configures `gprs0` + `/etc/resolv.conf`:
    ```sh
    modem-up <apn> [user] [pass]   # e.g. modem-up free
    modem-up --down                # deactivate PDP context and stop daemons
    ```

## Input (Touchscreen, Hardware Keypad & Power Key)

- **Cypress TrueTouch Gen3 Touchscreen (`cyttsp-spi` on `SPI3` / `spi@80129000`)**:
  - `UART2` (`serial@80007000`) is moved to Xperia U's actual pinmux
    `u2rxtx_b_1` (`GPIO18_AC2`/`GPIO19_AC1`), freeing `GPIO29..32` for `SPI3`.
  - `soc/stericsson/u8500/linux/patches/0008-pinctrl-nomadik-db8500-add-spi3_b_2-3-pin-group.patch`
    adds the 3-pin `spi3_b_2` pinctrl group (CLK/RXD/TXD without hardware
    FRM, matching `spi2_oc1_2`) so `GPIO31_V3` acts as a software GPIO CS
    for multi-byte Cypress TTSP SPI frames.
  - `touchscreen@0` (`cypress,cy8ctma340`, 1 MHz SPI, `GPIO88_C4` edge-falling
    IRQ, `GPIO94_D7` active-low reset, `vcpin` = `ab8500_ldo_aux1_reg` 2.8 V,
    `vdd` = `db8500_vsmps2_reg` 1.8 V, 480x854, `touchscreen-inverted-y`,
    `linux,keycodes = <KEY_BACK KEY_MENU KEY_HOME>` mapped to `xy_data`
    register `0x1B` bits `0..2` via patch `0029`)
    exits bootloader mode cleanly over SPI, registers `/dev/input/event1`
    (`Cypress TTSP TouchScreen`), and fires `cyttsp` IRQs on probe and open.
- **Hardware Keypad (`gpio-matrix-keypad`, `CONFIG_KEYBOARD_MATRIX=y`)**:
  All 4 side keys (`KEY_VOLUMEDOWN`, `KEY_VOLUMEUP`, `KEY_CAMERA`,
  `KEY_CAMERA_FOCUS`) share SKE column 6 (`GPIO158_C18`) with rows
  `GPIO163_C20`, `GPIO162_D20`, `GPIO155_C19`, `GPIO154_C16`, registering
  `/dev/input/event0` (`matrix-keypad`) with 4 edge IRQs.
- **Power Key (`ab8500-ponkey`)**: registers `/dev/input/event2`
  (`AB8500 POn(PowerOn) Key`, `KEY_POWER`).
- Verified live in `device/sony/kumquat/evidence/linux-6.18-input.txt`.

## Audio & Vibrator (`MSP1`/`MSP3` + `ab8500-codec` via `audio-graph-card2`)

- `device/sony/kumquat/linux/board.dts` enables `msp1` (`80124000.msp`,
  `msp1txrx_a_1_default` on `GPIO33..36`, playback over DMA40) and `msp3`
  (`80125000.msp`, capture over DMA40), connects both via `audio-graph-card2`
  (`CONFIG_SND_AUDIO_GRAPH_CARD2=y`) to `ab8500-codec` (`audioclk` parented to
  `AB8500_SYSCLK_ULP` 38.4 MHz), and routes all codec outputs/inputs including
  `Headset`, `Earpiece Speaker`, `Loudspeaker`, `Mic 1`/`Mic 2`, `DMic 1..6`,
  and Xperia U's AB8500-driven `Vibra 1 Motor` / `Vibra 2 Motor`.
- Verified live in `device/sony/kumquat/evidence/linux-6.18-audio.txt`: ALSA
  card `#0: XperiaU` registers `/dev/snd/controlC0`, `/dev/snd/pcmC0D0p`
  (MSP1 playback), `/dev/snd/pcmC0D1c` (MSP3 capture), and `/dev/snd/timer`
  with all `ab8500-codec.0` DAPM widgets and clocks cleanly wired and zero
  errors.
- **Vibrator (`EV_FF` / `FF_RUMBLE` + ALSA PWM, `0010` + `0035`)**:
  - `0010-asoc-ab8500-codec-wire-pwm-vibra-supply.patch` powers `Main Supply`
    and `AB8500_PWMGENCONF1` `PWMxCTRL/N/P` on `PWMGEN1`/`PWMGEN2` DAPM PMU
    (closed-loop accelerometer verification in
    `device/sony/kumquat/evidence/linux-6.18-vibra.txt`: `0.068 m/s^2` baseline
    -> `4.074 m/s^2` on `Vibra 1`, **60x** baseline).
  - `0035-asoc-ab8500-codec-add-input-ff-vibrator-support.patch` +
    `stericsson,vibra-ff-channel = <1>` in `board.dts` exposes `Vibra 1` as a
    standard Linux force-feedback input device (`"ab8500-vibra"`, `EV_FF` /
    `FF_RUMBLE` via `input_ff_create_memless()`), reference-counting
    `Main Supply` through a dedicated DAPM `"Vibra FF Supply"` node so haptics
    coexist cleanly with concurrent audio playback and power down when idle.
- **ALSA UCM2 Profile (`device/sony/kumquat/linux/initramfs/usr/share/alsa/ucm2/XperiaU/`)**:
  - Provides standard UCM2 (`Syntax 4`) routing for card `XperiaU` with
    `HiFi.conf` (`Speaker`, `Earpiece`, `Headphones`, `Mic`, `Headset` mic,
    wired to `Headset Jack`) and `FM.conf` (zero-CPU AB8500 `IF1` `SLOT24`/
    `SLOT25` FM routing to `Headphones` or `Speaker`).
- **Microphone capture verification** (`device/sony/kumquat/evidence/linux-6.18-mic.txt`):
  captured live `48 kHz` `S16_LE` mono PCM over `MSP3` (`/dev/snd/pcmC0D1c`)
  with `Mic 1a or 1b Select = Mic 1b`, `AD3 Source Select = Mic 1`,
  `Digital Interface AD To Slot 0 Map = AD_OUT3`, `Mic 1 = 28` (+28 dB),
  `Mic Master Volume = 48` (+16 dB), `Mic High Pass Switch = 1`. A 5-second
  recording (`240000` frames, `rms = 146.8` / `-47.0 dBFS`, `peak = 3009`)
  cleanly captured ambient room audio (steady broadband AC noise, 1 Hz clock
  ticks, and a transient tap at `1.08 s`).
- **3.5 mm headset playback, microphone & jack/button detection**
  (`0024-asoc-ab8500-codec-add-headset-jack-and-button-detection.patch`):
  - `board.dts` sets `stericsson,amic1a-bias-vamic2` on `&codec` (routing the
    3.5 mm headset mic on `Mic 1a` to `V-AMIC2` `2.05 V`, while `Mic 1b` keeps
    `V-AMIC1` for the built-in handset mic), wires `GPIO95_E8` (`plug-enable`)
    + `GPIO96_D8` (`plug`, active-low), `io-channels = <&gpadc 0x05>`
    (`acc_det2`), and AB8500's dual `ACC_DETECT_2` comparators
    (`ACC_DETECT_21` @ `1700 mV` on IRQs `37`/`38` for plug/unplug and
    `ACC_DETECT_22` @ `900 mV` on IRQs `35`/`36` for inline remote buttons),
    exposing `/dev/input/event3` (`XperiaU Headset`: `SW_HEADPHONE_INSERT`,
    `SW_MICROPHONE_INSERT`, `KEY_MEDIA`, `KEY_VOLUMEUP`, `KEY_VOLUMEDOWN`,
    `KEY_VOICECOMMAND`) and ALSA `Headset Jack` kcontrol.
  - Verified live with a 4-pole headset with mic:
    - Stereo playback (`440 Hz` L / `660 Hz` R via `DA1/DA2` on `SLOT9`/`SLOT11`,
      `Headset Source = Audio Path`) heard cleanly in both ears.
    - Headset mic (`Mic 1a`, `V-AMIC2`, `ACC_DET_2 = 1398 mV`): `rms = 736.3`
      (`-33.0 dBFS`, `peak = 6402`).
    - Live unplug (`ACC_DET_2 = 1953 mV` -> `SW_HEADPHONE_INSERT=0`,
      `SW_MICROPHONE_INSERT=0`), replug (`ACC_DET_2 = 1257 mV` ->
      `SW_HEADPHONE_INSERT=1`, `SW_MICROPHONE_INSERT=1`), inline button press
      (`ACC_DET_2 = 0 mV` -> `KEY_MEDIA` down) & release (`1281 mV` ->
      `KEY_MEDIA` up), and clean 5 s `ApDeepSleep` (`status=0xf6`) with zero
      spurious jack/button wakeups.

## LEDs (AS3676 12-Channel RGB Illumination Bar + TI LM3561 Flash/Torch)

All 13 discrete LED channels on Sony Xperia U are exposed under `/sys/class/leds`:

- **ams AS3676 12-Channel RGB LEDs (`2-0040`, `0002-backlight-as3676-lcd-backlight.patch`)**:
  - Top notification RGB LED: `pwr:red` (`CURR1`, `2.0 mA`), `pwr:green`
    (`CURR2`, `2.0 mA`), `pwr:blue` (`CURR33`, `1.0 mA`, extended mode + charge pump).
  - Transparent 3-zone illumination bar (all 9 channels on auto charge pump,
    `cp_sw=0x7f/0x1c`, `CP_control=0x40`):
    - Left zone: `l-key:red` (`RGB1`, `6.41 mA`), `l-key:green` (`RGB2`,
      `12.0 mA`), `l-key:blue` (`RGB3`, `7.66 mA`).
    - Middle zone: `m-key:red` (`CURR41`, `6.41 mA`), `m-key:green` (`CURR42`,
      `12.0 mA`), `m-key:blue` (`CURR43`, `7.66 mA`).
    - Right zone: `r-key:red` (`CURR30`, `6.41 mA`), `r-key:green` (`CURR31`,
      `12.0 mA`), `r-key:blue` (`CURR32`, `7.66 mA`), using AS3676 extended
      mode (`0x3` in `CURR3_CTRL` with pattern bit cleared).
  - Supports kernel LED triggers (`heartbeat`, `timer`, `default-on`,
    `ab8500_fg-*`, `mmc0`/`mmc1`).
- **TI/National LM3561 Camera Flash/Torch (`2-0053`, `0004-leds-add-ti-lm3561-flash-torch.patch`)**:
  - Enabled via active-high `GPIO6_AF6`, `1000 mA` current limit, registering
    `/sys/class/leds/lm3561:white:flash` via `LEDS_CLASS_FLASH`.
  - Exposes 8 torch steps (`brightness=1..8`, `18.0..149.6 mA`) plus
    hardware-timed flash strobe (`flash_brightness` `36..600 mA`,
    `flash_timeout` `32..1024 ms`, `flash_strobe`, `flash_fault`).
- Verified live in `device/sony/kumquat/evidence/linux-6.18-leds.txt`:
  all 13 LEDs register cleanly (`ID1=0xae ID2=0x52`, `cp_sw=0x7f/0x1c`,
  `lm3561 flags=0x00`), RGB sweeps across `pwr:*` and all 3 illumination bar
  zones, `heartbeat` and `timer` triggers, LM3561 torch (`18 mA` / `56 mA`,
  zero faults) and 64 ms flash strobe (`73.6 mA`, hardware auto-terminated
  with `strobe=0`), followed by clean return to 2ndstage fastboot.

## Front Camera (`Aptina MT9V115` VGA YUV422 MIPI CSI-2)

- **Sensor (`5-003d`, `0005-media-i2c-add-aptina-mt9v115-sensor.patch`)**:
  - `device/sony/kumquat/linux/board.dts` exposes the dedicated camera I2C bus
    on `GPIO8_AD5` (SDA) / `GPIO9_AE4` (SCL) via `i2c-gpio` (`i2c-5`, keeping
    Nomadik `I2C2` on `GPIO10/11` uninterrupted), wires `PRCMU CLKOUT2`
    (`ab8500_sysclk / 2 = 19.2 MHz`) on `GPIO228_AJ6` (`clkout2_a_1`),
    `vddcsi-supply = <&ab8500_ldo_ana_reg>`, the 4 active-high camera LDO
    enable GPIOs (`GPIO64`, `GPIO67`, `GPIO65`, `GPIO5`), and standby GPIO
    `GPIO142_C11`.
  - `drivers/media/i2c/mt9v115.c` implements a mainline V4L2 subdev for the
    Aptina MT9V115 (`VGA 640x480`, `QVGA 320x240`, `QCIF 176x144`,
    `MEDIA_BUS_FMT_UYVY8_2X8`, `MEDIA_BUS_FMT_SGRBG10_1X10`,
    `MEDIA_BUS_FMT_SGRBG8_1X8`, 1-lane 178 Mbps MIPI CSI-2) with runtime PM
    power sequencing and a standalone `stream` sysfs test attribute.
    - `UYVY8_2X8`: normal IFP YUV422 (`0x332e=0x0000`, `0x3330=0x0000`, CSI-2 `DT=0x1e`).
    - `SGRBG10_1X10`: unprocessed 10-bit sensor-core raw Bayer bypass
      (`0x332e=0x0000`, `0x3330=0x0200`, 640×480, Aptina 8+2 `[D9..D2, D1..D0]`
      over CSI-2 `DT=0x1e`; `u8500-sia-csi2` unpacks in-place in a `work_struct`
      to standard little-endian 16-bit `V4L2_PIX_FMT_SGRBG10` / `BA10`, `0..1023`).
    - `SGRBG8_1X8`: 8-bit Bayer (`0x332e=0x0040`, `0x3330=0x0000` before
      `0x8400=0x02`; MT9V115 MCU automatically configures `0x3c40=0xa834`
      `DT=0x2a` and `0x3c46=width`).
- **Live verification (`device/sony/kumquat/evidence/linux-6.18-camera-front.txt`)**:
  probed `mt9v115 5-003d: detected Aptina MT9V115 (id=0x2284, module=SEMCO,
  xclk=19200000 Hz)` concurrently with all 5 `I2C2` devices, locked the
  `19.2 MHz -> 178 Mbps` PLL, exited standby, configured `640x480` YUV422,
  started and stopped MIPI CSI-2 streaming via the sensor MCU (`0x8400 =
  0x02/0x01 -> 0x00`), and powered down cleanly via runtime PM.
- **NMF SIA capture bringup (`soc/stericsson/u8500/linux/nmf-cm`, `camera/sia-grab.c`)**:
  - Ported ST-Ericsson's NMF Component Manager (`u8500_cm.ko`, DT node
    `stericsson,db8500-cm`) to Linux 6.18 with direct `ioremap_wc()` carveouts
    from the reserved `hwmem` region (`0x0a100000`), `PRCMU_BMLCLK` +
    `PRCMU_IPI2CCLK`, `SIA_TIMER_ITC` (`0xa025bc00`) init on SIA pipe enable,
    and minor-dispatched `cmld_fops` for clean unload (`rmmod u8500_cm`).
  - Added static `/bin/sia-grab` tool that loads read-only stock NMF firmware
    (`hybrid_hsem`, `ext_ispctl`, `ext_grab`) from `/dev/mmcblk0p10`,
    configures `CSI1` (`Secondary_Interface_Configuration`, 1 lane, 178 Mbps,
    DT `0x1e` YUV422) while MT9V115 holds LP-11, arms `ext_grab.execute(pipe=4)`,
    and triggers MT9V115 HS streaming to capture a verified 640x480 UYVY VGA
    frame (`614400` bytes) with zero kernel warnings.
- **Blobless mainline V4L2 SIA CSI-2 capture (`0018-media-platform-add-u8500-sia-csi2-capture-driver.patch`, `camera/v4l2-grab.c`)**:
  - `drivers/media/platform/st/u8500-sia/u8500-sia-csi2.c` (`stericsson,db8500-sia-csi2`,
    `camera-rx@a0254000`, 16 MiB `shared-dma-pool` at `0x0b000000`) binds
    `mt9v115 5-003d` via `v4l2-async` + OF graph endpoints, registers
    `/dev/video0` and `/dev/media0`, and drives the DB8500 SIA peripheral
    registers directly from ARM MMIO — **zero MMDSP firmware, zero `u8500_cm`**.
  - Sequence: enables `db8500-sia-mmdsp` + `db8500-sia-pipe` EPODs, `bmlclk` +
    `ipi2cclk`, clears `SIA_TIMER_ITC` (`0xa025bc00`), un-gates SIA internal
    peripheral clocks (`0xA008` / ARM `0xa0254010 = 0xFFFF`), soft-inits SIA
    top (`0xA000 = 2`), programs STBus plug clients (`0xA32B..0xA35C`), runs
    D-PHY compensation (`0xA404/0xA405`) while MT9V115 holds LP-11 via
    `s_power(1)`, configures 1-lane `CSI1` (`UI_X4 = 22`, D-PHY v0.81b,
    `DT0`/`PIXW`), arms `DMA_OUT` ch 11 (`0x0800`) + IPP Sensor Direct
    (`0xA469 = 1`), and streams frames to `vb2-dma-contig` buffers.
  - Verified live with `/bin/v4l2-grab` capturing clean 640×480 `RAW10`
    (`V4L2_PIX_FMT_SGRBG10` `BA10`, `614400` B, 15 frames, true `0..1023`
    linear `GRBG` Bayer bypassing IFP LSC/AWB/DPC), 640×480 `RAW8`
    (`V4L2_PIX_FMT_SGRBG8` `GRBG`, `DT=0x2a`, `307200` B, 15 frames),
    640×480 `UYVY` (`614400` B, 15 frames, AE converged), and 320×240 QVGA
    `UYVY` (`153600` B, 8 frames) back-to-back with zero kernel warnings.
    A scratch VBLANK drop buffer (`drop_paddr`) keeps IPP SD frame-locked on
    userspace buffer underruns so slow consumers never stall.

## Rear Camera (`Sony IMX072` 5MP + `DW9714` VCM Autofocus)

- **Sensor (`5-0010`, `0006-media-i2c-ccs-add-sony-imx072-smia-support.patch`)**:
  mainline `ccs` SMIA/CCS driver extended for Sony IMX072 on `u8500-sia` `CSI0`
  (2 data lanes, `312 Mbps`, `dt=0x2b`, `10 bpp`, `CLKOUT1` MCLK, `GPIO141_C12`
  active-low reset), exposing `/dev/video1` (`u8500-sia-csi0`) plus
  `imx072 pixel_array 5-0010` and `imx072 binner 5-0010` subdevs.
- **VCM Autofocus (`5-000c`, `CONFIG_VIDEO_DW9714=y`)**:
  mainline `dongwoon,dw9714` actuator linked via `lens-focus = <&imx072_vcm>`,
  exposing `/dev/v4l-subdev2` (`Focus, Absolute`, `0..1023`).
- Verified live in `device/sony/kumquat/evidence/linux-6.18-camera-rear.txt`:
  captured 3 consecutive full-resolution `2608x1960` `BG10` frames
  (`10,223,360` B each, `mean=30.5..32.5`) and verified DW9714
  `V4L2_CID_FOCUS_ABSOLUTE` set/readback across `0 -> 256 -> 512 -> 0`.
  Using the shared 96 MiB reusable default CMA pool (`CONFIG_DMA_CMA=y`,
  `linux,cma-default`) and `cap->bus_info` aligned with `media_device`,
  **`v4l2-compliance` passes 50/50 (0 fail, 0 warn) on both CSI0 and CSI1**.

## B2R2 2D Blitter / CSC (`u8500-b2r2` V4L2 M2M)

- **Driver (`80130000.b2r2`, `global/drivers/media/platform/u8500-b2r2/u8500-b2r2.c`)**:
  out-of-tree V4L2 memory-to-memory driver (`stericsson,db8500-b2r2`, IRQ 82 /
  `GIC_SPI 56`, `db8500_b2r2_mcde_reg` supply, `PRCMU_B2R2CLK` runtime PM)
  registered as `/dev/video0`. Passes **`v4l2-compliance` 49/49 (0 fail, 0 warn)**.
- **Supported formats**:
  - Output (src): `ST12` (`YUV420MB`), `NV12`, `NV21`, `UYVY`, `VYUY`, `RGBP`,
    `BX24`, `BA24`, `XR24`, `AR24`, `BGR3`
  - Capture (dst): `UYVY`, `VYUY`, `RGBP`, `BX24`, `BA24`, `XR24`, `AR24`, `BGR3`
- **Silicon format fixes verified on DB8500**:
  - `B2R2_NATIVE_YCBCR42X_R2B` reads `[Cr, Cb]` (`V, U`) natively (while
    `ST12` reads `[Cb, Cr]` natively), so `NV12` sets `.is_vuy = true` and
    `NV21` sets `.is_vuy = false`.
  - `B2R2_NATIVE_YCBCR422R | B2R2_TY_BIG_ENDIAN` is `VYUY` (32-bit byte swap),
    not `YUYV`.
  - `B2R2_NATIVE_RGB888` is `BGR24` in little-endian memory, not `RGB24`.
- Verified live in `device/sony/kumquat/evidence/linux-6.18-b2r2.txt`:
  **16/16 pass** (direct copy, RGB565/XBGR32/BGR24/UYVY/VYUY/NV12/NV21/ST12
  conversions, 2x up/down scaling, and `NV12 -> RGB565` scaled conversion)
  with 16/16 IRQ 82 completions and zero timeouts/warnings.

## H.264 High Profile Hardware Video Decode (SVA MMDSP + B2R2 + KMS)

- **Standalone demo (`soc/stericsson/u8500/linux/video/h264dec-demo.c`)**:
  drives the DB8500 SVA MMDSP H.264 hardware decoder directly through
  `u8500_cm.ko` (`/dev/cm_control`, `/dev/cm_channel`) and the stock SVA NMF
  components (`/system/usr/share/nmf/repository/mmdsp_8500_v2/h264dec/mpc/`),
  with zero Android/OMX/libste_dec_h264/hwmem userspace dependencies. Supports
  `--no-kms` and `--dump <out.yuv>` (cropped untiled YUV420P in display order)
  alongside live B2R2 `ST12 -> XRGB32` + MCDE KMS display output.
- **Full H.264 High Profile (Level 4.0, up to 1080p) feature set**:
  - Multi-SPS (`[32]`) and multi-PPS (`[256]`) parsing with High Profile
    extensions (`transform_8x8_mode`, `second_chroma_qp_index_offset`, frame
    cropping, POC types 0/1/2).
  - Custom 4×4 and 8×8 scaling matrices un-zigzagged into raster order
    (matching SVA `ScalingList()`).
  - Both CABAC (via DB8500 HED hardware block `h264dec.mpc.cabac`) and CAVLC,
    `pred_weight_table` (L0/L1 explicit/implicit weighted prediction),
    deblocking filter parameters (`disable_deblocking_filter_idc`, `alpha`/`beta`),
    and linked-list multi-slice access units (`sl16[0x06/2] = slice_num`,
    `sl16[0x00/2] = 0` valid / nonzero conceal).
  - Full 17-slot H.264 DPB with 32-bit signed POC, Clause 8.2.4 `RefPicList0` /
    `RefPicList1` ordering, `ref_pic_list_modification`, sliding-window and
    MMCO (ops 1..6) reference marking, B-pyramid (reference B-frames), and
    POC display reordering.
  - Dynamically sized SVA buffers matching `AllocateESRAM` / `AllocCupContextArray`:
    `mb_w * 1920` B ESRAM line buffer (`CM_MM_MPC_ESRAM16`), zeroed
    `mb_w * mb_h * 2` B `MbSliceMap` (`CM_MM_MPC_SDRAM16`), and
    `mb_w * mb_h * 192` B per-slot CupContext MV buffers packed inside the
    40 MiB reserved DMA window (`0x0c000000..0x0e800000`, up to 17 slots at
    ≤576p, 15 slots at 720p, 7 slots at 1080p).
- **Verified live against `ffmpeg` software reference on `kumquat` (`BX9030V0CX`)**:
  - `320×240` High Profile L3.1 (CABAC, 8×8dct, custom JVT scaling lists,
    `weightp=2`, `weightb=1`, `ref=4`, `b-pyramid=normal`, `deblock=-1,-1`):
    **30/30 bit-exact** (`min_psnr=inf`, 0/3,456,000 byte diffs), **500.0 fps** raw HW decode.
  - `480×270` cropped (from `480×272`) High Profile L3.1 (CAVLC, 8×8dct, JVT
    scaling lists, `weightp=2`, `b-pyramid=normal`), both 1-slice and 4-slice:
    **15/15 bit-exact** each (`min_psnr=inf`, 0/2,916,000 byte diffs), **363.6 fps** raw HW decode.
  - `1280×720` High Profile L3.1 (CABAC, 8×8dct, `weightp=2`, `ref=4`,
    `b-pyramid=normal`): **24/24 bit-exact** (`min_psnr=inf`, 0/33,177,600 byte diffs),
    **76.0 fps** raw HW decode.
  - `1920×1080` cropped (from `1920×1088`) High Profile L4.0 (CABAC, 8×8dct,
    `weightp=2`, `ref=4`, `b-pyramid=normal`): **18/18 bit-exact**
    (`min_psnr=inf`, 0/55,987,200 byte diffs), **37.4 fps** raw HW decode.
  - *DB8500 HED multi-slice CABAC silicon note*: when an intermediate (non-final)
    CABAC slice ends with an odd last byte (`rbsp_stop_one_bit` at bit 0, zero
    trailing alignment bits before the next start code), the DB8500 HED hardware
    can error-conceal the final macroblock of that slice (`first_mb(next) - 1`);
    multi-slice CAVLC and all single-slice CABAC streams are unaffected.
- **Mainline Stateful V4L2 M2M Driver (`u8500-vdec.ko`, `global/drivers/media/platform/u8500-vdec/`)**:
  - Wraps the SVA MMDSP H.264 High Profile L4.0 decoder into a standard
    `/dev/video*` V4L2 stateful memory-to-memory decoder (`compatible =
    "stericsson,db8500-vdec"`, backed by the shared 96 MiB reusable default CMA
    pool, `request_firmware()` under `u8500-sva/`), driven
    in-kernel via new `EXPORT_SYMBOL_GPL` NMF Component Manager helpers in
    `u8500_cm.ko` (`soc/stericsson/u8500/linux/nmf-cm/{u8500_cm_kapi.h,cm_kapi.c}`).
  - Exposes `V4L2_PIX_FMT_H264` OUTPUT -> `V4L2_PIX_FMT_YUV420MB` (`'S','T','1','2'`)
    CAPTURE with `vb2-dma-contig`, `VIDIOC_EXPBUF` DMABUF export,
    `V4L2_EVENT_SOURCE_CHANGE`, `V4L2_EVENT_EOS`, `VIDIOC_G_SELECTION`
    (exact H.264 crop), volatile `V4L2_CID_MIN_BUFFERS_FOR_CAPTURE`, and
    `VIDIOC_DECODER_CMD` (`STOP`/`START` + `V4L2_BUF_FLAG_LAST`). Decodes
    directly into CAPTURE `vb2_dma_contig` buffers (zero-copy DPB).
  - Pure standard V4L2 test client (`soc/stericsson/u8500/linux/video/v4l2-h264-test.c`,
    zero `cmioctl.h`, zero `/dev/mem`) verified live on `BX9030V0CX`:
    - **4/4 bit-exact SHA-256 vs `ffmpeg`**: `hp_320x240` (30/30),
      `cavlc4_480x270` (15/15, 4-slice CAVLC, `crop=480x270`), `hp_720p`
      (24/24), and `hp_1080p` (18/18, `crop=1920x1080`).
    - **Raw V4L2 M2M throughput**: **458.7 fps** (320×240), **61.2 fps** (720p),
      and **30.3 fps** (1080p High Profile L4.0).
    - **3-hop zero-copy DMABUF pipeline (`u8500-vdec` `EXPBUF` -> `u8500-b2r2`
      `DMABUF` -> `mcde` PRIME `DMABUF` page-flip)**: **49.6 fps** at 720p
      (120/120 blits & flips) and **27.9 fps** at 1080p (54/54 blits & flips)
      with zero CPU pixel copies.
    - **Dynamic OPP & lifecycle**: boosts `sva=100` (`APE_100` / `DDR_100`)
      during decode, releases cleanly on `close()` (`APE_50` / `DDR_25..50`),
      and passes `rmmod u8500-vdec && insmod u8500-vdec.ko` with re-decode and
      zero kernel warnings.

## Hardware-Specific Fixes (`soc/stericsson/u8500/linux/patches/`)

1. **`0001-musb-gadget-deliver-pending-rx-packet-on-ep-restart.patch`**:
   Calls `rxstate(musb, req)` directly in `musb_ep_restart()` instead of
   flushing the RX FIFO (`MUSB_RXCSR_FLUSHFIFO`), preventing both dropped
   initial `CNXN` handshakes and dropped in-flight bulk-OUT ADB payloads /
   interactive keystrokes on FunctionFS `adbd`.
2. **`0002-usb-phy-ab8500-do-not-pulse-host-en-on-probe.patch`**:
   Removes the 100 us `AB8500_BIT_PHY_CTRL_HOST_EN` pulse from
   `ab8500_usb_restart_phy()` (which back-drives VBUS and trips USB-C PD host
   overcurrent latches), blocks `HOST_EN` in gadget-only builds, and enables
   the peripheral PHY directly when `AB8500_IT_SOURCE2_REG` reports `VBUSDET`
   at boot.
3. **`0003-arm-hw-breakpoint-mask-rt-in-debug-oslsr-hook.patch`**:
   Masks the `Rt` register field (`0xffff0fff` / `0xee110e91`) in
   `CONFIG_ARM_ERRATA_764319`'s `debug_oslsr_hook` so GCC 13's `r7` register
   allocation (`0xee117e91`) is caught cleanly on fused Cortex-A9 r2p1
   (`DBGSWENABLE=0`).
4. **`0004-mfd-db8500-prcmu-handle-sysclk-already-enabled.patch`**:
   Returns immediately from `request_sysclk(true)` when the 2ndstage already
   left `PRCM_REQ_MB3_SYSCLK_MGT == ON`, avoiding a 20 s timeout waiting for a
   redundant `WAKEUP_BIT_SYSCLK_OK` interrupt on PRCMU firmware 3.63.5.
5. **`0005-power-supply-ab8500-charger-defer-probe-for-usb-phy-and-components.patch`**:
   Defers `ab8500_charger_probe()` with `-EPROBE_DEFER` when `usb_get_phy()`
   has not registered yet (upstream returns fatal `-EINVAL`) or when any BM
   subdriver (`ab8500-fg`, `ab8500-btemp`, `ab8500-chargalg`) has not bound yet.
6. **`0006-power-supply-ab8500-charger-cap-unrecognised-usb-to-500ma.patch`**:
   Caps `USB_STAT_NOT_CONFIGURED` VBUS input current to 500 mA
   (`USB_CH_IP_CUR_LVL_0P5`) instead of 1.5 A so warm-booted host PC USB links
   (where BC1.1 charger detection does not re-run) are not overloaded; true
   BC1.1 DCPs (`USB_STAT_DEDICATED_CHG`) keep 1.5 A.
7. **`0007-wifi-cw1200-sdio-add-of-support-and-request-fw-before-reset.patch`**:
   Adds Device Tree support (`st,ref-clk`, `st,sdd-file`, `st,have-5ghz`,
   `st,no-nptb`, out-of-band rising-edge GPIO IRQ), `CONFIG_VMAP_STACK` bounce
   buffering, U8500 32-byte `align_size` rounding, 4-byte direct-mode APB
   firmware upload chunks, and pre-reset `request_firmware()` to `cw1200`.
8. **`0008-pinctrl-nomadik-db8500-add-spi3_b_2-3-pin-group.patch`**:
   Adds the 3-pin `spi3_b_2` pinctrl group (`GPIO29_W2`, `GPIO30_W3`,
   `GPIO32_V2`, omitting `GPIO31_V3` FRM, mirroring `spi2_oc1_2`) so `SPI3`
   can use `GPIO31_V3` as a software GPIO chip-select for `cyttsp-spi`.
9. **`0009-usb-musb-ux500-forbid-runtime-autosuspend.patch`**:
   Calls `pm_runtime_forbid(&musb->dev)` in `ux500_probe()` so `musb-hdrc`
   does not runtime-autosuspend 500 ms after every packet and run
   `musb_restore_context()` across active FunctionFS ADB sessions.
10. **`0010-asoc-ab8500-codec-wire-pwm-vibra-supply.patch`**:
    Adds `PWMGEN1 Enable`/`PWMGEN2 Enable` DAPM widgets routed to `Main Supply`
    that enable `AB8500_PWMGENCONF1` `PWMxCTRL`/`PWMxNCTRL`/`PWMxPCTRL` on PMU,
    making mainline `ab8500-codec`'s PWM vibrator mixer controls drive the
    motor cleanly.
11. **`0011-bluetooth-add-stericsson-cg2900-serdev-driver.patch`**:
    Adds a mainline `serdev` Bluetooth HCI H:4 driver (`drivers/bluetooth/btcg2900.c`)
    for ST-Ericsson CG2900/CG2905/CG2910 controllers over `UART0` with
    power-on reset sequencing, firmware patch/settings upload, BD_ADDR store,
    system reset, and selftest verification.
12. **`0012-asoc-ab8500-codec-keep-clk32kout2-enabled.patch`**:
    Preserves `AB8500_STW4500CTRL3_CLK32KOUT2DIS = 0` during
    `ab8500_audio_init_audioblock()` so AB8500 does not gate off the 32.768 kHz
    `CLK32KOUT2` clock feeding the CG2900/CW1200 connectivity combo.
13. **`0013-mfd-db8500-prcmu-fix-mb0-prekernel-ack-and-ac-sleep-wake-req.patch`**:
    Acknowledges any latched pre-kernel PRCMU MB0 wakeup in
    `db8500_prcmu_probe()` (preventing stalled MB0 delivery after 2ndstage),
    programs wakeup masks after `db8500_irq_init()`, and clears both
    `PRCM_HOSTACCESS_REQ_HOSTACCESS_REQ` and `PRCM_HOSTACCESS_REQ_WAKE_REQ`
    (with `reinit_completion()`) in `prcmu_ac_sleep_req()`/`prcmu_ac_wake_req()`.
14. **`0014-soc-ux500-add-u8500-shrm-driver.patch`**:
    Adds mainline `u8500_shrm.c` (`stericsson,u8500-shrm`: `shrm0` Phonet
    netdev with `PN_PIPE` `SRC_OBJ` rewrite, `/dev/rpc`, `/dev/modemaudio`,
    `/dev/sec`, `NETLINK_SHRM`).
15. **`0015-power-supply-ab8500-chargalg-add-charge-behaviour-inhibit.patch`**:
    Exposes standard writable `POWER_SUPPLY_PROP_CHARGE_BEHAVIOUR`
    (`auto` / `inhibit-charge`) on `ab8500_chargalg` to cleanly inhibit USB/AC
    charging for fuel-gauge power measurements and resume charging on `auto`.
16. **`0016-clk-ux500-make-sgaclk-scalable-and-fix-div25-overflow.patch`**:
    Registers `PRCMU_SGACLK` (`sgclk`) via `clk_reg_prcmu_scalable()` (flags
    `0`) instead of gate-only `clk_reg_prcmu_gate()`, and fixes a 32-bit
    `unsigned long` overflow in `db8500-prcmu.c`'s `/2.5` divider arithmetic
    (`(u64)rate * 10` / `(u64)src_rate * 10`) so `266.24 MHz` (`/3`) and
    `319.488 MHz` (`/2.5`) compute and program `PRCM_SGACLK_MGT` accurately.
17. **`0017-drm-lima-devfreq-skip-opp-regulator-for-switch-supply.patch`**:
    Only binds the optional `mali` regulator to the OPP core in
    `lima_devfreq_init()` when `regulator_count_voltages(ldev->regulator) > 0`,
    allowing frequency-only GPU `devfreq` on switch-only power domains such as
    DB8500's `db8500_sga_reg` EPOD.
18. **`0018-media-platform-add-u8500-sia-csi2-capture-driver.patch`**:
    Adds the blobless mainline V4L2/videobuf2/media-controller capture driver
    `drivers/media/platform/st/u8500-sia/u8500-sia-csi2.c` driving DB8500 SIA
    IPP `CSI1` + Sensor Direct + STBus Plug + `DMA_OUT` directly from ARM MMIO
    without MMDSP firmware or `u8500_cm`.
19. **`0020-drm-mcde-add-runtime-pm-support.patch`**:
    Adds runtime PM and `SYSTEM_SLEEP_PM_OPS` (`drm_mode_config_helper_suspend`
    + `pm_runtime_force_suspend`) to `drm/mcde` so blanking or system suspend
    powers down MCDE clocks and the `DSS` EPOD (`0x700005 -> 0x400005`) and
    cleanly restores display on wake.
20. **`0021-arm-ux500-pm-enter-prcmu-ap-sleep-on-suspend.patch`**:
    Wires DB8500 PRCMU suspend into `arch/arm/mach-ux500`: `standby` enters
    `PRCMU_AP_IDLE` (`status=0xf0`), and `mem` enters `PRCMU_AP_DEEP_SLEEP`
    (`status=0xf6`, `VARM` + `VAPE` both off with DB8500 Public Boot ROM resume
    at `0x90017000` and BackupRAM1 context slots, saving/restoring SCU, GIC,
    VFP, CP15, banked ARM regs, PRCC clock enables, and ICN interconnect; set
    `pm.deepsleep=0` for `PRCMU_AP_SLEEP` `status=0xf3` with `VARM` retention).
    Hardware verified with unblanked display + `rtc1` (`PL031`) wakealarm:
    clean `target=0x04 status=0xf6`, `CPU1 is up`, display restored, and eMMC
    reading at `26.0 MB/s`. With `0042..0046` + `board.dts` unused `SysClkReq`
    pull-downs and rail cleanup (verified via AB8500 hardware Coulomb Counter
    `/sys/battery/suspend_cc` with modem booted to idle `awake=0x6`),
    `ApDeepSleep` power drops **`-81%`** from **`226.7 mW` (`-55.78 mA`)**
    down to **`42.8 mW` (`-10.47 mA` @ `4.09 V`, TCXO/SYSCLK off on battery)**
    and **`49.8–50.9 mW` (`-13.2..13.4 mA` @ `3.78–3.80 V`)** while plugged
    into USB with 100% automatic ADB reconnect and live post-suspend
    `lsm303dlhc` accel/mag recovery.
21. **`0022-watchdog-db8500-preserve-active-timeout-across-suspend.patch`**:
    Updates `wdd->timeout` in `db8500_wdt_set_timeout()` and restores the
    active watchdog timeout instead of the 600 s module default across
    suspend/resume.
22. **`0023-mmc-mmci-handle-zero-status-busy-end-irq-on-ux500.patch`**:
    Lets `ux500_busy_complete()` run in `mmci_irq()` when ux500's latched
    falling-edge `BUSYEND` IRQ fires with `MMCISTATUS == 0`, preventing an
    11.4M IRQ/s storm and `mmc0` hang on eMMC `CMD6` resume after `VAPE`-off
    deep sleep.
23. **`0024-asoc-ab8500-codec-add-headset-jack-and-button-detection.patch`**:
    Adds 3.5 mm headset jack detection (`ACC_DETECT_21` @ `1700 mV` + optional
    `plug-gpios`/`plug-enable-gpios`), 3/4-pole classification via `V-AMIC2` +
    `GPADC ACC_DET2`, and inline button detection (`ACC_DETECT_22` @ `900 mV`)
    to `ab8500-codec`, reporting both `evdev` and ALSA jack kcontrols.
24. **`0025-asoc-ab8500-codec-add-if1-i2s-fm-radio-support.patch`**:
    Adds `IF1 Headset Playback Switch` / `IF1 Speaker Playback Switch` DAPM
    routing and 16-bit I2S master clock setup on AB8500 `IF1` (`DA_DATA1`,
    `SLOT24`/`SLOT25`) for zero-CPU hardware CG2900 FM radio playback, plus
    `IF1 To IF0 Loopback Switch`.
25. **`0026-cpuidle-ux500-coupled-apidle-and-status-counters.patch`**:
    Enables `ARCH_NEEDS_CPU_IDLE_COUPLED` for `ARM_U8500_CPUIDLE` and converts
    `ApIdle` (`PRCMU_AP_IDLE = 0x05`, ARM retention, `VAPE` on) into a proper
    coupled idle state with a Dekker peer-wakeup handshake (`ux500_pm_wake_cpu`),
    fixing the mainline `cpuidle-ux500.c` bug where an immediate failed
    `prcmu_is_cpu_in_wfi()` poll jumped past `cpu_do_idle()`, and exposing
    hardware `apidle_ok` / `apidle_abort` / `apidle_last_status` (`0xf0` =
    `PRCMU_IDLE_OK`) module parameters. (Confirmed via ST-Ericsson `Kconfig`
    and DB8500 v2.2 testing that `PRCMU_AP_DEEP_IDLE` / VARM-off with VAPE-on
    is not supported on DB8500; VARM power-off is used in `ApDeepSleep` on
    `mem` suspend.) Verified live on `BX9030V0CX`: SMP + eMMC + CPU1 hotplug
    clean, `99.1%` idle `ApIdle` residency (`428` `PRCMU_IDLE_OK` entries /
    `57` aborts over `40 s`), dropping blank-screen USB-connected battery draw
    from `-106.4 mA` (`WFI`-only) to `-101.8 mA` (`-4.6 mA` / ~`19 mW`).
26. **`0027-mfd-db8500-prcmu-dynamic-ape-and-ddr-opp-scaling.patch`** (+ SVA
    voter in `soc/stericsson/u8500/linux/nmf-cm/osal-kernel.c`):
    Implements real dynamic APE (`APE_50_OPP`: `VAPE=950 mV`, `ACLK/DMACLK=
    99.84 MHz` <-> `APE_100_OPP`: `VAPE=1125 mV`, `199.68 MHz`) and DDR
    (`DDR_25_OPP` / `DDR_50_OPP` / `DDR_100_OPP` via `PRCM_DDR_SUBSYS_APE_MINBW`)
    OPP scaling via a mutex-protected `prcmu_qos_*` voter arbiter with
    `late_initcall_sync` boot-floor release, system-sleep resume resync, and
    read/write `/sys/devices/platform/soc/80157000.prcmu/{ape_opp,ddr_opp}`
    sysfs controls (`auto` or manual override) with residency & transition
    counters. Fixes three upstream `db8500-prcmu` bugs: syncing
    `mb1_transfer.ape_opp` from hardware on probe (previously `APE_NO_CHANGE`,
    silently blocking the first `APE_100 -> APE_50` drop), populating the
    missing `PRCMU_ACLK` entry in `clk_mgt[]` (previously reading offset `0x000`
    instead of `PRCM_ACLK_MGT`), and saving/clamping/restoring
    `PRCM_SGACLK_MGT`'s 5-bit `CLKPLLDIV` across `APE_100 <-> APE_50` so
    PRCMU firmware's `div <<= 1` does not overflow `div=16` (`49.92 MHz`
    Mali-400 OPP) into `CLKPLLDIV=0` and freeze the AXI bus on GPU resume.
    Dynamic voters: CPUFreq `armss` (`200 MHz -> 50/25`, `400 MHz -> 50/50`,
    `>=800 MHz -> 100/100`), Mali-400 `sgclk` (via new
    `clk_reg_prcmu_opp_scalable()`), B2R2 `b2r2clk`, SIA `bmlclk`/`ipi2cclk`,
    and SVA MMDSP (`sva` voter in `u8500_cm.ko`). Verified live on `BX9030V0CX`
    (with `schedutil` + coupled `ApIdle`, AB8500 fuel gauge `inhibit-charge` in
    `device/sony/kumquat/evidence/linux-6.18-power.txt`): saves **28–31 mW**
    automatically at idle with display OFF (`438–441 mW -> 410 mW`, 98.9%
    `APE_50` / 97.9% `DDR_25`) and **30.5 mW** with display ON (`884 mW ->
    853 mW`, zero MCDE/DSI underruns); GPU wakes cleanly from `APE_50 / DDR_25`
    and drops back on autosuspend; SVA 1080p High Profile decode boosts to
    `APE_100 / DDR_100` even with CPU pinned at 200 MHz (`33.5 fps` vs `18.1 fps`
    without voter; `36.1–39.8 fps` under `schedutil`, 60/60 `err=0`) and drops
    back to `50 / 25` on exit.
27. **`0028-mfd-db8500-prcmu-defer-sgaclk-rate-changes-at-ape50.patch`**:
    Extends `0027`'s `PRCM_SGACLK_MGT` protection to always save/clamp the full
    `(CLKPLLDIV | SGACLKDIV_BY_2_5_EN)` mask to `div=8` across `APE_100 <->
    APE_50`, serializes `PRCMU_SGACLK` rate updates under `mb1_transfer.lock`,
    defers `APE_50` `PRCMU_SGACLK` divider writes into `sga_saved_mgt` until
    `APE_100_OPP` returns (preventing PRCMU's `APE_50 -> APE_100` right-shift
    from halving `div=2` into `div=1` = `798.72 MHz`), and reports the saved
    `APE_100` rate from `clock_rate(PRCMU_SGACLK)` while at `APE_50`.
28. **`0029-input-cyttsp-touchscreen-props-and-capacitive-keys.patch`**:
    Stores `struct touchscreen_properties` in `cyttsp_core` and reports MT
    coordinates via `touchscreen_report_pos()` so DT properties such as
    `touchscreen-inverted-y` are honored (mainline passes `NULL` and ignores
    them), and adds optional `linux,keycodes` support mapped to bits `0..7`
    of `xy_data` register `0x1B` (`tt_undef[0]`) for the Xperia U's 3
    capacitive navigation dots (`BIT(0)=KEY_BACK`, `BIT(1)=KEY_MENU`,
    `BIT(2)=KEY_HOME`).
29. **`0030-tee-add-stericsson-u8500-issw-tee-driver.patch`**:
    Adds the mainline Linux TEE subsystem driver `drivers/tee/ux500/`
    (`TEE_IMPL_ID_UX500=5`, `/dev/tee0`, contiguous lowmem `tee_shm_pool`,
    `BASS_APP` sysfs metadata, and in-kernel `tee_client_*` TA bus).
30. **`0031-hwrng-add-ux500-tee-rng-driver.patch`**:
    Adds `drivers/char/hw_random/ux500-tee-rng.c` exposing TrustZone hardware
    entropy via `COPS_TA` `COPS_SERVICE_GET_CHALLENGE` as `/dev/hwrng`.
31. **`0032-keys-trusted-add-ux500-tee-hardware-key-sealing.patch`**:
    Adds `security/keys/trusted-keys/trusted_ux500_tee.c` implementing OTP-HUK
    hardware-sealed Linux Trusted Keys (`"ux500-tee"`) over `COPS_SERVICE_BIND_DATA`.
32. **`0033-crypto-ux500-fix-hash1-clock-and-cryp1-issw-sync.patch`**:
    Fixes DB8500 `hash@a03c2000` (`HASH1`) clock from `prcc_pclk 6 2` (`HASH0`)
    to `prcc_pclk 6 4` (`HASH1`), synchronizes `stm32-cryp` (`CRYP1`) against
    ISSW SMC `PRCC6 BIT(1)` clock gating with clock restore, and guards
    `stm32_cryp_irq_read_data()` against `!cryp->payload_out`.
33. **`0034-wifi-cw1200-sdio-read-mac-address-from-of-nvmem.patch`**:
    Reads permanent WLAN MAC via `of_get_mac_address()` in `cw1200_sdio_probe()`
    with `-EPROBE_DEFER` support for NVMEM providers (paired with kumquat
    `0007-nvmem-add-sony-trim-area-ro-provider.patch` and `btcg2900` NVMEM
    `"bd-address"` support).
34. **`0035-asoc-ab8500-codec-add-input-ff-vibrator-support.patch`**:
    Registers `"ab8500-vibra"` (`EV_FF` / `FF_RUMBLE` via
    `input_ff_create_memless()`) when DT sets `stericsson,vibra-ff-channel`
    (1 or 2), routing power through a dedicated DAPM `"Vibra FF Supply"` ->
    `"Main Supply"` path so haptics work alongside audio and power down cleanly.
35. **CoreSight disabled in `board.dts`**:
   `ptm@801ae000`, `ptm@801af000`, `funnel@801a6000`, `replicator`,
   `tpiu@80190000`, and `etb@801a4000` are TrustZone/JTAG-locked on retail
   Xperia U units and hang during `of_platform_default_populate()` AMBA ID
   probing if left enabled.
35. **Zero-copy H.264 decode in Weston (`u8500-vdec` + in-kernel `u8500-b2r2` + `u8500_cm` ESRAM fix)**:
    - `global/drivers/media/platform/u8500-b2r2/u8500_b2r2_kapi.h` and
      `u8500-b2r2.c` export `u8500_b2r2_available()` and
      `u8500_b2r2_convert_st12()` (with `schedule_delayed_work()` armed prior
      to `b2r2_kick_aq1()`, `cancel_delayed_work_sync()` on completion, and
      200 ms runtime PM autosuspend).
    - `global/drivers/media/platform/u8500-vdec/u8500-vdec-drv.c` keeps SVA
      DPB reference frames internally in `ST12` and hardware-converts output
      frames directly into queued V4L2 `CAPTURE` DMABUF buffers via B2R2,
      advertising `UYVY` (default when `u8500-b2r2` is bound), `XBGR32`
      (`XR24`), `RGB565` (`RGBP`), and native `ST12`, with `step=2` frame
      sizes for `H264`/linear formats (keeping `16` for `ST12`) so non-16-aligned
      heights such as `1920x1080` negotiate cleanly in GStreamer.
      `vdec_queue_setup()` reserves `40 MiB` (leaving room for the `OUTPUT`
      queue and SVA scratch inside the `60 MiB` `vdec_dma_pool`).
    - **Critical `u8500_cm` ESRAM / `DMA40-LCPA` overlap fix**
      (`soc/stericsson/u8500/linux/nmf-cm/configuration.c`): moved
      `U8500_ESRAM_CM_BASE` from `0x40010000` (`448 KiB`) to `0x40020000`
      (`U8500_ESRAM_BANK1`, `384 KiB`, `0x40020000..0x4007FFFF`). Previously
      `SVA` overwrote live `DMA40-LCPA` descriptors at `0x40010000..0x400107FF`,
      freezing `IRQ 62` (`dma40`) and `IRQ 87` (`mmci-pl18x`) and deadlocking
      `jbd2/mmcblk0p11-8` in `mmc_blk_rw_wait` (caught via `dmesg-ramoops-0`
      from the `mlockall()` `kumquat-wdt` helper on standalone Debian).
    - Verified live on `BX9030V0CX` (Debian 13 `trixie`, Weston 14.0.2,
      Mesa 25.0.7 Lima, coupled `ApIdle` ON, dynamic `APE`/`DDR` OPP `auto`,
      Mali `simple_ondemand`, stock GStreamer 1.26):
      - Plain auto-negotiated
        `gst-launch-1.0 filesrc ! h264parse ! v4l2h264dec ! waylandsink`
        imports `video/x-raw(memory:DMABuf), format=DMA_DRM, drm-format=UYVY`
        with zero capsfilter and zero errors:
        - `480x848` High Profile L3.0 (90 frames): **`0.957 s` (~94.0 fps)**
        - `848x480` High Profile L3.0 (90 frames): **`0.963 s` (~93.4 fps)**
        - `1280x720` High Profile L3.1 (90 frames): **`2.097 s` (~42.9 fps)**;
          5x back-to-back: `2.047 s, 2.106 s, 2.438 s, 2.104 s, 2.106 s`
        - Live `weston-screenshooter` capture of `480x848` (`sync=true`)
          confirmed crisp frame `32` (`00:00:01.067`) with exact colors and
          zero artifacts; `720p` `UYVY` frame 0 luma vs ref:
          `mean_abs_diff=0.000 max_diff=0`.
      - `1920x1080` High Profile L4.0 (60 frames) -> `UYVY` -> `fakesink`:
        **`2.990 s` (~20.1 fps)**, zero errors (`waylandsink` rejects
        `1920x1080` `UYVY` `4147200 B` with `cannot have a wl_buffer` cleanly
        without hanging). `u8500-b2r2` cleanly returns to `pm=suspended`.
      - `TRY_FMT` on `/dev/video1` accepts `UYVY`, `XR24`, `RGBP`, and `ST12`;
        **`v4l2-compliance -d /dev/video1` passes 49/49 (0 fail, 0 warn)**;
        stock `v4l2h264dec` auto-negotiates `UYVY` (`BGRx`/`RGB16` capsfilters
        currently fail `h264parse` negotiation).
