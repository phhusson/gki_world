# F(x)tec Pro1 Linux

This layer supplies the board opt-in for the mainline `msm8998-fxtec-pro1`
device tree, the development config fragment, and the host-side recovery loop
used to test Linux on the Pro1 without manual power cycles.

## Device tree

The upstream `msm8998-fxtec-pro1.dts` is the base.  The device patch
(`patches/0001-...-bringup.patch`) makes these board-specific changes:

- disables the full CoreSight topology (`etf`, `etm1..8`, `etr`,
  `funnel1..5`, `replicator1`, `stm`); the upstream topology hangs this
  board at `late_initcall`;
- enables USB3 SuperSpeed + USB2 dual-role Type-C OTG (`0010-...-typec-otg.patch`,
  `0011-...-usb3-superspeed.patch`) with `pmi8998_charger` driving the role
  switch and 5 V VBUS boost (`soc/qcom/msm8998/linux/patches/0018-...`);
- adds the AP watchdog at `17817000.watchdog`;
- moves ramoops to `0xfc000000` and reserves the harness marker page and
  the second-stage console log;
- adds the PM8998 PON watchdog child, so Linux takes over the backstop
  U-Boot arms before the handoff;
- enables `blsp1_i2c6` (`c17a000`) with the NXP NCI controller (`0x28`) and
  the AW9523B key expander (`0x58`), and keeps `blsp2_i2c1` (`c1b5000`)
  with the Goodix GT9286 touchscreen (`0x14`);
- wires up Display (`&mdss` with `resets = <&mmcc MDSS_BCR>`, `&mdss_dsi0`,
  `&mdss_dsi0_phy`, `disp_vci_vreg` on GPIO 62, PMI8998 `&lab`/`&ibb`, and
  the BOE BF060Y8M-AJ0 1080×2160 video-mode AMOLED panel on DSI0);
- enables Adreno 540 GPU (`&gpucc`, `&adreno_smmu`, `&adreno_gpu`) with
  the Pro1-signed `qcom/msm8998/fxtec/a540_zap.mbn` zap shader in
  `zap_shader_region` (`0xf6400000`);
- adds Audio / Microphone (`&lpass_q6_smmu`, `slimbam` at `0x17184000`,
  `slim` at `0x171c0000`, `wcd9340` / `wcd9340_ifd` with `MCLK` routed to
  `DMIC0`/`DMIC1`/`DMIC2`/`DMIC4` and `AMIC2`, APR v2 under
  `&remoteproc_adsp/glink-edge` with `q6core`/`q6afe`/`q6asm`/`q6adm`, and
  `sound` using `qcom,apq8096-sndcard`);
- enables PM8998 VADC board thermistors (`xo_therm`, `msm_therm`,
  `quiet_therm`, `vph_pwr`) and `pm8998_adc_tm` thermal zones (`xo-thermal`,
  `msm-thermal`, `quiet-thermal`), adds `#cooling-cells = <2>` on
  `&adreno_gpu`, and connects cooling maps (`cpu0..3-thermal` → `cpufreq-cpu0`,
  `cpu4..7-thermal` → `cpufreq-cpu4`, `gpu-{bottom,top}-thermal` →
  `devfreq-5000000.gpu`, and `pm8998-thermal` → both clusters).

The SoC layer also carries MSM8998 display and audio fixes:

- `0005-iommu-arm-smmu-qcom-add-msm8998-mdss.patch`: adds `qcom,msm8998-mdss`
  to `qcom_smmu_client_of_match[]` so `mmss_smmu` uses an identity default
  domain instead of attaching an empty DMA domain while bootloader
  continuous splash is still scanning out;
- `0006-clk-qcom-mmcc-msm8998-add-byte-intf-div-clks.patch`: adds the missing
  `mdss_byte{0,1}_intf_div_clk` 2-bit CDIV dividers (`0x237c`/`0x2380`) so
  `dsi_link_clk_set_rate_6g()` setting `byte_intf_clk = byte_clk / 2` for
  the 10nm PHY does not halve `byte0_clk_src` and the DSI PLL (which
  otherwise drops refresh rate to ~30.5 Hz);
- `0007-soc-qcom-pd-mapper-add-msm8998-adsp.patch`: adds `&adsp_audio_pd`/
  `&adsp_root_pd` (`instance_id = 74`, matching `adspua.jsn`/`adspr.jsn`) and
  `&slpi_root_pd`/`&slpi_sensor_pd` (`instance_id = 90`, matching
  `slpir.jsn`/`slpius.jsn`) to `msm8998_domains[]` so `avs/audio` resolves
  and ADSP/SLPI services register;
- `0008-asoc-qcom-apq8096-fix-slim-rx-ports.patch`: sets `SLIM_MAX_RX_PORTS`
  from `16` to `13` to match `rx_ch` and `WCD934X_RX_MAX` so
  `wcd934x_set_channel_map()` succeeds and initializes `tx_chs[]`/`rx_chs[]`.

The CPRh/OSM cpufreq nodes are enabled (`qcom-cpufreq-hw` + `qcom-cpr3` +
`qcom_spm` for L2 SAW4 AVS).

The SMB1381 parallel charger (`0x08` on `blsp2_i2c1`) is monitored read-only
via `0008-power-supply-add-qcom-smb138x.patch`.

## Build

```sh
device/fxtec/pro1/linux/build-linux.sh
# -> .bootloader/build-msm8998-linux/Image
#    .bootloader/build-msm8998-linux/msm8998-fxtec-pro1.dtb
#    .bootloader/build-msm8998-linux/boot-linux.img
```

The script builds in its own worktree (`.kernel/pro1-6.18`, from
`.kernel/linux-6.18.y`, or `KERNEL=/path/to/linux`).  It applies the shared
`soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch` plus
the SoC and device patches idempotently, copies
`global/drivers/iio/common/qcom_smgr` and
`global/drivers/interconnect/qcom/msm8998/msm8998.c` in-tree, builds the 8
out-of-tree `.ko` modules (`qseecom.ko` + 7 Pro1 drivers from
`global/drivers/`), merges the config fragments, builds the kernel and DTB,
and packages a self-contained `boot-linux.img` with `gkiw-adbd`, `rmtfs`,
`tqftpserv`, `/lib/modules/*.ko` (auto-loaded by `boot.sh`), and the
WCN3990/MSS firmware from `.bootloader/pro1-initramfs.cpio.gz`.

## Recovery loop

The loop has four parts:

1. **U-Boot 0118** leaves the PM8998 PON watchdog armed for 90 s across the
   Linux handoff (`soc/qcom/msm8998/harness/patches/0118-*`).  A kernel that
   hangs before its watchdog driver still resets the SoC.
2. **Linux** probes `qcom-pon` and `pm8916_wdt`; because
   `WATCHDOG_HANDLE_BOOT_ENABLED` is set, the watchdog core keeps petting the
   PMIC backstop until userspace opens the device.
3. **init** owns `/dev/watchdog`, waits up to 60 s for the first host
   heartbeat, then reboots if heartbeats stop for 10 s
   (`global/harness/linux/init.c`).
4. **gkiw-recover** watches the phone's USB state and automatically boots the
   newest image from U-Boot, reinstalls U-Boot from ABL when needed, and
   resets EDL with `qdl reset` (`global/tools/gkiw-recover`).

Run the host daemon for the whole development session:

```sh
global/tools/gkiw-recover --uboot .bootloader/build-msm8998/gkiw-2ndstage-pro1.img \
    --image /home/phh/tmp-build/pro1/pro1-wifi2.img
```

It also pets the heartbeat ACM while a Linux session is up.  A deliberate
pre-driver hang now returns through EDL/ABL/U-Boot and relaunches the image
without touching the phone.

## Hardware status

Working:

- UFS, USB ACM console + heartbeat, AP watchdog, PM8998 PON watchdog;
- SD card (`c0a4900.mmc` / `sdhci_msm`, CD `gpio95`): verified live
  `mmcblk0` (`NCard 58.2 GiB`, `p1`) at full UHS-I SDR104 (`200 MHz`,
  4-bit, `1.80 V`), `45.8 MB/s` sustained non-destructive read with zero
  errors;
- CPU DVFS (`qcom-cpufreq-hw` + `qcom-cpr3` + `qcom_spm`, `schedutil`,
  verified hardware scaling 300–1900.8 MHz on Silver and 300–2361.6 MHz on
  Gold with closed-loop CPRh voltage scaling on SAW4);
- Goodix GT9286 touchscreen (input device registered);
- NXP NCI NFC (`/dev/nfc0`, `nxp-nci_i2c` bound);
- AW9523B pinctrl/GPIO expander (`0x58` bound, `gpio-ranges = <&aw9523 0 0 16>`)
  and QWERTY keyboard (`matrix-keypad`, `CONFIG_KEYBOARD_MATRIX=y`, 8×8
  matrix `P0_0..7` rows / `P1_0..7` cols, 61-key `linux,keymap` from stock
  `aw9523b.c`): verified live `EV_KEY` press/release events (`KEY_A=30`,
  `KEY_Q=16`, `KEY_ENTER=28`) alongside `Keyboard extra keys`
  (`KEY_RIGHTSHIFT=54`), `Hall sensors` (`SW_KEYPAD_SLIDE` on `tlmm 124`,
  verified `low` closed → `high` open), and `keyboard-leds`
  (`white:kbd_backlight`, `yellow:capslock`);
- I2C inventory: `c179000` empty, `c17a000` NFC + AW9523B, `c1b5000`
  SMB1381 (`0x08`, `qcom-smb138x`) + Goodix (`0x14`);
- QMI over QRTR (`CONFIG_QRTR` + `CONFIG_QRTR_SMD`) — the Q6V5 and ath10k
  QMI handle errors are gone;
- MSS, ADSP and SLPI boot from the monolithic
  `qcom/msm8998/fxtec/*.mbn` firmware exposed through `/lib/firmware` (the
  stock `/dev/sde5/image` `.mdt`/`.b*` files remain as a fallback); the ADSP
  SLIMbus, DIAG, EFS, voice and network services are visible over QRTR;
- FastRPC/rfsa: `adsprpcd`, `rmtfs`, `diag-router`, `libqrtr` and the FastRPC
  userspace libraries are in the initramfs; `/dev/fastrpc-adsp` exists;
- WCN3990 WiFi (`remoteproc_mss` + `ath10k_snoc` + `anoc2_smmu`, `wlan0`):
  enabling `CONFIG_ARM_SMMU` (plus `CONFIG_MSM_GPUCC_8998`/`CONFIG_MSM_MMCC_8998`
  so all three SMMUs `16c0000`/`5040000`/`cd00000` probe cleanly),
  `CONFIG_QCOM_PD_MAPPER` (`msm/modem/wlan_pd`), `tqftpserv` (QRTR service
  `4096` serving `/readonly/firmware/image/wlanmdsp.mbn`), `diag-router`
  (from `device/freebox/fbx7hd/linux/diag-router.c`, preventing the ~3–8 s
  `DOG_HB` starvation crash on `wlan0` up), signed `regulatory.db(.p7s)`,
  and keeping `msm8998.dtsi`'s `qcom,no-msa-ready-indicator` on `&wifi`
  brings up `WLAN.HL.1.0-01521-QCAHLSWMTPLZ-1` and `wlan0`; verified live
  5 GHz WPA2 association (`SFR_E908`, `5180 MHz`, `alpha2=FR`,
  `PTK=CCMP GTK=CCMP`), DHCP lease (`192.168.1.149/24`), `ping` to gateway
  (0% loss, `13.6–19.8 ms`), and WiFi ADB (`gkiw-adbd --tcp 5555`) past
  `249 s` uptime with zero `DOG_HB`, `err_qdi`, or SMMU faults.
- Modem QMI & GNSS (`4080000.remoteproc`, QRTR node `0`): verified live
  responses from `DMS` (`0x02`, `"QUALCOMM INCORPORATED"`,
  `8998.AT.2.0.c4-01010-1911281020`, `LPM` mode), `UIM` (`0x0b`, 2 absent
  SIM slots), `NAS` (`0x03`, not registered), `WDS` (`0x01`, disconnected),
  and `QMI_LOC` (`0x10`, port `77`): `REG_EVENTS` + `START` brings the
  GNSS engine to `ENGINE_STATE: 1` and streams live `$GPGGA`/`$GPVTG`/
  `$GPRMC`/`$GPGSA` NMEA sentences at 1 Hz (`eng=1 nmea=37 pos=9` over 10 s
  indoors, clean `STOP`).
- IPA v3.1 (`ipa@1e40000`, `qcom,msm8998-ipa`, `CONFIG_QCOM_IPA=y`,
  `soc/qcom/msm8998/linux/patches/0014-arm64-dts-qcom-msm8998-ipa.patch`):
  binds to `anoc2_smmu` (IOMMU group 0), `RPM_SMD_IPA_CLK`, SMD-RPM
  interconnects (`memory`/`imem`/`config`), and `smp2p-mpss` entries;
  verified live: `IPA driver initialized`, `received modem starting/running
  event`, IRQs `147` (`ipa`), `149` (`ipa-clock-query`), `150`
  (`ipa-setup-ready`), and active `interconnect_summary` votes (`avg=80000
  peak=640000` on `memory`/`imem`, `peak=80000` on `config`).  No
  `ipa-setup-ready` IRQ or `rmnet_ipa0` netdev yet (modem remains in LPM
  with no SIM and no `ipa_fws.*` blob present on `/mnt/modem/image/`).
- Unused `1c00000.pcie` / `pcie_phy` disabled in `msm8998-fxtec-pro1.dts`
  (clears `vdda`/`vddpe-3v3` dummy regulator warnings).
- Modem RF/online mode (`QMI_DMS` `SET_OP_MODE`): transitions cleanly from
  `0x05` (LPM) to `0x00` (Online), then hard-resets back to 2ndstage
  fastboot ~1–2 s later with no `console-ramoops-0` (no SIM).
- HW RNG (`qrng@793000`): `gcc_prng_ahb_clk` is gated off at boot
  (`0x00152004 = 0x808a1980`, `BIT(13)=0`; `0x00134004 = 0x00000000`), and
  upstream `drivers/char/hw_random/qcom-rng.c` sets `.hwrng_support = false`
  for `qcom,prng` and `qcom,prng-ee` in v7.3.6 (only `qcom,trng` registers
  an `hwrng`).
- NoC QoS MMIO (`qnoc-msm8998`, `0020-interconnect-qcom-msm8998-qos-mmio.patch`):
  - **Enabled & verified live** across **4/5** QoS fabrics (17 ports):
    - `bimc` (`reg = <0x01008300 0xfd00>`, `qos_offset = -0x300` to avoid
      overlapping `cpu_bwmon` at `0x01008000–0x010082ff`): `mas_gnoc_bimc`
      (port 0, `fixed`, `prio_level=0`, `0x01008300 = 0x010f0001`),
      `mas_oxili` (port 1, `bypass`, `0x0100c300 = 0x030f0000`),
      `mas_mnoc_bimc` (port 2, `bypass`, `0x01010300 = 0xff0f0000`).
      (`mas_snoc_bimc` port 3 at `0x01014300` is RPM-owned and crashes on
      AP read.)
    - `snoc` (`reg = <0x01620000 0x40000>`, `qos_offset = 0x5000`; port 0
      at `0x01625000` does not exist): `mas_qdss_bam` (port 1),
      `mas_qdss_etr` (port 2), and `mas_hmss` (port 3) programmed `fixed`
      (`prio=0x5`, `mode=0x0`).
    - `a1noc` (`reg = <0x01669000 0x3000>`, narrowed to avoid
      `1680000.iommu`, with `ufs_axi`/`aggre1_ufs_axi`/`aggre1_usb3_axi`
      `intf_clocks`): `mas_ufs` (port 0), `mas_pcie_0` (port 1), and
      `mas_usb3` (port 2) programmed `fixed` (`prio=0x5`, `mode=0x0`).
    - `mnoc` (`reg = <0x01744000 0x8000>`, with `mnoc_ahb` `intf_clock`):
      `mas_rotator` (port 0), `mas_mdp_p0` (port 1), `mas_mdp_p1` (port 2),
      `mas_venus` (ports 3+4), `mas_cpp` (port 5), `mas_vfe` (port 6),
      and `mas_jpeg` (port 7) programmed `bypass` (`mode=0x2`).
    - Zero `qnoc` / `qcom-bwmon` errors, `INT_MAX = 0`, and `wlan0`
      connects cleanly.
  - **Deferred**: `a2noc` port 1 (`mas_ipa`, `0x01706008`) crashes on
    probe even with `RPM_SMD_IPA_CLK` enabled (needs IPA power domain /
    clock dependency).
- Idle power & USB inhibit:
  - Baseline USB-inhibited discharge (`echo 0 > pmi8998-charger/status`,
    setting `USBIN_SUSPEND_BIT` in `USBIN_CMD_IL`):
    - **Screen ON**: **`268.6–286.1 mA` @ `4.216 V` (`1.13–1.21 W`)**
      (floating on USB: `-5.4 mA` @ `4.245 V`).
    - **Screen BLANKED** (`echo 0 > backlight/brightness` + `echo 4 >
      fb0/blank`; `display-subsystem`, `display-controller`, `dsi` all
      `suspended`, `mx` and `cx` drop to `off-0`): **`154.3–159.2 mA` @
      `4.228–4.229 V` (`0.65–0.67 W`)** before `c4` spikes to
      `1.50–1.57 GHz` (`249–267 mA`), settling back down (`206.5 mA` at
      `t=5` as `c0`/`c4` return to `300 MHz`).
  - `cpuidle` spends >88% in deepest states (`cpu0` `cpu-sleep-0-1`:
    `10.37 s`, `cpu4` `cpu-sleep-1-1`: `10.04 s`).
  - Dropped `clk_ignore_unused pd_ignore_unused` from `build-linux.sh`
    (verified clean boot on `/tmp/pro1-pm.img`).
  - Fixed Venus probe-failure clock/PM leak (`0015-media-venus-fix-probe-pm-runtime-leak.patch`):
    gated off all `video_*` clocks (`video_axi_clk` `406 MHz`,
    `video_maxi_clk` `200 MHz`, `video_ahb_clk` `40 MHz`,
    `video_core_clk` `19.2 MHz`); `axi_clk_src` and `gcc_mmss_gpll0_clk`
    dropped `en=3 → en=2`, `ahb_clk_src` dropped `en=4 → en=3`.
  - Wired `.sync_state = icc_sync_state` on `qnoc-msm8998`
    (`0012-interconnect-qcom-add-msm8998.patch`): drops all 29 `INT_MAX`
    (`2147483647`) boot-floor nodes to `0` once all 7 fabrics reach
    `state_synced: 1`.  Two pieces were required so `4080000.remoteproc`
    (`mpss`) and `wlanmdsp.mbn` stay healthy:
    1. `0019-remoteproc-qcom-q6v5-mss-add-icc.patch` +
       `device/fxtec/pro1/linux/patches/0012-...-mss-icc.patch`: vote
       `40000 / 160000` kBps on `cfg` (`apps_proc → slv_mss_cfg`) and `imem`
       (`apps_proc → slv_imem`) across `q6v5_start()`/`q6v5_stop()`.
    2. Leave `msm8998_bimc.bus_clk_desc` unset: scaling `bimc_clk`
       (`QCOM_SMD_RPM_MEM_CLK`) down from boot rate to `312.5 MHz` during
       `icc_sync_state()` hard-resets the SoC the instant `wlanmdsp.mbn`
       starts on MSS.  `a1noc`, `a2noc`, `mnoc`, `snoc`, and `cnoc` all
       scale normally.
    Verified live on Pro1: `INT_MAX` count `0`, `4080000.remoteproc` boots
    in `1.26 s`, `wlanmdsp.mbn` loads cleanly, and `wlan0` connects.
  - Verified via `clk_enable_count` that blanking gates `mdss_axi_clk`,
    `mdss_mdp_clk`, `mdss_ahb_clk`, `bimc_smmu_axi_clk`,
    `bimc_smmu_ahb_clk`, and `mnoc_ahb_clk` all to **`en=0`** (reading
    `clk_summary` itself briefly resumes them via `clk_pm_runtime_get()`).
  - Blanked idle floor with both CPU clusters capped at `300 MHz`
    (`scaling_max_freq=300000`): **`151.9–168.5 mA` @ `4.225–4.227 V`
    (`0.64–0.71 W`)** (post-boot kworker bursts up to `189–293 mA` before
    settling); uncapped on `/tmp/pro1-venus-icc.img` (with `venus.mdt`,
    all **7/7** NoC fabrics and **3/3** clock controllers natively
    `state_synced: 1`, `INT_MAX` count `0`): **`186.0 mA` @ `4.225 V`
    (`0.79 W`)**.
  - **Settled blanked USB-inhibited idle over WiFi ADB**
    (`/tmp/pro1-nosync-wifi.img`, `venus.mdt` + `0017`, `0016` removed,
    `wlan0` connected, all 3 remoteprocs running, `pet-wdt` every 1 s):
    after the post-boot burst subsided (`s=10–30 s`), uncapped idle settled
    at **`117.2–118.2 mA` @ `4.229–4.230 V` (`0.496–0.500 W`)**; capped at
    `300 MHz`, **`115.7 mA` @ `4.228 V` (`0.489 W`)**.
  - Fixed `1e40000.ipa` idle hold (`0017-net-ipa-release-uc-power-on-modem-running.patch`):
    `ipa_uc_power()` took a proxy `pm_runtime_get_sync()` on
    `QCOM_SSR_BEFORE_POWERUP` and only dropped it on
    `IPA_UC_RESPONSE_INIT_COMPLETED`; releasing it via
    `ipa_uc_power_release()` on `QCOM_SSR_AFTER_POWERUP` /
    `QCOM_SSR_BEFORE_SHUTDOWN` when `!ipa->setup_complete` lets
    `1e40000.ipa` suspend cleanly (**`runtime_status=suspended`**,
    **`ipa_clk clk_enable_count=0`**).
  - System suspend (`/sys/power/state`: `freeze mem disk`,
    `mem_sleep`: `[s2idle]`): `echo freeze > /sys/power/state` with
    `rtc0/wakealarm=+2` on `/tmp/pro1-ipa-fix.img` enters and exits
    cleanly (`PM: suspend exit` at `10.026 s`).  With `0017` applied, the
    post-resume `4080000.remoteproc` crash and `qcom_icc_rpm_smd_send`
    `-110` timeout are both gone (the modem only reports `fatal error`
    during `gkiw-wdt`'s later `15.093 s` shutdown).
  - Note: `/sys/kernel/debug/clk/clk_summary` reads cleanly (`588` lines)
    while blanked; the earlier SError in `clk_is_enabled_regmap` occurred
    during `gkiw-wdt` shutdown (`arm-smmu` disabling / `q6v5-mss` fatal
    error).
- `cpuidle` & devfreq: verified all 3 idle states active (`WFI`,
  `cpu-sleep-0-0`, `cpu-sleep-0-1`), `1da4000.ufshc` devfreq (`50–200 MHz`),
  and `5000000.gpu` devfreq (`257–710 MHz`).
- Interconnect (`qnoc-msm8998`, SMD-RPM, `CONFIG_INTERCONNECT_QCOM_MSM8998=y`):
  extracted all 107 nodes across 7 fabrics (`a1noc`, `a2noc`, `bimc`, `cnoc`,
  `gnoc`, `mnoc`, `snoc`) from stock `ad-hoc-bus` DTS into
  `drivers/interconnect/qcom/msm8998.c` and
  `include/dt-bindings/interconnect/qcom,msm8998.h` (globally unique node
  IDs, `.keep_alive = true`, `NOC_QOS_MODE_INVALID` with no QoS MMIO yet).
  Wired consumers `ufshc`, `adreno_gpu`, `usb3`, `mdss_mdp`, and `venus` in
  `msm8998.dtsi`; verified live in
  `/sys/kernel/debug/interconnect/interconnect_summary` with zero errors
  (`c901000.display-controller`: `avg=346581 peak=800000` on `mdp0`/`mdp1` →
  `slv_ebi`; `a8f8800.usb`: `avg=240000 peak=700000` on `usb-ddr` and
  `peak=40000` on `apps-usb`).
- CPU bandwidth monitor (`cpu_bwmon`, `qcom,msm8998-bwmon`,
  `CONFIG_QCOM_ICC_BWMON=y`, `soc/qcom/msm8998/linux/patches/0013-*`):
  monitors `1008000.pmu` (`GIC_SPI 183`, 12-level OPP table
  `762000..13763000 kB/s`) and votes dynamically on `apps_proc` → `slv_ebi`
  (verified live: IRQ `137` firing, `2288000 KB/s` vote in
  `interconnect_summary`).
- WCN3990 Bluetooth (`blsp1_uart3` / `qcom,wcn3990-bt` / `hci_qca`, `hci0`):
  downloads `qca/crbtfw21.tlv` + `qca/crnv21.bin` (`.zst` supported via
  `CONFIG_FW_LOADER_COMPRESS_ZSTD`), `QCA SOC Version 0x40010214`,
  `ROM 0x201`, `3.2 Mbps` UART; verified live over-the-air BLE scan
  (`gkiw-bt uscan 5`) running alongside `wlan0`.
- Display (`qcom,msm8998-mdss` / DPU1 3.0 + DSI0 10nm PHY + BOE BF060Y8M-AJ0
  / SW43404 1080×2160 AMOLED + PMI8998 LAB/IBB + `disp_vci_vreg` GPIO 62):
  `/dev/dri/card0`, `/dev/fb0` (`1080x2160` 32bpp `msmdrmfb` + `fbcon`),
  `card0-DSI-1` `connected`/`enabled`, full 60 Hz scanout (`dsi0_pll_bit_clk`
  991.6 MHz, `mdss_byte0_clk` 123.95 MHz, `mdss_byte0_intf_clk` 61.98 MHz,
  `mdss_pclk0_clk` 165.27 MHz, verified `INTF_1` frame counter advancing at
  ~61 fps with zero underruns and zero SMMU faults), RGBW color bar test
  drawn to `/dev/fb0`, and MIPI DCS backlight writes
  (`/sys/class/backlight/c994000.dsi.0/brightness`, 0..255) verified
  alongside `wlan0` and `hci0`.  (Note: reading `actual_brightness` issues a
  video-mode DSI BTA read which times out on this panel; write `brightness`
  directly.)
- Adreno 540 GPU (`5000000.gpu` / `5040000.iommu` / `gpucc` / `a540_zap.mbn`
  in `zap_shader_region` `0xf6400000`, plus `qcom/{a530_pm4.fw,a530_pfp.fw,
  a540_gpmu.fw2}`): bound to `msm_dpu`, ringbuffer initialized (`rptr=wptr=19`,
  `rbbm-status=0x1`), devfreq `257–710 MHz` (`simple_ondemand`), verified via
  `DRM_IOCTL_MSM_GET_PARAM` on `/dev/dri/renderD128` (`GPU_ID=540`,
  `CHIP_ID=0x5040001`, `MAX_FREQ=710000097`, live `TIMESTAMP`), 0 SMMU faults
  and 0 GPU errors alongside Display, `wlan0`, and `hci0`.
- Microphone (`adsp` + `apr_audio_svc` + `lpass_q6_smmu` + `slim-ngd@171c0000`
  + `wcd934x` chip id `0x108` minor `0x1` + `qcom,apq8096-sndcard`): sound card
  `0 [fxtecpro1]` registers `/dev/snd/controlC0` and `/dev/snd/pcmC0D0c`.
  Verified live 48 kHz `S16_LE` stereo PCM capture (period size multiple of
  480 frames, e.g. 960) via `CDC_IF TX{0,1} MUX = DEC{0,1}`,
  `AIF1_CAP Mixer SLIM TX{0,1} = 1`, `MultiMedia1 Mixer SLIMBUS_0_TX = 1`,
  and `ln_bb_clk2` active (`19.2 MHz`):
  - `DMIC0`/`DMIC1` (`MIC BIAS1`): `min=-51 max=537 rms=62.52 nonzero=46199/48000`
  - `DMIC4`/`DMIC5` (`MIC BIAS4`): `min=-297 max=619 rms=71.92 nonzero=46643/48000`
  - `DMIC2`/`DMIC3` (`MIC BIAS3`): quiet (`min=0 max=1 rms=0.03 nonzero=49/48000`)
  Zero SMMU faults and zero underruns alongside Display, Adreno 540, and `hci0`.
- Speakers / Audio playback (`qcom,sdm845-sndcard` + `qcom,soundwire-v1.3.0`
  `swm@c85` + `wcd9340-gpio@42` + dual `wsa881x` `speaker@0,1`/`@0,2`,
  `CONFIG_SOUNDWIRE_QCOM=y`, `CONFIG_REGMAP_SOUNDWIRE=y`,
  `CONFIG_GPIO_WCD934X=y`, `CONFIG_GPIO_SHARED_PROXY=y`,
  `CONFIG_SND_SOC_WSA881X=y`, `CONFIG_SND_SOC_QCOM_SDW=y`,
  `CONFIG_SND_SOC_SDM845=y`, `qcom,dout-ports = <6>`, `qcom,din-ports = <6>`):
  both SoundWire speakers bind (`Attached`), `0 [fxtecpro1]` registers
  `pcmC0D0p` (`SLIMBUS_0_RX` playback), and a 3-second 440 Hz 48 kHz
  stereo `S16_LE` sine wave (`144000/144000` frames) via `SLIM RX{0,1} MUX =
  AIF1_PB`, `RX INT{7,8}_1 MIX1 INP0 = RX{0,1}`, `COMP{7,8} Switch = 1`,
  `RX{7,8} Digital Volume = 84`, `Spkr{Left,Right} PA Volume = 10`,
  `COMP/BOOST/DAC Switch = 1`, `VISENSE Switch = 0` was audibly confirmed
  with zero errors and zero underruns.
  - **3.5mm headset (`HPHL`/`HPHR`)**: verified live 4 s 440 Hz stereo
    playback (`192000/192000` frames) via `SLIM RX{0,1} MUX = AIF1_PB`,
    `RX INT{1,2}_1 MIX1 INP0 = RX{0,1}`, `RX INT{1,2} DEM MUX =
    CLSH_DSM_OUT`, `COMP{1,2} Switch = 1`, `RX{1,2} Digital Volume = 84`,
    `HPH{L,R} Volume = 16` (audibly confirmed).
- Thermal sensors & cooling (23 live zones, 3 cooling devices):
  - `tsens0` (13 zones: `cpu0..7`, `clust0-mhm`, `clust1-mhm`, `cluster1-l2`,
    `gpu-bottom`, `gpu-top`) and `tsens1` (6 zones: `modem`, `mem`, `wlan`,
    `q6-dsp`, `camera`, `multimedia`);
  - `pm8998_temp` (`pm8998-thermal`) and `pm8998_adc_tm` (`xo-thermal`,
    `msm-thermal`, `quiet-thermal`) reading live board temperatures
    (`36–43 °C` at idle);
  - Cooling maps bound: `cpu0..3-thermal` → `cpufreq-cpu0` (`max=21`),
    `cpu4..7-thermal` → `cpufreq-cpu4` (`max=29`), `gpu-{bottom,top}-thermal`
    → `devfreq-5000000.gpu` (`max=6`), `pm8998-thermal` → `cpufreq-cpu0` +
    `cpufreq-cpu4`.
- PM8998 VADC (`iio:device0`): `die_temp`, `xo_therm`, `msm_therm`,
  `quiet_therm`, and `vph_pwr` (`4.297 V`).
- RTC (`rtc0`): `rtc-pm8xxx` (`800f000.spmi:pmic@0:rtc@6000`).
- Battery, fuel gauge & charger (`pmi8998_rradc` + `pmi8998_charger` /
  `qcom_smbx` + `pmi8998_fg` / `0007-power-supply-add-qcom-fg.patch` +
  `simple-battery` `3200 mAh` / `3.4–4.395 V`, matching hardware
  `FLOAT_VOLTAGE_CFG=0x79`):
  - `pmi8998-charger`: `STATUS=Charging`, `ONLINE=1`, `USB_TYPE=SDP`,
    `VOLTAGE_NOW=4.805 V`, `CURRENT_MAX=500 mA`, `CURRENT_NOW=479 mA`;
  - `qcom-battery` (`qcom,pmi8998-fg`, read-only FG gen3 `0x4000`/`0x4100`):
    `PRESENT=1`, `STATUS=Charging`, `HEALTH=Good`, `TECHNOLOGY=Li-ion`,
    `CAPACITY=91%`, `VOLTAGE_NOW=4.204 V`, `CURRENT_NOW=+248 mA`,
    `TEMP=35.7 °C`;
  - `pmi8998-rradc` (`iio:device1`): `usbin_i`, `usbin_v`, `batt_id`,
    `batt`, `pmi8998_skin` (`33.8 °C`), `pmi8998_die` (`39.9 °C`), `chg`
    (`44.1 °C`).
  - `smb1381-charger` (`qcom-smb138x`, `3-0008` on `blsp2_i2c1`, read-only
    status driver `0008-power-supply-add-qcom-smb138x.patch`): detected
    `subtype=0x17 rev=2.1` (`chgr_stat=0x47`, `en=0x01`, `misc=0x03`);
    exposes `MODEL_NAME=SMB1381`, `STATUS=Not charging`, `HEALTH=Good`,
    `ONLINE=0`.
- Hardware crypto: ARMv8 Crypto Extensions (`cbc`/`ccm`/`ctr`/`cts`/`ecb`/
  `essiv`/`gcm`/`rfc4106`/`xctr`/`xts-aes-ce`), `crc32`/`crc32c`, and
  `AF_ALG` userspace crypto APIs (`QCE` remains `BROKEN` upstream in v7.3).
- Type-C OTG host mode & USB3 SuperSpeed (`qcom_smbx` + `dwc3` +
  `qcom-qmp-usbc-phy`, `CONFIG_TYPEC=y`, `CONFIG_PHY_QCOM_QMP_COMBO=y`,
  `soc/qcom/msm8998/linux/patches/0018-power-supply-qcom-smbx-typec-otg.patch`,
  `device/fxtec/pro1/linux/patches/0010-...-typec-otg.patch`,
  `device/fxtec/pro1/linux/patches/0011-...-usb3-superspeed.patch`):
  - `pmi8998_charger` handles `type-c-change` IRQ, sets
    `OTG_CURRENT_LIMIT_CFG (0x152) = 0x02` (preventing `0x1110 = 0x02`
    overcurrent trips), pulses `CMD_OTG` `0 → 1` (`USBIN_V = 5.02 V`,
    `OTG_EN = 0x11`, zero faults), and switches `a800000.usb-role-switch`
    between `device` and `host` on both `cc1` and `cc2` orientations.
  - Verified live over WiFi ADB: Kingston DataTraveler Duo (`0951:173c`,
    USB 3.2 Gen 1) enumerates at **`5000M` SuperSpeed** (`usb 2-1`,
    `/dev/sdg` `sdg1`/`sdg2`, `63.8 MB/s` sustained read).
  - Note: wired DisplayPort / HDMI out is not present in Pro1 hardware.
- Sensors (`remoteproc_slpi` + `slpi_v2.mbn` + `slpir.jsn`/`slpius.jsn` +
  `qcom_pd_mapper` `slpi_root_pd`/`slpi_sensor_pd` instance `90` + shared
  in-kernel `global/drivers/iio/common/qcom_smgr/` with
  `CONFIG_QCOM_SNS_REG=y` + `CONFIG_QCOM_SMGR=y`, replacing userspace
  `sns_reg2d`):
  - `qcom-sns-reg` auto-selects the `msm8998` profile, loads
    `qcom/msm8998/fxtec/sns.reg` (25,468 bytes), and applies the SLPI
    quirks (`gid=10` NOT FOUND, `gid=2690` from `0x1700` masked by
    `slot_mask=0x1f`, `gid=2800` padded to 12 bytes with `reset_pin=0xffff`,
    `gid=3329` masked to `0xff`).
  - `qcom-smgr` queries `SINGLE_SENSOR_INFO (0x0006)` per sensor ID so only
    firmware-advertised `(sid, data_type)` pairs register (skipping
    unsupported `qcom-smgr-temp` `sid=0 dt=1`), clamps `BUFFERING_REQ` to
    `min(10, max_sample_rate)`, and fails fast on `BUFFERING_RESP` NAKs.
  - Live IIO devices verified on Pro1:
    - `qcom-smgr-accel` (`sid=0 dt=0`): `Invensense ICM ACC` (`625, 262248, 8519680`)
    - `qcom-smgr-gyro` (`sid=10 dt=0`): `Invensense ICM GYRO` (`0, 0, 0`)
    - `qcom-smgr-mag` (`sid=20 dt=0`): `MMC3630KJ` (`-106048, -123733, -33464`)
    - `qcom-smgr-prox` (`sid=40 dt=0`): `PA22A Proximity` (`0`)
    - `qcom-smgr-light` (`sid=40 dt=1`): `PA22A Light` (`5308416`)
  - The Hall sensor is exposed cleanly via `gpio-keys` (`SW_KEYPAD_SLIDE`
    on `tlmm 124`) rather than duplicating `sid=80` in IIO.
- Front camera (`qcom,camera@2`, `s5k4h7` at `1-0010` chip id `0x487b` +
  `cci@ca0c000` + `camss@ca00020` `csiphy2` → `csid2` → `ispif0` →
  `vfe0_rdi0` → `/dev/video0`): verified live RAW10 Bayer capture using
  the exact `libmmcamera_s5k4h7yx.so` init and mode tables (`{0x0101, 0x03}`
  in init, `0x0114=0x01` 2-lane) at both `1512x1134` (`2150064 bytes: min=0
  max=255 mean=44.41 nonzero=2147993/2150064 seq=0`, 450 MHz link / 280 MHz
  pixel rate) and `3024x2268` (`8582112 bytes: min=0 max=255 mean=44.98
  nonzero=8574637/8582112 seq=0`, 576 MHz link / 316 MHz pixel rate) with
  zero timeouts, zero SMMU faults, and zero errors.  Supported by
  `0009-media-qcom-camss-add-msm8998.patch` (adds `qcom,msm8998-camss`, fixes
  `vfe_parent_dev_ops_get()` for 4-CSID/2-VFE, allocates `camss->ispif` for
  `CAMSS_660`, fixes `csiphy_set_clock_rates()` so `csi2_phy` does not clobber
  `timer_clk_rate`, and adds `csiphy_msm8998_config_lanes()` matching
  `msm_csiphy_5_0_1_hwreg.h` / `msm_csiphy_2phase_lane_config_v50`),
  `0010-clk-qcom-mmcc-msm8998-mclk-mnd-width.patch` (`.mnd_width = 8` on
  `mclk{0..3}_clk_src`), and `0002-media-i2c-add-s5k4h7.patch`.
- Rear main camera (`qcom,camera@0`, `imx363` at `0-0010` chip id `0x0363` +
  `cci_i2c0` + `camss@ca00020` `csiphy0` → `csid0` → `ispif0` →
  `vfe0_rdi0` → `/dev/video0`): verified live 4-lane RAW10 Bayer (`SRGGB10P`)
  capture using the exact `libmmcamera_imx363.so` init (32 regs) and mode
  tables (76 regs each) at both `2016x1512` (`3810240 bytes: min=0 max=255
  mean=43.87 nonzero=3806442/3810240 seq=0`, 337.5 MHz link / 280 MHz pixel
  rate) and `4032x3024` (`15240960 bytes: min=0 max=255 mean=43.54
  nonzero=15229074/15240960 seq=0`, 669 MHz link / 840 MHz pixel rate).
  Supported by `0003-media-i2c-add-imx363.patch`, `rear_cam_vdig_reg`
  (`pm8998_gpios 20`), `rear_cam0_vana_reg` (`tlmm 29`), and skipping
  `vfe_get()`/`vfe_put()` in `vfe_parent_dev_ops_get()/put()` for
  `CAMSS_660` in `0009-media-qcom-camss-add-msm8998.patch`.
- Rear aux camera (`qcom,camera@1`, `gc5025` at `1-0037` chip id `0x5025` +
  `cci_i2c1` + `camss@ca00020` `csiphy1` → `csid1` → `ispif0` →
  `vfe0_rdi0` → `/dev/video0`): verified live 2-lane RAW10 Bayer (`SRGGB10P`)
  capture using the exact `libmmcamera_gc5025.so` init (117 regs) and stream
  tables at `2592x1944` (`6298560 bytes: min=0 max=255 mean=48.15
  nonzero=6292513/6298560 seq=0`, 540 MHz link / 288 MHz pixel rate).
  Supported by `0004-media-i2c-add-gc5025.patch`, `rear_cam_vdig_reg`
  (`pm8998_gpios 20`), `rear_cam1_vana_reg` (`tlmm 27`), `reset-gpios`
  (`tlmm 23`), and `standby-gpios` (`tlmm 28`, required active-high).
- All three cameras (`imx363`, `gc5025`, `s5k4h7`) capture frames
  back-to-back in a single boot with zero timeouts, zero SMMU faults, and
  zero errors.
- Camera EEPROM & AF (`imx363` / `cci_i2c0`, matching
  `vendor_a/etc/camera/camera_config.xml`):
  - `at24` (`0-0050`, `atmel,24c64` / Sunny BL24SA64CS, `vcc-supply =
    <&vreg_lvs1a_1p8>`, read-only): verified 8192-byte calibration dump at
    `/sys/bus/i2c/devices/0-0050/eeprom` (header
    `01 05 13 03 17 03 01 00`).
  - `lc898217xc` (`0-0072`, `onnn,lc898217xc`, `0005-media-i2c-add-lc898217xc.patch`,
    linked via `lens-focus = <&imx363_lens>`): probes cleanly (`init reg
    0xe0=0x00`), verified `V4L2_CID_FOCUS_ABSOLUTE` register `0x84` write
    `512` → readback `0x0200` (`512`).
  - `gc5025` uses on-sensor OTP (`gc5025_otp`) with no external AF actuator;
    `s5k4h7` has no external EEPROM or AF actuator.
- Camera flash / torch LED (`&pmi8998_flash` at `d300`, `leds-qcom-flash`):
  - Registered `white:flash` (`led-sources = <1>`) and `yellow:flash`
    (`led-sources = <2>`), matching stock `led_flash0` (`500 mA` torch,
    `1500 mA` flash, `1280 ms` timeout).
  - Verified sysfs torch write/readback (`brightness = 5`, `rc=0`, empty
    `flash_fault`, zero errors) on both channels.
- Notification LED (`&pmi8998_lpg`, `CONFIG_LEDS_QCOM_LPG=y`,
  `CONFIG_LEDS_CLASS_MULTICOLOR=y`, `CONFIG_QCOM_PBS=y`):
  - Registered `/sys/class/leds/rgb:status` (`multi_index: blue green red`,
    `max_brightness: 511`) on TRILED channels `led@3` (blue, `d046=0x20`),
    `led@4` (green, `d046=0x40`), and `led@5` (red, `d046=0x80`).
  - Visually verified white (`255 255 255`, `d046=0xe0`) and individual
    channels in order **blue → green → red**.
- Vibrator / haptics (`&pmi8998_haptics` at SID 3 `c000`,
  `0006-input-misc-add-qcom-spmi-haptics.patch`):
  - Probes cleanly as `input0` (`qcom-spmi-haptics`, `type=0x15
    subtype=0x09`, `FF_RUMBLE` LRA direct play mode, `3200 mV` vmax,
    `5000 us` play rate).
  - Verified live via PMI8998 regmap `0-03`: `STATUS1 (0xc00a)` and
    `EN_CTL1 (0xc046)` transition `0x00/0x00` → `0x82/0x80` during
    `FF_RUMBLE` playback and back to `0x00/0x00` on stop.
  - Verified live via `qcom-smgr-accel` (`iio:device2`) on `6.18.65`:
    `IDLE_PRE std=(0.0,0.0,0.0)`, `VIBRATE span=(25,0,0) std=(8.0,0.0,0.0)`,
    `IDLE_PST std=(0.0,0.0,0.0)`.

Blocked / next:

- **Firmware extraction**: [device/fxtec/pro1/firmware.yaml](../firmware.yaml)
  documents every verified blob (`modem_a`, `bluetooth_a`, `vendor_a`,
  `persist:/sensors/sns.reg`, `btlap64.{mdt,b00..b07}`) with SHA256
  checksums for `gkiw-install firmware --board fxtec-pro1`.

## Mobile data, persistent MACs, and fingerprint (QSEECom)

- **Mobile data (LTE + IPA v3.1 + RmNet + QMI)**: verified live on
  `rmnet_data0` with `0%` ICMP loss, DNS A+AAAA, HTTP `example.com`,
  back-to-back calls with zero `ds_rmnet_meta_sm` assertions, and IPA
  runtime PM `auto` (`0021`–`0024` + `global/tools/qmi/qmi_ipa_exp.c`
  `WDA_SET` TLVs `0x19=0`, `0x1a=flow_ctrl`, `0x1b=32`, `0x1c=8192`).
- **Persistent WiFi & Bluetooth MACs**: `wlan0` = `02:aa:eb:3e:a3:3a`
  (from `/dev/sda2` `persist/wlan_mac.bin`), `hci0` = `02:aa:eb:3e:a3:3b`
  (`wlan_mac + 1` via `gkiw-bt set-addr` / `MGMT_OP_SET_PUBLIC_ADDRESS`).
- **Betterlife `BF3582P` fingerprint sensor via mainline `/dev/tee0` (`btlap64`)**:
  Uses the shared `soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch`
  plus `device/fxtec/pro1/linux/patches/0014-firmware-qcom-scm-qseecom-fxtec-pro1.patch`
  (`fxtec,pro1` allowlist, `GFP_DMA32` `app_start_buf`, and persistent
  per-listener `GFP_DMA32` buffers with the `0x7000` cap lifted to `0x7e000`),
  `global/drivers/tee/qseecom/qseecom.ko` (`/dev/tee0` + `/dev/teepriv0`,
  `QSEECOM_LST_BUF_SIZE=0x7e000`), and `global/drivers/tee/qseecom/qcom_supplicant.c`
  (`WV_LST_BUF=0x7e000`, `WV_GPFS_OBJ_SZ=0x80000`, GPFS `cmd=0..3` with
  `/persist/data/` normalization, opt-in `WV_ALLOW_FP_RPMB=1` for RPMB `0x98`).
  - Registered QSEECom TA app name for `vendor_a:/firmware/btlap64` is **`"fingerprint"`**.
  - Verified live on `6.18.65` with [btl_3582p_test.c](../tools/btl_3582p_test.c)
    (`chip_id=0x5783`, `BF3582P`, `60×80` raw grayscale image) and
    [btl_enroll_test.c](../tools/btl_enroll_test.c) (edge-triggered
    `GPIO_V2_LINE_FLAG_EDGE_RISING` + `poll()` on `tlmm 126`):
    - Full 14-sample enroll (`ENROL` `0xc7`, accepting `st=1` while `rem`
      decrements `14 → 0`) → `END_ENROL(fid=121): ret=0 st=0 r5=121`.
    - Encrypted template written via GPFS (`95,251 B` + `8,192 B` DB) and
      committed to RPMB `0x98` (`wc=242/243`).
    - Across a full reboot with `/tmp/fp_gpfs` restored:
      `GET_FINGER_IDS: ret=0 st=0 count=1 fid[0]=121` and
      `IDENTIFY(0xd8)` (`bl_ca_identify_b`, `rsp[5]`) matched **`fid=121`**!
- **Adreno 540 GPU & fast `fb0` boot on `6.18.65`**:
  - `soc/qcom/msm8998/linux/patches/0026-clk-qcom-gcc-msm8998-keep-gpu-bimc-snoc-clks.patch`
    adds `CLK_IGNORE_UNUSED` to `gcc_gpu_bimc_gfx_src_clk` and
    `gcc_gpu_snoc_dvm_gfx_clk`, fixing SoC resets on `5040000.iommu` / GPU wake.
  - `soc/qcom/msm8998/linux/patches/0027-drm-msm-skip-load-gpu-for-in-kernel-clients.patch`
    skips synchronous `load_gpu()` for fbdev clients (`fb0` ready in **`2.051s`** on `6.18.65`).
  - Verified live: `SMMU_WAKE_OK`, raw `DRM_IOCTL_MSM_GEM_SUBMIT` `CP_MEM_WRITE`
    (`dst=0xdeadbeef`), and Turnip/Vulkan.
- **2ndstage dynamic framebuffer probe (`0121`)**:
  `global/harness/2ndstage/patches/0121-gkiw-simplefb-qcom-sspp.patch` reads
  live geometry from `qcom,mdp-base = <0x0c901000>` (`VIG0..3`, `RGB0..3`, `DMA0..3`);
  verified live on Pro1:
  `simplefb: qcom mdp@0xc901000 pipe+0x4000: 1080x2160 stride=4320 base=0x9d400000 (bpp=4)`.
- **Camera end-to-end streaming on `6.18.65`** (all 3 sensors + `camss`
  `csiphy* -> msm_csid0 -> msm_ispif0 -> msm_vfe0_rdi0 -> /dev/video0`,
  OOT `.ko` modules, 3 frames each, zero timeouts/errors/SMMU faults):
  - `s5k4h7 1-0010` (`msm_csiphy2`, `3024x2268 pgAA`, `8582112 B`):
    `nz=99.9%`, `min=0 max=255 mean=45.11–45.15 std=59.07–59.17`.
  - `imx363 0-0010` (`msm_csiphy0`, `4032x3024 pRAA`, `15240960 B`):
    `nz=98.5–99.4%`, `min=0 max=255 mean=26.35–31.64 std=37.73–46.96`.
  - `gc5025 1-0037` (`msm_csiphy1`, `2592x1944 pRAA`, `6298560 B`):
    `nz=99.8–99.9%`, `min=0 max=255 mean=33.00–33.51 std=47.11–48.27`.
- **Suspend-resume (`s2idle`) on `6.18.65`**:
  - With `wlan0` down, **4/4** back-to-back cycles (`3× freeze` including
    pre-blanked `fb0`, plus `1× mem` with `mem_sleep=[s2idle]`) pass cleanly
    (`suspend_stats/success=4 fail=0`), woken by `pm8xxx_rtc_alarm` (IRQ 53),
    with all 3 remoteprocs (`remoteproc0..2`) remaining `running`.
  - **With `wlan0` connected — fixed**
    (`0016-ath10k-wcn3990-fix-suspend-teardown.patch`): skipping
    `ath10k_mac_vif_recalc_txbf()` (`WMI_TLV_VDEV_PARAM_TXBF`) after
    `WMI_VDEV_DOWN` (alongside skipping pairwise `DISABLE_KEY` and
    `!arvif->is_started` PS on `ATH10K_BUS_SNOC`, and checking
    `device_may_wakeup()` in `ath10k_wow_op_suspend()`/`resume()`)
    eliminates `err_qdi.c:450:EX:wlan_process:PC=b00c06f4` during disconnect
    and suspend teardown. Verified live on `6.18.65`: **2/2** back-to-back
    cycles (`freeze` + `mem`, `suc=2 fail=0`) with `wlan0` connected
    (`192.168.1.185/24`), **0% packet loss** pinging `192.168.1.1` after
    each resume, and zero `remoteproc2` crashes.
  - **Panel `SET_DISPLAY_OFF` fixed**: moved `boe_bf060y8m_aj0_off()` from
    `.unprepare()` to `.disable()`
    (`0015-drm-panel-boe-bf060y8m-aj0-disable.patch`) so HS `OFF` DCS
    commands transmit while the DSI video engine is still active; zero
    `wait for video done timed out` / `-110` errors on `fb0` blank or
    `s2idle`.
  - **PSCI OSI cluster + system power domains enabled**
    (`0017-arm64-dts-qcom-msm8998-psci-osi-domains.patch` +
    `CONFIG_QCOM_STATS=y`): `cpu_pd0..7` → `cluster_pd0`/`cluster_pd1`
    (`cluster_sleep_0`, `0x41000003`) → `system_pd` (`system_sleep_0`,
    `0x42000003`) alongside `cprh`. Verified live on `6.18.65`:
    `CPUidle PSCI: Initialized CPU PM domain topology using OSI mode`,
    `cluster0` `S0` `1962 ms` (`144` usages, `2` rejected), `system_pd`
    `S0` `6828 → 7920 ms` (`341 → 399` usages, `21 → 22` rejected across
    a 6 s `s2idle` with `fb0` blanked). `qcom_stats` `vlow`/`vmin` remain
    `Count: 0` (`vlow Client Votes: 0x8b838b83`); active clocks with `fb0`
    blanked include `xo_board (7)`, `ln_bb_clk1 (2)`, `ln_bb_clk2 (1)`,
    `gcc_mss_*`, `gcc_usb30_sleep_clk`, and `gcc_blsp{1,2}_ahb_clk`.
  - **`lpass_core_gdsc` set `VOTABLE`**
    (`0018-clk-qcom-gcc-msm8998-lpass-core-gdsc-votable.patch`, matching
    `gcc-msm8996.c`): drops immediately to `off-0` on boot instead of
    being pinned `ALWAYS_ON`. (`usb_30_gdsc` must stay `PWRSTS_RET_ON`
    because `PWRSTS_OFF_ON` breaks `dwc3-qcom-legacy` rebind.)

## Verified Venus video codec result

Pro1's bootloader hands over `VIDEO_TOP_GDSC` powered on with
`WRAPPER_CLOCK_CONFIG` (`0x0cce0004`) set to `0x007f001f` (vs `0x00000000`
on `fbx7hd`), stalling any AP read/write to VBIF (`0x0cc80000..0x0cc80588`).
Patch `soc/qcom/msm8998/linux/patches/0011-media-venus-ungate-wrapper-clocks-v3.patch`
clears `WRAPPER_CLOCK_CONFIG` before programming `reg_tbl` on
`HFI_VERSION_3XX`, after which all 8 preset registers read back cleanly,
`venus_boot_core()` returns `0`, and `/dev/video6` (`qcom-venus-decoder`) +
`/dev/video7` (`qcom-venus-encoder`) pass full H.264 encode → EOS → decode →
EOS:

```text
ENC VIDIOC_ENCODER_CMD(STOP) ret=0 errno=0
ENC H264 total=433 bytes got_LAST=1 head=00 00 00 01 67
DEC SOURCE_CHANGE=1 CAP=384x256 stride=384
DEC VIDIOC_DECODER_CMD(STOP) ret=0 errno=0
DEC dqbuf idx=0 bytes=147456 Y_avg=0xa8 (expected ~0xa8) flags=0x4009
DEC ok_y=1 got_LAST=1
PASS: Full Venus H.264 hardware encode -> EOS -> decode -> EOS round-trip!
```

## Verified cpufreq result

```text
/sys/devices/system/cpu/cpufreq/policy0/scaling_driver     qcom-cpufreq-hw
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor   schedutil
```
