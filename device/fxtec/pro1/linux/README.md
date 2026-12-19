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
- uses the proven USB2-only DWC3 path (`qusb2phy`, high speed), which is
  what makes the USB ACM gadget enumerate reliably;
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
  `zap_shader_region` (`0xf6400000`).

The SoC layer also carries two MSM8998 display fixes:

- `0005-iommu-arm-smmu-qcom-add-msm8998-mdss.patch`: adds `qcom,msm8998-mdss`
  to `qcom_smmu_client_of_match[]` so `mmss_smmu` uses an identity default
  domain instead of attaching an empty DMA domain while bootloader
  continuous splash is still scanning out;
- `0006-clk-qcom-mmcc-msm8998-add-byte-intf-div-clks.patch`: adds the missing
  `mdss_byte{0,1}_intf_div_clk` 2-bit CDIV dividers (`0x237c`/`0x2380`) so
  `dsi_link_clk_set_rate_6g()` setting `byte_intf_clk = byte_clk / 2` for
  the 10nm PHY does not halve `byte0_clk_src` and the DSI PLL (which
  otherwise drops refresh rate to ~30.5 Hz).

The CPRh/OSM cpufreq nodes are enabled (`qcom-cpufreq-hw` + `qcom-cpr3` +
`qcom_spm` for L2 SAW4 AVS).

The device tree has no front-camera (`s5k4h7`) or audio machine nodes yet;
the SMB138X charger also has no mainline driver.

## Build

```sh
device/fxtec/pro1/linux/build-linux.sh
# -> .bootloader/build-msm8998-linux/Image
#    .bootloader/build-msm8998-linux/msm8998-fxtec-pro1.dtb
#    .bootloader/build-msm8998-linux/boot-linux.img
```

The script builds in its own worktree (`.kernel/pro1-v7.3.6`, or
`KERNEL=/path/to/linux`).  It applies the SoC and device patches
idempotently, merges the config fragments, builds the kernel and DTB, and
packages a self-contained `boot-linux.img` with `gkiw-adbd`, `rmtfs`,
`tqftpserv`, and the WCN3990/MSS firmware from
`.bootloader/pro1-initramfs.cpio.gz`.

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
- CPU DVFS (`qcom-cpufreq-hw` + `qcom-cpr3` + `qcom_spm`, `schedutil`,
  verified hardware scaling 300–1900.8 MHz on Silver and 300–2361.6 MHz on
  Gold with closed-loop CPRh voltage scaling on SAW4);
- Goodix GT9286 touchscreen (input device registered);
- NXP NCI NFC (`/dev/nfc0`, `nxp-nci_i2c` bound);
- AW9523B pinctrl/GPIO expander (`0x58` bound);
- I2C inventory: `c179000` empty, `c17a000` NFC + AW9523B, `c1b5000`
  SMB138X (`0x08`/`0x09`, no mainline driver) + Goodix;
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
  `4096` serving `/readonly/firmware/image/wlanmdsp.mbn`), and keeping
  `msm8998.dtsi`'s `qcom,no-msa-ready-indicator` on `&wifi` brings up
  `WLAN.HL.1.0-01521-QCAHLSWMTPLZ-1` and `wlan0`; verified live 2.4 GHz and
  5 GHz SSID scan via `iw dev wlan0 scan`.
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

Blocked / next:

- **Venus**: all three SMMUs probe cleanly, Display and Adreno 540 are up;
  Venus video codec (with `0004` 3xx fix) is ready to bring up.
- **Microphone/audio**: the ADSP is now running and exposes the SLIMbus
  service; the WCD934x codec, SLIMbus controller and sound-card machine nodes
  are still missing.
- **Gsensor**: the SLPI is now running; the sensor QMI stack is still missing.
- **Front camera**: no mainline `s5k4h7` driver; CAMSS/CCI/CSIPHY nodes are
  still disabled.

## Verified cpufreq result

```text
/sys/devices/system/cpu/cpufreq/policy0/scaling_driver     qcom-cpufreq-hw
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor   schedutil
```
