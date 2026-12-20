# HTC Touch Pro2 (`rhodium` / MSM7200A) — Hardware Audit, Display Overclock & Bringup Report

All measurements below were verified **live on hardware** (`rhodium-4117b362`, mainline Linux 6.18.65 `armv6l` running Debian 13 `trixie` `armel` via U-Boot 2ndstage `gkiw sdboot 0:1`) and reverse-engineered directly from the device's stock SPL (`Rhodiu SPL EVT`), WinCE XIP/OAL (`nk.exe`), WinCE drivers (`clkregim.dll`, `remote_apis_clnt.dll`, `disptools.dll`, `ahi2dati.dll`, `CIF.dll`, `backlight_seid.dll`, `H2W_ACCESSORY.dll`, `wavedev.dll`, `windiag.dll`, `sdhcwln.dll`, `SDHC.dll`, `bcmsddhd.dll`, `Serial_BTUR_DM.dll`, `BRCMInit.dll`, `touch.dll`, `keypad.dll`, `battery.dll`, `OEM_Misc.dll`), and live SMEM.

---

## 1. CPU DVFS, Hardware SVS Voltage & Scalable Clocks

Implemented in `drivers/clk/clk-msm7200a.c` ([0008-clk-gpio-msm7200a-sdcc.patch](../../../soc/qcom/msm7200a/linux/patches/0008-clk-gpio-msm7200a-sdcc.patch)) + `qcom-msm7200a.dtsi` ([0005-arm-dts-qcom-msm7200a-dtsi.patch](../../../soc/qcom/msm7200a/linux/patches/0005-arm-dts-qcom-msm7200a-dtsi.patch)) via standard mainline `cpufreq-dt` (`ondemand` default; `userspace`, `powersave`, `performance` also enabled).

### Live 5-OPP CPU + AHB + SVS + AXI Sweep ([evidence/dvfs.txt](evidence/dvfs.txt))
| CPU OPP | Live ACPU | Live AHB | Hardware SVS (`0xc0100124`) | AMSS AXI/EBI1 (`proc 48`) | 25k Loop Time | Net Batt Charge |
|---:|---:|---:|---|---:|---:|---:|
| 122.88 MHz | 122.88 MHz | 61.44 MHz | PLevel 3 (`0x1b`) | Level 1 (**61.44 MHz**) | 14.87 s | +42 mA |
| 245.76 MHz | 245.76 MHz | 81.92 MHz | PLevel 4 (`0x24`) | Level 1 (**61.44 MHz**) | 8.98 s | +42 mA |
| 256.00 MHz | 256.00 MHz | 128.00 MHz | PLevel 5 (`0x2d`) | Level 3 (**160.0 MHz**) | 5.30 s | +38 mA |
| 384.00 MHz | 384.00 MHz | 128.00 MHz | PLevel 6 (`0x36`) | Level 3 (**160.0 MHz**) | 4.12 s | +34 mA |
| 528.00 MHz | 528.00 MHz | 132.00 MHz | PLevel 7 (`0x3f`) | Level 3 (**160.0 MHz**) | 4.05 s | +32 mA |

### Every Scalable Clock on MSM7200A (Audited via AMSS `CLKREGIM` proc 36 + live `CLK_CTL` PLLs)
- **Live PLLs** (`0xa8600300..0x370`, 19.2 MHz TCXO): `PLL0 = 245.76 MHz`, `PLL1 = 960.0 MHz`, `PLL2 = 1056.0 MHz`, `PLL3 = OFF`.
- **ACPU**: 8 hardware OPPs (`19.2..528 MHz`); active OPP table exposes `122.88..528 MHz`. **528 MHz is max stock OPP** (`PLL2 / 2`).
- **AXI / EBI1 Bus**: Dynamically scaled by AMSS `CLKREGIM` proc 48 between **61.44 MHz** (level 1) and **160.0 MHz** (level 3; level 4 also caps at 160 MHz).
- **3D GPU (`GRP`, `0xa8600084 = 0x0a8c`)**: **122.88 MHz** (`PLL0 / 2`). Zero-copy PRIME + Q16 transforms + fast MDDI boosted 3D Gears from **14.1 → 58.4 FPS** (4.1×).
- **MDP / VFE (`clk[37]`)**: **245.76 MHz** (AMSS).
- **ADSP / QDSP5 (`clk[35]`)**: **245.76 MHz** (switchable via `proc 33`).
- **MDDI Host (`PMDH_NS_REG` `0xa860008c`)**: Overclocked to **245.76 MHz (`0x0a04`, `PLL0 / 1`)** — see Section 2.

---

## 2. Display Overclocking & KMS HDMI-QMS Seamless Refresh Switching (48–64 Hz / 81 Hz)

Overclocked the PMDH MDDI link to **245.76 MHz** (`0x0a04`, 15.41 ms full 480×800 = **64.9 Hz** bus ceiling, 335 µs 16-row partial) and reverse-engineered the Seid Novatek `NT35580` panel timing registers (`0x0680`, `0xd480`, `0xd680`) to expose **standard KMS HDMI-QMS-style seamless refresh-rate switching** across **48–64 Hz** by default and **48–81 Hz** via `allow_partial_refresh_rates=1` ([evidence/display-qms-refresh.txt](evidence/display-qms-refresh.txt)).

### Stage 1 — PMDH MDDI Link Ceiling (`CLK_CTL + 0x8c`, `PMDH_NS_REG`)
| `PMDH_NS` | Source / Div | Link Clock | Full 480×800 DMA2 | 16-row Partial | Client MDDI Write Reception |
|---|---|---:|---:|---:|---|
| `0x0a21` | `PLL1 / 5` | 192.0 MHz (boot default) | 18.32 ms | 390 µs | 6/6 (100%) |
| `0x0a19` | `PLL1 / 4` | 240.0 MHz (WinCE fast) | 15.77 ms | 340 µs | 5/6 (100% steady) |
| **`0x0a04`** | **`PLL0 / 1`** | **245.76 MHz (default)** | **15.41 ms (64.9 Hz)** | **335 µs** | **6/6 (100%, visually clean)** |
| `0x0a1a` | `PLL2 / 4` | 264.0 MHz | 15.37 ms | 330 µs | **0/3 (silent client CRC drops)** |
| `0x0a01` | `PLL1 / 1` | 960.0 MHz | STALL | — | PMDH link stall |

### Stage 2 — Seid Novatek `NT35580` Panel Timing & End-of-Line Strobe Scaling
- **`0x0680`** (`SeidPowerOn` table entry `[00]` in `disptools.dll`): sets line clock count `total_clks = 64 + reg_0680` (`actual_hz ≈ 6845 / total_clks`, 0.15% accuracy across 48–81 Hz; raw TE sweep reached 35.9–104.9 Hz).
- **`0xd480` / `0xd680` strobe collision fix**: stock WinCE end-of-line gate/source strobes (`0xd480 = 0x57` [87], `0xd680 = 0x5c` [92]) collided with the next scanline as soon as `total_clks <= 92` (`0x0680 <= 0x1c`, 74.4 Hz), collapsing the panel into green vertical lines. Scaling `0xd680 <= total_clks - 8` and `0xd480 <= total_clks - 13` cleanly unlocked **77.9 Hz** and **80.7–81.7 Hz** (+32% over 61.3 Hz). Above ~82 Hz (`83.4 Hz`), the panel hits its physical matrix ceiling (recoverable via `SLPIN`/`SLPOUT`).
- **Standard KMS UAPI (`drivers/gpu/drm/mdp2/qcom-mdp2.c`)**:
  - **Default (`allow_partial_refresh_rates = 0`)**: exposes 17 modes (**48–64 Hz** in 1 Hz steps, **60 Hz preferred**) where full 480×800 frames fit inside 1 vblank.
  - **Unlocked (`/sys/devices/platform/soc/aa200000.display/allow_partial_refresh_rates = 1`)**: triggers `drm_kms_helper_hotplug_event()` and expands modes to 34 modes (**48–81 Hz**) for high-refresh `FB_DAMAGE_CLIPS` partial updates (~76–81 FPS TE-synced).
  - **Zero-blanking HDMI-QMS fastset**: `qcom_mdp2_crtc_atomic_check()` clears `mode_changed` when only refresh rate changes on an active 480×800 CRTC, enabling standard `DRM_IOCTL_MODE_ATOMIC` commits (`flags = 0`) to switch `MODE_ID`, panel timing, `MDP_SYNC_CONFIG_0`, and `drm_calc_timestamping_constants()` seamlessly without blanking.
  - **Suspend/Resume PM**: `suspend_late` sends `DISPOFF (0x2800)`; `resume_early` restores `PMDH_NS=0x0a04`, TE, `DISPON (0x2900)`, and refreshes the active framebuffer.

---

## 3. AXI / EBI1 / SMI Memory Bus Bandwidth & Performance Counters

1. **Per-AXI-Master Bus Bandwidth Counters**: MSM7200A does not expose per-AXI-master bus counters; WinCE manages bandwidth solely via AMSS `CLKREGIM` resource votes (`axi_lvl 0..3`).
2. **ARM1136J-S Hardware PMU (`arm,arm1136-pmu`, live-verified)**: `perf_event_open(PERF_TYPE_RAW)` reads `CCNT`, `PMN0`, `PMN1` including `0x10` (`EXT_DATA_ACCESS`: 1,016 compute vs 267,064 on 8 MiB EBI1 stream) and `0x11` (`LSU_STALL_BUS_FULL`: 6,935 vs 31,501).

---

## 4. Available 2D UI Hardware Accelerators on MSM7200A

| Engine | Base / Driver | Clock | Capabilities | Linux Status |
|---|---|---:|---|---|
| **MDP 3.0.7 PPP** (Pixel Processing Pipeline) | `0xaa200000` (`drivers/gpu/drm/mdp2/qcom-mdp2.c`) | 153.6–245.8 MHz | Blit, **0.25x–4x 4-tap polyphase scaling**, **90/180/270° rotation + H/V flip**, **NV21/NV12 YUV→RGB CSC**, **ARGB8888 per-pixel & constant alpha blending**, dynamic clock gating (`IDL`) | **IMPLEMENTED & LIVE-VERIFIED** ([evidence/mdp3-refresh-pmu.txt](evidence/mdp3-refresh-pmu.txt)) |
| **ATI Imageon `0x5130` 2D/3D GPU (`GRP`)** | `0xa0010000` (`/dev/msm7k-grp`) | 122.88 MHz | 2D `IT_PAINT` solid fills, `BITBLT`, ROP3, clipping, lines + 3D Gouraud/textured quads (~200 fps) + zero-copy `dma_buf` PRIME | **IMPLEMENTED & LIVE-VERIFIED** ([evidence/gpu-3d.txt](evidence/gpu-3d.txt)) |
| **Qualcomm ADM / DMOV** | `0xa9700c00` SD3 (`qcom-msm7k-adm`, VIC IRQ 21) | 160 MHz (AXI) | 5 Apps SD3 channels (`4/5/6/8/10`, ch 7 reserved for NAND): 1D chained `DMA_MEMCPY` (**102.0 MiB/s**), **2D `BOX_MODE` `DMA_INTERLEAVE`** rectangular stride blit (**99.3 MiB/s**, ~1.85× faster than CPU uncached), CRCI `DMA_SLAVE` (used by SDCC1 ch 8 CRCI 6 & SDCC2 ch 10 CRCI 7) | **IMPLEMENTED & LIVE-VERIFIED** ([evidence/adm-dma.txt](evidence/adm-dma.txt), [evidence/irq-dma-cleanup.txt](evidence/irq-dma-cleanup.txt)) |

---

## 5. Full `qcom-mdp2` (MDP 3.0.7) DRM/KMS Driver (`drivers/gpu/drm/mdp2/`)

Promoted out of `drivers/gpu/drm/tiny/` to `drivers/gpu/drm/mdp2/qcom-mdp2.c` ([0007-drm-qcom-mdp2.patch](../../../soc/qcom/msm7200a/linux/patches/0007-drm-qcom-mdp2.patch)) with complete MSM7200A MDP 3.0.7 + PMDH MDDI feature support:
- **2 Hardware DRM Planes**: `PRIMARY` + `OVERLAY` (direct zero-copy DMA2 fast path + hardware MDP PPP composition).
- **10 Pixel Formats**: `RGB565`, `BGR565`, `RGB888`, `BGR888`, `XRGB8888`, `ARGB8888`, `XBGR8888`, `ABGR8888`, `NV21`, `NV12`.
- **Hardware 2D PPP**: `0.25x..4x` scaling, `0/90/180/270°` rotation & flip, per-pixel/constant alpha blending, YUV→RGB CSC, and dynamic clock gating (`MDP_CGC_EN`).
- **Permanent X-Offset Fix**: synchronous PMDH MDDI host reset (`MDDI_CMD=0x0400` + `PAD_CTL` 5 ms sequence from `disptools.dll`) + `MDP_DMA2_MDDI_VDO_CFG = 0x556500e3` ([evidence/display-te-damage-xoff.txt](evidence/display-te-damage-xoff.txt)).
- **Partial Updates (`FB_DAMAGE_CLIPS` / `DIRTYFB`)**: full-width horizontal band transfers (`335 µs` for 16 rows vs `15,410 µs` full frame — **46×** faster bus transfer).
- **Real Hardware Panel TE VSYNC IRQ + Tear-Check**: `gpio-msm7200a` `irq_chip` on VIC hwirq 32 → TLMM GPIO 97 (`MDP_VSYNC`) → `drm_crtc_handle_vblank()`, paired with MDP 3.0.7 tear-check (`+0x000`, `+0x018=0x0d0d`, `+0x080=1`, `+0xbc000=0x82`, `+0x08c=0x10`).
- **245.76 MHz PMDH Link + Seamless KMS Refresh Switching**: 48–64 Hz default / 48–81 Hz unlocked (`allow_partial_refresh_rates=1`) with zero-blanking `MODE_ID` fastset ([evidence/display-qms-refresh.txt](evidence/display-qms-refresh.txt)).
- **MDDI Client Access & Auto-Backlight Disable**: exported `msm7k_mddi_write_reg()` / `msm7k_mddi_read_reg()` for panel ALS/backlight control (`0x6a17=1`, `0x5e03=0`, `0x5100` manual PWM).

---

## 6. Exhaustive Scout: All WinCE Hardware Drivers, Factory Provisioning & AMSS Modem Services

Audited all 680 DLLs in WinCE (`windows_all.txt`), SPL (`Rhodiu SPL EVT`), UTF-16LE strings of hardware DLLs, all 9 live SMD channels, and all 42 AMSS ONCRPC services in SMEM (`0x30000000..0x30000089`).

### Hardware Subsystems Working & Live-Verified in Mainline Linux 6.18.65
1. **Core Platform & Interrupt-Driven TLMM**: ARM1136EJ-S CPU + VIC (IRQ + FIQ) + 19.2 MHz DGT Timer + Dual-bank EBI1 RAM + `ramoops` + 122-pin TLMM GPIO/pinmux (`gc.base = -1` dynamic allocation) + full 6-bank `gpio_irq_chip` (VIC hwirq 32 Group 1 + VIC hwirq 33 Bank 1, Apps `GPIO_OWNER`, WinCE opposite-level `IRQ_TYPE_EDGE_BOTH` emulation, and ARM9 SMEM `0xef55c`/`0xef574`/`0xef58c` deep-sleep wakeup bitmaps + `syscore` save/restore).
2. **Native Hardware I2C Controller (`i2c-msm7k`, `0xa9900000`)**: 200 kHz (`I2C_NS_REG=0x0a00`, `I2C_CLK_CTL=0x072d`), edge-triggered VIC hwirq 34 (`INT_PWB_I2C`), TLMM GPIO 60/61 ALT1, and WinCE `I2C_HWReset_fcn_7500` explicit STOP + 10-clock SCL bus recovery (`naks=0`, `irq_timeouts=0` — [evidence/hw-i2c.txt](evidence/hw-i2c.txt)).
3. **CPU DVFS (`cpufreq-dt`) + Hardware SVS + AXI Bus Scaling** + **ARM1136 Hardware PMU** ([evidence/dvfs.txt](evidence/dvfs.txt)).
4. **Hardware Watchdog (`qcom-msm7k-wdt`)**: 32.768 kHz CSR GPT + ARM11 FIQ (NMI) `PS_HOLD` reset (`/dev/watchdog0`).
5. **Power Management & Hardware Wakeups**: `standby` (SWFI) + `mem` (Apps Power Collapse + TCXO-off `limit_sleep=0`), Power-button suspend (`systemd-logind` + GPIO 83 wake), clamshell slide-out wake (MicroP-KSC GPIO 27 + WinCE `uPKeyBlock(1)` `KSC_REG_KEYBLOCK 0x13` blocking pocket key presses in sleep), RTC `wakealarm`, and warm reboot ([evidence/suspend.txt](evidence/suspend.txt), [evidence/suspend-power-slide.txt](evidence/suspend-power-slide.txt)).
6. **HTC DEX IPC MFD & Real PMIC Regulators (`regulator-dummy = 0` consumers)**: Battery/Charger (`htc_rhodium_battery`), 12 PM7540 DEX rails (`&vreg_wlan` 2.85 V wired as real shared rail for SDCC1/I2C0/BMA150/camera-IO/BT-VDDIO; `&vreg_gp6` 2.85 V for SDCC2; `&vreg_gp1`/`gp3`/`gp5` for camera; `&vreg_rftx`/`rfrx2` for MDDI; `&vreg_vbat` 3.7 V for BT-VBAT), RTC (`rtc0`), and Vibrator.
7. **Full MDP 3.0.7 DRM/KMS (`drivers/gpu/drm/mdp2/qcom-mdp2.c`)**: 245.76 MHz MDDI, Primary+Overlay, 10 formats, PPP scale/rotate/CSC/blend, `FB_DAMAGE_CLIPS` partial updates, hardware TE VSYNC IRQ + tear-check, PMDH X-offset reset, HDMI-QMS seamless 48–64 / 48–81 Hz refresh switching, and `DISPOFF`/`DISPON` PM callbacks.
8. **ATI Imageon `0x5130` 3D/2D GPU** (`/dev/msm7k-grp` + zero-copy `dma_buf` DRM PRIME @ 58.4 fps).
9. **Qualcomm ADM / DMOV DMA Engine (`qcom-msm7k-adm`)**: Apps SD3 (`0xa9700c00`, VIC IRQ 21), 5 `dmaengine` channels (`4/5/6/8/10`, ch 7 reserved for NAND), **102.0 MiB/s** 1D & **99.3 MiB/s** 2D `BOX_MODE`, plus CRCI `DMA_SLAVE` for SDCC1 & SDCC2.
10. **Internal 512 MiB NAND Flash — Strictly Read-Only (`msm7k-nand-ro`) & On-Device Firmware/MAC Extraction**: Samsung x16 4-bit RS-ECC via ADM ch 7 (`mtd0` 36 MiB ARM9 MPU-locked `-EACCES`; `mtd1` 476 MiB RO @ **4.88 MiB/s**, 0 ECC errors), paired with standalone C99 [linux/extract-rhodium-fw.c](linux/extract-rhodium-fw.c) + [firmware.yaml](firmware.yaml) extracting all 3 Broadcom BCM4325D1 blobs bit-exact from IMGFS (5,604 files) directly on device ([evidence/firmware-extract.txt](evidence/firmware-extract.txt)).
11. **QDSP5 Hardware Video Decoder, JPEG Codec & H.263 Video Encoder (`qcom-msm7k-vdec`)**: `/dev/msm7k-vdec` (H.263 & bit-exact 640×480 H.264 @ 28.9 fps), `/dev/msm7k-jpeg` (`JPEGTASK` `mod=43` `task=8` queues `0x652`/`0x656`: 640×480 NV21 HW JPEG encode in **34.8 ms** at **51.35 dB Y** `ffmpeg` PSNR + 1:1 & 1/2 downscale HW JPEG decode in **40.3 / 27.5 ms**), and `/dev/msm7k-venc` (`VIDEOENCTASK` `mod=38` `task=5` queue `0x61a`: 352×288 CIF H.263 HW encode — I-frame **11.6 ms**, P-frames **30.9 ms / ~32.3 fps**, **48.6–52.0 dB Y** zero-error `ffmpeg` decode — [evidence/hw-jpeg-venc.txt](evidence/hw-jpeg-venc.txt)).
12. **QDSP5 ALSA Audio Capture, PCM Playback, MP3/AAC Compress-Offload & Physical Volume Keys (`msm7k-audrec`, `rhodium-volkeys`)**: 8/16 kHz mic capture (`pcmC0D0c`, >40 dB SNR), 8–48 kHz mono/stereo speaker & earpiece playback (`pcmC0D0p`, QDSP5 `AUDPPTASK` + `SND`/`AUDMGR` RPC + **TPA2016D2** I2C speaker amp — [evidence/audio-playback.txt](evidence/audio-playback.txt)), mainline **ALSA Compress-Offload (`/dev/snd/comprC0D0`)** tunnel-mode **MP3 & AAC** hardware decoding via QDSP5 `AUDPLAY0TASK` across **ARM11 Apps Power Collapse** ([evidence/audio-offload.txt](evidence/audio-offload.txt)), plus Debian `alsa-utils` and native `rhodium-volkeys` daemon ([linux/rhodium-volkeys.c](linux/rhodium-volkeys.c)) binding physical volume buttons (GPIOs 39/40) to ALSA `"Playback Volume"` ([evidence/audio-polish.txt](evidence/audio-polish.txt)).
13. **Dual Cameras — Front VGA & Rear 3.2 MP Autofocus (`msm7k-vfe` V4L2)**: `/dev/video0` Sharp `RJ6ABA100` VGA (`640×480` NV21/NV12) + `/dev/video1` Micron/Aptina **`MT9T013` 3.2 MP Bayer** (`1024×768` @ `14.9 fps` & **`2048×1536` @ `3.4 fps`** via QDSP5 VFE hardware Bayer ISP) + **VCM autofocus actuator** (`V4L2_CID_FOCUS_ABSOLUTE 0..255` — [evidence/rear-camera.txt](evidence/rear-camera.txt)).
14. **Wi-Fi (`BCM4325D1` SDIO on SDCC1 with ADM DMA, Factory MAC, & Modular Autoload)**: `cfg80211.ko` + `brcmfmac.ko` autoloaded by udev after `/` mounts, upstream-signed `wireless-regdb` `regulatory.db`, legacy BCM4325 `-EBADE` iovars silenced (`join_pref`/`nmode`/`vndr_ie`), and real per-unit HTC `00:23:76` MAC patched from `/dev/mtd1+0x00100000` (verified from WinCE `bcmsddhd.dll` `dev_GetEEPROMpoint`).
15. **microSD (SDCC2 with ADM DMA & GPIO 38 CD IRQ)**: 58.2 GiB SDXC @ **9.6–10.5 MB/s** reads / **7.1 MB/s** writes (~15% CPU, ~20× fewer IRQs), booting Debian 13 `trixie` directly via U-Boot 2ndstage `gkiw sdboot 0:1` ([evidence/sdboot.txt](evidence/sdboot.txt), [evidence/debian-trixie.txt](evidence/debian-trixie.txt)).
16. **Bluetooth (`BCM4325D1` UART2DM, Factory BD_ADDR, & HW Sleep) + FM Radio (`radio-bcm4325`)**: `hci_uart.ko` + `btbcm.ko` autoloaded by udev, real `vbat` + `&vreg_wlan` supplies, hardware **`BT_HOST_WAKE` IRQ (TLMM GPIO 94)** + `bcm_setup_sleep` (`0xfc27`), automatic factory HTC `00:09:2D` BD_ADDR via SPL SMI RAM `PA 0x00081c34` (`nvmem-rmem` `spl-bootinfo@81000` → `bt-bdaddr@c34` → `hci_bcm` → `btbcm_set_bdaddr 0xfc01`, originating at `/dev/mtd1+0x00103000`), and `/dev/radio0` V4L2 FM tuner ([evidence/bluetooth-fm.txt](evidence/bluetooth-fm.txt), [evidence/firmware-extract.txt](evidence/firmware-extract.txt)).
17. **GPS / AGPS** (`msm7k-gnss` PDAPI + `xtra.bin` + `GPSNMEA`, live unplugged 3D fix).
18. **SMEM + SMD RPMSG Bus** (all 9 channels: `RPCCALL`, `DS`, `DIAG`, `CONTROL`, `DATA1..3`, `DATA9`, `GPSNMEA`).
19. **Cellular Modem — VoWiFi SIM/USIM EAP-SIM & EAP-AKA Auth** (`gkiw-rhodium-sim-auth` over `DS` `/dev/ttyRPMSG0` — [evidence/sim-eap-auth.txt](evidence/sim-eap-auth.txt)).
20. **Cellular Modem — 3G HSDPA Mobile Data (`ppp0`)** (mainline `N_PPP` + `gkiw-rhodium-ppp` over `DS` + `DATA1`, live Orange France 3G roaming @ ~1.68 Mbps avg / ~3.0 Mbps steady — [evidence/mobile-data-3g.txt](evidence/mobile-data-3g.txt)).
21. **MicroP KLT/KSC + Sensors + Input + USB**: Interrupt-driven QWERTY/AZERTY keyboard & slide Hall switch (GPIO 27 IRQ), interrupt-driven direct buttons (`gpio-keys` GPIOs 83/39/40/18), interrupt-driven proximity sensor (GPIO 90 IRQ), manual LCD backlight (HW auto-backlight disabled), status/kbd/caps/fn LEDs, Ambient Light Sensor (`in_illuminance_raw`), BMA150 accelerometer on `&vreg_wlan`, TSSC Resistive Touchscreen & Zoom Bar, ChipIdea USB 2.0 UDC (`gkiw-adbd` over FunctionFS, clean `usb_phy_generic` optional `vbus`).
22. **ARMv6 Assembly Crypto (`CONFIG_CRYPTO_AES_ARM=y`)** + Linux 6.18 ARM asm SHA-1/256/512 & ChaCha20+Jitterentropy CRNG.

### Audited & Confirmed Hardware-Inaccessible to Apps (1 item)
- **Hardware Crypto Engine (`CE` @ `0xa8400000`) & Hardware TRNG/PRNG** ([evidence/wdt-als-nand-crypto.txt](evidence/wdt-als-nand-crypto.txt)): MPU-locked to ARM9 SecureMSM (`RAZ/WI` + external abort past `+0x140`); no Apps PRNG exists; AMSS SMD RPC `609 µs` floor is >50× slower than native ARM1136 asm crypto & `/dev/urandom` (`15.1 MiB/s`).

### Remaining Hardware Components Not Yet Implemented (3 items)
| # | Component | WinCE Driver / Evidence | Notes |
|---:|---|---|---|
| 1 | **Analog Composite TV-Out** | `disptools.dll` (`display_TVOut`, `display_set_TVOUT_region`) | MSM7200A built-in NTSC/PAL TV encoder routed out ExtUSB |
| 2 | **HTC H2W ExtUSB Accessory Bus** | `H2W_ACCESSORY.dll` | ExtUSB headset/remote/TV-out/car-kit detection (non-3.5 mm; intentionally skipped) |
| 3 | **USB OTG / Host Mode** | `msm7500usbfnhs.dll` (`0xa0800000` ChipIdea) | Currently `dr_mode = "peripheral"` only |

*(Optional modem/audio extras not needed for core bringup: legacy 2G/3G voice call & SMS RIL over `DS`/`CM`/`WMS`/`MVS` and Audience A1010 dual-mic noise-cancel DSP.)*

---

## 7. Hardware Milestones Summary

| Subsystem | Driver / Patch | Key Live Measurement | Evidence |
|---|---|---|---|
| **Accelerated Landscape Agent Terminal (`rhodium-term`)** | [rhodium-term.c](linux/rhodium-term.c), [rhodium-fonts.h](linux/rhodium-fonts.h), [rhodium-term.service](linux/rhodium-term.service) | Standalone DRM/KMS Atomic RGB565 terminal (**1.1 MiB RSS**, **3.46 ms** `FB_DAMAGE_CLIPS` partial updates, 60 Hz rock-solid default + optional `--hz` QMS), `SW_KEYPAD_SLIDE` landscape/portrait auto-rotation, 4 `xterm-256color`/TrueColor tabs + procedural Unicode box/Braille, AZERTY/QWERTY + `caps`/`fn` LEDs, Zoom Bar scrollback & touch status bar | [evidence/rhodium-term.txt](evidence/rhodium-term.txt) |
| **QDSP5 HW JPEG Codec & H.263 Video Encoder** | `qcom-msm7k-vdec`, `msm7k-adsp` ([0013](../../../soc/qcom/msm7200a/linux/patches/0013-soc-qcom-msm7k-rpccall-adsp.patch), [0019](../../../soc/qcom/msm7200a/linux/patches/0019-misc-qcom-msm7k-grp-and-vdec.patch)) | `/dev/msm7k-jpeg` (`JPEGTASK` 640×480 NV21 encode **34.8 ms** @ **51.35 dB Y** `ffmpeg` PSNR; 1:1 & 1/2 decode **40.3 / 27.5 ms**) + `/dev/msm7k-venc` (`VIDEOENCTASK` 352×288 H.263 I+14P @ **~32.3 fps**, **48.6–52.0 dB Y**, 0 `ffmpeg` errors) | [evidence/hw-jpeg-venc.txt](evidence/hw-jpeg-venc.txt) |
| **Kernel Hardening & Hardware Volume Keys** | `brcmfmac`, `board.dts`, `config.fragment`, `rhodium-volkeys.c` ([0002](linux/patches/0002-arm-dts-qcom-add-rhodium-dtb.patch), [0004](linux/patches/0004-wifi-brcmfmac-bcm4325-support.patch)) | `CONFIG_STRICT_KERNEL_RWX=y` + `STRICT_MODULE_RWX=y` (verified across `mem` Apps Power Collapse), `&sdcc2` `disable-wp;`, zero `-52` country spam, `alsa-utils` + native `rhodium-volkeys` daemon (GPIOs 39/40 → ALSA `"Playback Volume"`) | [evidence/audio-polish.txt](evidence/audio-polish.txt) |
| **Factory Wi-Fi & BT MACs + Modular Boot Polish** | `extract-rhodium-fw.c`, `nvmem-rmem`, `hci_bcm`, `btbcm`, `brcmfmac` ([0002](linux/patches/0002-arm-dts-qcom-add-rhodium-dtb.patch), [0004](linux/patches/0004-wifi-brcmfmac-bcm4325-support.patch), [0006](linux/patches/0006-bluetooth-bcm4325-uart-and-fm-radio.patch)) | NAND IMGFS C extractor (`3` blobs bit-exact) + factory Wi-Fi MAC (`00:23:76`, `mtd1+0x100000`) + automatic kernel BT BD_ADDR (`00:09:2D`, `mtd1+0x103000` → SPL `0x00081c34` → `nvmem-rmem`); modular `cfg80211`/`brcmfmac`/`hci_uart` autoload, `BT_HOST_WAKE` GPIO 94 IRQ, `regulator-dummy = 0` consumers, upstream-signed `regulatory.db`, zero `-52` spam | [evidence/firmware-extract.txt](evidence/firmware-extract.txt) |
| **Power-Button Suspend & Slide-Out Wake** | `gpio-msm7200a`, `pm-msm7200a`, `htc-microp`, `qcom-mdp2`, `i2c-msm7k` ([0001](../../../soc/qcom/msm7200a/linux/patches/0001-arm-msm7200a-armv6-platform.patch), [0005](linux/patches/0005-mfd-htc-microp.patch), [0007](../../../soc/qcom/msm7200a/linux/patches/0007-drm-qcom-mdp2.patch), [0008](../../../soc/qcom/msm7200a/linux/patches/0008-clk-gpio-msm7200a-sdcc.patch), [0023](../../../soc/qcom/msm7200a/linux/patches/0023-i2c-msm7k-hardware-controller.patch)) | 4/4 `mem` Apps Power Collapse cycles waking cleanly on clamshell slide-out (GPIO 27 + `uPKeyBlock(1)`) and Power button (GPIO 83), `irq_timeouts=0`, intact display/ADB/Wi-Fi | [evidence/suspend-power-slide.txt](evidence/suspend-power-slide.txt) |
| **Native HW I2C, IRQs & SDCC ADM DMA** | `i2c-msm7k`, `gpio-msm7200a`, `mmci` + `msm7k-adm`, `htc-microp` ([0008](../../../soc/qcom/msm7200a/linux/patches/0008-clk-gpio-msm7200a-sdcc.patch), [0022](../../../soc/qcom/msm7200a/linux/patches/0022-dmaengine-qcom-msm7k-adm.patch), [0023](../../../soc/qcom/msm7200a/linux/patches/0023-i2c-msm7k-hardware-controller.patch)) | 200 kHz HW I2C VIC 34 IRQ (`naks=0`); full 6-bank TLMM IRQ; QWERTY/prox/buttons/SD CD IRQ-driven; SDCC1/2 ADM CRCI DMA boosting microSD reads **7.9 → 9.6–10.5 MB/s** (~15% CPU) | [evidence/hw-i2c.txt](evidence/hw-i2c.txt), [evidence/irq-dma-cleanup.txt](evidence/irq-dma-cleanup.txt) |
| **U-Boot `sdboot` & Debian 13 `trixie`** | `msm7k_sdcc` U-Boot 2ndstage + Debian `armel` | Raw ARM32 `/2ndstage/{zImage,cmdline,dtbs}` microSD boot directly to `systemd` (`running`, 0 failed units, 47 MiB RAM used, 160 MiB LZ4 `zram0`, `gkiw-adbd`, Wi-Fi/BT, OpenSSH) | [evidence/sdboot.txt](evidence/sdboot.txt), [evidence/debian-trixie.txt](evidence/debian-trixie.txt) |
| **Rear 3.2 MP Autofocus Camera** | `msm7k-vfe` ([0015](../../../soc/qcom/msm7200a/linux/patches/0015-media-qcom-msm7k-vfe-camera.patch)) | Dual V4L2 (`/dev/video1` `MT9T013` ID `0x2600` + VCM `0x0c`, 32 MiB CMA): QDSP5 VFE Bayer ISP (`1024×768` @ **14.9 fps**, **3.2 MP `2048×1536`** @ **3.4 fps**, 10-bit ramp `0..254`), `V4L2_CID_FOCUS_ABSOLUTE` VCM sweep | [evidence/rear-camera.txt](evidence/rear-camera.txt) |
| **Display Overclock & KMS QMS** | `drivers/gpu/drm/mdp2/qcom-mdp2.c` ([0007](../../../soc/qcom/msm7200a/linux/patches/0007-drm-qcom-mdp2.patch)) | `PMDH_NS=0x0a04` (**245.76 MHz**, 15.41 ms full / 335 µs 16-row); seamless `flags=0` KMS `MODE_ID` switching **48–64 Hz** default / **48–81 Hz** unlocked (`0x0680` + scaled `0xd480`/`0xd680` + `MDP_SYNC_CONFIG_0`) | [evidence/display-qms-refresh.txt](evidence/display-qms-refresh.txt) |
| **TE VSYNC, Partial Updates & X-Offset Fix** | `qcom-mdp2` + `gpio-msm7200a` ([0007](../../../soc/qcom/msm7200a/linux/patches/0007-drm-qcom-mdp2.patch), [0008](../../../soc/qcom/msm7200a/linux/patches/0008-clk-gpio-msm7200a-sdcc.patch)) | Synchronous PMDH reset (`0x556500e3`) fixes X-offset; `FB_DAMAGE_CLIPS` **46×** faster; GPIO 97 hardware TE IRQ + MDP tear-check (`+0xbc000=0x82`) | [evidence/display-te-damage-xoff.txt](evidence/display-te-damage-xoff.txt) |
| **ALSA Audio & QDSP5 MP3/AAC Offload** | `msm7k-audrec`, `msm7k-adsp`, `pm-msm7200a` ([0001](../../../soc/qcom/msm7200a/linux/patches/0001-arm-msm7200a-armv6-platform.patch), [0013](../../../soc/qcom/msm7200a/linux/patches/0013-soc-qcom-msm7k-rpccall-adsp.patch), [0014](../../../soc/qcom/msm7200a/linux/patches/0014-sound-arm-msm7k-audrec.patch)) | QDSP5 `AUDPPTASK` HostPCM (`pcmC0D0p`) + `AUDPLAY0TASK` ALSA Compress-Offload (`comprC0D0`, MP3 & AAC tunnel decode up to `61,440 B` / ~3.84 s chunks) + `SMEM[95]` `INT_ADSP_A11` (`pending=0x200`) wakeup across 3+3 `mem` Apps Power Collapse cycles | [evidence/audio-playback.txt](evidence/audio-playback.txt), [evidence/audio-offload.txt](evidence/audio-offload.txt) |
| **3G HSDPA Mobile Data** | `msm7k_smd` + `N_PPP` ([0016](../../../soc/qcom/msm7200a/linux/patches/0016-rpmsg-msm7k-wince-smd.patch)) | Live Orange France 3G roaming (`ppp0` over `DS` + `DATA1`): `ping 1.1.1.1` 0% loss, HTTP, **~1.68 Mbps avg / ~3.0 Mbps steady** | [evidence/mobile-data-3g.txt](evidence/mobile-data-3g.txt) |
| **VoWiFi SIM EAP-SIM/AKA** | `gkiw-rhodium-sim-auth` | Live 1.8 V USIM `AT+CSIM` logical channel: `EF_ICCID`/`EF_IMSI`, EAP-SIM `(SRES, Kc)` (`SW=9000`), EAP-AKA Milenage `f1` | [evidence/sim-eap-auth.txt](evidence/sim-eap-auth.txt) |
| **ADM / DMOV DMA Engine** | `qcom-msm7k-adm` ([0022](../../../soc/qcom/msm7200a/linux/patches/0022-dmaengine-qcom-msm7k-adm.patch)) | 5 SD3 ch (`4/5/6/8/10`), VIC IRQ 21, **102.0 MiB/s** 1D & **99.3 MiB/s** 2D `BOX_MODE` (~1.85× CPU uncached) | [evidence/adm-dma.txt](evidence/adm-dma.txt) |
| **HW Watchdog, ALS & RO NAND** | `qcom-msm7k-wdt`, `htc-microp`, `msm7k-nand-ro` ([0020](../../../soc/qcom/msm7200a/linux/patches/0020-watchdog-qcom-msm7k-wdt.patch), [0021](../../../soc/qcom/msm7200a/linux/patches/0021-mtd-msm7k-nand-ro.patch)) | FIQ NMI `PS_HOLD` bite reset; MDDI ALS (`0x5e03`) + manual backlight; 476 MiB RO NAND @ **4.88 MiB/s**, 0 ECC errors | [evidence/wdt-als-nand-crypto.txt](evidence/wdt-als-nand-crypto.txt) |
