# Ruled out (each tested live unless noted)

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

## SW_CONF sysreg mode
Vendor: USI00 mode reg at sysreg_peric0+0x1004 (0x10421004);
+0x1008 is the usi_0_i2c companion (our DTS offset 0x1008 is
wrong). NWd writes of SPI value (2) to both offsets: no effect.
Reads masked to 0 from NWd (all USIs, incl. known-good USI01).
Vendor usi_v2.c explicitly skips FP channel mode writes, so
stock NWd doesn't set it either (S-Boot/SK own it).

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
IRQ never fires (consistent with PIO polling; vendor driver
uses IRQ only on DMA path). Stock confirmation (GSI, vendor
kernel, successful FP unlock): /proc/interrupts GIC 414
(spi-s3c64xx registered by NWd driver) stays 0 on all CPUs
after unlock — stock transfers are PIO-polled too. ACPM
debugfs log_level readback is counter-like garbage; writes
have no effect (not a usable knob). EL3 firmware (identical in both
chains — S-Boot-direct boots fail the same) owns the secure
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
- Vendor threshold (spi-s3c64xx): len ≤ fifo_lvl (64B) → PIO
  polling (`use_dma=0`); DMA only above. FP reg transfers are
  3–9 bytes → PIO. Empirically PL330 untouched during invokes
  (see 01). NWd channel reservations (stock) don't gate SK.
- etspi driver's own DMA-clock enable (`fp_spi_dma="apb_pclk"`)
  is compiled only for EXYNOS7870/7880; on 9820 it's absent.
- SPDMA (secure PL330, separate from PDMA0): exists as a clock
  domain (`GATE_SPDMA`/`SPDMA_QCH` in vendor-clk.c, parent
  UMUX_CLKCMU_BUSC_BUS) but has **no DT node/base address** in
  stock DTS (only pdma0@0x1A2E0000 + abox/vts/dp DMA nodes).
  Candidate base 0x1A2F0000 reads all-zero (masked or hole);
  0x1A2D0000 aborts. Unverifiable from NWd. Moot for current
  transfers if PIO threshold holds (≤64B); would matter only
  for large image DMA once basic SPI works.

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
(0x300000) after U-Boot. Decisively: S-Boot-direct kernel boots
(watchdog → fastboot boot, U-Boot skipped) fail identically.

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
