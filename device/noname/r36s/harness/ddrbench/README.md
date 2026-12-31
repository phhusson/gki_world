# R36S (`RK3326` / `PX30`) Bare-Metal `PMUSRAM` DDR Power Bench

Standalone ~3.4 KiB AArch64 EL3 payload that executes strictly from internal
`PMUSRAM` (`0xff020000`) immediately after stock stage-1 LPDDR3 init—with zero
Linux, GPU, display, SD card, or USB noise—to isolate the real power cost of
DDR clock scaling (`sclk_ddrc` `664 → 332 → 166 → 83 MHz`), `uMCTL2`
auto power-down, forced self-refresh, and active DRAM bus traffic.

It samples the RK817 PMIC gas-gauge ADC on `i2c0` (`0xff180000`, addr `0x20`)
under a fixed 80 mA USB input current clamp (`0xE5 = 0xd9`, verified via
`0xEB = 0xc7`), writes the raw results struct (`magic = 0x44445242`, `"DDRB"`)
to DRAM `0x1c180000`, restores `0xE5 = 0xdb`, and chainloads into the appended
OSS TF-A `BL31 + U-Boot` bundle so the results can be read over fastboot:

```sh
fastboot -s 1e9d326c010be78f oem uboot-cmd:"md.l 0x1c180000 0x36"
```

## Building & Running

```sh
make -C device/noname/r36s/harness/ddrbench
python3 -c '
import os, sys
sys.path.insert(0, "device/noname/r36s/harness")
import usbboot
bl31 = ".bootloader/build-r36s/bl31.elf"
uboot = open(".bootloader/build-r36s/u-boot-dtb.bin", "rb").read()
wrapped = usbboot.wrap_with_bl31(bl31, uboot)
bench = open("device/noname/r36s/harness/ddrbench/ddrbench.bin", "rb").read()
open("/tmp/ddrbench-stage2.bin", "wb").write(bench.ljust(0x2000, b"\x00") + wrapped)
'
device/noname/r36s/harness/usbboot.py --no-bl31 --stage2 /tmp/ddrbench-stage2.bin
```

## Captured Evidence (R36S Silicon, `RK817_ID = 0x817a`, `eb = 0xc7`)

| State | `CLKSEL_CON2` | `PWRCTL` | `STAT` | Bat Draw (above 80 mA USB) | ΔmW vs 664 Normal | Step ΔmW |
|---|---:|---:|---:|---:|---:|---:|
| **664 MHz Normal (no PD)** | `0x0b00` | `0x08` | `0x01` | 212.3 mW (`50.9 mA @ 4.170 V`) | baseline | — |
| **664 MHz auto-PD (`0x0a`)** | `0x0b00` | `0x0a` | `0x01` | 208.0 mW (`49.9 mA @ 4.170 V`) | −4.3 mW *(−6.5 mW post)* | −4.3 mW |
| **664 MHz Self-Refresh** | `0x0b00` | `0x28` | `0x23` | **155.7 mW** (`37.3 mA @ 4.171 V`) | **−56.6 mW** | **−52.3 mW** |
| **332 MHz Self-Refresh (`÷2`)** | `0x0b01` | `0x28` | `0x23` | **144.2 mW** (`34.6 mA @ 4.171 V`) | **−68.1 mW** | **−11.5 mW** |
| **166 MHz Self-Refresh (`÷4`)** | `0x0b02` | `0x28` | `0x23` | 140.6 mW (`33.7 mA @ 4.171 V`) | −71.7 mW | −3.6 mW |
| **83 MHz Self-Refresh (`÷8`)** | `0x0b03` | `0x28` | `0x23` | 139.2 mW (`33.4 mA @ 4.171 V`) | −73.1 mW | −1.4 mW |
| **664 MHz DRAM R/W Stress** | `0x0b00` | `0x0a` | `0x02` | 268.0 mW (`64.3 mA @ 4.167 V`) | +55.7 mW | — |
| **664 MHz auto-PD (post)** | `0x0b00` | `0x0a` | `0x01` | 205.8 mW (`49.4 mA @ 4.169 V`) | −6.5 mW | — |

Key finding: **Self-Refresh (`−56.6 mW`) saves ~5× more power than halving `sclk_ddrc` (`664 → 332 MHz`: `−11.5 mW`).**
