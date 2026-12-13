# Measured hardware state (NWd-readable, live device)

## Clocks (CMU_PERIC0 0x10400000)
- Gates `0x202c/0x206c/0x2070 = 0x00300000` (bits 20+21) for
  USI00 `_CLK`/ipclk/pclk, persistently (S-Boot ungated whole
  block: regs 0x200c–0x2104 all 0x300000). Reads past 0x2104
  fault from NWd (secure-owned region; vendor DMA gates there
  are not modeled by mainline at all).
- Mux `0x0180 = 0x10` (sel=1 @bit4 → 200 MHz parent), divider
  `0x1804 = 0` (/1 = 200 MHz). Kernel reports ipclk 200 MHz,
  pclk 66.6 MHz. Vendor contract sets 50 MHz (`speed*4`);
  forcing div=3 tested — no change.
- PERIC0 has no genpd domain. PERIC1 sysreg reads abort from
  U-Boot (see 07) and return 0 from Linux where readable.

## Sysreg mode registers (sysreg_peric0 0x10420000)
Reads return 0 for all offsets (TZPC-masked for NWd), writes
silently accepted-or-ignored (proven to land for USI01 by its
working SPI). Vendor layout: +0x1000 usi_uart_dbg,
+0x1004 usi_0 (SPI), +0x1008 usi_0_i2c, +0x100c usi_1, ...
Our DTS usi0 offset 0x1008 is the wrong (i2c companion) register.

## GIC (GICD 0x10101000, GIC-400/v2)
NS view: CTLR=0x1, IGROUPR11=0, ITARGETSR382=0x01 (CPU0),
IPRIORITY382=0xa0. IGROUPR writes from NWd ignored (secure-bank
locked). U-Boot patch 0023 (clear bit30) is a no-op in practice.

## PMU idle-IP (PMU 0x15860000, IDLE_IP at +0x3e0, MASK +0x3f0)
IP0=0 IP1=0 IP2=0 IP3=0x00008000; MASK0..3=0xffffffff.
"10450000.spi" = index 50 (IP1 bit18) = 0 (active);
"10450000.hsi2c" = index 6 (IP0 bit6) = 0 (active).
Bit set = idle (vendor `exynos_update_ip_idle_status` polarity);
mechanism consulted only at system sleep entry.

## Pinmux / GPIOs
- gpp0 (PERIC0 pinctrl 0x10430000): NWd reads partially masked;
  writes ignored. TA writes via phys:// land (below).
  PUD/DRV low halves read back 0x1111/0x2222 after TA init.
- gpa1 (ALIVE pinctrl 0x15850000+0x20; note early wrong-base
  0x10040000 readings were garbage): CON=0x0f00000f (pin3 FUNC_0
  input), PUD=0x10101110 (pin3 no-pull), DAT=0, DRV=0.
- gpg0 (PERIC0 +0x80): after fppwr, CON=0x11000000 (pins6,7
  FUNC_1), DAT=0xc1 (both high), PUD pin7=0/pin6=1.
  Before fppwr: CON=0 (inputs) — S-Boot leaves them inputs.
- gph1 (PERIC1 +0x100): after fppwr CON pin0=1, DAT=7 (pin0=1),
  PUD pin0=1 (pull-down, matches stock).

## PL330 (0x1A2E0000)
ID/CIDR at 0xFE0+: 0x30/0x13/0x34/0x00/0x0d — IP alive, APB clock
running (HWACG self-ungates; GATE_PDMA0=0x65 in vendor numbering,
ACPM/QCH-mediated, no MMIO gate). Wrapper regs
0x1A2E4400/4420/4500 = 0 at rest (AXI addr bits [35:32],
programmed per-transfer by the owning driver — SK for its own).
Channel regs DS=0x0+n*8 (state), CPC=0x104+n*8,
SA=0x400+n*0x20, DA=0x404+n*0x20, CC=0x408+n*0x20:
all zero/stopped before and after FINGER invokes (see 01, 02).
NWd kernel: CONFIG_PL330_DMA=y but no DT node → never probes.
