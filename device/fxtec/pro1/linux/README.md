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
  with the Goodix GT9286 touchscreen (`0x14`).

The CPRh/OSM cpufreq nodes stay disabled.  Enabling them currently hangs
this board and is being debugged separately.

The device tree has no front-camera (`s5k4h7`) or audio machine nodes yet;
the SMB138X charger also has no mainline driver.

## Build

```sh
device/fxtec/pro1/linux/build-linux.sh
# -> .bootloader/build-msm8998-linux/Image
#    .bootloader/build-msm8998-linux/msm8998-fxtec-pro1.dtb
```

The script expects the `v7.3.6` kernel checkout under `.kernel/v7.3.6`
(or `KERNEL=/path/to/linux`).  It applies the SoC and device patches
idempotently, merges the config fragments, and builds the image and DTB.

The Pro1 boot image is built separately from that kernel/DTB and the
`pro1-initramfs.cpio.gz` initramfs.  The initramfs must contain the WCN3990
firmware under `/lib/firmware/ath10k/WCN3990/hw1.0/` for WiFi.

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
- Goodix GT9286 touchscreen (input device registered);
- NXP NCI NFC (`/dev/nfc0`, `nxp-nci_i2c` bound);
- AW9523B pinctrl/GPIO expander (`0x58` bound);
- I2C inventory: `c179000` empty, `c17a000` NFC + AW9523B, `c1b5000`
  SMB138X (`0x08`/`0x09`, no mainline driver) + Goodix;
- QMI over QRTR (`CONFIG_QRTR` + `CONFIG_QRTR_SMD`) — the Q6V5 and ath10k
  QMI handle errors are gone;
- MSS, ADSP and SLPI boot from the stock firmware partition
  (`/dev/sde5/image`), mounted by init and exposed through `/lib/firmware`;
  the ADSP SLIMbus service and the SLPI are now visible over QRTR;
- the WCN3990 rails (`l5`, `l7`, `l17`, `l25`) and `rf_clk2_pin` are held on.

Blocked / next:

- **WiFi**: `ath10k_snoc` now binds and the `wlfw` QMI client registers, but
  the WCN3990 boot ROM never announces QRTR service `0x45` (`wlfw`).  The
  WCN3990 rails and `rf_clk2_pin` are on and MSS/ADSP/SLPI are running.  The
  `anoc2` SMMU was enabled as a test: it probes and the board survives, but
  the `wlfw` service is still absent (the GPU/camera SMMUs fail with `-110`,
  so that build was reverted).  The pmaports Pro1 recipe was then replicated:
  `diag-router`, `rmtfs`, `libqrtr`, the Pro1 `board-2.bin` and the generic
  `wlanmdsp.mbn` are now in the initramfs, and `diag-router`/`rmtfs` run from
  init.  `wlfw` is still absent.  Next suspects are the kernel-side
  `qcom_rmtfs_mem`/FastRPC/rfsa stack (the modem file service, currently a
  module and without an `adsprpcd`/rfsa userspace) and the `.mdt`/`.mbn`
  firmware split: pmaports uses the monolithic `qcom/msm8998/fxtec/*.mbn`
  files and `firmware-name` properties, while this image uses the stock
  `sde5/image` `.mdt` + `.b*` payloads.  Using the msm8998-mainline kernel
  instead of v7.3.6 is the other remaining option.
- **Microphone/audio**: the ADSP is now running and exposes the SLIMbus
  service; the WCD934x codec, SLIMbus controller and sound-card machine nodes
  are still missing.
- **Gsensor**: the SLPI is now running; the sensor QMI stack is still missing.
- **Front camera**: no mainline `s5k4h7` driver; CAMSS/CCI/CSIPHY nodes are
  still disabled.
- **CPU DVFS**: CPRh/OSM hangs the board; nodes kept disabled.

## Expected cpufreq result (once the CPRh/OSM hang is fixed)

```text
/sys/devices/system/cpu/cpufreq/policy0/scaling_driver     qcom-cpufreq-hw
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor   schedutil
```
