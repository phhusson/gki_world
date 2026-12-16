# Ruled out (each tested live unless noted)

> **UPDATE 2026-12-16 — root cause found (`SYSREG_PERIC0` PCLK).**
> Raw stock-kernel register dumps (injected probe, see 07) showed
> this file's earlier claim that mainline gate state matched stock
> was wrong: mainline forces gate manual mode and left 22 gates
> off, including `CMU_PERIC0+0x2058` (`SYSREG_PERIC0` PCLK,
> mainline `0x00100000`, stock `0x00200000`). Fixing that single
> gate live restored prep41 in 3 ms; `CLK_IS_CRITICAL` in
> `clk-exynos9820.c` fixes it at boot. The entries below are
> historical negative results; the "S-Boot-direct boots fail the
> same" remark was never actually achieved (unsigned recovery was
> rejected, see 07). Use 07/09 for the resolution.

## Pinmux (gpp0-0..3)
TA sets it itself via `phys://` mmap of PERIC0 pinctrl
(`fp_set_poweron_active`, TA 0xece8, called from SPIInit wrapper
0x89e0 at every cmd16 dispatch, cf. 0xcf3c):
CON+0x00 |= 0x2222, PUD+0x08 |= 0x3111, DRV+0x0c |= 0x2222
(low halves). NWd readbacks confirm PUD/DRV landed
(0x1111/0x2222 low). NWd/U-Boot writes to these fields are
TZPC-ignored (CON reads masked 0 for NWd).

## TZPC secure setup
SW log `set_fp_tzpc result : 0x7` at boot (~9 s): FP_CSMC cmd10
ran, spi+usi+gpio sub-results all pass. Runs identically in our
boot chain (S-Boot/SK side, not DTB-derived).

## Stock GSI clock/QoS/PMU differential (2026-12-15, all negative)

GSI ground truth from `vclk`/`clk_info` on the working stock
kernel (FP unlock verified): BUSC mux `MUX_CLKCMU_BUSC_BUS`
value 2 (400 MHz, PLL_SHARED2_DIV2), BUSC div
`CLKCMU_BUSC_BUS` value 1 (200 MHz), `DIV_CLK_BUSC_BUSP`
value 1 (100 MHz), SPDMA/QE gates on at 200/100 MHz,
PERIC0 IP mux/div 1/1 (200 MHz), BUS mux/div 1/5
(66.67 MHz), USI00 mux 1 (200 MHz), USI00 div value 3
(50 MHz), USI01 div 1 (100 MHz), USI00/SPDMA/QE QCH
`0x3f0002`. Full table and raw mainline dump in 07.

Mainline raw diffs found: `CMU_TOP+0x100c=0` (stock 2),
`+0x1808=0` (stock 1), `CMU_PERIC0+0x1804=0` (stock 3);
plus stock's pmucal DRCG/MEMCLK/HCHGEN register values and
stock's BTS QoS enable on QE_SPDMA (`TREX_CON=1`,
`RCON/WCON=0x4101`, MO limits 4/4/1; mainline `TREX_CON=0`).
**Correction (2026-12-16):** the earlier claim that all gate bits
matched was based on stock semantic `vclk` rates, not raw gate
registers. Stock raw gates are all `0x00200000` (auto); mainline
is `0x00300000` (manual on) or `0x00100000` (manual off) for 22
gates. In particular `CMU_PERIC0+0x2058` (`SYSREG_PERIC0` PCLK)
is `0x00200000` on stock and `0x00100000` on mainline — the actual
root cause of the SPI failure.

All diffs were replayed exactly (readbacks verified) and
tested one by one and combined with prep41:
- BUSC mux=2 / div=1 / USI00 div=3 (individually and together)
- full `pmucal_lpm_init` subset on SYSREG_PERIC0/BUSC/PERIS/
  CORE + CMU_TOP/PERIS/CORE HCHGEN
- exact `bts_setqos(BS_DEFAULT)` on QE_SPDMA `0x1a330000`
All gave prep41 ret8 / 1001 ms unchanged. Live clock-gate
tests: clearing USI00 IPCLK gate (0x206c bit21) or forcing
SPDMA ACLK gate closed (0x212c MANUAL+CG_VAL=0) wedges the
system; auto-clearing the SPDMA gate (0x212c->0) has no
effect. Also confirmed mainline never probes USI00 (`usi0`
DT disabled, no `10450000.spi` device), so Linux cannot have
perturbed TZPC-owned USI00/USI_CON/SW_CONF state.

## USI00 clocks (incl. CMU_TOP upstream — reviewer follow-up)
All gates on, measured repeatedly: CMU_PERIC0 0x202c/0x206c/0x2070
= 0x00300000; full parent chain 200 MHz ipclk / 66 MHz pclk.
Mux 0x0180 = 0x10 (sel=1 at bit4, valid parent), divider 0x1804 = 0
(200 MHz). Vendor contract is 50 MHz (`clk_set_rate(speed*4)` in
etspi driver); forcing div field=3 changed nothing.
PERIC0 has no genpd power domain (always on).
Gating clocks off changes behaviour to whole-system wedge
(see 01) — proving clock reaches the IP when on.
Reviewer follow-up (raw CMU_TOP, base 0x1a240000): muxBUS=1
muxIP=1 divBUS=5 divIP=1 gatBUS=gatIP=0x300000 — upstream branch
enabled; USI01 (working) shares dout_cmu_peric0_ip parent with
identical mux sel (0x01a0=0x10). Mux bypass test (write 0 to
CMU_PERIC0+0x0180 → OSCCLK 26 MHz direct, bypassing CMU_TOP
entirely): arg2 still ETIMEDOUTs identically. Polling all CMU
regs during an invoke (237k samples): SK touches **no** CMU
register (mux/div/gates static), so earlier div/mux tests were
not overwritten by SK. Dead-IPCLK theories refuted.
(Bootargs do include clk_ignore_unused, so clk_disable_unused
never runs; modules load after initcalls but hold state.)

## SW_CONF sysreg mode (**root cause: SYSREG_PERIC0 PCLK gate**)
Vendor: USI00 mode reg at sysreg_peric0+0x1004 (0x10421004);
+0x1008 is the usi_0_i2c companion (our DTS offset 0x1008 is
wrong). NWd writes of SPI value (2) to both offsets had no effect
because `CMU_PERIC0+0x2058` (`SYSREG_PERIC0` PCLK gate) was left
disabled by mainline clocks (`0x00100000`; stock `0x00200000`).
With that gate running, the secure world's SW_CONF/mode write
works and USI00 shifts normally. Reads of sysreg are masked to 0
from NWd (all USIs, incl. known-good USI01). Vendor usi_v2.c
skips FP channel mode writes, so SK/secure world owns the mode.

## GIC routing (USI00 SPI = GIC_SPI 382 = INTID 414)
Correction (reviewer): earlier measurements targeted INTID 382
(= GIC_SPI 350) — wrong IRQ. Correct INTID 414 (IGROUPR12 bit30,
ITARGETSR[414], IPRIORITYR[414]): NS view IGROUPR12=0,
ITARGETSR=0x01, IPRIORITY=0xa0 (readable ⇒ not Group0 per GICv2
RAZ/WI rules for Group0), ISENABLER12=0x10000000 (bit30 clear),
ISPENDR12=0. Writing IGROUPR12 bit30 from NWd is also ignored
(secure-bank locked). Full IPRIORITYR scan (INTID 32..639):
128 reads of 0x00, all in unimplemented range ≥512 — no
Group0-visible SPIs. Polling ISPENDR12 bit30 during arg2:
IRQ never fires — expected, because SK's SPI driver (SPDMA
path or its PIO branch) polls status registers and never
enables the USI interrupt; the NWd vendor spi-s3c64xx uses IRQ
only on its own DMA path, which is not used for FP. Stock
confirmation (GSI, vendor kernel, successful FP unlock):
/proc/interrupts GIC 414 (spi-s3c64xx registered by NWd
driver) stays 0 on all CPUs after unlock — the real transfer
happens inside SK via SPDMA, status-polled. ACPM
debugfs log_level readback is counter-like garbage; writes
have no effect (not a usable knob). EL3 firmware (identical in both
chains; direct S-Boot bypass was never achieved) owns the secure
assignment; NWd cannot alter or read it. EL3 SFR SMC reads
denied (-1, allowlist). U-Boot patch 0023 touched the wrong
bit of the wrong IRQ register — no-op either way.

## DMA / PL330
- PL330 IP alive: ID/CIDR regs read sane (0x30/0x13/0x34/0x00/0x0d
  at 0xFE0+). Clock is HWACG/QCH (ACPM), self-ungates on access;
  mainline models no gate for it.
- Wrappers (ar/aw/inst at 0x1A2E4400+) read 0 = AXI addr bits
  [35:32], programmed per-transfer by whoever owns the DMAC.
  Stock NWd leaving stale values doesn't affect SK → SK programs
  its own. Irrelevant here (see next).
- Vendor NWd threshold (spi-s3c64xx: len ≤ 64B → PIO) applies
  to the normal-world driver only, not to SK. SK's own SPI
  driver (WriteRead 0x363c) chooses DMA vs PIO from the DMA
  flag in the TA's SPI cfg (ctx+0x18); the FINGER TA hardcodes
  DMA=1, so **every** transfer (including the 3–9 byte register
  transfers) runs on SK's DMA engine. That engine is SPDMA at
  phys 0x1A2D0000, identified from SK's device table (VA
  0x489b8 hwctx, +0x00 = engine base), not from stock DTS.
  So PL330/PDMA0 staying untouched during invokes is expected,
  and the earlier "FP transfers are PIO" conclusion was wrong.
- SPDMA is TZPC-protected from NWd (0x1A2D0000 reads abort);
  its clock domain is GATE_SPDMA/SPDMA_QCH (ACPM/QCH, parent
  UMUX_CLKCMU_BUSC_BUS). SPDMA init 0x2158 (BUS_COMPONENT
  0x1A210208/218) also aborts from NWd. Clocks/QCH/gates were
  replicated/swept anyway (see 07) with no effect.
- etspi driver's own DMA-clock enable (`fp_spi_dma="apb_pclk"`)
  is compiled only for EXYNOS7870/7880; on 9820 it's absent.
- PL330 (the *non-secure* engine at 0x1A2E0000) was brought up
  separately in mainline on 2026-12-15 (DT node + s3c64xx
  4BURST/alignment fix): memcpy and aligned slave TX/RX to the
  USI01 FIFO complete. That proves the BUSC→PERIC0 DMA fabric
  path is alive in mainline; it does not change the SPDMA
  failure (different engine, secure-only).
- AXI/PPMPU fault path ruled out by direct latch reads (07,
  2026-12-15): ITMON INT_INFO/EXT0-2 on AVPS (SPDMA/PDMA master),
  SP, BUSC_DP and PERIC0 are unchanged across prep41 with masks
  enabled (ERR_OCCURRED=0, EXT all 0); PPMPU fail-info SMC for
  channels 0..3 read/write returns valid success codes with all
  fail_info words 0 before and after prep41. No bus/firewall
  error is latched on SPDMA's AXI traffic.

## Sensor power + GPIOs
- LDO gph1-0, RST gpg0-7, SLEEP gpg0-6: S-Boot leaves them inputs;
  NWd test module gkiw-fppwr sets FUNC_1 + levels (LDO=1, RST
  pulse, SLEEP=1) — writes land (banks not TZPC-locked), end
  state matches stock electrically. Invoke-time re-sequencing
  (rmmod+insmod right before arg2): no change.
- DRDY gpa1-3 (`pins_poweron_tz` in stock): measured at correct
  ALIVE base 0x15850000: CON pin3 = FUNC_0 input, PUD pin3 = 0,
  DAT = 0 — electrically identical to stock (drv irrelevant on
  input). Nobody actively configures it in our path (TA helpers
  mmap only PERIC0 pinctrl; kernel fp_drdy group is on a stub
  under disabled usi0) — reset state suffices. DRDY is not in
  the master-clocked transfer path anyway.

## PMU idle-IP status
PMU base 0x15860000, IDLE_IP at +0x3e0 (IP0..3), index 50 =
"10450000.spi" (IP1 bit18) reads **0 = active**; index 6
hsi2c also 0; MASK regs all-ones (reset). Vendor spi driver
marks active at probe/resume even in secure-mode, but bit is
already clear from boot defaults; mechanism gates only at
system sleep entry, never consulted at runtime awake.

## EL3 SFR register access (SMC_CMD_REG)
Vendor abox_gic.c pattern (`smc #0`, x0=-101, x1=class|addr>>2)
tested from NWd: EL3 returns -1 for SW_CONF, GICD IGROUPR11,
USI00 regs, gpp0 CON/DAT (allowlist). No secure-view reads or
mediated writes available.

## U-Boot (2ndstage) tampering
Audit: CMU_PERIC0 driver models only UART_DBG clocks; DTS has
no USI00 node (exynos-usi never probes it, SW_CONF untouched);
no PERIC0 reset driver; board writes are DECON trigger, HSI2C,
DWC3 only; pinctrl never configures gpp0. PERIC0 gates intact
(0x300000) after U-Boot. A direct S-Boot bypass was attempted via
recovery but never achieved (unsigned image/BCB rejected; see 07);
the root cause was later proven to be mainline's clock driver
leaving `CMU_PERIC0+0x2058` off, not U-Boot.

## Debug-UART hypothesis
No `usi_uart_dbg` node exists in any of our trees (kernel/U-Boot);
stock's is disabled and uses a separate mode reg (+0x1000).
Linux samsung-uart and U-Boot serial drivers contain zero sysreg
writes. Stock also probes serial0 debug UART and works.

## Log-level knobs
No REE→SK log-level SMC in tzdev table (BOOT_LOG_READ=16 is
readback only; TELEMETRY_CONTROL=2/PROFILER=17 unused, no
callers). No log-level property names in tzdaemon/tzts/TA/SK
plaintext strings. Levels appear compile-time.

## Missing trustlets / phys:// providers
All 4 driver TAs (TIMA-phys SSSTT\x0b, MST, CryptoManager,
VaultKeeper) register in our flow (SW log ~17 s). phys://
survey of all 27 trustlets: only FINGER touches PERIC0 pinmux;
eseDrv touches eSE P61 pins (PERIC1); PROCA is kernel-integrity;
TUI TAs touch tzpc/tzasc display zones (on-demand). phys://
service itself works (builtin).

## Startup container divergence
Deployed blob is byte-identical to stock's (extracted from live
recovery kernel, md5 38a0de99… at file offset 0x1b659d8).
Rejected newer container (7841f9d1…, from Samsung open-source
tree) is for a newer firmware generation. Entry sets identical
(87 files); only libtzld.so hash/version differs.

## Session ordering / Prepare
Full stock-state combo (div=50 MHz + SW_CONF@0x1004 + fresh
power sequence + cmd1 Prepare first via fpclient5): no change.
cmd1 with zero payload returns 62 in-band as expected.

## Sensor selection / cmd16 arg choice
TA auto-detects chip via SPI ID read (table VA 0x2700, ET523
entry 0x28e0) — but detection is *below* the failure layer:
SK transfers die first. Args 2, 3, 4 all tested → identical
SK-level failure. Args 5/8/9/13 share arg4's handler.
See 03-ta-and-cmd16.md.

## NWd SPI stack health
USI01 non-secure SPI works in production on this kernel:
CS47L93 codec (spi0.0, madera driver) programmed over SPI,
audio verified end-to-end. USI16 controller probed (no client
driver bound). NWd exynos-usi/spi machinery is proven good;
failure is specific to secure-owned USI00 inside SK.
PL330 4BURST + alignment-gated SPI DMA now also works on
mainline (driver patch in device/samsung/beyond0lte/linux/):
PL330 memcpy, aligned 64/128B spidev transfers, and IRQ
fallback for unaligned lengths all complete cleanly (see 07).

## SK heap memory overlap / missing memory-registration SMC
SK's SPI bounce buffers are one-page allocations from its own
boot-configured heap (region table at 0x52770, populated only
by SK boot init f9d4->0b4c->13bfc/13c60; no SMC/runtime path
adds regions). S-Boot's runtime DTB gives Linux the same
memory windows as our mainline DTS, and the likely secure
carveouts (0xbab00000..0xc0000000, 0xe0000000..0xe1900000)
are outside Linux RAM in both kernels, so NWd cannot allocate
over SK's heap. The only vendor tzdev call registering a
kernel-allocated area with SK (tz_cma.c, SMC_MEM_REG) is
compiled out in stock (CONFIG_TZDEV_CMA=n on beyond0lte and
magisk defconfigs); SHMEM_LIST SMCs only carry WSM page lists
(working), and SMC_RESERVED_RANGE_* is unused. Full analysis:
10-sk-memory-and-smc.md.
