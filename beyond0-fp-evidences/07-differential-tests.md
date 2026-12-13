# Differential tests via other SPI trustlets

## esecom (eSE APDU-over-SPI, 32-bit, SPI port 2)

File: `/vendor/tee/…657365636f6d` (113 KB). Same Samsung
`gtoSPI_transceive` APDU stack as Samsung Pay. Deploys/opens
in our flow. Invoke protocol cracked from handler: param_types
must be exactly **0x67** (p0=MEMREF_INOUT, p1=MEMREF_OUTPUT),
two 4120-byte buffers (`tciMessage_t`); size check
4119 < len ≤ 8240. Commands dispatch (0=unsupported,
1=example, 3=Initialize, 4=Finalize, 7=SaveODEKey…) but every
SPI-reaching path first calls `check_device_status` →
`ICCC_read_data` → fails: **"warranty_bit invalid"** →
"Device Status not verified". No transceive ever attempted.
Inconclusive for SPI health (gate is RPMB secure-info, not SPI).

## Samsung Pay TA (system partition, 53454d655345, 32-bit, port 2)

Same gtoSPI APDU stack. Deploys/opens. Invoke expects
param_types **0x65** (p0=INPUT, p1=OUTPUT), sizes ≤92160,
REE-shared buffers. Zero-payload invokes **SIGSEGV the TA**
(SK isolates panic; fault in its module) before any SPI.
Valid APDU construction needs protocol RE; likely ICCC-gated
afterwards anyway. Inconclusive.

## MST (Samsung Pay mag-stripe) — unrelated

Root `mst_TA` → driver `TA_MSTDRV`: `drv_ioctl(TRACK1/TRACK2)`,
GPIO bit-banging (MST_DATA/MST_EN pins, baud timing). Vendor
kernel `TEEC_OpenSession` has zero MST references and is
identical to our port. MSTDRV registers in our flow regardless.

## PROCA — unrelated, historically a nuisance

PROCA TA (`0050524f4341`) = kernel-integrity measurement
(`pa_identity` certs via dev://pa_driver). Treble history
(`device_phh_treble`): single PROCA commit f7c1c61 (2019)
**disables** `vendor.samsung.security.proca@1.0-service`
because it killed su — fingerprint was never gated on it there.

## phys:// survey (all 27 trustlets pulled from /vendor/tee)

Open `phys://`: FINGER (gpp0 pinmux), eseDrv (eSE P61 pins,
PERIC1), PROCA (no MMIO relevance), TUI×2 (tzpc/tzasc display
zones, on-demand), 4 driver TAs (own HW). None touches
PERIC0/USI00/sysreg/CMU clocks. phys:// service itself works
(SK builtin; FINGER pinmux lands through it).

## FINGE\x02 variant

`BAuth_SessionOpen` selects UUID …474502 ("FINGE\x02") for
session types {1,5,6,7,9} and …474552 ("FINGER") for {3,8}.
On this device only the 474552 file exists in /vendor/tee.
Deploying FINGER image under \x02 → hash reject 0xffff000f;
size-0 PREPARE → "Unable to upload ta image". Stock on this
device therefore uses plain FINGER (what we test).

## GSI differential attempt (our client on stock kernel) — blocked

Stock GSI (vendor kernel 4.14 + Android system, FP unlock
verified working by user) with our static IW client:
- Stock libteecl protocol differs from our port's: MEM_REGISTER
  is a 20-byte {buf,size,write} struct on /dev/tzdev
  (get_mem_region_id, ioctl 0x40146378), anonymous-mmap buffers,
  regions scoped per-fd (id9, id10…), release via ioctl
  0x40046379 (nr121). Our port's 12-byte {size,write} on a
  separate /dev/tziwshmem node (umem model) gets ENOTTY there.
- With protocol adapted (20B struct, same-fd registration,
  release-after-prepare), TA deploy + TA-image rights succeed
  on stock, but the invoke-buffer SET_SHMEM_RIGHTS is rejected
  (0xffff0001) in all variants tried (write 0/1, sizes
  1 MB/2 MB, order before/after prepare, release+re-register).
  Vendor driver registers regions with SK only through its
  kernel-side TEEC path (tzdev_mem_register → SMC MEM_REG);
  raw-IW manual grants for the second region don't reach SK's
  registry. Proper GP client would need Bionic toolchain
  (unavailable). Inconclusive by client-protocol mismatch,
  not by FP/SPI evidence. Stock FP unlock works (sensor
  alive — dead-sensor hypothesis eliminated by user test).

## GSI live-stock session (vendor kernel + Android, su available)

- Fingerprint unlock works (user-verified) → sensor alive,
  dead-hardware branch closed.
- /proc/interrupts: GIC 414/416/446/458 registered to
  spi-s3c64xx, all counts 0 even after successful unlock →
  stock transfers are PIO-polled (see 02 §GIC).
- Cmdline: no clk_ignore_unused/earlycon (console=ram);
  kernel 4.14.113 (2020-12-29). No clk_summary debugfs;
  vclk debugfs exists: USI00 sclk rate 50 MHz (set by NWd
  etspi clk_set_rate), USI01 100 MHz.
- strace of fingerprint HAL service (pid 5926) during unlock:
  82× ioctl(fd7=esfp0, SPI_IOC_MESSAGE)=0 — but in secure
  builds every etspi_io_* transfer function early-returns 0
  without touching HW (et5xx-spi_data_transfer.c), so those
  are no-op successes; real transfers are TA-internal via
  dev://spi→blowfish exactly as in our flow. TA open sequence
  uses plain FINGER UUID (…474552) file from /vendor/tee.
  IW sequence: SYSCONF(124) → MEM_REGISTER(120)→id9 →
  SET_SHMEM_RIGHTS → PREPARE(93B) → release(121) →
  MEM_REGISTER→id9 → rights → invokes. (Our raw-IW client
  on stock gets rights-rejected for the invoke buffer:
  SK registry is populated via kernel-side register path.)

## Clock-gating experiment (see 01 for wedge)

Raw-clear USI00 gates → invoke wedges system (watchdog).
Gate readback after restore confirms bits were off during
gated invoke. PL330 gating not similarly testable (ACPM/QCH,
no MMIO gate); PL330 proven untouched by SK for FP transfers
(sticky regs, see 02 §DMA).
