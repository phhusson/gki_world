# Failure signature

> **RESOLVED 2026-12-16.** Root cause: mainline's clock setup left
> `CMU_PERIC0 + 0x2058` (`SYSREG_PERIC0` PCLK gate) disabled at
> `0x00100000`; stock keeps it on/auto (`0x00200000`). The secure
> FINGER SPI driver writes the USI00 mode register in
> `SYSREG_PERIC0` (`0x10421004`), so with that PCLK gated the mode
> write is lost and USI00 does not shift/complete transfers. Live
> write `0x2058 = 0x00200000` restored prep41 in 3 ms; the kernel fix
> marks `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` `CLK_IS_CRITICAL` so
> boot reads `0x00300000`. Full prep62/41/42/0 then succeeds and
> logs sensor firmware `ET523_1.7.4_R3.6`. Historical failure
> details below are kept for reference.


## What works (all verified live on device)

- tzdev port: context/session connect, MEM_REGISTER ioctls (120/121),
  TA deploy (PREPARE) + open with hash verification passing.
- SRPMB service in-kernel (`SMC_SRPMB_WSM 0x82003811`): ACSD loads
  RPMB DB with no errors; socket `rpmb_socket` accepts SK connection.
- Trivial TA invokes return 0: cmd18 (no-op), cmd10 (Cancel),
  cmd17 (status byte = 1).
- esecom TA (32-bit, SPI port 2) and Samsung Pay TA also deploy/open.
- `set_fp_tzpc result : 0x7` in SW log at boot (spi/usi/gpio TZPC
  sub-results all pass) — FP_CSMC cmd10 ran successfully.

## What fails

Any cmd16 Type_Check subcase that performs a SPI transfer:

- **arg2** (reg-read case, handler 0x9590): returns −1 in-band
  (`out=[0 4294967295 ...]`) in ~2 ms total client time.
  SW log: `TEES_SPIWriteRead error, errno: 62` (ETIMEDOUT) +
  `Failed to send/receive data, tee_err: 0xffff3001`, ~200 µs
  after `FINGERPRINT commandId : 16` — synchronous-looking failure.
  (Timing split measured precisely: arg4 commandId→first error
  = 2.02 s (handler entry sleep is only 20 ms; first WriteRead
  blocks ~2 s in SK, subsequent retries at exactly 1.000 s
  cadence = SK per-WriteRead timeout). arg2's single WriteRead
  fails at submission in ~231 µs. Two distinct SK failure modes:
  arg2 rejected immediately, arg3/arg4 transfers start and poll
  to timeout. TA-side sleeps are 1–20 ms and don't explain either.
  Call-site deltas (wrapper 0x8c80: in={cfg+16,len}, out={ctx,len}):
  arg2 TX=[01 00..] len 6+6 single WriteRead (0x95cc);
  arg4 ready-read TX=[20 00 00] len 3+3 (0x9200);
  arg3 TX=16B pattern (ac,reg,af,00)×4 for regs 10–13,
  SPIWrite(0x941c)+WriteRead(0x944c) loop, 1 ms sleep, no
  Exit/Init between retries; each iteration logs SPIWrite EBUSY
  errno 16 then WriteRead ETIMEDOUT errno 62.)
- **arg3** (reg-write sequence, handler 0x9370): retries 40×;
  each x27 chunk calls SPIWrite (2B) then SPIWriteRead (2B).
  Exact SW> order (see 07): `TEES_SPIWrite error, errno: 16`
  (`tee_err: 0xffff000d`) then `TEES_SPIWriteRead error,
  errno: 62` (`tee_err: 0xffff3001`), repeating. It waits for
  sensor ACK `resp[3]==0x38` that never arrives. Client times
  out (70–90 s). The SPIWrite errno 16 means SPDMA TX completed
  (0x2624=0) and the failure is the USI00 STATUS_REG check
  (0x2a04: TX_DONE=0 / TX_FIFO_LVL!=0), not a TX DMA stall.
- **arg4** (ET5xx type-check, handler 0x9198, same code for
  args 5/8/9/13): repeated ETIMEDOUTs (~1 s cadence), then TA log
  `Sensor is not ready!!` (ready-reg 0x00 != 0xAA check). Invoke
  exceeds 90 s client timeout.

TEEC-level invoke always returns success (result=0x0); the TA
converts the SK error to −1 in the output payload. SPIInit itself
succeeds first: `blowfish : tlSecSPIGetMode mode 1` logged by SK
at cmd17/cmd16 entry, `TEES_SPIInit` returns 0 to the TA.

## Clock-gating differential (key experiment)

Raw-clearing USI00 CMU gate bits (0x202c/0x206c/0x2070 bit21)
before cmd16 arg2: invoke hangs the *entire system* (SK SMC path
stalls, heartbeat starves, watchdog resets to fastboot).
Reproduced twice. Baseline (clocks on): fast −1 return.

Interpretation: SK blowfish genuinely reaches USI00 MMIO/clock
domain during transfers; with clock running it polls a status
that never completes and fails fast; with clock gated its MMIO
access stalls the fabric. The failure is at/inside the USI IP
transfer, not in any pre-transfer check.

## PL330 observation during failure

NWd poll of PL330 (0x1A2E0000) during cmd16 arg2: 1.18M samples,
zero channel activity; sticky SA/DA/CC/INTSTATUS/ES/FTM remain
0 after invoke. This is expected: SK's SPI driver does not use
PL330 at all. Its DMA path uses the secure-only SPDMA engine at
phys 0x1A2D0000 (SK device table hwctx @VA 0x489b8; doorbell
+0xd08/+0xd0c, completion status +0x100+8*slot polled for 1 s
with no interrupt). The 1001 ms prep41 duration is exactly that
single SPDMA completion poll; PL330/PDMA0 is a separate,
non-secure engine (see 02 §DMA and 07 for the SPDMA details).
