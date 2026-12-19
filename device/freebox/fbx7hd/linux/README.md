# Freebox fbx7hd (batfish) Linux

Freebox fbx7hd system-on-module (APQ8098 / Snapdragon 835, board-id 5/2,
"batfish", also matches `freebox,fbx7hd-refrit`) on a minimal carrier that
only wires USB2.  The first stage is the Freebox ABL; the gki_world 2ndstage
(U-Boot, product `freebox-fbx7hd-batfish`) sits in `bank1` and answers
fastboot on serial `2369662923`.

## Build and boot

```sh
device/freebox/fbx7hd/linux/build-linux.sh
# -> .bootloader/build-fbx7hd-linux/boot-linux.img

# host heartbeat: keep it running for the whole session
device/freebox/fbx7hd/linux/gkiw-fbx-heartbeat.sh &

fastboot -s 2369662923 boot .bootloader/build-fbx7hd-linux/boot-linux.img
adb -s 2369662923 shell
```

The kernel is v7.3.6 built in its own worktree (`.kernel/fbx7hd-v7.3.6`), so
local changes other ports keep in `.kernel/v7.3.6` never leak in.
`build-linux.sh` options:

| Variable | Default | Meaning |
|---|---|---|
| `DTS_DEFINES` | `FBX_RPM_REGULATORS FBX_UFS FBX_PMICS FBX_I2C FBX_CPUFREQ FBX_BT` (+ `FBX_WIFI`/`FBX_GPU`/`FBX_VENUS` when FW is in `FBX_FW`) | optional DT blocks |
| `EXTRA_CMDLINE` | empty | appended to the kernel cmdline (`msm.separate_gpu_kms=1` auto-added with `FBX_GPU`) |
| `FBX_FW` | `~/tmp/firmware-fbx7hd` | Freebox firmware directory (`firmware/image/{mba.mbn,modem.*,wlanmdsp.mbn,bdwlan.bin,venus.*}`, `a540_zap.*`, `a530_*.fw`, `a540_gpmu.fw2`, or structured `/lib/firmware` tree) |
| `FBX_MSS_FW_DIR` | `qcom/apq8098/freebox` | firmware-name directory for `mba.mbn`/`modem.mdt` |
| `WIFI_ENV` | `~/.config/gkiw/wifi.env` | `WIFI_SSID`/`WIFI_PSK` -> wpa_supplicant.conf |

The image is an Android v0 boot image with the Android default load
addresses, so the 2ndstage puts the kernel at its own `kernel_addr_r`
(`0xf6400000`).  `fastboot boot` works; `fastboot stage` followed by
`fastboot oem uboot-cmd:bootm a0000000` is the same boot without the fastboot
pre-boot hook.

## Recovery loop (verified)

- The 2ndstage arms the APSS watchdog (`0x17817000`, 30 s) and keeps it armed
  across the handoff.  A bite is a warm reset: ABL boots the 2ndstage again
  and DDR is retained (the 2ndstage log and RAM contents survive).
- Linux binds `qcom,kpss-wdt` to that block; `init` owns `/dev/watchdog` and
  only pets it while the host stamps `/gkiw-heartbeat` over adb (the
  heartbeat script).  Losing the host reboots into the 2ndstage in ~15 s.
- `watchdog.open_timeout=60` stops the kernel from keeping the watchdog alive
  forever if init never opens it.
- A PSCI reset (Linux `reboot`, U-Boot `reset`) also returns to the 2ndstage,
  but it does **not** retain DDR.
- The PM8998 PON watchdog (`qcom,pm8916-wdt`, `/dev/watchdog1`, pretimeout IRQ
  `pm8916_wdt`, `RESET_TYPE_HARD`) is also enabled and owned by `init` as a
  120 s PMIC backstop alongside `kpss-wdt` (`/dev/watchdog0`).  Verified both
  the S1 pretimeout bark IRQ and a real S2 hard-reset bite (while keeping
  `kpss-wdt` petted): PM8998 cold-resets cleanly back into ABL -> 2ndstage
  fastboot.

Early-boot debugging without UART: the kernel log can be read straight from
RAM after a watchdog bite.  Build without `log_buf_len=` so `__log_buf` is
static, compute its physical address (`0xf6400000 + (__log_buf - _text)` from
`System.map`, `nokaslr`), and dump it with `fastboot oem pstore:<addr>:<size>`
in 8–16 KiB chunks (the 2ndstage only services its watchdog between
commands).

## Memory map

The `/reserved-memory` layout is the msm8998.dtsi one; it matches the map in
the 2ndstage DT.  Board additions:

| Region | Address | Size |
|---|---|---|
| ramoops | `0x89200000` | 1 MiB (same window as 2ndstage `gkiw-pstore`) |
| 2ndstage log | `0x89100000` | 128 KiB |
| init progress marker | `0x9c000000` | 4 KiB |
| fastboot buffer | `0xa0000000` | 128 MiB (2ndstage) |

## Storage

UFS (SK hynix H28S6D302BMR, 32 GB) works with the PM8998 RPM rails.
`sda4` = persist (ext4), `sda7` = `bank1` (2ndstage fbx image), `sda8` =
userdata (ext4), `sdh` = `fbx7hd_bank0_1.2` (stock rescue image; its kernel,
DTBs and rootfs are encrypted `SKRY` payloads).

## Status

Working:
- 8 CPUs with cpuidle, CPU DVFS (`qcom-cpufreq-hw` + `qcom-cpr3` + `qcom_spm`,
  `schedutil`, verified hardware scaling 300–1900.8 MHz on Silver and
  300–2361.6 MHz on Gold with closed-loop CPRh voltage scaling on SAW4),
  ARMv8 CPU PMU (`arm,armv8-pmuv3`, GIC PPI 6, 7 counters on CPUs 0–7, verified
  hardware counters + overflow sampling IRQs on both Silver and Gold clusters),
  SoC thermal zones (`tsens`, `thermal_zone0..18`);
- `qcom-socinfo` (`/sys/devices/soc0`: `Snapdragon`, `APQ8098`, `soc_id=319`,
  `revision=2.1`, `serial_number=2369662923`);
- USB2 peripheral (adb via FunctionFS), dual watchdogs with host heartbeat:
  APSS (`qcom,kpss-wdt`, `/dev/watchdog0`, warm reset preserving DDR) and
  PM8998 PON (`qcom,pm8916-wdt`, `/dev/watchdog1`, verified S1 pretimeout bark
  IRQ and S2 hard-reset bite recovering cleanly to 2ndstage fastboot);
- UFS (SK hynix `H28S6D302BMR`, `265.8 MB/s` read);
- PM8998 RPM regulators, PM8005 (`s1` at `752 mV`), SPMI/PON (`pm8941_pwrkey`);
- PM8998 RTC (`/dev/rtc0`), PM8998 VADC (`iio:device0`: `die_temp`, `xo_therm`,
  `msm_therm`, `quiet_therm`, `vph_pwr`, `vcoin`; `amux_thm2`/`3`/`4` are
  unpopulated on the SoM);
- PM8998 thermal sensors & alarms: `pm8998_temp` (`pm8998-thermal`, IRQ
  `temp-alarm`) and `pm8998_adc_tm` (`xo-thermal`, `msm-thermal`,
  `quiet-thermal`, IRQ `pm-adc-tm5`);
- Hardware crypto: ARMv8 Crypto Extensions (`aes`, `pmull`, `sha1`, `sha2`,
  `crc32`) via built-in `*-aes-ce` (`cbc`/`ctr`/`ecb`/`xts`/`ccm`/`gcm`),
  `sha{1,256,512}-lib`, `crc32{,c}-lib`, plus `AF_ALG` userspace crypto API
  (verified NIST vectors through `cbc-aes-ce`, `sha1-lib`, `sha256-lib`).
  (Upstream v7.3 marks `CRYPTO_DEV_QCE` `BROKEN` due to TZ races and lower
  throughput than ARMv8 CE; `qcom,prng-ee` has no TRNG support in `qcom-rng`,
  and UFS ICE on MSM8998 is v2.x while mainline `qcom-ice` requires v3+.)
- Adreno 540 GPU (`5000000.gpu` + `5040000.iommu` + `gpucc`, headless DRM
  `/dev/dri/renderD128` via `msm.separate_gpu_kms=1`): loads Freebox-signed
  `a540_zap.mdt`/`.b00..b02` via PAS into `gpu_mem` (`0x95600000`), plus
  `qcom/{a530_pm4.fw,a530_pfp.fw,a540_gpmu.fw2}`; `GPU_ID=540`, `CHIP_ID=0x5040001`,
  `GMEM=1024 KB`, `devfreq` `257–710 MHz`, verified real GPU PM4 `CP_MEM_WRITE`
  command submission + fence completion over SMMU.
- Venus video codec (`cc00000.video-codec` + `cd00000.iommu` + `mmcc`): loads
  Freebox-signed `venus.mdt`/`.b00..b04` via PAS into `venus_mem`
  (`0x93c00000`), registers `/dev/video0` (decoder: H264/HEVC/VP8/VP9/MPEG2/4/
  VC1/H263/XVID -> NV12/Q08C) and `/dev/video1` (encoder: NV12 ->
  H264/HEVC/VP8/MPEG4/H263).  Includes `0004-media-venus-fix-3xx-h264-enc-and-eos.patch`
  to guard the 4xx-only `H264_TRANSFORM_8X8` property on `HFI_VERSION_3XX` and
  pass `alloc_len = 1` (with `0xdeadb000 & dma_mask`) on `V4L2_{DEC,ENC}_CMD_STOP`
  so Venus 3xx's `addr + alloc_len - 1 >= addr` range check doesn't underflow.
  Verified full 320×240 H.264 hardware encode (High profile Annex-B) ->
  `V4L2_ENC_CMD_STOP` (`V4L2_BUF_FLAG_LAST`) -> H.264 hardware decode
  (`SOURCE_CHANGE` -> exact luma `Y=0xa8` NV12) -> `V4L2_DEC_CMD_STOP`
  (`V4L2_EVENT_EOS` + `V4L2_BUF_FLAG_LAST`) round-trip with zero session errors.
- WCN3990 WiFi (`remoteproc_mss` + `ath10k_snoc`, `wlan0`):
  `boot.sh` starts the built-in self-contained `rmtfs` (RAM-shadowed EFS from
  `modemst1`/`modemst2`/`fsg`/`fsc` over `/dev/qcom_rmtfs_mem1`) and
  `tqftpserv` (QRTR service `4096`, serving `/readonly/firmware/image/wlanmdsp.mbn`
  and `/readwrite/*`), then starts `4080000.remoteproc` (`mba.mbn` + `modem.mdt`
  from Freebox firmware).  In-kernel `qcom_pd_mapper` handles `msm/modem/wlan_pd`,
  `ath10k_snoc` loads Freebox's `bdwlan.bin` as `board.bin`, registers `wlan0`
  (`WLAN.HL.1.0-01202-QCAHLSWMTPLZ-1.221523.2`), and scans 5 GHz SSIDs cleanly
  alongside WCN3990 Bluetooth.
- WCN3990 Bluetooth (`blsp1_uart3` / `qcom,wcn3990-bt` / `hci_qca`, `hci0`):
  downloads `qca/crbtfw21.tlv` + `qca/crnv21.bin` (`.zst` supported via
  `CONFIG_FW_LOADER_COMPRESS_ZSTD`, copied from host `/lib/firmware/qca` when
  not in `FBX_FW`), `QCA SOC Version 0x40010214`, `ROM 0x201`, `3.2 Mbps` UART,
  verified live over-the-air BLE scan (`gkiw-bt uscan 5`).  Because `crnv21.bin`
  carries the default placeholder address (`39:90:21:64:07:00`), `btqca` sets
  `HCI_QUIRK_USE_BDADDR_PROPERTY` until a public BD address is supplied via DT
  `local-bd-address` or `MGMT_OP_SET_PUBLIC_ADDRESS`.
- GPIOs: `gpiochip0` (TLMM, 150), `gpiochip1` (PM8998, 26), `gpiochip2` (PM8005, 4);
- `qcom_stats` (`/sys/kernel/debug/qcom_stats/{vlow,vmin}`);
- BLSP I2C (PIO mode, all scan empty on the bare SoM):
  `blsp1_i2c4` (`c178000`), `blsp1_i2c5` (`c179000`), `blsp1_i2c6` (`c17a000`),
  `blsp2_i2c1` (`c1b5000`), `blsp2_i2c3` (`c1b7000`).
  (`blsp1_i2c2`/`3` and `blsp2_i2c4`/`5` hang at probe, likely TZ/DSP-owned;
  `blsp1_i2c1` and `blsp2_i2c6` use reserved GPIOs; `blsp2_i2c2` conflicts with
  `blsp2_uart1`.)

Not described yet: PCIe, display/HDMI, audio.
