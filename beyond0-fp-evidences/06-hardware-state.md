# Measured hardware state (NWd-readable, live device)

## Clocks (CMU_PERIC0 0x10400000)

**UPDATE 2026-12-16 — raw gate differential / root cause:** a
stock-kernel probe (injected syscall payload; see 07) showed stock
leaves every gate in auto mode (`0x00200000`), while mainline sets
`GATE_MANUAL` bit20 (`0x00300000` when on, `0x00100000` when the
bootloader's CG_VAL was 0). `CMU_PERIC0 + 0x2058`
(`CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK`) is `0x00200000` on stock and
`0x00100000` on mainline; this is the actual FP SPI root cause.
Writing `0x2058 = 0x00200000` live fixed prep41 in 3 ms; the kernel
fix marks the clock `CLK_IS_CRITICAL` (boot readback `0x00300000`)
and full prep62/41/42/0 passes. Note `0x202c/0x206c/0x2070` are
also `0x00300000` (manual on) in mainline, i.e. the earlier
statement that stock matches those gate values was wrong.

Old baseline observations (before fix):
- Gates `0x202c/0x206c/0x2070 = 0x00300000` (bits 20+21) for
  USI00 `_CLK`/ipclk/pclk, persistently (mainline's manual gate
  setup; reads past 0x2104 fault from NWd because secure-owned).
- Mux `0x0180 = 0x10` (sel=1 @bit4 → 200 MHz parent), divider
  `0x1804 = 0` (/1 = 200 MHz). Kernel reports ipclk 200 MHz,
  pclk 66.6 MHz. Vendor contract sets 50 MHz (`speed*4`);
  forcing div=3 tested — no change. Stock-side confirmation
  (GSI vclk debugfs): VCLK_DIV_CLK_PERIC0_USI00_USI rate =
  50000000 (ours 200 MHz), USI01 = 100000000; IP (gate) vclks
  report rate 0 in stock too (HWACG, meaningless there).
  Stock GSI also had BUSC mux value 2 (400 MHz) and BUSC
  divider value 1 (200 MHz); mainline raw reads were 0 and 0.
  Replaying stock BUSC mux/div + USI00 div=3 (readback
  verified) gave no change: prep41 still ret8 / 1001 ms.
  Raw CMU_TOP (0x1a240000): muxIP=1 divIP=1 gateIP=0x300000,
  muxBUS=1 divBUS=5 gateBUS=0x300000 — upstream enabled and
  shared with working USI01 (mux 0x01a0 also sel=1). OSCCLK
  mux-bypass also fails identically; SK touches no CMU regs
  during invokes (237k-sample poll, zero transitions).
- Gate/RMW experiments: clearing USI00 IPCLK gate (0x206c
  bit21) wedges the whole system; auto-clearing SPDMA ACLK
  gate (CMU_BUSC 0x212c -> 0) has no effect; forcing manual
  gate closed (0x212c = 0x00100000) wedges. Both clocks are
  live and required at baseline.
- PERIC0 has no genpd domain. PERIC1 sysreg reads abort from
  U-Boot (see 07) and return 0 from Linux where readable.
- PMU-cal (`pmucal_lpm_init`) and BTS QoS (`bts_setqos` on
  QE_SPDMA 0x1a330000) writes replayed exactly with readback
  verified: no change (TREX_CON 0→1, RCON/WCON 0x4000→0x4101,
  MO limits 0xffff→4/4/1). See 07 for table/raw values.

## Sysreg mode registers (sysreg_peric0 0x10420000)
Reads return 0 for all offsets (TZPC-masked for NWd), writes
silently accepted-or-ignored. **The module's PCLK gate is
`CMU_PERIC0+0x2058`; mainline had it disabled (`0x00100000`),
stock keeps it on (`0x00200000`).** The secure USI00 driver writes
USI00 mode at `0x10421004`; with the PCLK gate off that write is
lost, so USI00 never shifts despite its own USI00 IPCLK/PCLK gates
being on. Vendor layout: +0x1000 usi_uart_dbg, +0x1004 usi_0
(SPI), +0x1008 usi_0_i2c, +0x100c usi_1, ... Our DTS usi0 offset
0x1008 is the wrong (i2c companion) register.

## GIC (GICD 0x10101000, GIC-400/v2)
USI00 SPI = GIC_SPI 382 = **INTID 414**. NS view: CTLR=0x1,
IGROUPR12=0, ITARGETSR[414]=0x01, IPRIORITY[414]=0xa0,
ISENABLER12=0x10000000 (bit30 clear), ISPENDR12=0. IGROUPR12
bit30 writes from NWd ignored (secure-locked). IPRIORITYR scan
INTID 32..639: 128 zero-reads, all ≥512 (unimplemented range);
every implemented SPI reads 0xa0. ISPENDR[414] never sets
during invokes (PIO path doesn't use IRQ). (Earlier INTID-382
readings were the wrong IRQ — off-by-32.)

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
NWd kernel: CONFIG_PL330_DMA=y; a `pdma0@1a2e0000` DT node
and `dmas` on `&spi_2` were added on 2026-12-15, so PL330 now
probes (DMAC-341330, 8 chans, GIC_SPI 64/INTID 96). Verified
functional: DRAM→DRAM memcpy passes at default clocks; PL330
slave TX/RX to the USI01 (madera) FIFO completes for aligned
buffers once the controller is put in 4-byte burst mode.
RX stalls seen earlier were a mainline spi-s3c64xx config bug
(no S3C64XX_SPI_MODE_4BURST, maxburst=1), fixed by
`spi-s3c64xx-exynos9820-dma.patch` (4BURST + maxburst=4 +
alignment gate: 4-beat bursts require len and buffers aligned
to (bpw/8)*4 or PL330 faults with FTC data_write_err =
0x20000 on an unaligned buffer). PL330 IRQ 96 fires for DMA
completions. USI00 remains secure-owned (SPDMA, not PL330).

## ITMON / PPMPU fault latches (2026-12-15)

ITMON nodes mapped by `gkiw-itmon.ko`: AVPS `0x1b133000`
(SPDMA/PDMA master), SP `0x1b1d3000`, BUSC_DP `0x1b1e3000`,
PERIC0 `0x1b893000`; slots REQ_R/REQ_W/RESP_R/RESP_W at
+0x00/+0x20/+0x40/+0x60 (INT_MASK +0x00, INT_INFO +0x08,
EXT0/1/2 +0x10/+0x14/+0x18). With INT_MASK=1 and INT_CLR written
via `gkiw-itmonw.ko` (`/proc/itmonw`), before/after prep41
snapshots are identical: AVPS REQ_R/REQ_W, SP RESP_R/RESP_W,
BD RESP_R/RESP_W, PC0 RESP_R/RESP_W read INT_INFO=`0x04000000`
(bit26 ERR_VALID, ERR_OCCURRED bit27=0, code=0; persists the
INT_CLR write); all other INT_INFO=0; EXT0-2 all 0 on all 16
slots. No ERR_OCCURRED or EXT data ⇒ no AXI error latched on
SPDMA/PDMA AVPS or SP/BUSC_DP/PERIC0 paths during prep41.

PPMPU via `gkiw-ppmpu.ko` (`/proc/ppmpu`):
`SMC_CMD_CHECK_PPMPU_CH_NUM(4,28,0)` → 0;
`SMC_CMD_GET_PPMPU_FAIL_INFO` for ch0..3 × READ/WRITE returns
`0x2419` (READ, skip logging) / `0x1eed` (WRITE, need logging);
all `struct ppmpu_fail_info` words are zero before and after
prep41. No DRAM/TZASC/PPMPU violation latched.

## EL2 ownership / Samsung uH micro-hypervisor (2026-12-15)

- Normal world is booted at **EL1**, not EL2: mainline dmesg says
  `CPU: All CPU(s) started at EL1` and `kvm [1]: HYP mode not available`;
  U-Boot's `build-exynos9820/.config` has
  `# CONFIG_ARMV8_SWITCH_TO_EL1 is not set` and its armv8 transition
  keeps the current EL (EL2 path would hand Linux EL2, which Linux
  would report as "started at EL2"). Hence our U-Boot (2ndstage)
  is entered and runs at EL1.
- EL2 is occupied by Samsung **uH** ("GREENTEA" EL2 micro-hypervisor,
  RKP). GPT (4K LBA): `uh` partition is `/dev/sda10`
  (LBA 21632..22143, 512×4K = 2 MiB; dump saved as
  `artifacts/uh.bin`, sha256
  `6a04f7534ecf7be3cec4862997bce97de7c81a15c0014e84abfc446269785fe7`,
  starts `GREENTEA`, contains `RKP_*` strings). `uhcfg` =
  `/dev/sda11` (1024×4K = 4 MiB). Mainline DTS reserves
  `el2_code@87000000` (2 MiB) and `el2_earlymem@97e200000` (30 MiB)
  `no-map`; stock DTB has the same regions as `compatible = "el2,uh"`
  (without `no-map`).
- S-Boot (`bl-sdb.img`/`sboot-bl2.bin`) contains the uH loader
  and verification strings: `[uH] load hypervisor`,
  `loading uH image from %d..`, `Could not load uH. (invalid ppi)`,
  `Could not do normal boot.(invalid uH length)`, `invalid signing`,
  `ODIN MODE (UH Load Fail)`. BL2 code references
  `0x87000000`/`0x200000` and uses both `smc #0` and `hvc #0`
  wrappers (`0xb7b30`, `0xb7b50`). uH load failure aborts normal boot.
- Stock kernel has `CONFIG_UH=y`, `CONFIG_UH_RKP=y`,
  `CONFIG_UH_LKMAUTH=y`, `CONFIG_UH_LKM_BLOCK=y`.
  `arch/arm64/kernel/uh_entry.S` implements `uh_call()` as `hvc #0`;
  `init/main.c` calls `uh_call(UH_APP_INIT,...)`,
  `uh_call(UH_APP_RKP, RKP_GET_*_BITMAP/RKP_START)` before/after
  `mm_init()`, and RKP hooks call `uh_call` throughout mm/fs/security.
  `drivers/uh/uh_debug_log.c` exposes `/proc/uh_log` reading
  `UH_LOG_START=0x87100000` (0x40000) via `phys_to_virt`.
- Mainline has no `CONFIG_UH` support and never sends `uh_call`;
  uH is still resident at EL2 in both boot paths. Reading physical
  `0x87000000` from a mainline EL1 module (`ioremap` + read) wedged
  the SoC with no EL1 oops (watchdog reset to fastboot), consistent
  with EL2/S2MPU protection of the uH code region; recovered to
  clean mainline baseline (prep62 ret62, prep41 ret8/1001 ms).
- Consequence: a shim logger hypervisor cannot take EL2 via U-Boot;
  uH already owns EL2 and is loaded from the signed/verified `uh`
  partition by S-Boot. In QEMU (where we own EL2) or in an EL1
  tracer on stock GSI, observation is still feasible.
