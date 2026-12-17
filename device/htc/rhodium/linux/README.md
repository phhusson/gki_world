# HTC Touch Pro2 (Rhodium) — Linux 6.18.65 bringup

Mainline Linux 6.18.65 (`armv6l`, pure ARM1136EJ-S without ARMv6K/Thumb-2) booted
via Windows Mobile → headless HaRET → U-Boot 2ndstage → `fastboot boot`.

## Hardware bringup status

| Subsystem | Status | Notes |
| --- | --- | --- |
| CPU (`ARM1136EJ-S` r1p2, `0x4117b362`) | Working | Pure ARMv6 (`CPU_V6`, no `CPU_V6K`); `ARM_ERRATA_411920` enabled |
| Memory (dual-bank EBI1) | Working | Bank 0 `0x10000000..0x16c00000` (108 MiB) + Bank 1 `0x20000000..0x28000000` (128 MiB); 225 MiB usable after reserved regions |
| Peripheral Port (`0x88000000..0xd0000000`) | Working | `msm7200a_map_io` clears `CP15 c15, c2, 4` and remaps `MT_DEVICE` to `MT_DEVICE_NONSHARED` (`TEX=2, C=0, B=0`) |
| Interrupt controller (`qcom,msm7200a-vic`) | Working | 64-IRQ VIC at `0xc0000000` |
| Timer (`qcom,msm7200a-timer`) | Working | 19.2 MHz free-running DGT at `0xc0100000` (clocksource + `sched_clock` + `delay_timer` + IRQ 8 oneshot clockevent) |
| USB gadget (`ci_hdrc.0` at `0xa0800000`, IRQ 47) | Working | Enumerates `gkiw-adbd` (`18d1:4ee7`, serial `rhodium-4117b362`) + FunctionFS ADB shell |
| Warm reboot (`htc,msm7200a-dex-reboot`) | Working | SMEM DEX `0x8e` + `0x01ffc0a0` BIT(4) ack + GPIO 25 (`PS_HOLD`) low; cleanly reboots back to Windows Mobile |
| `pstore`/`ramoops` (`0x27e00000`, 1 MiB) | Registered | Live at runtime; note that HTC SPL / Windows Mobile zeroes EBI1 Bank 1 on reset, so `ramoops` does not persist across a full reboot through Windows Mobile |

## Building

1. Apply `soc/qcom/msm7200a/linux/patches/*.patch` and
   `device/htc/rhodium/linux/patches/*.patch` onto Linux `v6.18.65`
   (`4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`) and copy
   `device/htc/rhodium/linux/board.dts` to
   `arch/arm/boot/dts/qcom/qcom-msm7200a-htc-rhodium.dts`.
2. Merge `allnoconfig` + `soc/qcom/msm7200a/config.fragment` +
   `device/htc/rhodium/linux/config.fragment`, then build `zImage` and
   `qcom/qcom-msm7200a-htc-rhodium.dtb` with `arm-none-eabi-gcc`.
3. Build the ARMv6 static initramfs with a pure ARMv6/v5TE toolchain (e.g.
   `zig cc -target arm-linux-musleabi -mcpu=arm1136j_s` + Debian `armel`
   static busybox; avoid `armhf` / ARMv6K / Thumb-2 binaries).
4. Package an Android v0 boot image with `soc/qcom/msm7200a/linux/mklinuximg.sh`
   (uses `kernel_offset=0x00010000` to bypass U-Boot's `0x10008000` XIP
   placeholder check) and boot with `fastboot -s rhodium-4117b362 boot <image>`.
