# Remaining hypotheses (ranked)

Everything NWd/U-Boot-observable has been tested (02). What
remains is SK-internal or blind-spot territory.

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
never-ready IP), gated-clock wedge (SK reaches the IP).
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

## 3. Vendor NWd tzdev probe-time SMCs

Diff vendor tzdev driver SMC sequence vs our port at probe/
connect (SYSCONF flags checked superficially — match).
Any extra SK registration SMC for secure SPI devices would
have shown as FP-path-specific calls; none found in
spi/etspi/usi drivers. Falsifier: full vendor tzdev source diff
(drivers/misc/tzdev from universal9820 mirror). Effort: low
(fetch + diff); prior: low.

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

Audited clean; S-Boot-direct boots (no U-Boot) fail identically.
Effectively exonerated. Listed for completeness.

## Explicitly not remaining

Startup container divergence (deployed blob byte-identical to
stock's own kernel blob — see 02), GIC routing (secure-bank
locked, identical EL3 init), DMA/clocks/wrappers (PIO proven),
idle-IP (already active, sleep-only mechanism), debug-UART
mode flip (no writer exists; stock probes serial0 too),
log levels (no knob; irrelevant to function).
