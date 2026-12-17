# MSM7200A second-stage bootloader

Development-only second stage for Qualcomm MSM7200A (ARM1136EJ-S, ARMv6)
devices. The first board is the HTC Touch Pro2 (`rhodium`); the device layer is
[`device/htc/rhodium`](../../../device/htc/rhodium/).

## Architecture notes

- **CPU**: ARM1136EJ-S (`CPU_ARM1136`), 32-bit ARMv6. Unlike `ARCH_SNAPDRAGON`
  (ARM64) or `ARCH_MSM8909` (ARMv7 Cortex-A7), there is no ARM generic timer;
  timekeeping uses the always-on 32.768 kHz General Purpose Timer (`GPT`) in
  the MSM7x00 CSR block (`0xc0100000`).
- **Peripheral Port Remap (`CP15 c15, c2, 4`)**: Windows Mobile clears
  `CP15 c15, c2, 4` to `0` while running with the MMU on. When HaRET disables
  the MMU to enter U-Boot, all MMIO accesses to `0xa0000000..0xdfffffff` stall
  unless `arch/arm/cpu/arm1136/start.S` reprograms `CP15 c15, c2, 4 = 0x80000016`
  (base `0x80000000`, size 2 GiB).
- **Console / Serial**: `serial_msm7k` (`qcom,msm-uart`) is included for boards
  with a clocked UART; `rhodium` uses `nulldev-serial` and logs to the
  persistent `gkiw_log` ring buffer (`0x1a100000`) to avoid touching unclocked
  UART MMIO.
- **USB**: ChipIdea HS OTG at `0xa0800000` (`qcom,ci-hdrc` + `ci_udc`). Clocks
  and ULPI PHY power are inherited from Windows Mobile when chainloaded via
  HaRET; the minimal `qcom,usb-hs-phy-msm7k` driver configures `PORT_PTS_ULPI`.
- **Watchdog**: MSM7200A has no APPS hardware watchdog in `0xc0100000`
  (`0xc0100020..0xc01000ff` are RAZ/WI; APPS WDT0 was introduced on
  QSD8x50/MSM8x60).

## Build

Requires a 32-bit ARM cross-compiler (e.g. `arm-none-eabi-` or
`arm-linux-gnueabi-`):

```sh
CROSS_COMPILE=arm-none-eabi- \
global/harness/2ndstage/scripts/build.sh \
    --soc device/htc/rhodium/harness/2ndstage.conf
```

Outputs:
- `.bootloader/build-msm7200a/u-boot-dtb.bin` (raw payload for HaRET)
