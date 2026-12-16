# Remaining hypotheses — RESOLVED 2026-12-16

## Root cause and fix (2026-12-16)

The fingerprint SPI failure was **not** SK-internal. Mainline's
clock setup left `CMU_PERIC0 + 0x2058`
(`CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK`) at `0x00100000` (manual
off); stock keeps it `0x00200000` (auto/on). The secure FINGER SPI
driver writes the USI00 SPI mode register at `SYSREG_PERIC0+0x1004`
(`0x10421004`), so with SYSREG_PERIC0 PCLK gated that write is lost
and USI00 never shifts/completes despite the USI00 IPCLK/PCLK gates
being on. Fix: mark `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK`
`CLK_IS_CRITICAL` in `drivers/clk/samsung/clk-exynos9820.c`; boot
then reads `0x2058=0x00300000`, `fpclient_timed` passes prep62=62,
prep41=41 (3 ms), prep42=42 (3 ms), prep0 (ET523_1.7.4_R3.6).
Patch: `device/samsung/beyond0lte/linux/clk-exynos9820-sysreg-pclk.patch`.

Isolation evidence: a raw stock-kernel register probe showed stock
gates all `0x00200000` vs mainline `0x00300000`/`0x00100000`
(22 off gates); restoring all gates fixed prep41 (9 ms), then a
single write `CMU_PERIC0+0x2058=0x00200000` fixed prep41 (3 ms).
See 07 for the stock probe method and full diff. The earlier
`man0` test cleared manual mode only on USI00/SPDMA gates, not
`0x2058`, so it was not a test of this gate.

The material below is the historical hypothesis log, retained for
the negative evidence; all items are closed/superseded. Note that
the earlier remark "S-Boot-direct boots fail identically" was
incorrect: a direct S-Boot bypass was never achieved (unsigned
recovery/BCB was rejected, see 07); watchdog/warm boots still go
through U-Boot fastboot. U-Boot audit is clean and the root cause
is in mainline's clock gate initialization, not U-Boot.

## 0. Reviewer follow-ups already closed (2026-12-13 PM)

- tzdev diff vs stock universal9820 (drivers/misc/tzdev):
  SYSCONF flags/payload identical; SMC_MAGIC identical;
  tz_kthread_pool_smpboot differs only by early_initcall →
  explicit init (module load necessity); tz_iwservice connect
  logic identical in reviewed aspects; tz_platform differs
  only SMC asm→arm_smccc_smc encoding (equivalent). File sets
  identical (incl. tz_boost/tz_hotplug present both sides;
  BOOST/HOTPLUG off in our config, vendor defaults also n;
  busy-loop test covered boost effect). No tz_clk/tz_spi hooks
  exist in either tree.
- Runtime power state: cpuidle driver = "none" (no idle states
  entered); pm_genpd_summary has no PERIC/USI/DMA domains.
  pd_ignore_unused/cpuidle.off boot variants unnecessary.
- Timing split resolved (see 01): arg2 submit-fail ~231 µs;
  arg3/arg4 WriteRead blocks ~1 s/attempt (first arg4 error
  at +2.02 s) — two SK failure modes, both at IP level.
- Stock pre-Type_Check sequence audited: bauthserver does
  BAuth_Open → BAuth_SessionOpen → BAuth_Type_Check directly
  (no Control_OP prerequisite; cmd12 sub-op handlers don't
  call SPIInit either). Matches our flow.

- CMU_TOP-dead-IPCLK (reviewer #1): raw CMU_TOP dump sane;
  OSCCLK mux-bypass fails identically; SK touches no CMU regs
  during invoke. Refuted.
- Stock-GSI clock/PMU/BTS replay (2026-12-15): working stock
  GSI `vclk`/`clk_info` ground truth captured (BUSC mux/div
  values 2/1 = 400/200 MHz, USI00 div 3 = 50 MHz, all gates/
  QCH on); mainline raw diffs were those two BUSC fields and
  USI00 div, plus pmucal DRCG/MEMCLK/HCHGEN and QE_SPDMA BTS
  TREX_CON=0 vs stock enabled. Every diff replayed exactly
  (readbacks verified), individually and combined: prep41 still
  ret8 / 1001 ms. Mainline never probes USI00 (`usi0` DT node
  disabled, no 10450000.spi device). Clock/QoS/PMU differential
  is now exhausted; details in 07/06.
- GIC INTID off-by-32: confirmed our bug (measured 382, real
  is 414). Corrected measurements in 02/06: 414 is
  Group1-readable (priority 0xa0), group writes ignored,
  IRQ never fires (PIO path — moot for current transfers).
- SPDMA: clock domain exists (GATE_SPDMA), no DT node/base
  found; candidate reads masked/abort — unverifiable from NWd,
  moot while transfers are PIO-sized.

## 1. SK-internal USI00 state (most likely)

Blowfish programming of USI00 (reset release in USI_CON, sysreg
mode, clock mux select) happens in secure view; something there
differs from stock despite identical S-Boot init. Evidence for:
fast synchronous ETIMEDOUT (status poll on a live-clocked but
never-ready IP), gated-clock wedge (SK reaches the IP), and the
2026-12-15 observability reads: ITMON AXI latches and PPMPU
fail-info are clean after prep41 (no fabric/firewall fault), and
cmd16 arg3's first SW> error is SPIWrite errno 16 (USI00
STATUS_REG TX_DONE=0 / TX_FIFO_LVL!=0 after SPDMA TX 0x2624
returned 0), not errno 62; WriteRead separately logs errno 62.
So SPDMA submission completes while USI00 does not shift the TX
data out — the stall is inside the secure-only USI00 TX/status
progression, not SPDMA AXI DMA.
Against: S-Boot runs identically in both chains, so any
S-Boot-set state is the same; the divergence must occur
between S-Boot and first invoke — i.e. in U-Boot (audited clean,
and bypassed entirely in direct-boot recoveries with identical
failure) or in NWd kernel/userspace actions before invoke
(none found). Falsifier: none available from NWd; needs SK
image (encrypted span, 05) or runtime SK tracing.

## 2. Property-dependent SK init — CLOSED (no consumer)

tzts_daemon imports only `__system_property_get/set` (no
foreach): it fetches by name on SK request over its iwd socket.
Our propshim logs every get/set (/tmp/props.log): across the
whole bringup SK/tzts requested **zero** properties beyond
liblog internals and self-checks (vendor.tzts_daemon). SK never
asks NWd for any property on the FP path, so replaying stock
build.prop values into props.store would have no consumer.
Store currently holds only the 5 daemon self-registration
entries. Closed by log evidence.

## 3. Vendor NWd tzdev probe-time SMCs — CLOSED (2026-12-15)

tzdev SMC surface audited: MEM_REG (14) and SHMEM_LIST_REG/RLS
(6/7) are the only memory-related commands; they carry the WSM
buffers (tz_mem) and are implemented/working in our port (TA
deploy/open, cmd1/cmd16, keymaster, ACSD, SRPMB). The only
call that registers a kernel-allocated *area* with SK is
tz_cma.c (SMC_MEM_REG of a CMA block), and stock's
exynos9820-beyond0lte(+magisk) defconfigs set
# CONFIG_TZDEV_CMA is not set — stock never performs it.
SMC_RESERVED_RANGE_START/END are unused constants. SK's own
heap region table is populated only at boot from S-Boot
boot-info (xrefs: 13c60/133d4 reachable only from 0xb4c); no
runtime/SMC path can add regions. Memory maps: S-Boot runtime
DTB = mainline DTS = /proc/iomem windows; secure gaps are
outside Linux RAM, so NWd cannot allocate SK's bounce pages.
See 10-sk-memory-and-smc.md. (Missing-SMC hypothesis also
contradicts the symptom: never-busy doorbell, not copy/WSM
faults.)

## 4. FINGE\x02 variant is the working TA in stock

SK registry has a second FINGER identity (\x02) whose image is
not on this device's filesystem or startup container, and which
we cannot deploy (hash reject) or activate (size-0 prepare
reject). If stock bauthserver's common session types map to
\x02, stock FP runs in that instance — possibly with different
embedded SPI config. But: no image exists on the stock device
for tzdaemon to load either, so on *this* device stock must
use plain FINGER for any file-based deploy. Prior: low.
Falsifier: find \x02 image (RPMB-resident? SK builtin?) — likely
same encryption wall as SK itself.

## Hybrid boot attempt (stock kernel + our ramdisk) — inconclusive

Built hybrid-stockkernel.img: stock recovery kernel (raw
Image 44.5 MB from recovery-live sda15, no appended DTB) +
bootloader DTB dump (~/tmp/s10e/fdt, 367462 B, via mkbootimg
v2 --dtb) + unmodified mainline ramdisk (Alpine/busybox,
gkiw-adbd). fastboot boot accepted the image but no adb
appeared within 200 s; device fell back to U-Boot fastboot
(early panic/hang before gadget init, or ramdisk init hang
on vendor kernel). No pstore record; U-Boot log buffer gave
no hybrid-boot lines. Phone recovered via fastboot boot of
mainline image, stack reloaded, baseline re-verified.
Diagnosing further needs serial console capture (UART_DBG)
or ramdisk adaptation for vendor-kernel expectations.

## 5. Sensor hardware dead

Would explain everything, contradicts "works on stock ROM".
Falsifier (user-side, 30 s): boot stock Android, try fingerprint
unlock in Settings. Not run (breaks dev loop; user decision).

## 6. U-Boot invisible side effects

Audited clean; direct S-Boot bypass was never achieved (see 07).
Root cause found in mainline clock gate init (SYSREG_PERIC0 PCLK),
so U-Boot is exonerated. Listed for completeness.

## Explicitly not remaining

Startup container divergence (deployed blob byte-identical to
stock's own kernel blob — see 02), GIC routing (secure-bank
locked, identical EL3 init), DMA/clocks/wrappers (PIO proven),
idle-IP (already active, sleep-only mechanism), debug-UART
mode flip (no writer exists; stock probes serial0 too),
log levels (no knob; irrelevant to function), missing
memory-handoff SMC / SK-heap overlap (tz_cma compiled out in
stock, region table boot-only, maps disjoint — see 10).
