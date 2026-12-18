# Live Linux 6.18.65 bringup evidence — HTC Touch Pro2 (Rhodium / MSM7200A)

Captured directly from a live `fastboot boot` session over ADB (`rhodium-4117b362`)
running mainline Linux 6.18.65 (`armv6l`) booted through Windows Mobile →
headless HaRET → U-Boot 2ndstage:

- `uname.txt`: `Linux (none) 6.18.65-dirty armv6l GNU/Linux`
- `cpuinfo.txt`: ARMv6-compatible processor rev 2 (v6l), ARM1136EJ-S `0x4117b362`
- `meminfo.txt`: ~215 MiB MemTotal across dual-bank EBI1 RAM (plus 16 MiB CMA for MDP2 DMA buffers)
- `iomem.txt`: Dual-bank EBI1 RAM (`0x10000000..0x16bfffff` + `0x20000000..0x27dfffff`), SMEM DEX (`0x01ffc000`), A2M (`0xc0100400`), CLK_CTL (`0xa8600000`), SDCC1 (`0xa0400000`), ChipIdea USB (`0xa0800000`), and MDP (`0xaa200000`)
- `interrupts.txt`: Live IRQs on VIC 8 (`msm7k_dgt`), VIC 19 (`qcom-mdp2`), VIC 24 (`mmci-pl18x`), and VIC 47 (`a0800000.usb`), with zero errors
- `udc.txt`: ChipIdea UDC (`ci_hdrc.0`) configured at USB high-speed
- `power_supply.txt`: `htc,rhodium-battery` (`battery` + `usb` supplies) via `htc,msm7200a-dex` MFD, including live `charge_behaviour` toggle (`inhibit-charge` `-197 mA` → `auto` `+60 mA`)
- `drm-mdp2.txt`: `qcom-mdp2` DRM/KMS (`/dev/dri/card0` + `/dev/fb0`, `480x800` `fbcon` visually confirmed on panel) passing 6 consecutive double-buffer `PAGE_FLIP`s alternating `stride=960` and `stride=1280`
- `wifi.txt`: BCM4325D1 (`0x02d0:0x4325`) SDIO enumeration on SDCC1, firmware `4.216.72.0` load, `wlan0` UP, and live 2.4 GHz AP scan finding 11 APs across channels 1, 6, and 11 (BSSIDs/SSIDs redacted)
- `sensors-vibra.txt`: `i2c-gpio` (`/dev/i2c-0`), MicroP-KLT (`0x66`, `fw=0x0a88`, ALS + `rhodium::kbd_backlight`), MicroP-KSC (`0x67`, `fw=0x0488`, slide + `input1`), and closed-loop BMA150 (`0x38`) accelerometer + `htc-dex-vibra` (DEX `0x17`/`0x18`) test showing peak-to-peak X/Y/Z oscillation jumping ~10× while vibrating (`Y` spread `17 → 162 LSB`, `Z` spread `12 → 121 LSB` at 1500 Hz BW)
- `touchscreen.txt`: `qcom-msm7k-tssc` (`0xaa300100` + ADIE `0xa8100018`, VIC IRQs 30/31) probe, `/dev/input/event1` capabilities, and 2,188-sample 5-stroke bezel rectangle calibration capture (`raw X=[115..899]`, `Y=[123..934]`, inverted X+Y, 5.0 ms pen-up latency, 3,371 sample IRQs / 5 pen-up IRQs / 0 errors)
- `regulators.txt`: `htc-dex-regulator` (`htc,msm7200a-dex-regulator`, 12 PM7540 rails) probe, `/sys/kernel/debug/regulator/regulator_summary`, direct DEX `0x15`/`0x16` ON/OFF across 8 rails, ARM9 DEX `0x1a` (`0x21a`) finding, and live mainline `regulator` consumer API verification on `vreg_gp6`
- `rtc.txt`: `htc-dex-rtc` (`rtc0`, 1980-01-01 epoch, DEX `0x81`/`0x82`/`0x84`) boot `hctosys`, `hwclock -w` / `hwclock -r` live ticking verification, and `wakealarm` programming via `/proc/driver/rtc`
- `suspend.txt`: `pm-msm7200a` live 3-cycle deep sleep verification: `standby` (3s SWFI, `modem=0x00018829`), `mem` (3s full hardware ARM11 Apps Power Collapse via `cpu_suspend()` + SPL `0x1060 -> PA 0x10000000 -> cpu_resume_arm` + 528 MHz `A11S` PLL restore in ~50-60 ms), and `mem` wakeup via HTC DEX RTC `wakealarm` (+5s exact to the second)
- `microphone.txt`: `msm7k-rpccall` (SMD `RPCCALL`, VIC IRQ 0), `msm7k-adsp` (QDSP5 mailbox, VIC IRQ 23), and `msm7k-audrec` ALSA capture (`/dev/snd/pcmC0D0c`, 8 kHz & 16 kHz mono S16_LE, PM7540 `MIC_BIAS` via `PA 0x01ffb9c0` + `DEX 0x1c(0x10)`), verified live with quiet floor `avg_abs=21..27` vs live acoustic peaks up to `min=-10631..max=+10783` (>40 dB SNR) and clean back-to-back reopen
- `sdcard.txt`: microSD card on SDCC2 (`0xa0500000`, VIC IRQ 26, pins 62–67 ALT2, `vreg_gp6` 2.85 V, GPIO 38 active-low CD) enumerating a 58.2 GiB SDXC card (`mmcblk1`/`mmcblk1p1`) at 25 MHz 4-bit alongside Wi-Fi SDIO (`mmc0`), verified with 4 MiB raw read and read-only mount
- `front-camera.txt`: `msm7k-vfe` V4L2 capture driver (`/dev/video0`, QDSP5 `QCAMERATASK`/`VFETASK` + Sharp `RJ6ABA100` VGA sensor at `i2c0:0x70`, `CAM_PAD_REG` `0xaa500000` `CAM_PCLK_SRC_SEL=2`), verified live with 10-frame 640×480 `NV21` (`20.4 fps`), reopen 5-frame `NV12` (`13.3 fps`), `read()` capture, visual inspection of decoded PNGs, and clean power-down preserving `BMA150` I2C0, microSD, and `wlan0`
- `dmesg.txt`: Full boot log showing VIC, DGT, HTC DEX MFD, `htc_rhodium_battery`, `htc-dex-vibra`, `qcom-mdp2`, `clk-msm7200a`, `gpio-msm7200a`, `i2c-gpio`, `bma150`, `htc-microp` (KLT + KSC), `mmci-pl18x` + `mmc-pwrseq-simple`, `brcmfmac`, `ci_hdrc.0`, and `ramoops@27e00000`
