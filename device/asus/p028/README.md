# Asus ZenPad 10 (`p028` / Z301M)

Mainline Linux `6.18.67` bringup on the Asus ZenPad 10 (`p028` / Z301M, MediaTek MT8163, 4× Cortex-A53, 2 GiB RAM, Mali-T720 MP2).

## Verified Subsystems

- **Core / Boot / Storage**: 2ndstage U-Boot in `boot` partition (TOPRGU watchdog recovery), 4/4 CPUs online via PSCI + SPM MTCMOS (`0001`, `0018`), eMMC (`11230000.mmc`), SD card (`11240000.mmc`), MT6323 PMIC via PWRAP (regulators, RTC, and `mt6323-poweroff` clean shutdown), hardware watchdog (`mtk_wdt` `/dev/watchdog0` with kernel boot-enabled petting and clean `sys_reboot` restart), USB & TCP ADB (`gkiw-adbd`).
- **Display & GPU**: `1280×800` MIPI-DSI panel ([panel-asus-p028.c](linux/panel-asus-p028.c)) via `mediatek-drm` (`mmsys`, `ovl0`, `rdma0`, `dsi0`, `mipi-tx`, `disp-pwm` backlight) with LCM ID GPIO detection (`GPIO 89/87`): KD OTM1287A units re-init from hardware reset (`GPIO 83/84`) with tuned `0xC181=0x88`/`0xC081=0xa0` for a clean `87.0 MHz` (`522 Mbps/lane`, `VFP=244`, `59.83 Hz`, `2.79 ms` / `16.7%` VBLANK) `SPM-SODI`-friendly mode (fallback `73.944 MHz` for NT35521S units); Panfrost Mali-T720 MP2 (`13040000.gpu`, KMS `vkcube` verified on Debian on `userdata`).
- **Input**: `edt-ft5x06` capacitive touchscreen (`i2c0 @ 0x38`, sleeps via `drm_panel_follower` on display blank, `0023`), MT6323 power key (`mt6397-keys`), MT8163 matrix keypad Volume Up / Volume Down ([mt8163-kpd.c](../../soc/mediatek/mt8163/input/mt8163-kpd.c)).
- **Wi-Fi, Bluetooth & GNSS (MT8163 CONSYS)**:
  - CONSYS WMT/BTIF/EMI bringup ([mt8163-consys.c](../../soc/mediatek/mt8163/consys/mt8163-consys.c)) with IRQ-driven BTIF RX, BlueZ MGMT, and BT 4.0 LE Read Local Supported Commands quirk (`hci0` classic + BLE scan/connect verified).
  - Gen2 AHB Wi-Fi (`mt6739-wifi`, `wlan0`) with 2.4/5 GHz STA + SoftAP, hardirq + CFS `rx_work`, default `PS_PROFILE_FAST_PS`, and **WoWLAN across `deep` suspend** (`FW_OWN`/`DRV_OWN`, `BTIF_SLEEP_EN`, wakes on directed ICMP ping in ~20 ms with 0% loss and 0 spurious wakeups over 60 s).
  - Hardware GNSS (`/dev/stpgps` over `STP_TYPE_GPS`, GPIO 118 external GPS LNA control, open-source [mtk-gnss](../../soc/mediatek/mt6739/gnss/mtk-gnss.c) + [extract-dsp-fw.c](../../soc/mediatek/mt8163/gnss/extract-dsp-fw.c) + `/dev/ugnss` → `/dev/gnss0` standard Linux GNSS NMEA node): boots the 45,056-byte MT8163 DSP image (`0050_0010` in 33 chunks), verified live with RF AGC (`$PMTKAGC`), 1 Hz GPS correlator epochs (`0xfe28`/`0xfe29`/`0xfe30`), and `/dev/gnss0` NMEA streaming alongside active Wi-Fi.
- **Audio**: Custom MT8163 ALSA driver ([mt8163-audio.c](../../soc/mediatek/mt8163/audio/mt8163-audio.c)) supporting internal speaker (external amp GPIO), internal microphone, and 3.5 mm headset jack detection (split `'Headphone Jack'` and `'Headset Mic Jack'` kcontrols) + playback/capture, with ALSA UCM2 profile ([HiFi.conf](linux/initramfs/usr/share/alsa/ucm2/mt8163-audio/HiFi.conf)) staged for PipeWire/PulseAudio.
- **Hardware Video Decode (VDEC)**: Stateless V4L2 M2M decoder ([mediatek-vdec](../../../global/drivers/media/platform/mediatek-vdec/mtk-vdec-core.c), [clk-mt8163-vdec.c](../../soc/mediatek/mt8163/clk/clk-mt8163-vdec.c), `364 MHz`, up to `1920×1088` `MM21`) supporting H.264 (Baseline CAVLC, Main/High CABAC, multi-frame I/P/B with per-reference chroma bases) and HEVC Main (8-bit 4:2:0) — verified bit-exact (`max_err=0` on Y/U/V) against FFmpeg on hardware.
- **Cameras**: MT8163 SENINF/CAMSV V4L2 driver ([mt8163-cam.c](../../soc/mediatek/mt8163/camera/mt8163-cam.c)) with clean standard V4L2 capture for both front (`ov2680`) and rear (`ov5670` with 24 MHz XVCLK, `0016`) sensors.
- **Sensors**: `inv-mpu6050` accel/gyro (`i2c1 @ 0x68`), `af8133j` magnetometer (`i2c1 @ 0x1e`), `al3320a` ambient light (`i2c1 @ 0x1c`).
- **USB Type-C, Charging & Battery**: `rt1711h` TCPCI/TCPM dual-role USB-C with `musb-mtk` + `phy-mtk-tphy` (device & OTG host verified in both orientations; runtime PM gates `univpll`, `clk48m`, `infra_usb`, and `ldo_vusb` when unplugged, `0024`), `bq25896` charger (`i2c0 @ 0x6b`) with OTG VBUS boost chaining (`0013`, `0014`), and MT6323 PMIC AUXADC battery monitor ([mt6323-battery.c](../../soc/mediatek/mt8163/power/mt6323-battery.c), 15-bit VBAT channel 6 + Z301M 4680 mAh 4.35 V OCV curve, linked to `bq25890-charger-0` for status/current/temperature).
- **DVFS, Power Domains & Suspend-to-RAM**:
  - CPUFreq (`mediatek-cpufreq` `0015`, `600–1300 MHz`, `FAN53555`/`SYM827` `ext_vproc` `1.15–1.30 V`, `schedutil` with zero same-voltage I2C writes) + thermal (`mtk-thermal` + `auxadc`).
  - `scpsys` MTCMOS power domains (`0019`, `0020`, `mtk-pm-domains`): `DISP/MM`, `MFG`, `VDEC`, `VENC`, `ISP`, and `AUDIO` dynamically power off when idle (`SPM_PWR_STATUS` `0x03effffa` → `0x024fff42` blanked), with Panfrost runtime `mmpll` gating (`0022`) and hardware DCM + DRAMC/DDRPHY dynamic clock gating (`PHYCLKDYNGEN`).
  - Full S3 `deep` suspend-to-RAM and automatic `cpuidle` `SPM-DPIDLE` / `SPM-SODI` ([mt8163-spm.c](../../soc/mediatek/mt8163/spm/mt8163-spm.c)):
    - `deep` suspend via ATF `PSCI CPU_SUSPEND(0x02010000)` + CPU1–3 MTCMOS hotplug kill (`0018`) using `mt8163_spm_suspend.bin`, waking cleanly on RTC, power key, and Wi-Fi `CONN2AP`.
    - `cpuidle` `SPM-DPIDLE` enters WFI-mode LPDDR3 Self-Refresh + PLL gating automatically across all 4 online CPUs (`0-3`) once all CPUs reach WFI (`MCUCFG STANDBYWFI[3:0]`) and display/GPU/USB/bus masters are idle (`99.2%` blanked residency, `<100 mA @ 4.9 V` / `<0.45 W` with Wi-Fi associated, ~9 ms ICMP ping RTT and 0% loss).
    - `cpuidle` `SPM-SODI` (Screen-On Deep Idle) uses `mt8163_spm_sodi.bin` (`pcm_sodi_v00.04_mt8163_20151224`, PMIC wrap phase 2, `sodi_flags=0x01003281`, unmasked `DISP_REQ` handshake) automatically across all 4 online CPUs when the display is active (~99% residency, glitch-free at 60 Hz and 52.6 Hz).
  - Blanked-idle wakeup tuning (`CONFIG_RCU_LAZY`, `CONFIG_CPU_IDLE`, CFS Wi-Fi RX workqueue, event-driven `gkiw-adbd` & `init`): total blanked-idle IRQs reduced from **~200/s** to **10.9/s** across all 4 cores (`arch_timer` **5.4/s**, `11008000.i2c` **0/s**, `gkiw-adbd`/`init` **0 wakeups**).

## Building & Firmware

```sh
# Build standalone boot image (with optional Wi-Fi credentials in initramfs):
GKIW_WIFI=1 device/asus/p028/build-linux.sh --kernel .kernel/p028-6.18

# Build release/setup bundle (2ndstage + kernel + modules):
device/asus/p028/build-setup.sh --kernel .kernel/p028-6.18
```

Firmware blobs are listed in [firmware.yaml](firmware.yaml) (never committed). CONSYS Wi-Fi/BT/FM blobs are extracted from the `system` partition (`vendor/firmware/`), and the 45,056-byte CONSYS GPS DSP firmware (`mt8163_gps_dsp.bin`, `MT6582_DSP_0050_0010`, SHA-256 `7f0592bf562094fe05ec130ac0505ef1493ccac467b6edefd5995d2ea0b82b43`) is extracted from `vendor/lib/libmnl.so` using `mt8163-extract-dsp-fw`. The SPM microcode blobs are embedded inside the stock Android `recovery` kernel `Image.gz`: `mt8163_spm_suspend.bin` (3816 bytes at offset `0xac7da8`, `pcm_suspend_v00.04_mt8163_20151222_v8`, SHA-256 `31f740c4cdacb990d5eadd4f2ec65b494edf378b37b62613b536e84861c7f2a3`) for `deep` suspend / `SPM-DPIDLE`, and `mt8163_spm_sodi.bin` (3624 bytes at offset `0xac9ad8`, `pcm_sodi_v00.04_mt8163_20151224`, SHA-256 `e010e855a5a473e11c7fced414aa044056ea382d3efd91f660edbe6bb79c3247`) for `SPM-SODI`.
