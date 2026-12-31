# DB8500 SIA / SVA ST MMDSP+ 64-bit VLIW DSP — Hardware & ISA Notes

Reverse-engineering notes and bare-metal silicon experiments on the **ST MMDSP+ 64-bit VLIW DSP** inside the NovaThor U8500 / DB8500 v2.2 on Sony Xperia U (`kumquat`, ST25i).

All register maps, instruction encodings, hardware single-stepping traces, clock frequency measurements, and compute results below were verified on live SIA MMDSP+ silicon (`0xA0200000`) running mainline Linux 6.18 via [mmdsp_lab.c](lab/kmod/mmdsp_lab.c) and [mmdsp_demo.py](lab/mmdsp_demo.py).

---

## 1. DB8500 MMDSP+ Hardware Map

The DB8500 integrates two independent ST MMDSP+ 24-bit fixed-point / 64-bit VLIW DSP subsystems:

| Subsystem | Physical Base | Size | STBus ID | Role on U8500 |
|---|---|---|---|---|
| **SVA** (Smart Video Accelerator) | `0xA0100000` | 1 MiB | `0xB2` | Video codec acceleration (H.264 / MPEG4 / JPEG) |
| **SIA** (Smart Imaging & Audio Accelerator) | `0xA0200000` | 1 MiB | `0xB4` | Audio DSP + ISP / camera grab pipelines |

Supporting blocks shared with ARM:
- **ESRAM:** `0x40000000`
- **HSEM (Hardware Semaphores):** `0x80140000`
- **Power / Clock control:** Managed via `soc:db8500-cm` (`sia-mmdsp` / `sva-mmdsp` regulators).

### Internal Register & Memory Map (Offsets inside `0xA0200000` / `0xA0100000`)

| Offset | Width | Description |
|---|---|---|
| `+0x00000..0x1FFFF` | 32-bit LE (low 24b) | `mem24[32768]` — 32K × 24-bit internal TCM SRAM (8 × 4K banks, split between XRAM and YRAM via `config_data_mem`) |
| `+0x40000..0x4FFFF` | 16-bit | `mem16[32768]` — 16-bit view of internal TCM SRAM |
| `+0x5D400` | 16-bit | `dma_ctrl[0..3]` — internal DMA controllers |
| `+0x5D800` | 16-bit | D-Cache control (`mode +0x5D80A`, `ctrl +0x5D80C`, `cmd +0x5D812` = `7` flush) + 3 perf counters |
| `+0x5E060` | 16-bit | `timer[0..2]` — 3 internal hardware timers (`timer0` MSB `+0x5E060`, LSB `+0x5E064`) |
| `+0x5EC10` | 16-bit | `config_data_mem` — XRAM/YRAM bank split bitmask (`0xFFFF` = all 8 banks mapped as XRAM) |
| `+0x60000` | 16-bit | `ident` — Hardware silicon ID (`0x00ac` on DB8500 v2.2 SIA) |
| `+0x60002..0x60008` | 16-bit × 4 | `identx[0..3]` — Extended ID (`00aa 00aa 0048 0057` = `'H' 'W'`) |
| `+0x6001C` | 16-bit | `pwr` — Power / debug status |
| `+0x6001E` | 16-bit | `gatedclk` — Clock gating status (`0x007f` active) |
| `+0x60020` | 16-bit | `softreset` — Synchronous DSP core soft reset |
| `+0x60026..0x6002C` | 16-bit × 4 | `cmd[0..3]` — Host-to-DSP IRQ assertion |
| `+0x60040..0x60054` | 16-bit | Indirect host (`ihost`) access: `emul_udata[0..7]` (`+0x40..0x4E`), `emul_uaddrl/m` (`+0x50/+0x52`), `emul_uaddrh` (`+0x6C`), `emul_ucmd` (`+0x54`: `0x10` write, `0x14` read) |
| `+0x60056` | 16-bit | `emul_ubkcmd` — Bit 3 (`0x0008`) enables external code memory fetches |
| `+0x60074` | 16-bit | `emul_clockcmd` — `0` = start core clock, `1` = stop core clock |
| `+0x60076` | 16-bit | `emul_stepcmd` — Write `1` to hardware single-step while `emul_clockcmd = 1` and `emul_ubkcmd |= BIT(3)` |

### Indirect Host (`ihost`) Registers & Critical Bring-up Quirks

Indirect registers are 64-bit values written byte-by-byte through `emul_udata[0..7]` with `emul_uaddrl = reg_idx` and `emul_ucmd = 0x10` (write) / `0x14` (read).

| `ihost` Reg | Name | Notes |
|---|---|---|
| `0x00` | `IHOST_ICACHE_FLUSH` | Bit 0 = flush enable (`0x01` = flush all entries) |
| `0x02` | `IHOST_ICACHE_MODE` | Bit 0 = perfmeter, Bit 1 = L2 cache on, Bit 2 = L1 cache on (`0x7`) |
| `0x03..0x05` | `CLEAR_PERFMETER` / `HIT` / `MISS` | I-cache performance counters |
| `0x07` | `IHOST_PRG_BASE_ADDR` | `[63:32]` = seg1 phys base, `[31:0]` = seg0 phys base (SDRAM) |
| `0x08` | `IHOST_STBUS_ID_CONF` | `0xB4` (SIA) / `0xB2` (SVA) |
| `0x0A..0x0C` | `DATA_EXT_BUS_BASE` / `MMIO_BASE_TOP` | External SDRAM data16/data24 & MMIO window (`0x80100000..0x801C0FFF`) |
| `0x0D` | `IHOST_ICACHE_STATE` | `0x3` = `WAIT_FOR_MISS` (idle/ready) |
| `0x13` | `IHOST_PRG_BASE2_ACTIV` | **Critical:** Bit 0 **must** be `1` (`0x0382038000040001` matching `dsp.c` segment thresholds) or the program MMU never fetches from `IHOST_PRG_BASE_ADDR` |
| `0x18` | `IHOST_INST_BURST_SZ` | Instruction fetch burst size (`2`) |
| `0x1A` | `IHOST_PRG_BASE_34_ADDR` | `[63:32]` = seg3 phys base, `[31:0]` = seg2 phys base |

**Verified hardware quirks:**
1. **Byte order:** Stock `.elf4nmf` binaries in `/system/usr/share/nmf/repository/mmdsp_8500_v2/` are **ELF64 Big-Endian** (`st_val` in code sections is in 64-bit instruction-word units, not bytes). In SDRAM, each 64-bit VLIW instruction is stored **little-endian** (`struct.pack("<Q", (hi << 32) | lo)` on LE ARM, matching `MMDSP_copyCode()`'s `swap64()`).
2. **Synchronous `softreset`:** Writing `1` to `H_SOFTRESET (+0x60020)` does **not** reset `PC` while `H_EMUL_CLOCKCMD == 1` (clock stopped). The clock must be running (`clockcmd = 0`, `ubkcmd = 0`) when `H_SOFTRESET = 1` is asserted.
3. **I-cache invalidation:** `IHOST_ICACHE_FLUSH = 1` while the DSP clock is stopped can leave stale L1/L2 lines across re-runs. Power-cycling the `sia-mmdsp` regulator (`hardreset`, ~200 µs) guarantees a completely clean PC, register file, and L1/L2 I-cache state.

---

## 3. Decoded ST MMDSP+ 64-bit VLIW Instruction Format

Each instruction is a 64-bit word `W = (hi << 32) | lo` packed with up to four parallel execution slots:
- **Move / Bus Slot:** `hi[31:18]` + `lo[30:24]`
- **ALU / Multiplier / MAC / Divider Slot:** `hi[17:0]` + `lo[31]`
- **Immediate / Branch / Y-Bus Payload:** `lo[23:8]`
- **Sequencer / Hardware Loop Slot:** `lo[7:0]`

```
hi[31:0]:  [31:30 bus] [29:24 src6] [23:18 dst6] [17:16 unit] [15:0 alu/mac op & regs]
lo[31:0]:  [31 mpy/aux] [30:24 agu7]             [23:8 imm16/addr16/rel16] [7:0 seq]
```

Canonical NOP: `15540088 00f00000` (`src=0x15 NONE`, `dst=0x15 NONE`, `unit=0`, `alu=0x0088`, `seq=0x00`).

### 3.1 Unified 6-bit Register File (`0x00..0x3F`)

Verified by loading unique 24-bit patterns into every register and reading back via absolute XRAM stores on live SIA silicon:

| ID | Width | Role |
|---|---|---|
| `0x00..0x06` | 24-bit RW | Data / ALU / Accumulator-low registers (`r02` = `A_L` / default ALU dst, `r03` = `B_L`) |
| `0x07` | 24-bit RW | **Status / Flags** (resets to `0x000001`; bit 2 = Negative after `SUB`/`CMP`) |
| `0x08..0x0e` | 24-bit RW | Data / Multiplier operands / Accumulator-high registers (`r0a:r02` = 48-bit Acc A, `r0b:r03` = 48-bit Acc B) |
| `0x0f` | 24-bit RO | **Hardwired Zero** (`0x000000`, ignores writes) |
| `0x10..0x13` | special | Internal / system ports |
| `0x14` | port | **Memory (XMEM) port** — `src=0x14` loads from memory, `dst=0x14` stores to memory |
| `0x15` | none | **Move NOP** (no source / no destination) |
| `0x18..0x1f` | special | PC / Hardware Loop Control (`LC`/`LA`/`LS`); reading returns `PC + 1` |
| `0x20` | 16/24-bit | **Hardware Stack Pointer (`SP`)** — full-descending (`PUSH` writes `[SP--]`, `POP` reads `[++SP]`) |
| `0x21..0x30` | 24-bit RW | Address / Index / Callee-saved GP registers (`r22 = ar0`, `r23 = ar1`, `r24 = ar2`; `r2e..r30` callee-saved) |
| `0x31` | 16-bit RW | 16-bit masked register (upper 8 bits forced to `0`) |

### 3.2 Memory Move & AGU Modes (`src=0x14` or `dst=0x14`)

- **Register-to-register move:** `hi = (src << 24) | (dst << 18) | 0x0088`, `lo = 0x00f00000`
- **Absolute XRAM load (`reg[dst] = XMEM[addr16]`):** `hi = (0x14 << 24) | (dst << 18) | 0x0088`, `lo = 0x15000000 | (addr16 << 8)`
- **Absolute XRAM store (`XMEM[addr16] = reg[src]`):** `hi = (src << 24) | (0x14 << 18) | 0x0088`, `lo = 0x15000000 | (addr16 << 8)`
- **Dual X+Y bus load:** `hi[31:30] = 0b01` (`0x54 = 0x40 | 0x14`), with Y-bus AGU encoded in `lo[23:8]` (e.g. `54000088 30990800` in `libmp3hybrid`).

Verified `lo[30:24]` AGU encodings:

| `lo[30:24]` | Addressing Mode |
|---|---|
| `0x03` | `[SP--]` (Push using `r20`) |
| `0x04` | `[++SP]` (Pop using `r20`) |
| `0x0b` / `0x0c` | Call / Return stack push & pop (`CALL` / `RTS`) |
| `0x15` | Absolute 16-bit XRAM `[lo[23:8]]` |
| `0x20` / `0x26` | `[ar0]` / `[ar0++]` (`r22`) |
| `0x40` / `0x46` | `[ar1]` / `[ar1++]` (`r23`) |
| `0x60` / `0x66` | `[ar2]` / `[ar2++]` (`r24`) |

### 3.3 24-bit 3-Operand ALU (`hi[17:16] = 0b00`, `hi[15:0] = O_A_B_D`)

When `hi[17:16] = 0b00`, `hi[15:0]` splits cleanly into four 4-bit nibbles: `op = hi[15:12]`, `srcA = hi[11:8]`, `srcB = hi[7:4]`, `dst = hi[3:0]`.

Verified on silicon with `r04 = 0x0000F0`, `r05 = 0x000033` -> `r02`:

| `op` | Operation | Silicon Result (`r02`) | `r07` Flags |
|---|---|---|---|
| `0x0` | `NOP` | unchanged | `0x000001` |
| `0x1` | `ADD (A + B)` | `0x000123` | `0x000001` |
| `0x2` | `SUB (A - B)` | `0x0000BD` | `0x000001` |
| `0x3` | `MIN(A, B)` | `0x000033` | `0x000007` |
| `0x6` | `MAX(A, B)` | `0x0000F0` | `0x000007` |
| `0x7` | `RSUB (B - A)` | `0xFFFF43` | `0x000005` |
| `0x8` | `AND (A & B)` | `0x000030` | `0x000001` |
| `0x9` | `SUBB (A - B - 1)` | `0x0000BC` | `0x000003` |
| `0xD` | `NOT (~A)` | `0xFFFF0F` | `0x000005` |
| `0xE` | `NEG (-A)` | `0xFFFF10` | `0x000005` |

Because the Move slot and ALU slot are completely orthogonal, a **single 64-bit VLIW instruction** can combine a post-increment memory load with an ALU op:
- `14001202 26f00000` -> `r00 = *ar0++ || r02 = r02 + r00` (1 cycle).

### 3.4 Immediates, 48-bit Q23 Pipelined Multiplier/MAC, and Hardware `DIVSTEP`

| Unit (`hi[17:16]`) | Verified Encoding | Semantics |
|---|---|---|
| `0b11` (`1557`) | `1557c878+r (imm16<<8)` | `MOVI r0..r7, #sign_ext(imm16)` |
| `0b00` (`1554`) | `155448f8 (imm16<<8)` | `CMP r00, #imm16` (updates `r07` flags) |
| `0b11` (`1557`) | `1557e44a 00f00000` | `r02 = ABS(r04)` |
| `0b11` (`1557`) | `1557f0aa 80f00000` | Q23 multiply high 24b: `r02 = (r00 * r08) >> 23` |
| `0b11` (`1557`) | `1557f482 80f00000` | Full 48-bit fractional MPY: `r0a:r02 = (r00 * r09) << 1` |
| `0b11` (`1557`) | `1557f48b 80f00000` | Full 48-bit fractional MPY: `r0b:r03 = (r00 * r08) << 1` |
| `0b11` (`1557`) | `1557f403 80f00000` | Full 48-bit fractional MPY: `r0b:r03 = (r08 * r09) << 1` |
| `0b11` (`1557`) | `1557f487 80f00000` | Pipelined Stage-1 MPY into internal 48-bit product register `P = (r00 * r09) << 1` |
| `0b01` (`1555`) | `155567bc 00f00000` | Pipelined Stage-2 **MAC**: `r04 = r0b + P` |
| `0b01` (`1555`) | `155597ba 00f00000` | Pipelined Stage-2 **MSUB**: `r02 = r0b - P` |
| `0b10` (`1556`) | `1556a4bc 00f00000` | **1-cycle hardware `DIVSTEP`** (used in `DO #24` inside ST's `<__div24u>`) |

### 3.5 Sequencer, Branches & Zero-Overhead Hardware `DO` Loops (`lo[7:0]`)

| `lo[7:0]` | Instruction | Encoding Notes |
|---|---|---|
| `0x03` | `JMP target20` | `hi = 203c0088` (bits `[27:24]` = `target[19:16]`), `lo = (target[15:0] << 8) \| 0x03`; 1 delay slot |
| `0x03` | `CALL target20` | `hi = 20500088`, `lo = 0x0b000003 \| (target[15:0] << 8)`; 1 delay slot |
| `0x05` | `RTS` | `14680088 0cf00005` |
| `0x08` | `DO reg, body_len` | `hi = (reg << 24) \| (0x1a << 18) \| 0x0088`, `lo = ((body_insns - 1) << 18) \| 0x08` (max 1024 iters) |
| `0x09` | `DO #imm8, body_len` | `lo = ((body_insns - 1) << 18) \| (imm8 << 8) \| 0x09` (e.g. `00001809` = 24× 1-insn loop) |
| `0xX2` | `Bcc rel16` | Signed 16-bit PC-relative offset in `lo[23:8]`; e.g. `0x12 = BGT`, `0x92 = BLE` (bit 7 inverts condition) |

---

## 4. Verified Live Silicon Benchmarks & Demos (`BX9030V0CX`)

### Clock Speed & Zero-Overhead `DO`-Loop IPC

Running tight 24-bit increment loops timed with `ktime_get()` across 2 ms and 5 ms runs (subtracting fixed startup latency):

| Workload | 5 ms Count | 2 ms Count | Delta / Δt | Effective Clock (1 cyc/insn) |
|---|---|---|---|---|
| `DO #1000` (1-insn body) | `994,000` (`5.003 ms`) | `397,000` (`2.001 ms`) | `597,000` / `3.002 ms` | **199.69 MHz** |
| `DO #500` (1-insn body) | `990,000` (`5.002 ms`) | `396,000` (`2.002 ms`) | `594,000` / `3.000 ms` | **199.58 MHz** |
| `100×` unrolled `ADD` | `968,600` (`5.002 ms`) | `387,000` (`2.002 ms`) | `581,600` / `3.000 ms` | **199.71 MHz** |

Accounting for the 5-cycle outer loop (`DO` + store + 2-cycle `JMP` + delay slot), SIA runs at **200.0 MHz (`APE_100_OPP`)** and executes the hardware `DO` loop body at **1.00 IPC (0 cycles loop branch overhead)**.

### Compute Demos Verified on Live Silicon

1. **Hardware Single-Stepping (`H_EMUL_STEPCMD`):** Stepped through an XRAM store sequence and observed `xram[0..15]` commit sequentially across step ticks.
2. **Fibonacci in Hardware `DO` Loop:** 30 iterations of `F(n) = F(n-1) + F(n-2)` produced `F(30) = 832040` and `F(31) = 1346269` (exact).
3. **1-Cycle 64-bit VLIW Parallelism:** `DO #15` over a single instruction `14001202 26f00000` (`r00 = *ar0++ || r02 += r00`, executing XRAM read + pointer post-increment + 24-bit ADD + zero-overhead loop wrap in **5 ns / 1 clock**) summed 16 XRAM words to `13600 (0x003520)` (exact).
4. **48-bit Q23 Multiply & 16-Tap FIR Dot-Product:**
   - `0x100100 * 0x300002 << 1` yielded `r0a = 0x060060`, `r02 = 0x400400` (all 48 bits exact).
   - 16-tap Q23 dot product using `MPY -> P` (`1557f487`) + `MAC` (`155567bc`) in a hardware `DO` loop produced `0x270000 (0.304688)` (exact).
5. **Hardware 24-Cycle Division (`<__div24u>` `DIVSTEP`):** Executing ST-Ericsson's compiled 24-iteration `DIVSTEP` core (`DO #24` + `1556a4bc`, 120 ns @ 200 MHz) with dividend in `r0a` and divisor in `r02` produced exact `(quotient in r02, remainder in r0c)`:
   - `1000000 / 7 = 142857 rem 1`
   - `1234567 / 137 = 9011 rem 60`
   - `0xABCDEF / 0x123 = 38692 rem 3`

---

## 5. Building & Running the Lab

```bash
# Build mmdsp_lab.ko against the kumquat kernel tree
make -C .kernel/kumquat-6.18 ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- \
     M="$PWD/device/sony/kumquat/mmdsp/lab/kmod" modules

# Load on device, run all silicon demos, and unload cleanly
adb push device/sony/kumquat/mmdsp/lab/kmod/mmdsp_lab.ko /tmp/
adb shell insmod /tmp/mmdsp_lab.ko
python3 device/sony/kumquat/mmdsp/lab/mmdsp_demo.py
adb shell rmmod mmdsp_lab
```
