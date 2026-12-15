# Beyond0lte fingerprint (Egis ET523) — evidence dossier

Everything measured/inferred while bringing up fingerprint on
SM-G970F (beyond0lte, Exynos9820) under mainline Linux + ported
TEEgris tzdev. Companion to
`device/samsung/beyond0lte/linux/README.md` (board bringup log);
this folder is the deep evidence record for the FP SPI problem.

## TL;DR

- Everything up to the SPI transfer works: tzdev, SRPMB/RPMB, ACSD,
  trustlet deploy/open, trivial TA invokes, pinmux (TA-set), TZPC
  setup (`set_fp_tzpc result : 0x7`), clocks, sensor power.
- Every SPI transfer inside SK's blowfish driver fails:
  WriteRead returns ETIMEDOUT (errno 62; ~200 µs sync-fail for
  cmd16 arg2, ~1 s polls in retry loops), while SPIWrite returns
  EBUSY (errno 16, USI00 TX_DONE=0 after SPDMA TX completed 0).
  TA converts to −1 in-band; TEEC invoke itself succeeds.
  ITMON AXI latches and PPMPU fail-info are clean after prep41
  (no fabric/firewall fault; see 07/06).
- Every NWd/U-Boot-side explanation we could construct has been
  tested and eliminated (see `02-ruled-out.md`). Gating USI00
  clocks changes the failure from fast −1 to a whole-system wedge,
  proving SK does reach USI00 MMIO/clock domain and fails on a
  status check there.
- Remaining explanations are SK-internal (encrypted image) or
  blind spots (property forwarding). See `09-remaining.md`.
- Two adjacent findings from 2026-12-15: SK's SPI DMA engine is
  SPDMA at 0x1a2d0000 (not PL330, not USI-internal), and its
  bounce buffers are one-page allocations from SK's own
  boot-configured heap, not from any NWd-registered area. No
  memory-handoff SMC exists (tz_cma is compiled out in stock);
  S-Boot's Linux memory windows match our DTS exactly, so NWd
  cannot allocate over SK's heap. See `10-sk-memory-and-smc.md`
  and `07-differential-tests.md`. Mainline PL330/s3c64xx SPI DMA
  was fixed separately (4BURST + alignment gate).
- Stock GSI clock/PMU/BTS ground truth captured and every
  differing mainline register replayed exactly (BUSC mux/div,
  USI00 div, pmucal DRCG/MEMCLK/HCHGEN, QE_SPDMA BTS QoS): all
  negative. Mainline never probes USI00. Remaining difference is
  secure-only state inside USI00/SPDMA; see `07`/`09`.
- EL2 is owned by Samsung's uH micro-hypervisor (`uh` partition,
  `GREENTEA`, RKP); U-Boot and Linux run at EL1. Stock kernel
  initializes/talks to uH via `uh_call` = `hvc #0`; mainline has
  no uH calls and its DT reserves `el2_code`/`el2_earlymem` no-map.
  See `06` for the EL1/EL2 evidence and shim-hypervisor consequence.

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
| `09-remaining.md` | Ranked remaining hypotheses + what would falsify each |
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
  → mainline kernel. Watchdog-recovery boots go S-Boot→kernel
  directly (U-Boot skipped) with identical FP behaviour.

## Current device state

Phone booted via S-Boot → U-Boot fastboot → kernel image
`/tmp/opencode/b0lte-adb4.img` (mainline kernel with the
PL330/s3c64xx 4BURST+alignment DMA fix, pdma0/spi_2 DT, plus
the existing ramdisk); stack loaded (tzdev + srpmb + fpclkhold
+ fppwr + fpdevctrl + fpdiag2 + tzdaemon/tzts via propshim2,
ACSD Ready); baseline prep62 = 62 (ok), prep41 = ret8 /
1001 ms. b0lte-adb3.img remains the pre-fix fallback image.
Heartbeat running on host.
Snapshots: `.bootloader/tzdev-fp-wip{6,7,8,9}-20261213.tar.gz`,
`.bootloader/tas-stock-20261213.tar.gz`.
