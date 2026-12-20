# HTC Touch Pro2 (Rhodium) — Linux 6.18.65 bringup

Mainline Linux 6.18.65 (`armv6l`, pure ARM1136EJ-S without ARMv6K/Thumb-2) booted
via Windows Mobile → headless HaRET → U-Boot 2ndstage (`gkiw sdboot 0:1` directly
to Debian 13 `trixie` `armel` on microSD, or `fastboot boot`). See
[../hardware_audit_report.md](../hardware_audit_report.md) for the full hardware
audit and benchmark report.

## Hardware bringup status

| Subsystem | Status | Notes |
| --- | --- | --- |
| CPU (`ARM1136EJ-S` r1p2, `0x4117b362`) | Working | Pure ARMv6 (`CPU_V6`, no `CPU_V6K`); `ARM_ERRATA_411920`, `HIGH_RES_TIMERS`, `NO_HZ_IDLE`, `COMPAT_32BIT_TIME` enabled |
| Memory (dual-bank EBI1) | Working | Bank 0 `0x10000000..0x16c00000` (108 MiB) + Bank 1 `0x20000000..0x28000000` (128 MiB); ~200 MiB MemTotal + 32 MiB CMA |
| Peripheral Port (`0x88000000..0xd0000000`) | Working | `msm7200a_map_io` clears `CP15 c15, c2, 4` and remaps `MT_DEVICE` to `MT_DEVICE_NONSHARED` (`TEX=2, C=0, B=0`) |
| Interrupt controller (`qcom,msm7200a-vic`) | Working | 64-IRQ VIC at `0xc0000000` |
| Timer (`qcom,msm7200a-timer`) | Working | 19.2 MHz free-running DGT at `0xc0100000` (clocksource + `sched_clock` + `delay_timer` + IRQ 8 oneshot clockevent) |
| ARM9 DEX IPC (`htc,msm7200a-dex`) | Working | Mainline MFD bus (`drivers/mfd/htc-dex.c`) replacing legacy `msm_proc_comm_wince`; owns SMEM `0x01ffc000` + `A2M_INT_6` (`0xc0100418`) |
| Warm reboot (`htc,msm7200a-dex-reboot`) | Working | Child of `htc-dex`: DEX `0x8e` + `0x01ffc0a0` BIT(4) ack + GPIO 25 (`PS_HOLD`) low; cleanly reboots back to Windows Mobile |
| Battery & USB charger (`htc,rhodium-battery`) | Working | Child of `htc-dex`: exposes `battery` (mV, uA, temp, capacity, status, `charge_behaviour` auto/inhibit-charge) + `usb` (online, 500 mA), calibrated from WinCE `battery.dll` |
| PMIC voltage regulators (`htc,msm7200a-dex-regulator`) | Working | Child of `htc-dex`: 12 PM7540 rails (`rftx`, `rfrx2`, `gp1`..`gp6`, `wlan`, `mmc`, `ruim`, `boost`) via DEX `0x15`/`0x16` (`BIT(id)`); `htc-dex` also implements DEX `0x1a` + `SMEM 0x01ffc130` (verified rejected as `0x21a` on Rhodium AMSS, so board DT sets `htc,no-voltage-control`) |
| Real-Time Clock (`htc,msm7200a-dex-rtc`) | Working | Child of `htc-dex`: `rtc0` (`hctosys`, `hwclock`, `wakealarm`), 1980-01-01 epoch over DEX `0x81`/`0x82`/`0x84` verified from WinCE `nk.exe` |
| Display (`qcom,msm7200a-mdp`) | Working | Full MDP 3.0.7 DRM/KMS (`drivers/gpu/drm/mdp2/qcom-mdp2.c`, `0xaa200000`, VIC IRQ 19 + TLMM GPIO 97 TE IRQ): Primary + Overlay planes, 10 formats, PPP hardware scale/rotate/CSC/alpha blend, `FB_DAMAGE_CLIPS` partial updates (`335 µs` 16-row), synchronous PMDH MDDI reset, `245.76 MHz` PMDH link (`0x0a04`), hardware TE VSYNC + tear-check, seamless QMS `48–64 Hz` (`81 Hz` via `allow_partial_refresh_rates=1`), and `DISPOFF`/`DISPON` suspend/resume PM |
| Clocks & TLMM GPIO (`clk-msm7200a`, `gpio-msm7200a`) | Working | `CLK_CTL` (`0xa8600000`) SDCC1/2 dividers + 122-pin TLMM GPIO/pinmux (`gc.base = -1` dynamic allocation) & full 6-bank `irq_chip` (VIC 32 Group 1 + VIC 33 Bank 1 + dual-edge emulation + ARM9 SMEM `0xef55c` deep-sleep wakeup & `syscore` save/restore) over `0xa9000000..0xa9300000` |
| I2C bus (`qcom,msm7200a-i2c` at `0xa9900000`) | Working | Native MSM7200A hardware I2C (`i2c-msm7k`, 200 kHz `I2C_CLK_CTL=0x072d`, `I2C_NS_REG=0x0a00`, VIC 34 edge IRQ, TLMM GPIO 60/61 ALT1, `/dev/i2c-0`) |
| Accelerometer (`bosch,bma150` at `0x38`) | Working | Unmodified mainline `bma180` IIO driver (`in_accel_{x,y,z}_raw`, `in_temp_raw`) powered by shared `&vreg_wlan` (2.85 V) |
| MicroP-KLT (`htc,microp-klt` at `0x66`) | Working | `htc-microp`: FW `0x0a88`, IIO ambient light sensor (`in_illuminance_raw`, reg `0x22`/`0x31`), `rhodium-backlight`, status/GPO LEDs, and interrupt-driven proximity sensor (GPIO 90 dual-edge IRQ) |
| MicroP-KSC (`htc,microp-ksc` at `0x67`) | Working | `htc-microp`: FW `0x0488`, interrupt-driven QWERTY/AZERTY keypad FIFO (TLMM GPIO 27 active-low IRQ, `keypad.dll` scancode table + `htc,keymap` DT overrides), `SW_KEYPAD_SLIDE`, and deep-sleep slide-out `wakeup-source` (`KSC_REG_KEYBLOCK` blocks keys in sleep while letting slide-out wake) |
| Direct GPIO buttons (`gpio-keys`) | Working | Interrupt-driven Power (GPIO 83, `wakeup-source`, `systemd-logind` suspend), Vol Up (GPIO 39), Vol Down (GPIO 40), End Call (GPIO 18) — active-low with TLMM internal pull-up |
| Resistive touchscreen (`qcom,msm7200a-tssc`) | Working | Integrated MSM7200A TSSC (`0xaa300100` + ADIE `0xa8100018`, VIC IRQs 30/31, verified from `touch.dll`): 200 Hz `BTN_TOUCH` / `ABS_X` / `ABS_Y` / `ABS_PRESSURE`, bezel-calibrated `X=[115..899]`, `Y=[123..934]`, inverted X+Y |
| Vibrator (`htc,msm7200a-dex-vibra`) | Working | Child of `htc-dex` (DEX `0x17`/`0x18`, verified from `OEM_Misc.dll`): `FF_RUMBLE` input + `/sys/class/leds/vibrator` |
| SDCC1 + Wi-Fi (`mmci-pl18x` + `brcmfmac`) | Working | Mainline `mmci` with ADM `BOX_MODE` CRCI DMA (ch 8, CRCI 6) on SDCC1 (`0xa0400000`, IRQ 24), real `&vreg_wlan` (`2850 mV`), and `mmc-pwrseq-simple` (GPIO 93 `WL_REG_ON`); modular `cfg80211` + `brcmfmac` autoloaded by udev, upstream-signed `regulatory.db`, factory HTC `00:23:76` MAC from `/dev/mtd1+0x100000` |
| Bluetooth + FM (`hci_bcm` + `radio-bcm4325`) | Working | BCM4325D1 over UART2DM (`0xa0300000`, 921.6 kbps), modular `hci_uart` + `btbcm` autoloaded by udev, `&vreg_vbat` + `&vreg_wlan` supplies, hardware `BT_HOST_WAKE` IRQ (GPIO 94) + `bcm_setup_sleep`, automatic factory HTC `00:09:2D` BD_ADDR via SPL SMI RAM `PA 0x00081c34` (`nvmem-rmem`), and `/dev/radio0` V4L2 FM radio |
| SDCC2 + microSD (`mmci-pl18x` + `msm7k-adm`) | Working | Mainline `mmci` with ADM `BOX_MODE` CRCI DMA (ch 10, CRCI 7) on SDCC2 (`0xa0500000`, IRQ 26), `&vreg_gp6` (`2850 mV`), and GPIO 38 CD IRQ: `9.6–10.5 MB/s` reads / `7.1 MB/s` writes (~15% CPU) |
| USB gadget (`ci_hdrc.0` at `0xa0800000`, IRQ 47) | Working | Enumerates `gkiw-adbd` (`18d1:4ee7`, serial `rhodium-4117b362`) + FunctionFS ADB shell |
| Cameras (`qcom,msm7200a-vfe`) | Working | Dual-node V4L2 driver (`msm7k-vfe`): `/dev/video0` front VGA `RJ6ABA100` (`640×480` NV21/NV12) + `/dev/video1` rear 3.2 MP `MT9T013` (`1024×768` & `2048×1536` NV21/NV12 via QDSP5 VFE hardware Bayer ISP) + VCM autofocus (`V4L2_CID_FOCUS_ABSOLUTE`), exposure/gain/WB + software AE |
| `pstore`/`ramoops` (`0x27e00000`, 1 MiB) | Registered | Live at runtime; note that HTC SPL / Windows Mobile zeroes EBI1 Bank 1 on reset, so `ramoops` does not persist across a full reboot through Windows Mobile |

## Wi-Fi & Bluetooth firmware extraction

The Broadcom BCM4325D1 Wi-Fi firmware, board NVRAM, and Bluetooth/FM patchram
are proprietary and not stored in this repository. They are listed in
`device/htc/rhodium/firmware.yaml` and can be extracted directly from the
read-only internal NAND IMGFS partition (`/dev/mtd1`, `"nand-apps-ro"`; note
`/dev/mtd0` is ARM9 MPU-protected and returns `-EACCES`) using
`device/htc/rhodium/linux/extract-rhodium-fw.c`:

```sh
zig cc -target arm-linux-musleabi -mcpu=arm1136j_s -O2 -static \
    -o extract-rhodium-fw device/htc/rhodium/linux/extract-rhodium-fw.c
./extract-rhodium-fw /dev/mtd1 /lib/firmware/brcm
```

This extracts (bit-exact):
- `rtecdc.bin` → `/lib/firmware/brcm/brcmfmac4325-sdio.bin` (313,500 B)
- `nvram.txt` (CR stripped, with per-unit factory `macaddr=` patched from `/dev/mtd1` offset `0x00100000`, matching WinCE `bcmsddhd.dll` `dev_GetEEPROMpoint`) → `/lib/firmware/brcm/brcmfmac4325-sdio.txt` (450 B)
- `BCM4325D1_004.002.004.0071.0072.hcd` → `/lib/firmware/brcm/BCM4325D1.htc,rhodium.hcd` (8,245 B)

The per-unit factory Bluetooth BD_ADDR is stored in 6 raw HCI little-endian
bytes at `/dev/mtd1` offset `0x00103000` (inspectable with
`extract-rhodium-fw --bt-mac /dev/mtd1`). HTC SPL copies it to SMI shared RAM
`PA 0x00081c34` on every boot, where the kernel reads it automatically via
`nvmem-rmem` (`spl-bootinfo@81000` / `bt-bdaddr@c34`) and programs it into
BCM4325D1 via `btbcm_set_bdaddr` (`HCI_VS_Write_BD_ADDR 0xfc01`).

## Building

1. Apply `soc/qcom/msm7200a/linux/patches/*.patch` and
   `device/htc/rhodium/linux/patches/*.patch` onto Linux `v6.18.65`
   (`4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`) and copy
   `device/htc/rhodium/linux/board.dts` to
   `arch/arm/boot/dts/qcom/qcom-msm7200a-htc-rhodium.dts`.
2. Merge `allnoconfig` + `soc/qcom/msm7200a/config.fragment` +
   `device/htc/rhodium/linux/config.fragment`, then build `zImage`, `modules`,
   and `qcom/qcom-msm7200a-htc-rhodium.dtb` with `arm-none-eabi-gcc`.
3. Install `zImage` and `qcom-msm7200a-htc-rhodium.dtb` onto FAT32 `/boot/2ndstage/`
   (`zImage` and `dtbs/msm7200a-htc-rhodium.dtb`) and install kernel modules
   (`cfg80211`, `brcmfmac`, `hci_uart`, `btbcm`) into `/lib/modules/` on the
   Debian `trixie` `armel` rootfs (`/dev/mmcblk1p2`), plus `wireless-regdb`
   selected to `regulatory.db-upstream`.
4. Alternatively, package an Android v0 boot image with `soc/qcom/msm7200a/linux/mklinuximg.sh`
   (uses `kernel_offset=0x00010000` to bypass U-Boot's `0x10008000` XIP
   placeholder check) and boot with `fastboot -s rhodium-4117b362 boot <image>`.
