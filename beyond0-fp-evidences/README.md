# Beyond0lte fingerprint (Egis ET523) — evidence dossier

Everything measured/inferred while bringing up fingerprint on
SM-G970F (beyond0lte, Exynos9820) under mainline Linux + ported
TEEgris tzdev. Companion to
`device/samsung/beyond0lte/linux/README.md` (board bringup log);
this folder is the deep evidence record for the FP SPI problem.

## TL;DR

- **RESOLVED 2026-12-16 — root cause found and fixed.** Mainline
  left the `SYSREG_PERIC0` PCLK gate (`CMU_PERIC0 + 0x2058`,
  `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK`) disabled at `0x00100000`
  while stock keeps it on (`0x00200000`). The secure FINGER SPI
  driver writes the USI00 SPI mode register in `SYSREG_PERIC0`
  (`0x10421004`); with that PCLK off the secure mode write is lost,
  USI00 stays unconfigured, and every transfer times out (WriteRead
  errno 62 / SPIWrite errno 16). Writing `0x2058 = 0x00200000`
  live fixed prep41 immediately (3 ms, ret op 41); marking
  `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` `CLK_IS_CRITICAL` in
  `drivers/clk/samsung/clk-exynos9820.c` makes it `0x00300000` at
  boot and full `fpclient_timed` now completes prep62, prep41
  (3 ms), prep42 (3 ms), prep0 and logs the sensor firmware
  `ET523_1.7.4_R3.6`. Patch:
  `device/samsung/beyond0lte/linux/clk-exynos9820-sysreg-pclk.patch`.
- Why the earlier search missed it: mainline's raw reads were
  compared against stock's *semantic* `vclk` rates, not stock's
  *raw* gate registers. A later injected stock-kernel probe showed
  stock keeps all gates in auto mode (`0x00200000`), while mainline
  forces `GATE_MANUAL` (`0x00300000` for enabled gates and
  `0x00100000` for 22 bootloader-off gates). `0x2058` was one of
  those 22.
- Historical failure signature before the fix: tzdev, SRPMB/RPMB,
  ACSD, trustlet deploy/open, trivial TA invokes, pinmux (TA-set),
  TZPC setup (`set_fp_tzpc result : 0x7`) and sensor power all
  worked; every secure SPI transfer failed inside SK blowfish
  (WriteRead ETIMEDOUT 62; SPIWrite EBUSY 16 / USI00 TX_DONE=0).
  ITMON AXI latches and PPMPU fail-info were clean after prep41
  (no fabric/firewall fault). See `01`, `02`, `07`, `08`, `09`.
- Negative axes tested before resolution (kept as evidence):
  PL330/SPDMA, QCH, BTS QoS, PLL/mux/div/BUSC, PMUCAL subset,
  memory hand-off SMC / SK heap overlap (bounce buffers are
  one-page allocations from SK's boot-configured heap), uH/RKP
  EL2 ownership, tzdev protocol/container parity, property
  forwarding. Mainline PL330/s3c64xx SPI DMA was fixed separately
  (4BURST + alignment gate).
- EL2 is owned by Samsung's uH micro-hypervisor (`uh` partition,
  `GREENTEA`, RKP); U-Boot and Linux run at EL1. Stock kernel
  initializes/talks to uH via `uh_call` = `hvc #0`; mainline has
  no uH calls and its DT reserves `el2_code`/`el2_earlymem` no-map.
  This was not the SPI blocker; see `06`.

## Contents

| File | What |
|---|---|
| `01-failure-signature.md` | Exact failure behaviour + SW log excerpts |
| `02-ruled-out.md` | Every eliminated hypothesis with evidence |
| `03-ta-and-cmd16.md` | FINGER TA command map, cmd16 dispatch, sensor selection, SPI cfg struct |
| `04-fpcsmc.md` | FP_CSMC (BL package) decompiled contract |
| `05-sk-and-libtzsl.md` | SK/TEEgris architecture, libteesl/libtzsl/libtzld, blowfish, log tap, SRPMB SMC |
| `06-hardware-state.md` | Measured register state: clocks, PMU idle-IP, GIC, sysreg, pinmux, GPIOs, PL330 |
| `07-differential-tests.md` | esecom / Samsung Pay / MST / PROCA / phys:// survey / gating experiment |
| `08-reproduction.md` | Exact boot + stack-load + client commands to reproduce |
| `09-remaining.md` | Resolved root cause and historical remaining-hypothesis log |
| `10-sk-memory-and-smc.md` | SK page allocator/region table, DMA bounce buffers, memory-map comparison, tz_cma/SMC hand-off ruled out |
| `artifacts/sk-full2.bin` | Reconstructed SK image (0x50000 bytes): code segment at offset 0x0 (BL file 0x264000, load VA `0xfffffffff0000000`) + data segment at offset 0x40000 (BL file 0x2a4000); import in Ghidra at base `0xfffffffff0000000` |
| `artifacts/ta.dis` | `objdump -d` of the FINGER trustlet ELF (`fp-ta.elf`, 164098 lines) |
| `artifacts/uh.bin` | Raw 2 MiB dump of the internal `uh` partition (`/dev/sda10`, GPT LBA 21632..22143): Samsung uH EL2 micro-hypervisor firmware (`GREENTEA` magic, RKP strings), sha256 `6a04f7534ecf7be3cec4862997bce97de7c81a15c0014e84abfc446269785fe7` |

## Artifacts

- `artifacts/sk-full2.bin`: rebuilt from the boot-LUN dump
  `bl-sdb.img`; mapping: VA `0xfffffffff0000000` + off
  `< 0x40000` → file `0x264000 + off`; VA off `>= 0x40000` →
  file `0x2a4000 + (off - 0x40000)`. Project used for the
  decompilation notes: Ghidra project `SKProj2`.
- `artifacts/ta.dis`: disassembly of the FINGER TA ELF
  (`fp-ta.elf`, base addresses as in the ELF; symbols from
  `ta.dis` offsets are quoted throughout 03/05/07).
- `artifacts/uh.bin`: exact 2 MiB raw dump of the internal `uh`
  partition (`/dev/sda10`, read twice and identical, sha256
  `6a04f7534ecf7be3cec4862997bce97de7c81a15c0014e84abfc446269785fe7`).
  First bytes `GREENTEA`; contains `RKP_*` strings. This is the
  EL2 micro-hypervisor image S-Boot loads to `el2_code@0x87000000`
  (see 06-hardware-state.md).

## Key identifiers (quick reference)

- Sensor: EgisTec **ET523** (`etspi,et5xx`, DT `etspi-chipid="ET523"`),
  ID regs FD/FE/FF = `00/17/05`, ready reg 0x00 = `0xAA` (vendor driver).
- Bus: USI00/SPI1 (`spi@0x10450000`, GIC SPI 382), 12.5 MHz, mode 1.
  Pins: gpp0-0 clk, gpp0-1 mosi, gpp0-2 miso, gpp0-3 cs (FUNC_2);
  DRDY gpa1-3; RST gpg0-7; SLEEP gpg0-6; LDO gph1-0.
- FINGER TA UUID: `00000000-0000-0000-0000-46494e474552`.
  Sibling variant `...46494e474502` ("FINGE\x02") is SK-registered
  but its image is not in /vendor/tee or the startup container.
- SK = Samsung Secure Kernel (BL32 SecureOS/TEEgris, S-EL1);
  trustlets at S-EL0; "blowfish" = SK SPI driver (`tlSecSPI*`).
- Boot: stock BL2/S-Boot → harness U-Boot (BL33, in boot partition)
  → mainline kernel. Watchdog-recovery boots reload U-Boot
  (`fastboot usb 0`); a direct S-Boot bypass was never achieved
  (unsigned recovery/BCB rejected).

## Current device state

Phone booted via S-Boot → U-Boot fastboot → fixed kernel image
`/tmp/opencode/b0lte-fpfix.img` (same ramdisk/DTB as
b0lte-adb4.img, plus `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` marked
`CLK_IS_CRITICAL`; raw `CMU_PERIC0+0x2058 = 0x00300000`);
stack loaded (tzdev + srpmb + fpclkhold + fppwr + fpdevctrl +
fpdiag2 + tzdaemon/tzts via propshim2, ACSD Ready); full
`fpclient_timed` passes prep62=62, prep41=41 (3 ms), prep42=42
(3 ms), prep0 (firmware ET523_1.7.4_R3.6). b0lte-adb4.img is the
pre-fix fallback and must not be left running for fingerprint.
Heartbeat running on host.
Snapshots: `.bootloader/tzdev-fp-wip{6,7,8,9}-20261213.tar.gz`,
`.bootloader/tas-stock-20261213.tar.gz`.
