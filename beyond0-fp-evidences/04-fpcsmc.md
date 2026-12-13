# FP_CSMC (BL package) — decompiled contract

Source: `/dev/sdb` SPKG at 0x1c3e00 ("TEEGRIS_EXYNOS9820_CSMC",
size 0x2578), ELF entry 0x2000, ~800 instructions. Full disassembly:
host `fpcsmc.dis`. Strings: `set_fp_tzpc_secure(spi|usi|gpio)`,
`set_fp_tzpc result : 0x%lx`, `FP_CSMC : FP_TEST_FASTCALL %d`;
imports `ese_tzpc_configs`, `ese_gpio_configs`, `func_table`
(BL-patched per board at load).

## Entry contract

Entry `(x0 = arg0, x1 = struct*)`, struct = `{u64 cmd, u64 arg0,
u64 arg1}`. MMIO via helpers 0x2b40 (read) / 0x2bb8 (write) over
EL3 phys-map helper 0x2a90 (func_table[10]).

## Dispatch

| cmd | Handler | Semantics |
|---|---|---|
| 10 | 0x21d0 | **set_fp_tzpc setup.** arg0 bitfield: bits31:30 select TZPC table A (0→table@0x4000), bits29:28 select GPIO table B (0→0x4048), bits27:24 pinmux mode nibble (arg fields replicated into CON/PUD/DRV masks for two pin groups), bits1:0 action flags per entry type (1=write mask value, 2=RMW clear bits, 3=read-verify). Refcounted state at +176; returns 0x10 if already set up. |
| 11 | 0x2488 | Apply table-B "on" values (helper 0x2108 arg=0: for 6 entries stride 16, RMW `base+off` with val@+12, mask@+20); optional status read if arg0≠0. Requires state≠0 else 0x10. |
| 12 | 0x24f8 | Apply table-B "off" values (0x2108 arg=1, val@+16); optional status read. |
| 20 | 0x2a40 | Read PERIC1 pinctrl 0x10832000, clear bits11:8 (mask 0xfffff0ff), write back, return −1 if bits11:8 still set else 0. |
| 100 | 0x2968 | Subtype dispatch on arg0 (arg1 in struct+16): 1→0x26d8, 2→0x2820 (PERIC0 pinmux writers, values mirror TA's fp_set_poweron_inactive/poweroff), 6→0x25a8 (USI00 TZPC probe: write 0x20→0x10410208, read 0x10410200 bit5; else write 0x400000, return bit22; then mask 0x10432000 low byte), 3→FP_TEST_FASTCALL log + fail −2, others→log + −2. |
| other | — | return −1 |

## Tables (as baked)

Table A (0x4000, 3 entries × 0x18 used by cmd10 loop):
`{type, pad, base, off, val, mask}` —
(3, 0x10810200, 8, 0, 0x400), (3, 0x10810200, 8, 0, 0x20000000),
(2, 0x10832000, 0, 0, 0x55). All PERIC1 addresses — the baked
tables are *not* beyond0lte's (PERIC0 FP); BL patches them at
load via the `ese_*_configs` imports. Table B (0x4048,
6 entries × 0x10 for helper 0x2108): base_hi 0x10830000 also
PERIC1 pinctrl — same caveat.

## Who calls it

Not the TA (EL0 cannot SMC). SK blowfish driver and/or S-Boot.
Runtime evidence: `set_fp_tzpc result : 0x7` in SW log at boot
in our flow too — cmd10 completed all three sub-results
(spi/usi/gpio). FP_CSMC does not touch USI reset, sysreg mode,
or clock muxes — only TZPC regions and GPIO/pinmux registers.

## TA-internal mirrors

The TA replicates the pinmux part itself via `phys://` mmap
(helpers at TA 0xece8/0xeb80/0xee28) with register values
identical to FP_CSMC cmd100 subtypes 1/2. Sensor power GPIOs
are *not* driven by these helpers (pinmux only).
