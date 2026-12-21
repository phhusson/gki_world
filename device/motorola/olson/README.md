# Motorola Razr 2019 (`olson`)

Mainline Linux `6.18.67` bringup on `olson` (XT2000-2, `reteu`, SDM710 / `qcom,sdm670`).

## Verified Subsystems
- **Core / Boot**: 2ndstage U-Boot (`boot_b`), 8/8 CPUs online, 6 GiB RAM, `qcom-wdt` (host-pet daemon), USB/ADB (`gkiw-adbd`), UFS 2.0 (6 LUNs).
- **Displays & Touchscreens & Keys**: Inner BOE (`1080x2142`) + Outer BOE (`800x600`) via `msm_dpu` ([0002-drm-panel-olson-dual-boe.patch](linux/patches/0002-drm-panel-olson-dual-boe.patch)), `s6sy761` (`event3`), `Synaptics S3601R` (`event4`), `pm8941_pwrkey`/`resin`, Vol Up + `SW_LID` (`gpio-keys`).
- **GPU / Remoteprocs**: Adreno 616 + GMU + `a615_zap`, MPSS (`4080000.remoteproc`), ADSP (`remoteproc1`), `rmtfs`, `tqftpserv`.
- **WiFi / NFC**: `wlan0` (`ath10k_snoc`), `nfc0` (`st21nfca`).
- **Bluetooth (`wcn3990-bt` / `uart6` / `hci0`)**: `qup_uart6_default` pinmux matched to stock DTB (`gpio45`/`48` bias-disable, `gpio46` RTS pull-down, `gpio47` TX pull-up), `max-speed = <3200000>`. Loads `qca/crbtfw21.tlv` and `qca/crnv21.bin`. Verified `HCIDEVUP` (after `MGMT_OP_SET_PUBLIC_ADDRESS` because default NVM `bdaddr` `39:90:21:64:07:00` flags `HCI_UNCONFIGURED`) and live over-the-air inquiry scan.
- **Haptics (`aw869x_haptic@5a`, `i2c4`)**: Minimal in-kernel `FF_RUMBLE` driver ([0004-input-aw869x-haptic.patch](linux/patches/0004-input-aw869x-haptic.patch)), chip ID `0x91`, loads `aw869x_haptic.bin` (11184 bytes SRAM) via `request_firmware_nowait()` in probe. Verified mechanically via 400 Hz accelerometer delta (~2.4–2.8× Z baseline).
- **SAR & ToF Proximity (`i2c10`)**: Minimal in-kernel IIO drivers ([0005-iio-sx933x-stmvl53l1.patch](linux/patches/0005-iio-sx933x-stmvl53l1.patch)) with `vreg_l5b_2p96` and `vreg_l6b_3p3`.
  - `sx933x-sar 3-0028`: stock `semtech,reg-init` table applied, `in_proximity0..4_raw`.
  - `stmvl53l1-tof 3-0029`: `id=0xeacc`, 91-byte ST default config, `in_distance_raw` in mm.
- **Interconnect BWMON & Scaling**: `sdm670_bwmon_data` (`count_unit_kb = 64`) ([0006-soc-qcom-icc-bwmon-sdm670.patch](linux/patches/0006-soc-qcom-icc-bwmon-sdm670.patch)), `cpu_bwmon: pmu@1436400` with 11-entry OPP table (`381000`–`6881000` kBps). Verified IRQ firing and dynamic scaling under `dd` without MDP/USB bandwidth regression.
- **DVFS & Thermal**: `policy0` (`schedutil`, `300–1708.8 MHz`), `policy6` (`schedutil`, `300–2208.0 MHz` with SDM710 OPPs), `1d84000.ufshc` (`simple_ondemand`, `50/200 MHz`), `5000000.gpu` (`simple_ondemand`, `180–504 MHz`). Passive 95 °C cooling maps bound to `cpufreq-cpu0`, `cpufreq-cpu6`, and `devfreq-5000000.gpu` on all 6 SoC TSENS zones; 6 PM660 board thermistors exposed via `generic-adc-thermal`.
- **Audio Smart Amp**: `cs35l41` (`i2c-3 @ 0x40`) probes as Rev B0.
- **Video Codec (`venus`)**: `qcom,sdm845-venus-v2` (`aa00000.video-codec`) + `videocc` (`ab00000.clock-controller`) with `venus.mdt`/`venus.b00..b04` bundled from `/mnt/modem/image/` (documented in [firmware.yaml](firmware.yaml)). Verified 6/6 hardware H.264 & H.265 `128x128` `NV12` decodes via `gkiw-v4l2m2m-dec`.
- **Front Camera (`s5k5e9` + `cci` + `camss`)**: Samsung S5K5E9 (`5 MP`, `2592x1944`, chip ID `0x559b`, I2C `0x10` on `cci_i2c0`, `csiphy1` `clock-lanes = <7>; data-lanes = <0 1>;`, `cam_mclk1` 24 MHz on `gpio14`, reset `gpio9`, regulators on `pm660l_gpios 2/3` and `pm660_gpios 6`). Minimal in-kernel driver ([0008-media-i2c-s5k5e9.patch](linux/patches/0008-media-i2c-s5k5e9.patch)) with register tables extracted from `sunny_s5k5e9.bin`. Verified live `RAW10` capture via `s5k5e9` → `msm_csiphy1` → `msm_csid2` → `msm_vfe2_rdi0` → `/dev/video8` (`6314112` bytes/frame, `mean=34.84–34.88`, `std=49.17–49.22`, `99.75%` non-zero, `17` `vfe2` IRQs).
- **Rear Camera (`imx519` + `ak7371` + `cci` + `camss`)**: Sony IMX519 (`16 MP`, `4656x3496`, chip ID `0x0519`, I2C `0x1a` on `cci_i2c0`, `csiphy0` `clock-lanes = <7>; data-lanes = <0 1 2 3>;`, `cam_mclk2` 24 MHz on `gpio15`, reset `gpio7`, `camera_rear_vdig_ldo` on `pm660l_gpios 4`). Minimal in-kernel driver ([0009-media-i2c-imx519.patch](linux/patches/0009-media-i2c-imx519.patch)) with register tables extracted from `sunny_imx519.bin`. Verified live `RAW10` (`SRGGB10P`) capture via `imx519` → `msm_csiphy0` → `msm_csid0` → `msm_vfe0_rdi0` → `/dev/video0` (`20360704` bytes/frame, `fc=3->6`, `mean=28.64–28.81`, `std=42.70–43.44`, `98.67%` non-zero, `22` `vfe0` IRQs).
  - **VCM Actuator (`ak7371` @ `0x0c`)**: Upstream `ak7375` driver (`CONFIG_VIDEO_AK7375=y`, zero kernel patches) linked via `lens-focus = <&ak7371>` on `imx519` → `/dev/v4l-subdev20` (`ak7375 0-000c`, `id=0x09`). Verified `V4L2_CID_FOCUS_ABSOLUTE` (`0..4095`) register latching (`512`, `1024`, `2048`, `0`) while rear camera rails (`camera_rear_vdig_ldo`, `camera_vana_ldo`, `camera_vio_ldo`) are active; NACKs (`-ENXIO`) when opened standalone without the full rear camera power rails active.
- **Fingerprint / QSEECom (`fpc1020_tee` + `qcom_scm`)**:
  - Stock `dtbo-0.dtb` declares `fpc,fpc1020` with only `irq` (`gpio26`) and `reset` (`gpio91`, `fpc1020_reset_default`). Vendor module `fpc1020_mmi.ko` is built from `fpc1020_tee.c` (no SPI in AP driver). All SPI I/O, capture, and matching run inside Qualcomm TrustZone TA `fpctzappfingerprint.{mdt,b00..b07}` in `/mnt/modem/image/`.
  - Enabled mainline `qcom_scm` QSEECom (`version 0x1400000`) by adding `motorola,olson` to `qcom_scm_qseecom_allowlist[]`, exported `qcom_scm_qseecom_get_version()`, `qcom_scm_qseecom_app_start_buf()`, `qcom_scm_qseecom_app_send_buf()`, and `qcom_scm_qseecom_app_send_shm_buf()`, and added minimal `fpc1020_tee` GPIO/IRQ + `/dev/qseecom` miscdevice chardev (`GET_VERSION`, `APP_GET_ID`, `APP_LOAD`, `APP_SEND`, `APP_SEND_SHM`) in [0010-qcom-qseecom-fpc1020-tee.patch](linux/patches/0010-qcom-qseecom-fpc1020-tee.patch). Removed duplicate `qseecom_region@9e400000` in [board.dts](linux/board.dts).
  - **Verified live**: `fpc1020_tee` probes cleanly (`irq=123 val=0`, `hw_reset` pulses cleanly), `/dev/qseecom` exposes `QSEECom version: 0x1400000`, and **`fpctzappfingerprint` loads and drives the physical FPC1020 sensor end-to-end inside TrustZone**:
    - Packing (from disassembling `libQSEEComAPI.so`): `.mdt` + `.b00` + `.b01` + `.b02..` contiguously via [soc/qcom/qsee-pack.c](../../soc/qcom/qsee-pack.c), tracked in [firmware.yaml](firmware.yaml) (`mdt_len=7004`, `img_len=656641`).
    - Load: `qsee-pack /mnt/modem/image/fpctzappfingerprint --load /dev/qseecom` → `app_id=4 (res=0x0 type=0xee01)`.
    - **SHM buffer placement**: Staging `shm_buf` inside `qseecom_region` (`0x9f400000`, `MEMREMAP_WC`) instead of `qcom_tzmem_alloc()` eliminated flaky `rsp0=-3` errors (`12, 1` now succeeds deterministically every call).
    - **QUPV3 wrap 0 AHB clocks**: `gcc_qupv3_wrap_0_s_ahb_clk` and `gcc_qupv3_wrap_0_m_ahb_clk` (`8c0000.geniqup`) must be enabled before `sensor_command(0)` (`group=10 cmd=0`), otherwise TZ resets the SoC on the SPI access. `fpc_fpc1020` declares both clocks in [board.dts](linux/board.dts) and `fpc1020_tee` brackets `QSEECOM_IOC_APP_SEND_SHM` with `clk_bulk_prepare_enable()` / `clk_bulk_disable_unprepare()` so they stay gated when idle and work cleanly on cold boot.
    - Two-way `fpc_tac_transfer` (`req={shm_size, shm_phys}`, shared buffer `{group, cmd, status, len, data[]}`) via `QSEECOM_IOC_APP_SEND_SHM`:
      - **`get_build_info` (`group=12 cmd=1 arg16=0x400`)** → `ioctl=0 rsp0=0 shm_status=0`, returns **644 bytes** (`0x284`) of live TA build info (`86e41539e7a3b9f0d71d12fe97a0c7d4`, `fpc_bio=0dd8add84a9f1bbc8e1afc5b85588b4714bd325d`, `C:prodtestlib=123dae190db597874babf6d39f6dc98d987d0ab0`, ...).
      - **`sensor_command(0)` (`group=10 cmd=0`) & `sensor_command(5)` (`group=10 cmd=5`)** → `rsp0=0 shm_status=0`, drives the physical FPC1020 hardware (`irq_cnt` `98` → `187` → `188`, de-asserts `irq` `1` → `0`).
      - **`get_sensor_otp_info` (`group=10 cmd=6`)** → `rsp0=0 shm_status=0`, reads factory OTP (`hwid=0x0e12`, `lot='G3TT58'`, `date='2018-12-26'`).
      - **Live finger detection & capture** (`group=10 cmd=3` → `poll(/sys/devices/platform/fpc1020/irq)` → `group=10 cmd=4`): verified live (`irq=0 cnt=484` → `FINGER IRQ! irq=1 cnt=485` → `capture: status=0`, vs `status=1` with no finger).
      - **Biometric enrollment (`group=11`)**: mapped all `group=11` commands (`0` `begin_enroll`, `1` `enroll`, `2` `end_enroll`, `3` `identify`, `6` `load_empty_db`, `7` `get_ids`, `8` `delete_template`, `9` `set_active_group`, `10` `get_authenticator_id`). Verified live `set_active_group(0)` → `load_empty_db` → `begin_enroll` → full 16–19 sample tap/lift `enroll` loop down to `st=0 remaining=0` (including real partial-sample rejection `st=5`). `end_enroll` (`11, 2`) returns `st=-1` without a `keymaster64`-signed `hw_auth_token_t` passed via `(3, 3)` (key provisioned via `(3, 5)`).
      - **`keymaster64` (`app_id=1`, pre-loaded from `keymaster_b`)**: verified live over `/dev/qseecom` (`QSEECOM_IOC_APP_SEND`):
        - `0x200` → `rsp0=0, version=4`.
        - `get_hmac_sharing_parameters` (`0x20e`) → `status=0` (64-byte params).
        - `compute_shared_hmac` (`0x20f`) → `status=0` (shared HMAC initialized).
        - `KEYMASTER_GET_AUTH_TOKEN_KEY` (`0x205 arg1=2`) → `status=0, key_off=12, key_len=152`.
        - Handed encapsulated key to `fpctzappfingerprint` via `(3, 5)` (`QSEECOM_IOC_APP_SEND_SHM`) → `ioctl=0 rsp0=0 shm_status=0`.
      - **UFS RPMB listener bridge & `gatekeeper` (inside `keymaster64` `app_id=1`)**:
        - Added `qcom_scm_qseecom_listener_register()` (`TZ_OWNER_QSEE_OS=0x32, svc=2, cmd=1`), `TZ_OS_LISTENER_RESPONSE_HANDLER_ID` (`0x32, svc=2, cmd=3`), and `QSEECOM_IOC_LISTENER_REG`/`RECV`/`RESP` in [0010-qcom-qseecom-fpc1020-tee.patch](linux/patches/0010-qcom-qseecom-fpc1020-tee.patch) (listener buffer staged at `0x9f600000`).
        - Minimal userspace RPMB daemon (`rpmb-daemon`) services `0x101`/`0x102`/`0x103` directly against `/dev/bsg/0:0:0:49476` (`SG_IO` v4 `SECURITY_PROTOCOL_IN`/`OUT` `0xEC`).
        - Verified live: `gk.enroll (0x1001)` → `status=0` (58 B handle, 3 RPMB reads + 4 RPMB writes OK), `fpc.pre_enroll (3, 2)` → 64-bit challenge, `gk.verify (0x1002)` → `status=0` (69-byte hardware-signed `hw_auth_token_t`), `fpc.verify_hat (3, 3)` → **`rsp0=0 shm_status=0`**.
      - **Full end-to-end fingerprint enrollment & matching (`group=11`)**: verified live with `authorize_enroll()` → `begin_enroll (11, 0)` → 15/15 live samples (`remaining: 14 → 0`) → **`end_enroll (11, 2): st=0 fid=1566711113`** → **`get_ids (11, 7): st=0 count=1 fid[0]=1566711113`** → **`identify (11, 3): st=0 info=[93, 49, 4095, 0, 9]`**.
      - **Full hardware self-test (`FPC_TA_SENSORTEST_SELF_TEST`)**: `group=5 cmd=0` (`SELF_TEST_INIT`, `irq=0 cnt=188`), `group=5 cmd=1` (IRQ test: asserts hardware `irq=1 cnt=192`), `group=5 cmd=2` (`SELF_TEST_CLEANUP`: clears `irq=0 cnt=192`) — all return `rsp0=0 shm_status=0 shm+0x2c=0`.
      - `group=5 cmd=4` (`fpc_tee_sensortest_run_test`, IDs `1..6`) all execute cleanly (`ioctl=0 rsp0=0`).
      - `group=3 cmd=2` returns an 8-byte challenge nonce; `group=5 cmd=6` with zeroed payload faults the TA instance until reboot.
  - Note: mainline `drivers/tee/qcomtee/` requires SHMBridge, which `olson` reports as unsupported (`SHM Bridge not supported`).
- **Microphone / Audio Capture (`cs47l90` + SLIMbus + QDSP6)**:
  - `cs47l90@0` controlled over `spi8` (`spi@a80000`, `gpio65–68` `qup8`, `qup-core`/`qup-config`/`qup-memory` interconnects), `vreg_l13a_1p8` (`1.8 V`), reset `gpio78` active-low, IRQ `gpio54`, `mclk2` (`sleep_clk`). Probes as `CS47L90 silicon revision 1`.
  - Audio data over LPASS SLIMbus (`slim@62dc0000` / `slimbam@62d84000`, `1fa:6364:0:0` enumerated at `laddr=0x87`, CS47L90 TX ports `BIT(8) | BIT(9)` = `SLIMTX1/2`).
  - QDSP6 APR (`apr_audio_svc`: `q6core`, `q6afe`, `q6asm` with SMMU stream ID `0x1801` from stock DTB, `q6adm`/`q6routing`) + minimal machine driver ([0007-asoc-olson-madera.patch](linux/patches/0007-asoc-olson-madera.patch)).
  - Registers ALSA card `0` (`olson-madera`, `/dev/snd/pcmC0D0c`, 1,874 controls). Verified end-to-end with `Tone Generator 1` (`rms=23172.41`, full-scale sine) and live HPF analog mic capture at 48 kHz / 2 ch / S16_LE (`IN1L` `ac_rms=16.09`, `IN1R` `ac_rms=7.13`, `IN2L` `ac_rms=6.90`, `IN2R` `ac_rms=17.09`).

## Sensors (ADSP / Qualcomm SEE)

All motion/environment sensors on `olson` live on the ADSP (`remoteproc1`) and use Qualcomm SEE (`SNS_CLIENT_SVC` `400:1` over QRTR), not legacy `SNS_SMGR`/`SNS_REG2`.

This setup uses a pure in-kernel IIO driver (`qcom_ssc`, exported as [0003-iio-qcom-ssc.patch](linux/patches/0003-iio-qcom-ssc.patch)) plus a static `hexagonrpcd` binary (no `udev`, `glib`, or `libssc` dependency).

### Standard Qualcomm SEE Wire Protocol Notes
These details are standard across Qualcomm SEE (`sns_std.proto` / `sns_client.proto` on SDM845/SDM670/SDM710/SM8x50+):
- `sns_client_request_msg.msg_id` is `fixed32` (protobuf wire type `5`).
- `sns_std_request.payload` (`SscClientRequestBody.msg`) is protobuf **field `2`** (field `1` is `batching`, field `3` is `is_passive`).
- Indications arrive on QMI message ID `0x0021` (`SNS_CLIENT_REPORT_IND_V01`; some versions also use `0x0022`).
- Standard measurement events (`accel`, `gyro`, `mag`, `ambient_light`) use `event.msg_id = 1025` (`0x0401`) with unpacked repeated `float` fields (`0x0d <f32> ...`).

### Device-Specific Details for `olson`
1. **Persist registry layout**: `olson`'s `/vendor/etc/sensors/sns_reg_config` reads `hw_device` (`olson`), `hw_rev` (`0xC000`), and `hw_revision` (`pvt`) directly from `/mnt/vendor/persist/sensors/registry/` (the parent directory of `registry/`). Upstream `hexagonrpcd`'s `rpcd_builder.c` only maps `registry/registry/`, so the bundled binary maps `/mnt/vendor/persist/sensors/registry` directly to `/tmp/hrpc/sensors/registry` (pointing to `/mnt/persist/sensors/registry` on `sdb2`).
2. **ADSP FastRPC node**: `olson` hosts SEE on `adsp` (`/dev/fastrpc-adsp`) rather than `sdsp`/SLPI (`/dev/fastrpc-sdsp`).
3. **Startup attach race**: [boot.sh](linux/boot.sh) retries `hexagonrpcd -f /dev/fastrpc-adsp -d adsp -s -R /tmp/hrpc` after a short delay to avoid the transient `Operation not permitted` race right after `/dev/fastrpc-adsp` appears.
4. **Proximity / vendor payloads**: While standard accel/gyro/mag/light events use `msg_id 1025` with `repeated float` data, proximity (`769` / `0x0301`) and vendor payloads can vary across devices and firmware versions.

### Verified IIO Devices on Live Hardware
- `qcom-ssc-accel` (`lsm6dsm_0`): `in_accel_{x,y,z}_raw` (m/s²)
- `qcom-ssc-gyro` (`lsm6dsm_0`): `in_anglvel_{x,y,z}_raw` (rad/s)
- `qcom-ssc-mag` (`ak0991x_0`): `in_magn_{x,y,z}_raw` (µT)
- `qcom-ssc-light` (`tmd2725_0/1`): `in_illuminance_raw` (lux)
- `qcom-ssc-prox` (`tmd2725_0/1`): `in_proximity_raw`
