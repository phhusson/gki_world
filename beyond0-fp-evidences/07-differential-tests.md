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

## GSI restarted-service strace (`str`, pid 16223, 5766 lines) + ACPM_FW

Full `-f` trace of service restart → 2 authenticates (1st
cancelled by user, 2nd succeeds). First `str` capture was
truncated at joinThreadPool (no `-f`, killed early); this one
has the real init. seh_fps_hal DOES do hardware-adjacent work,
but in `libbauthserver.so` (dlopen'd at first HIDL call with
fingerprint.default.so + libbauthtzcommon.so), not in the
31 KB service binary (only "seh_fps_hal starts" log there).

Startup init on main tid (lines ~1866-2010):
- sysfs reads: fingerprint/name="ET523", adm="1",
  type_check="3" (NWd sensortype enum, echoes FP_SET_SENSOR_TYPE
  value; etspi_type_check is compiled out in secure builds).
  type_check.dat file contains stale "ET320".
- /dev/esfp0 open; egisFpDeviceOpen ioctls: FP_POWER_CONTROL(1)
  (opcode 0x05), SIGUSR2 DRDY handler install, opcode 0x17
  wake-signal ioctl with {pid,12} arg.
- getVersion attempt fails in stock too ("prld fo fail ret:-1"
  opening zero-UUID TA file; "getVersion fail : 29") — tolerated.

Per-operation pattern (setActiveGroup/getAuthenticatorId/
enumerate/authenticate each): FPDLBAuthSensorControl::
BAuthDeviceCtrl(1) → egisFpDeviceSetClock(1) then
egisFpDevicePowerCtrl_ET510(1); tlc_open (FUNC 0x3: SYSCONF →
MEM_REGISTER → rights → FINGER PREPARE 93B → release →
OPEN_SESSION → register invoke buf → rights; "ptav:5.1.0.0",
"opta", Allocating WSM for TCI); TA init cmds; ...;
tlc_close (FUNC 0x4); BAuthDeviceCtrl(0) = PowerCtrl(0) →
SetClock(0). Worker tid does cmd12(30) poll + close between ops.

TA sequence (TLC_BAUTH names → tlc_communicate commandID):
cmd1 with result opcodes 62 (timeout 10), 41, 42, 7, 0
interleaved with DeviceEEPROMEnable tz 1/0; cmd12 subops
83, 84 (no input data), 48, 12 (reqUserID=User_0), 46, 30,
49 (skipped in authenticate). Authenticate then: cmd5
(status 2, onAcquired 6/10001), cmd6 poll loop
(opcode 4→5→6→0, onAcquired 10011/10002/10003/10005),
cmd12(46), onAuthenticated(fid=1,gid=0), cmd7 ×2.

DeviceSetClock/PowerCtrl/CpuSpeedup pinned by disassembly
(libbauthserver.so, ioctl nr 0x40206b00, ioc opcode @+28):
- egisFpDeviceSetClock: on→opcode 0x06 FP_SET_SPI_CLOCK
  speed_hz=12500000; off→0x10 FP_DISABLE_SPI_CLOCK.
  Kernel: etspi_sec_spi_prepare = clk_prepare_enable
  (fp-spi-pclk + fp-spi-sclk) + clk_set_rate(sclk, speed*4
  = 50 MHz). No DMA prepare on 9820 (compiled out).
- egisFpDevicePowerCtrl_ET510: opcode 0x18, len=on/off.
  Kernel etspi_power_control(1): pin_control(1), LDO=1,
  1.1 ms, SLEEP=1, 10 ms; (0): SLEEP=0, LDO=0, pin_control(0).
- egisFpDeviceCPUSpeedup: opcode 0x11, len=on/off. Stock
  kernel config has CONFIG_TZDEV_BOOST=y (ours=n) →
  tz_boost_enable/disable. Called separately by
  BAuthDeviceCpuSpeedUp around TA poll loops.
- egisfpDeviceSensorType: opcode 0x14, len=type.

Kernel lines captured live around 2nd authenticate
(01:36:46.435): FP_SET_SPI_CLOCK clock=12500000 →
ENABLE_SPI_CLOCK → etspi_Interrupt_Free (wake disabled
irq 463) → FP_CPU_SPEEDUP ON:1. No new NWd action class
beyond clock+power+boost; our fppwr/srpmb-clkhold test
modules replicated end states but not this ordering
(power+clock immediately before every tlc_open) nor boost.

ACPM_FW decode (acpm_ipc.c:154: id=[31:28] plugin,
0=framework, 2=DVFS, 4=DVFS/PSC, 8=regulator):
42% of logcat (13.5k lines / ~7 s wall in idle dump);
~800 fvparg txns cycling fvparg0 domains 1..63, all with
fvparg1 in 200k..2.3M (kHz-scale table values) — firmware
governor/table sweep, identical idle vs FP-active.
User's captured block (fvparg0=0x30003 op3, fvparg1=
0x21b8d0=2210000, acpm_reg pair + ramp) is one routine
DVFS set/query txn ~9 ms after FP_CPU_SPEEDUP ON — at
most CPU-boost fallout. No PERIC0/USI00 QCH transaction
appears: HWACG gates are CMU gate bits in vendor clk
driver, not ACPM DVFS IPC. ACPM useful only as declutter:
debugfs acpm_framework/log_level getter is broken
(returns uninitialised *val — the counter-garbage reads),
but setter works: level=1→~15.7k lines/4 s,
level=0→~1.2k lines/4 s (level-0 entries remain).

## Stock-kernel log inventory (what remains worth capturing)

Pulled `/proc/config.gz` (6442 lines) + debugfs inventory:
- CONFIG_TZDEV_BOOST=y (ours=n), CONFIG_DEBUG_SNAPSHOT_SPI/
  CLK/ACPM=y but no debug_snapshot exposed in this boot;
  CONFIG_KPROBES=y, EVENT_TRACING=y (958 events);
  no DYNAMIC_DEBUG, no FUNCTION_TRACER (available_tracers =
  "nop" only); no clk debugfs (vendor vclk is the equivalent).
- /sys/class/fingerprint/fingerprint/: vendor=EGISTEC,
  adm=1, type_check=3, intcnt=12 (DRDY count after 2 auth
  attempts), resetcnt=0 (NWd never resets sensor in stock
  flow), bfs_values FP_SPICLK=12500000.
- /proc/interrupts idle baseline: spi-s3c64xx 414/416/446/458
  and pdma0 (1a2e0000, hwirq 96) all 0 even after prior
  successful unlocks.
- Still worth capturing: (1) ACPM-muted (log_level=0) full
  kernel log of one authenticate — every etspi pr_info in
  order incl. FP_SET_SENSOR_TYPE status string, power
  on/off, speedup pairing, work_func_debug transitions;
  (2) /proc/interrupts delta around that authenticate
  (pdma0 firing?); (3) pinctrl(10430000)/gpio debugfs at
  DeviceCtrl0 vs authenticate-wait vs after close;
  (4) vclk rates during authenticate-wait. ftrace events
  (irq/sched) and symbol kprobes possible but low priority.

## Muted-ACPM authenticate capture: SW> lines + cmd1 sub-ops

With log_level=0, kernel log retains etspi + secure-world
SW> lines (tzlog) through a full authenticate (01:44:55):
- TA entry: SCrypto FIPS mode, TA_CreateEntryPoint,
  EXYNOS_GPIO_CONTROL(POWEROFF) at session open,
  version 5.1.0.0. (TA powers sensor GPIOs off at open.)
- Stock HAL never sends cmd16 in this flow. Sensor init is
  inside TA cmd1 payload sub-opcodes: 62=getMetaEncKey only;
  41: SPI 12.5MHz, ID read FD/FE/FF = 0/17/5 (ET523 match);
  42: SPI 4MHz (kernel FP_SET_SPI_CLOCK 4000000 between
  EEPROMEnable tz1/tz0), EEPROM phase; 0: SPI 12.5MHz,
  config writes, sensor fw "ET523_1.7.4_R3.6, 1.4.4.1.8".
  Every cmd1 starts with getMetaEncKey/kdf in SW>.
- cmd12(83)→FP_POWER_CONTROL(0)/pin sleep→(1)/pin idle→
  cmd12(84): HAL power-cycles sensor pins between the two
  Control_OP calls.
- FP_CPU_SPEEDUP wraps invokes: ON:1 around first cmd1,
  OFF after opcode62; ON:2 before cmd5/cmd6 poll loop,
  OFF with FP_DISABLE_SPI_CLOCK after cmd6 op4 +
  Interrupt_Init(int_ctrl=8, period=10, threshold=1),
  wake irq463. Thread then parks in WaitInt (no touch in
  this capture; etspi_work_func_debug every ~11 s:
  ldo:1 sleep:1 tz:1 spi_value:0 type:egis).
- Post-capture interrupts: spi 414/416/446/458 and pdma0
  still 0; etspi_irq 463 = 13 (+1), intcnt 13, resetcnt 0.

## WSM hypothesis — ruled out

Stock "Allocating WSM for TCI" (libbauthtzcommon tlc_open
0x3488): after TEEC_OpenSession + TEECS_SetCluster(0),
TEEC_AllocateSharedMemory(size=0x20000c, flags=3 INOUT).
Kernel-side that is tzdev_mem_register (alloc pages) +
SMC PFN-list register + SET_SHMEM_RIGHTS. Our port's
_tzdev_mem_register (tz_mem.c:132) does the identical SMC
registration (tzdev_smc_shmem_list_reg with cred+PFNs via
aux channel) for both umem and pinned-user-page paths;
our client registers iobuf write=1 same size and SK
accepts rights. TA invokes round-trip through it (cmd17
output, cmd16 execution reaching pinmux + SPI submit).
A missing/broken WSM would fail at invoke dispatch
(bad memref, TA never enters) — our failure is inside
SK blowfish transfer, after TA entry. Not the cause.
Residual unreplicated bits: TEECS_SetCluster(0) never sent
by our client; stock allocates WSM after OpenSession,
we register before it. Neither plausibly gates SPI.

## cmd1 sub-op replication on mainline (2026-12-13)

New client (fpclient_cmd2/3) mirrors stock HAL exactly:
DeviceCtrl(1) → open → SetCluster(0) → cmd1(62) → cmd12(83)
→ NWd power toggle 0→1 (new gkiw-fpdevctrl module matching
etspi_power_control timing) → cmd12(84) → cmd1(41/42/0).
TCI layout from libbauthtzcommon wrappers: buf+0=buf+4=cmdID,
subop at buf+12, out echo +0x100004, ret_op +0x100008,
timeout word +0x100010, payload len +0x100014.

Results match stock output fields for non-SPI subops
(62/83/84: ret_op=subop, timeout=10) — session/TCI layer
proven equivalent. prep41 (first SPI: ID read) fails:
SK SW> "TEES_SPIWriteRead error, errno: 62" 0.9 ms after
028301 speed-set, ret_op 8. prep42 ret8, prep0 ret9.
prep41 alone returns ret_op 62 (TA state machine: 62 first).

Ruled out at prep41 moment (each tested live, still ret8):
fresh fppwr power; exact HAL power toggle 83→84;
sclk divider 200→50MHz (CMU_PERIC0+0x1804=3);
SW_CONF=SPI poke (sysreg+0x1004=2, vendor one-hot encoding);
SetCluster(0) (IW cmd8, reply19 ok) and stock registration
order (open→setcluster→register iobuf);
QCH ENABLE=1 (USI00+SPDMA+QE) and MANUAL gate mode
(CMU_PERIC0/BUSC gate regs per vendor cmucal-sfr offsets;
QCH regs read 0x3f0002 default = CLOCK_REQ=1 EXPIRE=63);
cmd17-first poisoning (cmd6 without cmd17, prep41 changes
nothing); CPU boost (8 busy-loop hogs during run);
WSM (see above — SMC PFN registration identical).

Pinmux note: NWd writes to gpp0 CON/PUD/DRV low16 are
silently ignored by TZPC (readback unchanged, no abort);
NWd reads of pins0-3 fields return 0 even fresh-boot and
mid-transfer — secure-pin read masking, so TA phys://
pinmux landing cannot be confirmed/refuted from NWd.
Divider BUSY bit clears after poke ⇒ sclk parent clock
is running in mainline.

Further eliminations (same session):
- prep41 alone (first invoke) returns ret_op 62: TA cmd1
  is a state machine (62 must precede 41). Without cmd17
  probe, prep41 still ret8: no channel poisoning.
- 8 busy-loop hogs (boost stand-in): still ret8.
- GSI vclk debugfs is read-only (0444) — GSI-side clock
  toggling via debugfs impossible; GSI bisect would need
  esfp ioctl races or kprobes.
- Blind NWd writes to USI00 CON (0x104500c4) / OPTION
  (0x104500c8: CLKREQ_ON, reset release — mirroring
  mainline exynos_usi_enable) cause a synchronous abort
  and kernel panic (watchdog recovery). NWd cannot touch
  USI00 block registers at all; stock NWd never does
  either (vendor hwinit skipped for FP secure), so
  CLKREQ/reset state is S-Boot/SK-owned in both boots.
- DT usi0 enable would abort identically at probe
  (exynos_usi_enable reads USI_CON) — not viable.

Remaining theory space is SK-internal (encrypted):
its SPI submit waits on something NWd-invisible
(IRQ delivery via GIC grouping, SPDMA/QCH handshake
inside SK, or ACPM-side state). No NWd-visible lever
left untried except GSI kprobe/esfp-race bisect.

GIC poll during prep41 (gkiw-gicpoll, 155k samples/6s
over a full cmd6 run): IRQ414 never pending; pending
set {27,71,72,215,216,222,230,237,273} identical to
idle baseline — prep41 generates zero interrupt
activity of any kind. SK either polls USI status
(HW never completes) or rejects submit pre-transfer.
Clock chain verified in mainline: ipclk parent
200MHz (fout_pll_shared2 800M→div2 400M→cmo_ip),
div1804=3 ⇒ 50MHz, mux0180 SEL=1 matches stock
vclk_table. Divider is plain MMIO (not ACPM-owned).
Also tested negative: fresh RST pulse immediately
before the sequence (fppwr reload: RST low→high);
sclk at 200MHz (div1804=0) with full cmd6 sequence;
PERIC0 bus pclk raised 66.7→200MHz (CMU_TOP
divBUS field 5→1, gkiw-topdiv) — prep41 ret8 in
all cases. Dividers restored afterwards.

## Meta blob (in_data) — the missing cmd1 input

SW> diff vs stock exposed it: stock cmd1 invokes carry
a 21652-byte in_data (040101 arg1; TA strips 432B header
from the 22084-byte calib.dat) and log getMetaEncKey +
id 64/21952 lines; ours sent in_len=0 (tl_prepare_stub
short-circuit, 020101 field3=0). Source in libbauthserver:
common_prepare → retrieveMetaData(0, path, this+0x40,
&in_len) reads /data/vendor/biometrics/meta/calib.dat
whole-file (FPBAuthServiceStorage::readMetaData ftell),
BAuth_Prepare copies it at buf+16, len at buf+0xa010.

Zero blob with len=21652: TA engages getMetaEncKey but
"hmac cmp failed / decode_metadata failed : 28" (ret 28).
Real calib.dat (pulled from GSI userdata, 22084B,
md5 6e9c87ba...): decode passes (040101 len=21652,
020101 field3=1 — byte-identical to stock through
028301 speed-set), SPIInit + SPIDMAInit succeed
(wrapper return checked at 94aec), then TEES_SPIWriteRead
still errno62 (ret_op 8). QCH all1+MANUAL and kitchen-
sink clocks retested post-fix: still ret8.

Failure point is now precisely SK blowfish's transfer
submit after successful driver+DMA init. All NWd-visible
state matches stock; remaining suspects are SK-internal
(GIC IRQ grouping for SPI/DMA, SPDMA submit checks).

SK disassembly avenue: per public work (Tarasikov 2019,
Keysight/RISCURE 2021), the TEEGRIS EL1 kernel is
plaintext in the BL partition (S10: file 0x264000,
relocate to 0xfffffffff0000000, VBAR at +0x3a000,
syscall table via libtzsl wrappers); only the EL3
monitor (ATF) is encrypted — no public decrypted EL3
dumps exist. Our bl-sdb.img matches: code at 0x264000,
VBAR NOP sled at 0x29e000, dev://spi registration at
VA 0xfffffffff002ca14 (mount + 3 device nodes).
startup_old.tzar unpacked: libteesl TEES_SPIWriteRead
= ioctl(fd,3,{tx,rx,len}), SPIWrite=1, SetConfig=0;
SPIClockEnable/Disable are stubs (0xffff0009).
Next: locate blowfish driver ops via registration
struct (VA+0x410198) and disassemble its submit path.

ACPM firmware (BL+0x13c00, 80KB, Cortex-M Thumb):
DVFS domains are aud/cam/cpucl0-2/disp/g3d/int/
intcam/iva/mfc/mif/npu/score — no USI/PERIC domain,
no usi/peric/clk strings, no USI phys refs. ACPM does
not gate or manage USI00 clocks (dvfs_int at most
covers interconnect/bus freq). S-Boot check: BL2/EPBL
have no USI/sysreg/pinctrl phys refs either (only CMU
rate reads); USI00 phys lives in SK device tables
(file ~0x2ac240).

Dispatch chain mapped: EL0 sync VBAR+0x400 →
0x51e0 (nr<128, table VA+0x41c58, entry15=0xcef8)
→ devfs helper 0xcb10: file+32→+24→+24→ops+56
(mount=104B struct, template ptr at mount+24;
templates are 144B BSS structs at VA+0x410078+n*0x90,
spi at +0x410198). libteesl: WriteRead=ioctl3
{tx,rx,len}, Write=1, SetConfig=0, ClockEnable stub.
Ops population site + blowfish handler not yet found:
no USI phys immediates/MMIO adrp patterns in SK code
(drivers likely use mapped bases from device tables);
next hops are template-population stores and the
ioctl handler's pre-transfer checks.

SPI driver path located instead via dispatch site
0x2cc1c (nr1→0x2f78 write, nr2→0x32d0 read,
nr3→0x363c writeread, other→0x2cb00 config; entry
check node+168 bit10 → -21; w19=[file+88]+4 port).
WriteRead core 0x363c: per-port ctx (48B stride
@VA+0x4d138), bounce-buffer alloc + copy_from_user,
claim via 0x26f0 (refcount) / 0x2774 (busy flag +
168B hw descriptor walk), PIO xfer 0x2250
(FIFO at desc+0x1c/0x18, chunked 0xfe01), completion
poll 0x2624 (1s deadline = get_time+1e9ns, polls
status low-nibble==0 at [base+(idx<<3)-0x2fffef00],
on timeout dumps 3 regs via 0x2574 and returns -62
at 0x26d0). Poll register identity needs runtime
cfg table (BSS @VA+0x4d138; USI phys ptr at file
0x2ac268 in SK device tables).

PIO core 0x2250 decoded further: it builds a memory
descriptor (header bytes 0x22/0x20/0xfe... at desc+0x12,
config word at desc+14 from mode/bpw/cpol/cpha bits),
cache-cleans it (0x4180), gets its phys (0x13730),
polls idle via 0x21f0, then doorbell: three MMIO
writes at [base-0x2fffef04..0c] (port-pattern value,
descriptor phys, zero) — a descriptor DMA engine
(USI packet DMA or SPDMA-like), not raw FIFO PIO.
Completion poll 0x2624 waits status low-nibble==0
1s → -62. Engine base/clock/reset identity is in
hw descriptor walk 0x2774 (168B descriptors).

SetConfig (ioctl0 → 0x2de4): copies TA cfg (bpw/cpol/
cpha/dma/speed) into per-port ctx, builds config word
w19 (bpw fields + 0x780 mode bits, 0x786 if dma==1 and
hwctx present), then writes ~9 MMIO regs at
[hwbase-0x2fff0000 + {0,4,8,0xc,0x10,0x20,0x24,0x28,0x2c}]
(values: w23|0x20, 0, w23, w19, 0,0,0,0,0; +0xc=1 early).
TEES_SPIDMAInit is a libteesl stub (return 0) — DMA
mode is just a cfg byte to SK. Transfer engine is
descriptor-based (doorbell regs at block+0xd00,
desc phys write) — USI packet DMA or SPDMA-like;
PIO FIFO path only when hwctx+28==0 (DMA off).

phys:// pattern survey: FINGER TA touches exactly one
phys base (0x10430000 PERIC0 pinctrl, 6 sites in the
poweron/poweroff/inactive helpers) — no other MMIO
from the TA. SK has phys:// mount string (file
0x29fe5e) but no code xref found yet; other TAs with
phys:// are eseDrv, PROCA, numeric 0081/2081 and the
4 driver TAs (own peripherals). No DISP/USI phys
mmap anywhere — phys is not the SPI path.

S-Boot check: BL2 (0xa4000-0x19e000) and EPBL contain
no USI/sysreg/pinctrl phys immediates or pointers
(only CMU_PERIC0/CPU_TOP clock-rate reads); ACPM fw
touches CMU_PERIC0 clocks. S-Boot does not preset
SW_CONF or pinmux. SK device tables in data segment
(file ~0x2ac240: USI00 phys 0x10450000 entry, pinctrl
reg sequences 0x10430000+) carry MMIO bases drivers
map at init.

## Clock-gating experiment (see 01 for wedge)

Raw-clear USI00 gates → invoke wedges system (watchdog).
Gate readback after restore confirms bits were off during
gated invoke. PL330 gating not similarly testable (ACPM/QCH,
no MMIO gate); PL330 proven untouched by SK for FP transfers
(sticky regs, see 02 §DMA).

## SK decompilation completed (Ghidra, corrected image)

SK data segment VA mapping corrected: data at VAoff 0x40000
(BL file 0x2a4000), NOT 0x400000. Rebuilt `/tmp/opencode/
sk-full2.bin`, Ghidra project SKProj2. Device table var
DAT_42130 -> 0xfffffffff0048260 (320B entries). Port0 (USI00):
+0x08 phys 0x10450000, DMA slot args +0x10=0/+0x14=1,
+0x20 hwctx ptr (shared), +0x28/+0x30 clk objs, +0x48..
pinmux descs (PERIC0 pinctrl 0x10430000). Per-port ctx
@VA+0x4d138 (48B): +0 hwbase(+0x30000000 runtime fixup),
+8 port id, +0x18 DMA flag, +0x1c bpw, +0x24 cfg[12] mode.

Transfer engine identified: hwctx @0xfffffffff00489b8,
+0x00 engine phys **0x1A2D0000** (SPDMA block next to PL330
0x1A2E0000 — NOT USI-internal, NOT PL330). Doorbell
SPDMA+0xd08=pattern(port/mode), +0xd0c=desc phys, +0xd04=0;
idle poll 0x21f0 SPDMA+0xd00 bit0; completion poll 0x2624
SPDMA+0x100+slot*8 low nibble, 1s -> abort 0x2574
(doorbell 0x10001|port<<8 @+0xd08, idle poll) -> -62.
Begin 0x2b80: CON=start bits|0x20 pulse, count reg USI+0x20
(count<<16 via 0x29a4), clear MODE+0xc bit0. Per chunk:
0x2250 RX (mode2: USI+0x1c<->bounce) + TX (mode1: bounce<->
USI+0x18), polls; end 0x2b10: CON=cpol/cpha, count=0,
set MODE bit0; 0x2a04 waits USI+0x14 status. PIO branch
(DMA flag 0): FIFO +0x18 TX/+0x1c RX, status +0x14.
SetConfig/transfer clock toggles (0x2a48/0x2aac via
0x1380/0x13b8->0x112c/0x1098) run ONLY if TA cfg[12]==0;
TA cfg[12]=1 always -> SK never toggles USI/SPDMA clocks,
NWd/bootloader must hold them. SK clk descs set
AUTO_CLKGATING bit28 (0x10400168/0x206c/0x2070); with
AUTO=0+CG_VAL=1 clocks pass anyway.

SPDMA init 0x2158 (boot probe via 0xf9d4): slot queue
init + full-word writes 0x1A210218=1<<29, 0x1A210208=1<<13
(BUS_COMPONENT DRCG block; the other two hwctx+0x28 pairs
0x214/204 are the 0x2118 counterparts). Block 0x1A210000
is TZPC-firewalled from NWd: reads segfault, writes abort
(watchdog reboot, recovered; baseline ret8 reproduced).

## IOMMU / secure-memory hypotheses refuted

- No SYSMMU for USI/SPI/SPDMA/PL330: vendor 9820 DTS
  (full tree in ~/tmp/s10e/android_kernel_samsung_
  exynos9820) sysmmu nodes only dpu/aud/g2d/mfc/isp/iva/
  npu/score/vra/pcie; spi_1 has no iommus prop; no SPDMA
  node or driver in 9820 or exynos2200 vendor trees
  (drivers/dma listing); AutoV9 mainline uses PL330
  pdma0@0x1b2e0000, no sysmmu. SPDMA is secure-only IP,
  documented only via vendor clock/QCH defines
  (GATE_SPDMA/SPDMA_QCH, cmucal-sfr.c).
- No secure-memory SMC needed: SK allocates bounce
  buffers itself (0x13994 contiguous alloc, SK heap),
  descriptors live in SK hwctx memory (cache-cleaned
  0x4180, phys via 0x13730); NWd->bounce copy is CPU
  memcpy (works: prep41 reaches SPI, SW log = stock).
  SK SPI path contains zero SMCs and zero SMMU writes.
- Corrected QCH live retest: QCH_CON_SPDMA_QCH @CMU_BUSC
  (0x1a200000)+0x3194, SPDMA ACLK gate @+0x2128 (CG_VAL
  b21, MANUAL b20, AUTO b28) per vendor cmucal-sfr.c —
  earlier qchen used wrong offsets (0x31a0=TREX_D1,
  0x212c). gkiw-spdma2 all1 (QCH ENABLE + MANUAL +
  CG_VAL, correct regs; baseline QCH=003f0002,
  gates=00200000) -> prep41 STILL ret8. NWd-visible
  SPDMA/USI clocking fully excluded. CMU_TOP BUSC
  mux0/div0/gate=0x300000 (on).

## Remaining unknowns

- Idle-poll (0x21f0) vs completion-poll (0x2624) failure
  not yet distinguished (both -62; abort adds ~1s either
  way). Precise prep41 invoke duration + SW> internal
  timestamps may split them.
- SPDMA reset: SK init never touches reset regs; who
  deasserts SPDMA reset (S-Boot?) identical both boots
  in theory. Check vendor cmucal reset regs for SPDMA
  + whether mainline pdma0 probe asserts a shared line.
- Everything SK/S-Boot-side is identical by construction
  (SK boots pre-NWd in both paths). Correction: a direct
  S-Boot bypass was never actually achieved (see below);
  the root cause was later found in mainline clock gate
  initialization (SYSREG_PERIC0 PCLK, final section).
  Remaining NWd-influenceable surface at the time was
  thin: CMU_TOP/BUSC clock parents, PL330 reset.

## Timing proof + PL330 probe + clock matrix (all negative)

prep41 invoke = 1001 ms (single 1 s poll; idle-fail
path would cost ~3 s, completion-fail ~4 s with
cascaded aborts). Doorbell ring succeeds (APB alive,
no hang), engine never busy, completion status
(SPDMA+0x100+slot*8) neverasserts. TX completion is
masked by poll order (RX slot polled first).

PLL_SHARED0/1 regs are ZERO at mainline boot (S-Boot
never programs them; FRATE in mainline + U-Boot).
Programming them (APLL copies, lock verified) plus
full matrix muxsel(0-3) x usr(0/1) x usr2(0/1) x
div(0/2) x QCH ENABLE/max-EXPIRE x MANUAL gates x
LHS port enables x SYSREG_BUSC DRCG=0xffffffff:
prep41 always ret8/1001ms. Production cal offsets:
SPDMA_QCH@BUSC+0x31a0, ACLK gate@0x212c (qchen
original was correct; evt0-based spdma2 was wrong
but redundant). LHS_AXI_P_PERIC0 (QCH@3174/gate@20d8
+ PERIC0 LHM QCH@300c/gate@201c) enables: no effect.
SYSREG_BUSC (0x1A220000) is NWd-readable/writable;
DRCG_EN=0 at boot, all-ones write no effect.
Never overwrite live PLL_SHARED4 (crashes system;
watchdog recovers, regs volatile). NWd writes to
0x1A210000 abort (panic->watchdog).

PL330 functional probe (DT node added, 1-cell reg):
memcpy PASSES at defaults (BUSC ACLK + fabric->DRAM
alive; QCH ENABLE=0 is bypass, as with PIO audio).
PL330 slave->USI01: TX works via driver (madera
residue tx=0), RX stalls: req fires ~once (2 bytes
drained) then never re-fires despite FIFO full
(CS0=WFP, DMALDP wait; SRC width/burst/SINGLE/BURST,
DMA-first ordering, ENCLK, INT_EN bit1, 16B/64B
packets all stall). USI01 core itself shifts fine
via MMIO SK-sequence (RX bytes 0xFF, CLKREQ_ON
already 1 in OPTION). Likely mainline s3c64xx 9820
DMA watermark/fifo config issue — probably separate
from SPDMA, whose engine does not use PL330-style
req wires (packet doorbell/status).

S-Boot-direct boot test attempted via recovery
partition (lean ramdisk built+validated via fastboot
boot; misc BCB written; key combos warm+cold): S-Boot
ignores BCB and combos land in U-Boot fastboot
(probably secure-boot signature check on unsigned
recovery image). **Never achieved, so this is not
evidence that direct boot fails.** Abandoned; U-Boot
audit-clean (and later root cause proven in mainline
clock gate init, not U-Boot)
(no BUSC/SPDMA/BUS_COMPONENT refs in clk/board/dts).
Boot partition untouched; misc + stock recovery
restored and verified after test (md5 + ANDROID!
magic). arg3 loop: per-x27 SW> order is SPIWrite
EBUSY errno 16 then WriteRead ETIMEDOUT errno 62
(see 2026-12-15 ordered SW> capture at end of file).

Remaining suspects: SPDMA descriptor/bounce fetch
fault on secure AXI read path (TZASC/SBIC static —
identical by construction, paradox), or SPDMA-
internal RX packet-complete wait tied to USI DMA
req generation state that vendor NWd clk-init sets
differently (exact cal table values for CMU_PERIC0
USI clock domains not yet replicated bit-for-bit).
Device left clean: mainline + stack, baseline
prep62 ok / prep41 ret8.

## Vendor clk-init values + SBIC/TZASC search (both negative)

SBIC/TZASC/TZPC/S2MPU: no driver files, no DTS nodes,
no config programming anywhere in vendor tree (only
clock gate/QCH definitions in cal headers). Firewall
config is firmware-static (BL31/S-Boot), identical
both boots. Nothing for NWd to replicate.

Vendor clk init (clk-exynos9820.c + cal-if): no forced
mux/div/gate init values — registration reads back HW
(S-Boot defaults, same in mainline boot). PLLs program
on demand when a consumer enables a child clock
(e.g. PL330 probe -> GATE_PDMA0 -> BUSC chain ->
PLL_SHARED0 M/P/S + lock). Cal parents verified:
CMU_TOP BUSC mux sel0-3 = shared0/1/2/4 divs; BUSC
user mux sel0=oscclk,1=chain (default 1). BUSP divider
@CMU_BUSC+0x1800 = 1 at boot (running); ratio 0 stops
a critical clock (hang -> watchdog; recovered, regs
volatile). QCH expire values not table-driven (max
expire tested). Conclusion: no missed NWd-side init
values exist; the 32-config matrix + LHS + DRCG +
PL330-functional results stand. SPDMA stall remains
unexplained (secure-side descriptor/fabric path with
firmware-static config — paradox unresolved).
Fingerprint blocked at prep41 ETIME; device clean.

## PL330 RX-from-USI investigation (mainline)

PL330 probed in mainline after adding DT node
(1-cell reg; 2-cell caused amba EBUSY). Memcpy
DRAM->DRAM PASSES at defaults (IRQ96 fires once).
PL330 slave TX->USI01 FIFO works via s3c64xx
driver (madera residue tx=0). PL330 RX-from-USI01
FIFO stalls in every config tried (module
gkiw-pl330rx, MMIO core start SK-equivalent):
- SINGLE (burst=1): req fires once (edge at
  RDY crossing), drains exactly 1 word (2B),
  then waits forever (CS0=WFP, DMALDP).
- BURST (4/16): DMALDPB never passes (buf0=00),
  even DMA-first ordering and slow sclk (PSR=2499).
- Swept: RDY_LVL field bits16-11 (0,1,4,8,16,24,
  32,48,56,62), sclk PSR (0/249/2499), INT_EN bit1,
  CLK_CFG ENCLK, SLAVE_SEL bit0 both ways, QCH/gate
  kitchen sink, BUSC mux parents 0-3. All stall.
- USI01 core shifts fine via MMIO (RX bytes 0xFF);
  CLKREQ_ON already set (OPTION=3); MODE_CFG idle
  already 0x786 (RDY_LVL=0 reset/driver value).
- Vendor s3c64xx differs: prepare_dma maxburst =
  4BURST_LEN(4) when len%(bpw*4)==0 + MODE_4BURST
  set in enable_datapath; mainline always burst=1,
  never sets 4BURST. Vendor PL330 fork also has
  distinct slave_fifo handling (dma_map_resource).
Likely mainline s3c64xx+PL330-on-9820 DMA bug
(watermark/burst vs edge-style req); audio PIO
fallback works. SPDMA stall is separate (packet
engine, no DMALDP semantics).

## RESOLVED: s3c64xx 4BURST DMA fix + alignment gate

Root cause confirmed by rebuild+boot: the missing
piece was MODE_CFG bit0 (S3C64XX_SPI_MODE_4BURST)
combined with maxburst=4. In gkiw-pl330rx, MODE_CFG
0x787 + burst=4 now gives RX PASS (64B drained;
0xFF floating MISO) where 0x786+burst=4 and
0x787+burst=1 both stall. Driver patch (saved in
device/samsung/beyond0lte/linux/spi-s3c64xx-
exynos9820-dma.patch): enable 4BURST + maxburst=4 in
DMA mode (vendor-style); can_dma/use_dma now require
len>=fifo_depth, len%(bpw/8*4)==0 and tx/rx buffers
aligned to (bpw/8*4), else fall back to existing IRQ
path.

Second issue found via driver instrumentation: 4BURST
transfers fault PL330 when the buffer is not aligned
to (bpw/8*4): madera probe's 64-byte RX DMA at
0xe1904666 (mod 4 = 2) gave PL330 fault
CS-20400f FTC-20000 (FTC bit17 = data_write_err,
AXI BRESP SLVERR/DECERR) and silently corrupted data;
gkiw-pl330rx offset=2 reproduces exactly (offset 0/4
pass). Alignment gate fixes this: unaligned buffers
use IRQ/PIO (madera probe now clean, no faults).

Verified with patched Image + pdma0 DT (tree dts has
pdma0 node + spi_2 dmas; kept):
- boot: madera CS47L93 revision 1, no I/O errors, no
  PL330 Reset Channel messages, PL330 IRQ count 0
  (probe's unaligned 64B reads took IRQ fallback).
- spidev (driver API) test /tmp/opencode/spidevtest:
  64B/128B aligned full-duplex ret=64/128 (DMA; PL330
  IRQ +4), 63B ret=63, 65B ret=65 (IRQ fallback),
  all clean, no faults/errors.
- fingerprint baseline unchanged on patched kernel
  (prep62 ret62 ok, prep41 ret8/1001ms). SPDMA stall
  unaffected by this fix.

## SK heap / bounce buffers / SMC hand-off (see 10)

SK allocates the SPI DMA bounce buffers (one page each for
prep41/prep42) from its own page allocator over a boot-time
region table (0x52770.., entries {phys, SK VA, size, bitmap});
the ranges are copied from S-Boot's boot-info at SK startup
(f9d4 -> 0b4c -> 13bfc/13c60; xrefs show no runtime/SMC path
that adds regions).  S-Boot's runtime DTB gives Linux exactly
the same memory windows as our mainline DTS (verified from
~/tmp/s10e/fdt.bin and /proc/iomem); the secure gaps
(0xbab00000..0xc0000000, 0xe0000000..0xe1900000) are outside
Linux RAM in both kernels.  The only vendor tzdev call that
registers a kernel-allocated area with SK (tz_cma.c,
SMC_MEM_REG) is compiled out in stock
(CONFIG_TZDEV_CMA=n on beyond0lte and magisk defconfigs);
SMC_SHMEM_LIST_* only carries WSM page lists (working in our
flow), and SMC_RESERVED_RANGE_* is unused.  So no missing
memory-handoff SMC, and NWd cannot allocate SK's heap area —
also the never-busy SPDMA symptom is not a wrong-buffer
signature.  Details and function map: 10-sk-memory-and-smc.md.

## SPDMA stall narrowed: engine never busy (timing proof)

prep41 invoke = 1001 ms exactly (single 1 s poll).
Idle-fail path would cost ~3 s and completion-fail
~4 s (cascaded 21f0 aborts); observed 1 s with busy
bit (SPDMA+0xd00) never asserted -> doorbell accepted
by APB slave, engine core never starts (functional
clock absent / instant AXI fault), status stuck.

Live findings (gkiw-pllrd module):
- PLL_SHARED0/1 regs are ZERO at mainline boot (never
  programmed; S-Boot leaves them reset). SHARED2/4 on.
  Programming SHARED0 (APLL0 params, locks) alone,
  or +mux sel0/1/2/3, usr mux 0/1, div ratios 0/1/3/7,
  QCH ENABLE+MAX EXPIRE, MANUAL gates, kitchen-sink
  all-BUSC-QCH/gates: prep41 still ret8/1001ms.
- Production (non-evt0) cal offsets: SPDMA_QCH@31a0,
  ACLK gate@212c (qchen original correct; spdma2 used
  evt0 offsets — invalid test, redo not needed as
  qchen all1/man1 with production offsets also failed).
- NWd writes to BUS_COMPONENT 0x1A210000 abort (panic
  -> watchdog). Overwriting live PLL_SHARED4 (prog34
  experiment) crashed system (watchdog reboot) — never
  reprogram running PLLs; recovered, baseline intact.
- U-Boot code audit: no CMU_BUSC/BUS_COMPONENT/SPDMA
  references in clk/board/dts; FRATE shared PLLs.
  U-Boot exonerated by audit + measurements.
- No SPDMA reset reg in production CMU_BUSC map;
  no PD nodes for PERIC0/BUSC in mainline DTS (1 PD
  total); no ACPM/interconnect driver probed.

Next: CON2 user-mux (CMU_BUSC+0x148) toggle; matrix
usr×muxsel×div with PLL0 on; S-Boot-direct boot test
(flash kernel to boot partition) only if matrix fails
(U-Boot already audit-exonerated — low priority).

## Live clock-gating proof + stock GSI clock/QoS/PMU replay (2026-12-15)

### Gating experiments on mainline (live)

- `CMU_PERIC0+0x206c` (USI00 IPCLK gate): clearing bit21
  (CG_VAL) from `0x00300000` to `0x00100000` (MANUAL=1,
  clock gated; PCLK gate 0x2070 kept on) **wedges the whole
  system** during invoke (watchdog reset needed). Reproduced.
  So USI00 IPCLK is live and required; clearing it is not a
  "failure changes shape" result, it hangs the bus/SMC path.
- `CMU_BUSC+0x212c` (SPDMA ACLK gate): auto-mode clear
  (`0x00200000 -> 0x00000000`, MANUAL=0) **no effect**
  (prep41 still ret8 / 1001 ms). Forcing manual gate
  (`0x212c = 0x00100000`, MANUAL=1, CG_VAL=0) **wedges the
  system**, confirming 0x212c is the real SPDMA gate and its
  clock is supplied at baseline.
- All gates restored by clean reboot; baseline re-verified
  (prep62 ret62 ok, prep41 ret8 / 1001 ms).

### Stock GSI clock ground truth (vclk + clk_info debugfs)

Captured from working GSI (vendor kernel, FP unlock verified)
where `/dev/mem` is unavailable; semantic vclk/clk_info is the
only NWd-readable ground truth.

| Clock | Stock GSI value / rate | Parent path |
|---|---|---|
| PLL_SHARED0 / SHARED1 | 26 MHz / 26 MHz (disabled, APLL on-demand) | — |
| PLL_SHARED2 / SHARED3 / SHARED4 | 800 MHz / 637 MHz / 666.25 MHz | — |
| PLL_SHARED2_DIV2 | value 1, 400 MHz | PLL_SHARED2 |
| MUX_CLKCMU_BUSC_BUS | **value 2, 400 MHz** | PLL_SHARED2_DIV2 |
| GATE_CLKCMU_BUSC_BUS | value 1, 400 MHz | MUX_CLKCMU_BUSC_BUS |
| CLKCMU_BUSC_BUS (div) | **value 1, 200 MHz** | GATE_CLKCMU_BUSC_BUS |
| MUX_CLKCMU_BUSC_BUS_USER | value 1, 200 MHz | CLKCMU_BUSC_BUS |
| DIV_CLK_BUSC_BUSP | value 1, 100 MHz | BUSC_BUS_USER |
| SPDMA ACLK gate | value 1, 200 MHz | BUSC_BUS_USER |
| QE_SPDMA ACLK / PCLK | value 1, 200 MHz / 100 MHz | BUSC_BUS_USER / BUSP |
| PDMA0 ACLK, QE_PDMA0 ACLK/PCLK | 1, 200/200/100 MHz | same BUSC chain |
| MUX/GATE/div CLKCMU_PERIC0_IP | 1 / 1 / value 1, 400→200 MHz | PLL_SHARED2_DIV2 |
| MUX/GATE/div CLKCMU_PERIC0_BUS | 1 / 1 / value 5, 400→66.67 MHz | PLL_SHARED2_DIV2 |
| MUX_CLKCMU_PERIC0_USI00_USI_USER | value 1, 200 MHz | CLKCMU_PERIC0_IP |
| DIV_CLK_PERIC0_USI00_USI | **value 3, 50 MHz** | USI00_USI_USER |
| USI00 IPCLK / PCLK gates | value 1, 50 MHz / 66.67 MHz | as above |
| USI01 DIV / PCLK | value 1, 100 MHz / 66.67 MHz | same PERIC0 chain |
| USI00 QCH (0x10403024), SPDMA QCH (0x1a2031a0), QE_SPDMA QCH (0x1a203194), LHS_AXI_P_PERIC0 QCH (0x1a203174) | `0x003f0002` (CLOCK_REQ=1, EXPIRE=63) | — |

### Mainline raw register differential (probe module)

Fresh boot raw reads via `gkiw-itmon.ko` `/proc/probe`
(CMU_TOP `0x1a240000`, CMU_BUSC `0x1a200000`, CMU_PERIC0
`0x10400000`):

- CMU_TOP: `0x100c` = **0** (BUSC mux sel 0; stock 2),
  `0x1808` = **0** (BUSC div ratio 0; stock 1), `0x10b8=1`
  (PERIC0_BUS mux), `0x18a4=5` (PERIC0_BUS div),
  `0x10bc=1` (PERIC0_IP mux), `0x18a8=1` (PERIC0_IP div),
  `0x20bc=0x00300000` (PERIC0_BUS gate),
  `0x20c0=0x00300000` (PERIC0_IP gate),
  `0x2020=0x00300000`, `0x850=1` (CMU_TOP HCHGEN_CLKMUX).
- CMU_BUSC: `0x140=0x10` (BUSC_BUS_USER mux sel 1),
  `0x148=0`, `0x1800=1` (DIV_CLK_BUSC_BUSP),
  `0x212c=0x2128=0x210c=0x2110=0x2104=0x2108=0x20d8=0x20fc=0x2114=0x2118=0x00200000`
  (SPDMA/QE gates in auto mode),
  `0x31a0=0x3194=0x3174=0x003f0002` (QCH defaults).
- CMU_PERIC0: `0x180=0x10` (USI00_USI_USER sel 1),
  `0x1804=0` (USI00 divider /1 = 200 MHz; stock 3),
  `0x160=0x10`, `0x188=0`,
  `0x206c=0x2070=0x202c=0x00300000` (USI00 gates on),
  `0x3024=0x302c=0x003f0002` (QCH defaults),
  `0x2080=0x00100000`, `0x201c=0x00300000`,
  `0x300c=0x003f0002`.
- SYSREG_PERIC0 (`0x10420000`): offsets `0x104/0x108` and
  `0x850` read 0 from NWd (TZPC-masked/0); SYSREG_BUSC
  (`0x1a220000`) `0x104/0x108` read 0; SYSREG_PERIS
  `0x104=0,0x108=1`; SYSREG_CORE `0x104=0,0x108=1`;
  CMU_PERIS `0x850=1`, CMU_CORE `0x850=1`.
- QE_SPDMA (`0x1a330000`, NWd-readable/writable part):
  baseline `TREX_CON(+0x00)=0, TREX_RCON/WCON(+0x20/+0x40)=0x4000,
  RBLOCK/WBLOCK(+0x24/+0x44)=0xffff, MAX(+0x34/+0x54)=0xffff,
  TIMEOUT(+0x10)=0x00100010, FULL/BUSY=0xffff` — TREX QoS
  disabled in mainline (stock bts driver enables it at probe).
- Mainline SPI registration check: DT `usi0@104500c0`
  status disabled; no `10450000.spi` platform device; only
  spi0 (`10470000` = usi1/spi_2 audio) and spi1 (`10970000`
  = sensorhub) masters exist. Fingerprint child node
  `fingerprint@0` exists but is never bound/probed. Linux
  therefore never writes USI00 IP or its USI wrapper/SW_CONF.

### Replays (each followed by prep62 + prep41 run)

Write-test module (`gkiw-writetest`, `gkiw-pmu2`, `gkiw-bts`)
applied the exact stock values, read back to confirm, then ran
`fpclient_timed`:

1. **Stock clocks** (`CMU_TOP 0x100c=2`, `0x1808=1`,
   `CMU_PERIC0 0x1804=3`): readback
   TOP `0x100c=2, 0x1808=1`, PERIC0 `0x1804=3`;
   prep41 still ret8 / 1001 ms. (Restored to 0/0/0, re-verified.)
2. **USI00 divider only** (`0x1804=3`): no change.
3. **pmucal_lpm_init subset**: `SYSREG_PERIC0 +0x104=0xffffffff`,
   `+0x108 bit0=0`; `SYSREG_BUSC` same; `SYSREG_PERIS` same;
   `SYSREG_CORE` same; `CMU_TOP+0x850 bit0=1`;
   `CMU_PERIS+0x850` bits 0–4 cleared (was 1);
   `CMU_CORE+0x850 bit0=1`. Readbacks from NWd:
   `SYSREG_BUSC 0x104=0x3fffff7f, 0x108=0`;
   `SYSREG_PERIS 0x104=0x00000003, 0x108=0`;
   `SYSREG_CORE 0x104=0xfdffffff, 0x108=0`;
   `PERIC0 0x104/0x108=0` (masked); `CMU_PERIS 0x850 1→0`.
   prep41 still ret8 / 1001 ms.
4. **Stock BTS QoS on QE_SPDMA** (`bts_setqos(BS_DEFAULT)`):
   wrote `TREX_CON=1`, `RCON=WCON=0x4101`, `RBLOCK/WBLOCK=4`,
   `MAX=1`, `FULL/BUSY=0xffff`, `TIMEOUT=0x00ff00ff`
   (readbacks matched). prep41 still ret8 / 1001 ms.
5. **Combined**: all of (3)+(4)+(1) together; prep41 still
   ret8 / 1001 ms.

### Signal

Every NWd-observable clock, mux, divider, gate, QCH, PMU-cal
DRCG/MEMCLK/HCHGEN and BTS QoS delta between working stock GSI
and failing mainline has now been measured and replayed — with
no change in the failure (ret8 / 1001 ms, doorbell accepted,
engine never becomes busy). Also mainline leaves the TZPC-owned
USI00 block completely unprobed. The remaining difference is
therefore confined to secure-only state inside USI00/SPDMA or
S-Boot/SK-owned setup that no NWd access path can reach; see
`09-remaining.md` for the honest open status.

### ITMON hardware fault latches (2026-12-15)

Fresh mainline boot + stack-load; `gkiw-itmon.ko` mapped the four
ITMON nodes AVPS `0x1b133000` (SPDMA/PDMA master), SP
`0x1b1d3000`, BUSC_DP `0x1b1e3000`, PERIC0 `0x1b893000`; slots
REQ_R +0x00, REQ_W +0x20, RESP_R +0x40, RESP_W +0x60; per-slot
INT_MASK +0x00, INT_INFO +0x08, EXT0 +0x10, EXT1 +0x14, EXT2
+0x18. `gkiw-itmonw.ko` (`/proc/itmonw`) wrote INT_CLR=1 and
INT_MASK=1 to all 16 slots before the run. Snapshot before and
immediately after `fpclient_prep41` (prep62 → ctrl83/84 → prep41;
prep41 ret8 / 1001 ms) are byte-identical:

- INT_MASK=`0x00000001` on all slots; EXT0=EXT1=EXT2=`0` on all
  slots.
- INT_INFO=`0x04000000` on AVPS REQ_R/REQ_W, SP RESP_R/RESP_W,
  BD RESP_R/RESP_W, PC0 RESP_R/RESP_W; `0` on the other 8 slots.
  `0x04000000` is bit26 (ERR_VALID) with bit27 (ERR_OCCURRED)=0,
  ERR_CODE=0, AXID=0; unchanged across prep41 (and it persists
  after the INT_CLR write, i.e. static validity bit, not an
  error). No slot shows ERR_OCCURRED (bit27) or nonzero EXT.

=> no AXI SLVERR/DECERR/TMOUT latched on the AVPS (SPDMA/PDMA) or
SP/BUSC_DP/PERIC0 paths during prep41. (The same before/after
identity was also observed with INT_MASK=0 before `gkiw-itmonw`.)

### PPMPU fail-info SMC (2026-12-15)

`gkiw-ppmpu.ko` (`/proc/ppmpu`) mirrors the vendor IRQ-handler
SMC: physical page with dc civac/ivac maintenance around the SMC,
`SMC_CMD_CHECK_PPMPU_CH_NUM
(0x8200211b, 4, 28, 0)` → `0x0`, then
`SMC_CMD_GET_PPMPU_FAIL_INFO (0x8200211a, pa, (dir<<16)|ch, 0)`
for channels 0..3 × READ/WRITE. Return values are
`0x2419` (PPMPU_SKIP_FAIL_INFO_LOGGING) for READ and `0x1eed`
(PPMPU_NEED_FAIL_INFO_LOGGING) for WRITE on every channel — both
are valid vendor success codes, not the buffer-invalid path.
All 7 words of `struct ppmpu_fail_info` (intr_stat, illegal
read/write addr low/high, read/write field) are `0` on all
channels/directions before and after prep41.

=> no silent DRAM/TZASC/PPMPU violation on SPDMA's AXI reads or
writes during prep41.

### cmd16 arg3 ordered SW> lines (x27=0 and x27=4)

Fresh boot, `dmesg -c`, then `timeout 8 fpclient4
/tmp/fp-trustlet.bin 0 3` (cmd17 then cmd16 arg3). TA handler
0x9370 (per x27 chunk) calls SPIWrite (2 bytes) then SPIWriteRead
(2 bytes) before x27 += 4. Exact ordered SW> lines after
`SW> FINGERPRINT commandId : 16`:

- **x27=0 SPIWrite**:
  `SW> SECUREOS VERSION: ... binary version: b20aa90b`
  `SW> ERR: UNKNOWN TEES_SPIWrite() pid=18: TA: SPI write error, errno: 16`
  `SW> Failed to send data, tee_err: 0xffff000d`
- **x27=0 SPIWriteRead**:
  `SW> SECUREOS VERSION: ... binary version: b20aa90b`
  `SW> ERR: UNKNOWN TEES_SPIWriteRead() pid=18: TEES_SPIWriteRead error, errno: 62`
  `SW> Failed to send/receive data, tee_err: 0xffff3001`
- **x27=4 SPIWrite**: same `errno: 16` / `tee_err: 0xffff000d`.
- **x27=4 SPIWriteRead**: same `errno: 62` / `tee_err: 0xffff3001`.

The same alternating pairs repeat for x27=8/12 and every outer
retry: every SPIWrite logs errno 16, every SPIWriteRead logs
errno 62.

Interpretation (per SK 0x2f78 SPIWrite → 0x2624 TX completion /
0x2a04 USI00 STATUS_REG check in 05/10): SPIWrite can return
errno 16 only from 0x2a04 (TX_DONE=0 / TX_FIFO_LVL!=0) after
SPDMA TX (0x2624) completed with 0. Observing `SPIWrite errno:
16` (not 62) confirms SPDMA TX completed while USI00 did not
shift the TX data out; the `WriteRead errno: 62` path is its
separate 1 s completion/timeout poll.


## Root cause found: SYSREG_PERIC0 PCLK gate (2026-12-16)

### Raw stock register probe

Stock kernel has no module loading (`load_module` is replaced by a
LKMAUTH policy stub that rejects all modules) and no `/dev/mem`
(`CONFIG_DEVMEM=n`), so a small syscall payload was injected into a
patched stock boot image (`stock44-dump2.img`): branch at
`SyS_setdomainname` (`0xffffff80080c4364`, image offset 0x44364) to
code at image offset 0x106a000 (VA `0xffffff80090ea000`). Payload
opcodes: op0 `__ioremap(phys, size, PROT_DEVICE_nGnRE
=0x00e8000000000707)`; op1 read32; op2 write32. Userland `kread`
maps a block and reads valid SFR offsets; a batch child isolates
faults. Reading reserved holes from stock raises ITMON PERI_BUS_C
SLVERR (`0x96000010`) and oopses only the probing process; valid
SFR offsets are fine. Stock's `stock44-noel3smc.img` stubs three
SMC initcalls (`exynos_protect_kernel_text`, `exynos_set_debug_mem`,
`exynos_set_seh_address`) and still passes prep41.

Raw stock vs mainline CMU diff (vendor `cmucal-sfr.c` SFR offset
lists, CMU_PERIC0/TOP/BUSC/PERIS/CORE/PERIC1/CMGP):

- Stock: every gate register is `0x00200000` (MANUAL=0 auto,
  CG_VAL=1).
- Mainline: `exynos_arm64_init_clocks()` forces `GATE_MANUAL=1`
  (bit20) and clears `GATE_ENABLE_HWACG` (bit28) on every gate.
  Enabled gates read `0x00300000`; 22 gates whose bootloader CG_VAL
  was 0 read `0x00100000` (forced off): CMU_PERIC0 `2058/205c/2060/
  207c/2080/209c/20a0`, CMU_TOP `2054`, CMU_PERIC1 `2044/2048/2094/
  20e8/20ec/2108/210c/2110/2114`, CMU_CMGP `2024/2028/206c/2088/
  208c`.
- Key gate: `CMU_PERIC0+0x2058` = `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK`:
  stock `0x00200000`, mainline `0x00100000`.

### Isolation and fix

1. Restore all 247 differing gate registers to stock values on a
   running fixed-state mainline -> `fpclient_timed` prep41 =
   **3 ms, out w08=41** (was 1001 ms / w08=8).
2. Clean boot, write only `CMU_PERIC0+0x2058 = 0x00200000` ->
   prep41 = **3 ms, out w08=41**. (Earlier `gkiw-qchen man0`
   cleared bit20 only on `206c/2070/202c` + SPDMA/QE, not `2058`,
   so it missed the actual gate.)
3. Kernel fix: change `CLK_IGNORE_UNUSED` to `CLK_IS_CRITICAL` for
   `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` in
   `drivers/clk/samsung/clk-exynos9820.c`. CCF then prepares/enables
   it at registration; fresh boot reads `0x2058 = 0x00300000`.
   Full `fpclient_timed` passes prep62=62, prep41=41 (3 ms),
   prep42=42 (3 ms), prep0 and SW log shows
   `ET523_1.7.4_R3.6, 1.4.4.1.8`.

Mechanism: with SYSREG_PERIC0 PCLK gated, the secure USI00 driver's
write to the mode/SW_CONF register at `0x10421004` does not land;
USI00 never enters SPI mode, so SPDMA doorbell/status polling
times out (errno 62; SPIWrite returns EBUSY errno 16 after TX status
check). The earlier "clocks matched stock" conclusion was due to
comparing stock semantic `vclk` rates rather than raw gate state.
