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
- Every SPI transfer inside SK's blowfish driver fails with
  ETIMEDOUT (~200 µs sync-fail for cmd16 arg2; ~1 s cadence in
  retry loops), then EBUSY on retry. TA converts to −1 in-band;
  TEEC invoke itself succeeds.
- Every NWd/U-Boot-side explanation we could construct has been
  tested and eliminated (see `02-ruled-out.md`). Gating USI00
  clocks changes the failure from fast −1 to a whole-system wedge,
  proving SK does reach USI00 MMIO/clock domain and fails on a
  status check there.
- Remaining explanations are SK-internal (encrypted image) or
  blind spots (property forwarding). See `09-remaining.md`.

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

Phone booted (S-Boot fastboot → kernel), stack loaded
(tzdev + srpmb + fpclkhold + fppwr + tzdaemon/tzts), baseline
cmd16 arg2 = −1 fast return. Heartbeat running on host.
Snapshots: `.bootloader/tzdev-fp-wip{6,7,8,9}-20261213.tar.gz`,
`.bootloader/tas-stock-20261213.tar.gz`.
