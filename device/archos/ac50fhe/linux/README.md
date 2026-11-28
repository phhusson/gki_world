# Archos 50f Helium Linux bringup

Base: `msm8916-mainline/linux`, branch `wip/msm8916/6.18-rc6`. The board tree
`board.dts` is minimal: CPU/memory from the SoC dtsi, peripheral-mode USB
(ci_hdrc + ULPI PHY), eMMC, keys, touch, sensors, display, WiFi and PM8909 PWM,
plus ramoops and a reserved marker page. Audio, the modem and the camera are
not enabled yet.

## RPM / regulators

The APCS mailbox works and the RPM regulator, clock and power-domain drivers
probe, so the USB PHY uses the real PM8909 rails (`v1p8 = L7`,
`v3p3 = L13`) from `qcom-msm8909-pm8909.dtsi`.

Two things are needed for that on MSM8909:

* `board.dts` drops the `clocks`/`clock-names` properties from the APCS node.
  They belong to the APCS CPU clock driver, which we do not use, and fw_devlink
  otherwise blocks the mailbox until the `a7pll` supplier probes.
* `CONFIG_QCOM_A53PLL` must stay **off**. The PLL block at `0xb016000` does not
  respond on this SoC and hangs the boot before console init, even without
  `CONFIG_QCOM_CLK_APCS_MSM8916`. Without it the CPU stays at the
  bootloader-programmed rate.

`CONFIG_POWER_RESET_QCOM_PON` is required: it binds the PON node, which then
populates its children. Without it the `qcom,pm8916-wdt` device is never
created, so nothing pets the PMIC watchdog armed by the second stage and the
phone resets about 60 s after every boot.

## WiFi (WCN3620)

The WCNSS remoteproc, `WCNSS_CTRL` and `wcn36xx` are built in. The board enables
`&wcnss`, sets `&wcnss_iris` to `qcom,wcn3620`, and the initramfs ships the
stock WCNSS firmware (`wcnss.mdt`/`wcnss.b*` extracted from the dump's
`NON-HLOS.bin`) and `WCNSS_qcom_wlan_nv.bin` from `persist.img`. The firmware
blobs are not in git: build the initramfs with
`AC50FHE_FW=/path/to/fw`, which expects `non-hlos/image/wcnss.*` and
`WCNSS_qcom_wlan_nv.bin` in that directory.

The PM8909 RPM only accepts voltage corners 0..4; corner 5 (super turbo) makes
it stop answering and wedges every other RPM user. `patches/0005` adds a
dedicated `qcom,msm8909-rpmpd` descriptor capped at corner 4 so the WCNSS power
domain votes complete.

Verified:

```text
remoteproc remoteproc0: remote processor a204000.remoteproc is now up
qcom_wcnss_ctrl ...: WCNSS Version 1.5 1.2
wcn36xx: firmware WLAN version 'WCN v2.0 RadioPhy vUnknown with 19.2MHz XO'
wcn36xx: firmware API 1.5.1.2, 12 stations, 2 bssids
wlan0: <NO-CARRIER,BROADCAST,MULTICAST,UP> ... link/ether 02:00:00:00:00:01
```

`wcn36xx` requires `local-mac-address`; the DT currently uses a placeholder
until the factory MAC is extracted from the NV binary. `wlan0` starts
rfkill-soft-blocked: in the rfkill sysfs ABI `state=0` means *blocked*, so use
`echo 0 > /sys/class/rfkill/rfkill0/soft` (or `state=1`) before bringing the
interface up.

A statically linked `iw` can be added to the initramfs with `IW=/path/to/iw`
(built against static libnl-3/libnl-genl-3). Verified scan:

```text
# echo 0 > /sys/class/rfkill/rfkill0/soft
# ip link set wlan0 up
# iw dev wlan0 scan
BSS ...
        freq: 2412.0
        signal: -38.00 dBm
        SSID: <access point>
```

Association itself is not tested yet (no `wpa_supplicant` in the initramfs),
and Bluetooth (`qcom,wcnss-bt`) is not enabled yet.

## Storage and input

* **eMMC**: `&sdhc_1` (8-bit, HS200) on the PM8909 L5/L8 rails. The stock
  Android GPT is readable as `mmcblk0` with 29 partitions.
* **Keys**: PMIC `pwrkey` (power) and `resin` (volume down, `KEY_VOLUMEDOWN`),
  plus TLMM GPIO 90 as `gpio-keys` volume up (active low).
* **Touchscreen**: FocalTech FT6436 at I2C address `0x38` on **BLSP1 QUP5**
  (`0x78b9000`, GPIO 18/19), reset GPIO 12, IRQ GPIO 13, L17/L6 rails. The
  stock QRD DTS puts a second touch node on QUP3; this board is on QUP5.
  The mainline `edt-ft5x06` driver needs the `focaltech,ft6436` compatible and
  probes it as `EP0110M09`.
* **Accelerometer**: Bosch BMA222E (chip ID `0xf8`) at `0x18` on **BLSP1
  QUP1** (`0x78b5000`, GPIO 6/7), interrupt GPIO 96, L17/L6 rails. The
  `bma180` driver gets a BMA222E entry using the BMA250 register set.
* **Vibrator**: PM8909 QPNP vibrator on SPMI USID 1 at `0xc000`. Its registers
  match `qcom,pm8916-vib` (enable `0x46` bit 7, drive `0x41` bits 4:0,
  1200-3100 mV in 100 mV steps), so the existing `pm8xxx-vibrator` driver
  works after enabling `&pm8909_vib`. It exposes an input device named
  `pm8xxx_vib_ffmemless` with `FF_RUMBLE`; `gkiw-vib [seconds]` plays a
  rumble for hardware testing. `gkiw-vibtest` validates it without touching the
  phone: it sets the accelerometer bandwidth to 1 kHz, samples raw X/Y/Z while
  idle and while vibrating, and compares the AC RMS.  Measured on this unit:
  idle total RMS 2.55 vs 122.15 while vibrating (47.9x), X/Y peak-to-peak
  248/256 LSB.

## Known gaps

* **Display**: a real MDP3 DRM/KMS driver (`patches/0004-mdp3-drm.patch`)
  takes over the primary DMA and the DSI-video timing generator that the
  bootloader left running.  It exposes a fixed 720x1280 RGB888 CRTC/plane and
  a DPI connector, with the panel's real timing (950x1318 total, 67.796 MHz
  pixel clock, ~54 Hz) decoded from the live LK and DSI PLL registers;
  `enable()` programs the
  DSI-video timing, the DMA geometry (RGB888 output, 2160-byte stride) and the
  interface enable, and page-flips write the mapped buffer IOVA to the MDP3
  primary DMA (register `0x90008`).  The MDSS clocks/GDSC are held on and the
  PM8909 LPG PWM backlight is enabled, so the fbcon and `/dev/fb0` draw on the
  panel and the initramfs colour bars are visible.  The DSI host controller,
  PHY/PLL and panel (reset + init sequence) are still initialised by LK; the
  driver has no suspend/resume or runtime modeset path yet.

  **The DSI link itself is not alive.** On the test unit the panel backlight is
  on but the image is black. The MDP3 side is programmed correctly (DMA source
  IOVA, 720x1280 RGB888, `DSI_VIDEO_EN=1`, timing generator matching LK), but
  the DSI host has `DSI_VIDEO_MODE_EN` clear and writes to `DSI_CTRL` do not
  stick; the DSI PHY registers (`0x1ac8500`) and the `mmss_misc` block
  (`0x193e000`) read all zero, and `gcc_mdss_byte0_clk` reports 0 Hz.  LK's DSI
  PHY/PLL setup is not preserved: the byte/pixel clocks are children of the
  DSI PHY PLL, which only exists inside the full MSM DRM DSI stack upstream,
  and Linux tears down the unclaimed PHY rails (the stock node uses
  `pm8909_l2` for `vdda`, `l17` for `vdd`, `l6` for `vddio`; `l2` is disabled
  at boot).  Making `l2` always-on does not by itself revive the PHY.

  Getting a picture therefore needs a minimal DSI bring-up: program the 28LPM
  PHY PLL for the panel's 67.796 MHz pixel clock, re-apply the DSI PHY lane/
  timing configuration, send the otm1284a 720p video-mode init sequence (it is
  in the stock DTB) and enable DSI video mode.  The MDP3 is
  attached to the apps SMMU (`mdp_0` context bank, SID
  `0xc00`, phandle index 4) through `CONFIG_QCOM_IOMMU`.  GEM objects are
  shmem (no CMA): the plane's `prepare_fb` exports/maps each framebuffer's
  dma-buf through the SMMU and programs the resulting IOVA, and PRIME imports
  from another driver use their `import_attach` directly.  Export is available
  through the standard `DRM_IOCTL_PRIME_HANDLE_TO_FD` path; import through
  `drm_gem_shmem_prime_import_no_map`.  `global/harness/linux/gkiw-drmtest.c`
  verifies the import path without any DRM library: it seals two memfds, turns
  them into dma-bufs with `/dev/udmabuf` (`CONFIG_UDMABUF`), PRIME-imports
  them, adds framebuffers and alternates SETCRTC.  The MDP3 source register
  follows the two buffers' distinct IOVAs (`0xffc00000` / `0xff800000`).
* **ALS/proximity**: the Epticore EM3071x at `0x24` on QUP1 is enabled by a
  minimal local IIO driver (`patches/0003-em3071x-als-prox.patch`) derived from
  the vendor driver. It reports a 12-bit ALS count with a nominal `raw * 10`
  lux, and the proximity count from register `0x08` (low byte) after the
  vendor's PS setup sequence. The proximity channel exposes `in_proximity_raw`
  and `in_proximity_input` (0 = far, 1 = near, using the stock thresholds
  `epticore,prox_th_min = 80` / `prox_th_max = 250`). The part only answers
  SMBus *word* reads; userspace `i2c-dev` SMBus access wedges this QUP, so the
  read lives in the driver. Baseline on the test unit: `raw 1`, `input 0`
  (far); near/far still needs a physical target over the sensor.

## Audio

Playback and capture use the mainline msm8916 audio blocks directly, without
the DSP: `lpass-cpu` at `0x7708000`, the LPASS digital codec at `0x771c000`
(`qcom,msm8916-wcd-digital-codec`) and the PM8916-compatible WCD analog block
inside PM8909 at SPMI `0xf000` (`qcom,pm8916-wcd-analog-codec`).  The part
reports CODEC version 2, which is Qualcomm's "CONGA" (MSM8909) variant, not the
PM8916 2.0 register map.

The bring-up needed these fixes:

* `patches/0006` adds the msm8909 GCC audio clocks (upstream only had the ULT
  reset); the codec MCLK runs at 9.6 MHz and the primary I2S bit clock at
  1.536 MHz.
* `patches/0007` renames the digital codec's PDM outputs so the machine-level
  digital -> analog PDM route is not overwritten by the analog codec's
  identically named widgets.
* `patches/0008` adds the CONGA register defaults.  The critical one is
  `MASTER_BIAS_CTL = 0x30`: the PM8916 defaults leave it at zero, which leaves
  the analog block dead for both DAC and ADC even though every DAPM widget
  reports "On".
* `patches/0009` adds Speaker/Ext Speaker/Earpiece sinks to the machine driver
  and applies the card pinctrl at probe.
* The codec rails are wired in DT: `vdd-cdc-io` = `pm8909_l5`,
  `vdd-cdc-tx-rx-cx` = `pm8909_s2`, `vdd-micbias` = `pm8909_l13`.
* The LPASS/PMIC PDM link runs over TLMM GPIOs 59-64 (`cdc_pdm0`); the sound
  node's `cdc_pdm_default` state muxes them.

Loudspeaker playback (PMIC class-D amp, RX3 chain):

```text
gkiw-amixer set "RX3 Digital Volume" 64   # 0 dB = 84, 1 dB/step => -20 dB
gkiw-amixer set "SPK DAC Switch" 1
gkiw-amixer set "RX3 MIX1 INP1" 3
gkiw-aplay 3 100          # seconds, Hz
```

The device overlay (`initramfs/etc/gkiw/boot.sh`) applies the three mixer
settings at boot (at -20 dB), so plain `gkiw-aplay` works.  The generic
initramfs only runs that hook; the mixer names stay in the device tree.  `gkiw-audiotest [secs] [Hz]` plays a tone and compares the
accelerometer RMS idle vs playing; 200 Hz gives about 3.7-4.0x on this unit.

Handset capture (AMIC1 -> ADC1, mic bias 2.8 V):

```text
gkiw-amixer set "ADC1 Volume" 1
gkiw-amixer set "DEC1 MUX" 1     # ADC1
gkiw-arec 3                      # RMS per channel + 100 Hz/1 kHz bins
```

Capture uses a second DAI link (`WCD-Capture`, tertiary MI2S + codec DAI 1),
matching the stock layout (playback on MI2S0, capture on MI2S2).  Recording
1 kHz while `gkiw-aplay 6 1000` plays shows a clear 1 kHz peak (Goertzel ~660
vs ~0.4 idle), which is also the quickest way to check the speaker headlessly.

Still open: headphone/earpiece routing and jack detection, analog gain tables,
and the Q6/AFE voice path.

## Modem Q6 and audio services

The modem Q6 also runs the audio services: the stock `adsp-loader` loads the
`modem` image (`qcom,proc-img-to-load = "modem"`), and APR talks to
`APR_DOMAIN_MODEM`.  The board DT enables `&mpss` with
`firmware-name = "qcom/msm8909/mba.mbn", "qcom/msm8909/modem.mdt"` and adds the
APR node (`apr-v2`, channel `apr_audio_svc`) with the q6core/q6afe/q6asm/q6adm
services under the modem's SMD edge.

The modem firmware is the stock `mba.mbn` + `modem.mdt`/`modem.b*` from
`NON-HLOS.bin`; the initramfs installs them under `/lib/firmware/qcom/msm8909`
when built with `AC50FHE_FW`.  The modem does not auto-boot.  It also needs
`rmtfs` serving the `modemst1`/`modemst2`/`fsc`/`fsg` partitions, otherwise its
watchdog reports "stalled initialization" and resets.  The initramfs can carry
a static `rmtfs` (`RMTFS=/path/to/rmtfs`, built from
https://github.com/andersson/rmtfs with `-DANDROID` and static libqrtr) and a
helper that creates the `by-partlabel` links and starts both:

```text
# gkiw-modem-up
# dmesg | grep -i apr
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:3
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:4
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:7
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:8
```

With `CONFIG_SND_SOC_QDSP6`, the APR services bind to q6core/q6afe/q6asm/q6adm
and the AFE/ASM DAIs register.  This Q6/APR path is available for voice and
telephony, but media playback uses the direct LPASS path described in the
audio section instead; the old modem firmware rejects the mainline AFE clock
configuration before the port is set up.

## USB console

The USB PHY is driven by `ci_hdrc` in peripheral mode and the shared initramfs
builds a two-port USB ACM gadget (`1b8e:fada`): `/dev/ttyACM0` on the host is
the root shell, `/dev/ttyACM1` is the watchdog heartbeat. There is no UART
console: the second stage hangs when it touches the debug UART.

## Build (ARMv7)

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- qcom_defconfig
./scripts/kconfig/merge_config.sh -m .config \
    device/archos/ac50fhe/linux/config.fragment
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- olddefconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j16 zImage dtbs

BUSYBOX=/path/to/armhf-static-busybox CC=arm-linux-gnueabihf-gcc \
    INITRAMFS_OVERLAY=device/archos/ac50fhe/linux/initramfs \
    global/harness/linux/build-initramfs.sh /tmp/gkiw-acm-initramfs.cpio.gz
```

Wrap `zImage`, the DTB and the initramfs with `mklinuximg.sh`. It sets the load
addresses the second stage expects; with the `mkbootimg` defaults the DTB lands
at `0x01000100`, inside the kernel, and Linux dies before console init.

```sh
device/archos/ac50fhe/linux/mklinuximg.sh \
    zImage \
    arch/arm/boot/dts/qcom/qcom-msm8909-archos-ac50fhe.dtb \
    /tmp/gkiw-acm-initramfs.cpio.gz \
    /tmp/linux-boot.img
```

Then, from U-Boot fastboot (not stock LK; LK has no `oem pstore`):

```sh
fastboot boot /tmp/linux-boot.img
global/harness/2ndstage/host/gkiw-heartbeat /dev/ttyACM1 &
```

The initramfs exposes a root shell on `/dev/ttyACM0`. Keep the heartbeat
running or the phone resets (see below).

## Watchdog

The second stage arms the PMIC PON watchdog for 60 s just before booting Linux.
`pm8916_wdt` (patched to warm reset so ramoops survives) takes it over, but the
kernel no longer pets it: `/init` forks a small daemon that owns
`/dev/watchdog` and only sends keepalives while the host keeps writing to the
second ACM port (`/dev/ttyACM1`, gadget `/dev/ttyGS1`).

The port is not a shell, any byte counts as a heartbeat:

```sh
global/harness/2ndstage/host/gkiw-heartbeat /dev/ttyACM1
```

With the default 30 s timeout and 5 s heartbeat window, stopping the host tool,
crashing the harness or unplugging USB resets the phone back into the second
stage in about 35 s. ModemManager may briefly probe the new port at
enumeration, which delays that by ~20 s but does not keep it alive.

The timeout is `GKIW_WDT_TIMEOUT` in `global/harness/linux/init.c`.
