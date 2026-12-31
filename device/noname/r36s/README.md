# R36S Handheld Game Console (`noname/r36s`)

Mainline Linux `6.18.67` bringup on the R36S handheld game console (Rockchip RK3326 / PX30, K36 `rf3536k3ka` variant, 768 MiB LPDDR3, RK817 PMIC, Mali-G31 MP2 GPU), booting untethered from microSD at AArch64 EL2 under upstream open-source TF-A v2.12.0 BL31 (`PLAT=px30`, PSCI 1.1, **zero proprietary TEE/BL31**) and `gki_world` 2ndstage U-Boot.

## Verified Subsystems

- **Core / Boot & Storage**:
  - Untethered boot from OS microSD (`mmc0`, `ff370000.mmc`, UHS-I SDR104 @ 100 MHz): BootROM → stock DDR V2.08 + miniloader → `gki_world` 2ndstage U-Boot → OSS TF-A BL31 → `gkiw sdboot 0:1` → Linux `6.18.67` → Debian 13 (`trixie`) arm64.
  - Secondary GAME microSD slot (`mmc1`, `ff380000.mmc`, UHS-I SDR104 @ 100 MHz, card-detect `GPIO0_PA2`).
  - 4/4 Cortex-A35 CPUs online, 768 MiB LPDDR3 (`0x30000000`), DesignWare hardware watchdog (`ff1e0000.watchdog`), `ramoops@1c000000`, `nvmem` OTP, and clean boot **without** `clk_ignore_unused` or `pd_ignore_unused` (all unused power domains—`gmac`, `gpu`, `sdcard`, `mmc_nand`, `vi`, `vpu`, and `vo` when blanked—gate `off-0` cleanly when idle).
  - Direct MaskROM USB boot ([harness/usbboot.py](harness/usbboot.py)) and 2ndstage filesystem flashing (`fastboot flash mmc0:1:2ndstage/Image.gz ...`); see [harness/README.md](harness/README.md).
- **Display & Seamless 48–240 Hz KMS**:
  - Native Rockchip VOP-big (`ff460000.vop`) + DW-MIPI-DSI (`ff450000.dsi`) + INNO D-PHY (`ff2e0000.phy`) + NewVision NV3051D 3.5" 640×480 panel (`noname,r36s-panel` in [0001-drm-panel-nv3051d-add-r36s-panel.patch](linux/patches/0001-drm-panel-nv3051d-add-r36s-panel.patch), 4-lane non-continuous clock).
  - **Seamless VFP refresh-rate switching** ([0002-drm-rockchip-vop-seamless-vfp-modeset.patch](linux/patches/0002-drm-rockchip-vop-seamless-vfp-modeset.patch)): single `90 MHz` pixel-clock link across 7 modes—**120 Hz (`PREFERRED`)**, 240, 144, 100, 80, 60, and 48 Hz—switching tear-free via pure atomic commits (no `DRM_MODE_ATOMIC_ALLOW_MODESET`, no link re-init).
  - **PWM Backlight** (`pwm1`, 40 kHz): smooth 101-step perceptual ramp (`0..100`, `num-interpolated-steps = <10>`, default `80`).
- **GPU (Mali-G31 MP2 — Panfrost & PanVK)**:
  - `panfrost 1.4.0` (`ff400000.gpu`, `/dev/dri/card1` + `/dev/dri/renderD128`) with devfreq DVFS (`200 / 300 / 400 / 480 MHz`, `vdd_logic` `950..1125 mV`).
  - Verified live on Debian 13 (Mesa `25.0.7`):
    - **OpenGL ES 3.1 (`Panfrost`)**: `kmscube` locked **119.96 FPS** @ 120 Hz.
    - **Vulkan 1.0 (`PanVK`, `PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1`)**: direct zero-copy `DRM_FORMAT_MOD_LINEAR` dma-buf export → Rockchip VOP KMS scanout (`vkcube-kms`) at locked **119.95 FPS** (`640x480@120Hz`) and **240.13 FPS** (`640x480@240Hz`).
- **Video Decode & 2D Scaling (`Hantro VPU` → `Rockchip RGA2` → `KMS`)**:
  - **Hantro VPU** (`ff442000.video-codec`, `rockchip,px30-vpu` + `vpu_mmu`): built-in stateless V4L2 decoder (`/dev/video2`: H.264 / VP8 / MPEG-2) and JPEG encoder (`/dev/video1`).
  - **Rockchip RGA2** (`ff480000.rga`, HW rev `0x04.00`, `/dev/video0`): 2D hardware scaler & CSC (`PX30_PD_VO`, 300 MHz `SCLK_RGA_CORE`/`ACLK_RGA`).
  - [0004-media-rockchip-rga-prefer-single-plane-nv12.patch](linux/patches/0004-media-rockchip-rga-prefer-single-plane-nv12.patch) fixes zero-copy `NV12` DMABUF import from Hantro into RGA2 (single-plane `NV12` selection for GStreamer `v4l2convert` and fixing `fill_descriptors()` off-by-one/oversized `sg_table` rejection on Hantro capture buffers with trailing motion-vector storage).
  - Verified live on Debian 13 (GStreamer `1.26.2`: `v4l2slh264dec ! v4l2convert output-io-mode=dmabuf-import capture-io-mode=dmabuf ! video/x-raw,width=640,height=480,format=BGRx ! kmssink`):
    - Pure Hantro `1280×720` H.264 High decode: **175.4 FPS** (480 frames in 2.74 s).
    - Full zero-copy `1280×720` H.264 → RGA2 `640×480 BGRx` → KMS: **60 fps** synced at **~4.4% CPU** with zero warnings, and **109.7 FPS** unlocked (480/480 Hantro VDPU IRQs + 480/480 RGA2 IRQs, VPU/RGA auto-suspend to `off-0` when idle).
- **Hardware Crypto v2 & TRNG (`ff0b0000.crypto`)**:
  - Shared driver [global/drivers/crypto/rockchip-crypto-v2/rk_crypto_v2.c](../../../global/drivers/crypto/rockchip-crypto-v2/rk_crypto_v2.c) (wired via [0005-crypto-rockchip-wire-rk-crypto-v2.patch](linux/patches/0005-crypto-rockchip-wire-rk-crypto-v2.patch)), IRQ-driven LLI DMA engine + runtime PM autosuspend (all 4 crypto clocks gate `suspended` when idle).
  - **TRNG (`/dev/hwrng`, `px30-trng`, quality `900`)**: integrated 256-bit oscillator ring at `+0x0400`.
  - **14 hardware algorithms** — 8 skciphers (`ecb/cbc/ctr/xts(aes)`, `ecb/cbc(des)`, `ecb/cbc(des3_ede)`) and 6 hashes (`md5`, `sha1`, `sha224`, `sha256`, `sha384`, `sha512`) — **14/14 passed** Linux `6.18` `CONFIG_CRYPTO_SELFTESTS_FULL` fuzzing (**17,110 hardware IRQs**, 0 warnings), with `CONFIG_CRYPTO_SELFTESTS=y` active at boot.
  - Measured `AF_ALG` hardware throughput on silicon: **SHA-1 265 MB/s**, **SHA-256 250 MB/s**, **MD5 103 MB/s**, **SHA-512 62 MB/s**, **AES-128 ECB/CBC/CTR ~31–32 MB/s**.
- **Thermal, DVFS, Cooling Zones & DDR Bandwidth Monitor**:
  - `&tsadc` (`thermal_zone0` `soc-thermal`, `thermal_zone1` `gpu-thermal`), CPUfreq `policy0` (`schedutil`, 7 OPPs `408..1296 MHz` on `vdd_arm` `950..1350 mV`), and passive cooling bindings (`cpufreq-cpu0` + `devfreq-ff400000.gpu`) live-verified via thermal emulation.
  - **DDR Bandwidth Monitor (`ff610000.dfi`)**: mainline `rockchip-dfi` (`compatible = "rockchip,px30-dfi", "rockchip,rk3568-dfi"`, zero kernel patches) exposing both `/sys/class/devfreq-event/event0` and the `rockchip_ddr` `perf` PMU (`cycles`, `read-bytes`, `write-bytes`, `bytes`), live-calibrated on LPDDR3-664 (`332 MHz` clock, 32-bit bus, `2,656 MB/s` theoretical peak; `~1,700–1,776 MB/s` sustained).
- **Power Management (CPUidle, Suspend-to-RAM, Battery/Charger, Poweroff)**:
  - **CPUidle**: PSCI 1.1 `psci_idle` (`WFI`, `cpu-sleep`, `cluster-sleep`) with `rk_timer` (GIC SPI 62) broadcast wakeup across all 4 cores; hardware core power-gating verified in `PMU_PWRDN_ST` (`0xff000020`).
  - **Runtime Idle Power Optimizations** (live-verified **−40 mW** default / **−50 mW** with LED off + 408 MHz at blanked idle):
    - [0006-drm-rockchip-dsi-release-runtime-pm-after-bind.patch](linux/patches/0006-drm-rockchip-dsi-release-runtime-pm-after-bind.patch): releases bind-time DSI runtime PM refcount so `ff450000.dsi`, `ff2e0000.phy`, `pll_cpll`, and `PX30_PD_VO` all gate `off-0` when blanked (and resume cleanly on unblank).
    - [0007-asoc-rk817-gate-mclk-when-codec-idle.patch](linux/patches/0007-asoc-rk817-gate-mclk-when-codec-idle.patch): gates RK817 codec 100 MHz `clk_i2s1_out` MCLK and drops idle bias when audio is inactive (`clk_i2s1_out` toggles `0 -> 1 -> 0` automatically around playback).
    - [0008-clk-rockchip-px30-drop-unused-npll-critical.patch](linux/patches/0008-clk-rockchip-px30-drop-unused-npll-critical.patch): drops unused `pll_npll`, `aclk_gpu_niu`, `aclk_vi_niu`, `hclk_vi_niu`, `clk_uart2`, and `pclk_uart2` from `px30_cru_critical_clocks`.
    - [0009-soc-rockchip-grf-enable-px30-ddrc-powerdown.patch](linux/patches/0009-soc-rockchip-grf-enable-px30-ddrc-powerdown.patch): enables Synopsys `uMCTL2` LPDDR3 automatic precharge power-down **and** auto self-refresh (`PWRCTL = 0x0b`, default `PWRTMG = 0x00402010`; preserved across `mem` suspend by TF-A). Combined with deferrable `adc-keys` and the 90 MHz burst DSI link (77% blanking gap at 60 Hz), this drops blanked idle to **−29.3 mW** above the 80 mA USB floor and cuts `60 Hz` (`BL=0`) display power by **−54 mW** vs a stock 22.5 MHz link (`119.9 mW` vs `173.9 mW`, making `120 Hz @ 90 MHz` only `+10 mW` over stock `60 Hz @ 22.5 MHz`). See [harness/ddrbench/README.md](harness/ddrbench/README.md) for the standalone bare-metal `PMUSRAM` DDR power evidence.
    - [0010-asoc-rockchip-i2s-gate-hclk-in-runtime-pm.patch](linux/patches/0010-asoc-rockchip-i2s-gate-hclk-in-runtime-pm.patch): gates 150 MHz `hclk_i2s1` in `rockchip_i2s` runtime suspend/resume (`0 -> 1 -> 0` around playback).
    - [0011-input-poller-deferrable-for-slow-pollers.patch](linux/patches/0011-input-poller-deferrable-for-slow-pollers.patch): uses `INIT_DEFERRABLE_WORK` for `>=100 ms` input pollers so 10 Hz `adc-keys` coalesces with other wakeups (`saradc` IRQs dropped from ~30/s to ~1/s at idle).
    - Dropped unused `vdd_1v5_dvp` (`LDO_REG9`) and idle `vcc_sd2` (`LDO_REG8`) `regulator-always-on` / `regulator-boot-on` in [board.dts](linux/board.dts).
  - **Deep Suspend-to-RAM (`mem`)**: all 13 RK817 `regulator-state-mem` rails configured in [board.dts](linux/board.dts) (`vcc_ddr` + `vdd_logic @ 0.95 V` + PMU/SD rails on; `vdd_arm`, `vcc_3v0`, `vdd_1v5_dvp` off on `pmic_sleep` `GPIO0_PA4`). Verified `s2idle` and deep `mem` suspend across 6 s and 25 s (>21 s `dw_wdt` HW max) RTC wakes as well as **Power-button wake** (`rk805-pwrkey` via `GPIO0_PB2`), with clean resume of all 4 CPUs, DSI display/backlight, PanVK 120 FPS, audio, both SD cards, and USB gadget.
  - **Battery & Charger**: RK817 PMIC (`i2c0 @ 0x20`), 10 mΩ sense resistor, stock 2808 mAh OCV table, DC5V charging input, RTC (`rtc0`), and clean `poweroff`.
- **Audio (`rk817_int`)**:
  - RK3326 `&i2s1_2ch` + RK817 codec via mainline `simple-audio-card`: internal Class-D speaker (`SPKO`), stereo 3.5 mm headphones (`HPOL`/`HPOR`, verified L/R channels), and headphone jack detect (`GPIO2_PC6` active-high).
- **Controls & LEDs** (100% mainline, zero kernel patches):
  - **17 GPIO gamepad buttons** (`gpio-keys`: D-pad, A/B/X/Y, L1/L2/R1/R2, Select, Start, FN→`BTN_MODE`, L3/R3) + **Power button** (`rk805-pwrkey`).
  - **Volume +/-** (`adc-keys` on `saradc 2`, 15 mV / 295 mV).
  - **Dual analog sticks** (`adc-joystick` + `io-channel-mux` + `gpio-mux` on `GPIO2_PB7`/`PC0`, enable hog `GPIO2_PB4` low → `saradc 1`, calibrated `85..900` across `ABS_X/Y/RX/RY`).
  - **LEDs**: `blue:status` (`GPIO0_PA0`, active-high, default on) and `red:charging` (`GPIO0_PC1`, active-high, `rk817-battery-charging` trigger). (No vibration motor is populated on this board.)
- **USB OTG Dual-Role (`ff300000.usb`)**:
  - `dr_mode = "otg"` + `usb-role-switch` (`role-switch-default-mode = "peripheral"` for ADB/ACM/NCM gadget), chained 5 V VBUS (`usb_midu` RK817 `BOOST` 5.0 V → `otg_switch` → `vcc5v0_otg` `GPIO3_PA4` from stock `otg-gpio`), built-in host class drivers (HID, mass storage, ACM, USB Ethernet/serial), and [0003-phy-rockchip-inno-usb2-skip-otg-sm-with-role-switch.patch](linux/patches/0003-phy-rockchip-inno-usb2-skip-otg-sm-with-role-switch.patch) so the USB2 PHY stays powered and skips BC1.2 charger detection when `dwc2` switches to host mode via `/sys/class/usb_role/ff300000.usb-role-switch/role`. *(Note: the R36S USB-C OTG port has no CC controller IC, so USB host peripherals require a passive USB-C-to-A OTG adapter rather than native CC-negotiated USB-C hubs.)*

## Building & Deploying

```sh
# 1. Build Linux 6.18.67 Image, DTB, and harness boot-linux.img
device/noname/r36s/linux/build-linux.sh

# 2. Deploy kernel & DTB to a booted OS SD card (over ADB or 2ndstage fastboot)
gzip -9 -c .bootloader/build-r36s-linux/Image > /tmp/Image.gz
fastboot -s 1e9d326c010be78f flash mmc0:1:2ndstage/Image.gz /tmp/Image.gz
fastboot -s 1e9d326c010be78f flash mmc0:1:2ndstage/dtbs/rockchip/rk3326-gkiw-r36s.dtb \
    .bootloader/build-r36s-linux/rk3326-noname-r36s.dtb
```
