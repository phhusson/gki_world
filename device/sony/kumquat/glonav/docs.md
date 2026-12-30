# CG2900 / GloNav (`G6_20_C1` ROM 748) Reverse-Engineering Notes

Factual notes gathered from static analysis of the vendor GPS patch files and
read-only diagnostic probing on Sony Xperia U (`kumquat`, DB8500 + CG2900 ROM 748).

> [!NOTE]
> The GPS baseband core is **confirmed to be a CEVA-Teak (Teak / TeakLite-II
> family) 16-bit fixed-point DSP**. Both `rom748_cg2900.patch` (2,597 decoded
> instructions) and `patch_748.txt` (3,824 decoded instructions) disassemble
> with **0 undefined instructions** against the open-source `wwylele/teakra`
> CEVA-Teak decoder, including Teak/TeakLite-II-specific instructions (`b0`/`b1`
> accumulators, `swap a<->b`, `mov [sp], r2`, and `r6` addressing).

## 1. Patch Files & Sources

| File | Target | Format | Patch Version / Summary |
| --- | --- | --- | --- |
| `rom748_cg2900.patch` (identical to `lbsd` offset `0xb23b4`) | `G6_20_C1` ROM 748 (CG2900) | `{D1}` / `{D6}` 6-bit ASCII framed records | Header `HEAD Rom748 patch: Patches the G6_20_C1 chip`, 155 records (`146` `{D1}` + `9` `{D6}`), 11,795 bytes. Embedded wide string `" E748A013 1   "` (`2012-10-17`) at `0xebf3`. |
| `patch_748.txt` (bundled in `lbsd`) | Legacy GNS7560 ROM 748 | `#COMD 6` / `#COMD 24` / `#COMD 25` ASCII hex | 375 non-empty lines (`366` `#COMD 6`, `6` `#COMD 25`, `3` `#COMD 24`), 5,400 words. Embedded wide string `" E730A011     "` at `0xee4a`, plus packed ASCII `"COFF"`, `"         -0"`, `"INFO 3 "`. |

Both files target the **CEVA-Teak 16-bit word-addressed DSP ISA** and both
install `br 0xe240` (`4180 e240`) at `0xe700..0xe701`.

## 2. Core Architecture: CEVA-Teak / TeakLite-II

Verified properties observed directly in the patch disassembly:

- **Harvard word-addressed memory:** Separate 16-bit Program (`P:`) and Data
  (`D:`) spaces; smallest addressable unit is a 16-bit word (`sizeof(char) == 1`
  word, so C strings such as `" E748A013 1   "` are stored 1 ASCII character
  per 16-bit word).
- **18-bit Program Counter (`pc`):** `br` (`4180`) and `call` (`41c0`) encode
  bits `[17:16]` in opcode bits `[5:4]` and `[15:0]` in a trailing word.
- **4× 40-bit accumulators:** `a0`, `a1`, `b0`, `b1` (with low/high/extension
  parts `a0l`/`a0h`/`a0e`, `b0l`/`b0h`/`b0e`, etc.), confirmed by `mov #imm, b0l`
  (`5e12`), `mov #imm, b1l` (`5e13`), `swap a<->b` (`4984`), and `swap a1<->b0`
  (`4982`).
- **Address registers:** `r0..r7` (including `r6`, confirmed by
  `mov p->d [r6], [r1]` (`0626`) and `modr [r6++s], dmod` (`00be`) in
  `patch_748.txt`). By C ABI convention:
  - `r7` is the frame/struct pointer (`mov a0l, [r7+imm7s]` `dc80..dcff`,
    `mov [r7+imm7s], a0` `d880..d8ff`).
  - `r2` is the primary scratch/pointer register (`mov #addr, r2` `5e02`,
    followed by `set`/`rst`/`cmpv`/`tstb` on `[r2]`).
  - `a0l` / `a1l` carry call arguments 0 and 1 (`mov #imm8, a0l` `21xx`;
    `mov #imm8, a1l` `31xx`; `call <fn>` `41c0`).
- **Hardware loops & DSP primitives:** `bkrep` (`5c00`, nested hardware block
  repeat), `rep` (`0c00`), `divs` (`0e00`/`0f00`, 16-iteration restoring
  division step), `shfi` (`9240`..`9fff`), `exp` (`9459`), `sv` (shift-value
  register), `dint` (`43c0`), `mov [sp], r2` (`47e2`).

### 2.1 5-Bit `Register` Encoding (used by `5e00`/`5e40`/`5e60`/`5800`)

| Index | Reg | Index | Reg | Index | Reg | Index | Reg |
| ---: | --- | ---: | --- | ---: | --- | ---: | --- |
| `0x00` | `r0` | `0x08` | `st0` | `0x10` | `b0h` | `0x18` | `a0` |
| `0x01` | `r1` | `0x09` | `st1` | `0x11` | `b1h` | `0x19` | `a1` |
| `0x02` | `r2` | `0x0a` | `st2` | `0x12` | `b0l` | `0x1a` | `a0l` |
| `0x03` | `r3` | `0x0b` | `p` | `0x13` | `b1l` | `0x1b` | `a1l` |
| `0x04` | `r4` | `0x0c` | `pc` | `0x14` | `ext0` | `0x1c` | `a0h` |
| `0x05` | `r5` | `0x0d` | `sp` | `0x15` | `ext1` | `0x1d` | `a1h` |
| `0x06` | `r7` | `0x0e` | `cfgi` | `0x16` | `ext2` | `0x1e` | `lc` |
| `0x07` | `y0` | `0x0f` | `cfgj` | `0x17` | `ext3` | `0x1f` | `sv` |

### 2.2 4-Bit `Cond` Encoding (used by `br`/`call`/`ret`/`brr`/`callr`/`moda4`)

| Code | Mnemonic | Code | Mnemonic | Code | Mnemonic | Code | Mnemonic |
| ---: | --- | ---: | --- | ---: | --- | ---: | --- |
| `0` | `always` | `4` | `ge` | `8` | `c` | `12` | `nr` (not norm) |
| `1` | `eq` | `5` | `lt` | `9` | `v` | `13` | `niu0` |
| `2` | `neq` | `6` | `le` | `10` | `e` | `14` | `iu0` |
| `3` | `gt` | `7` | `nn` | `11` | `l` | `15` | `iu1` |

### 2.3 Common Instruction Reference (Verified Against Both Patches)

| Opcode / Mask | Teak Mnemonic | Notes / Examples |
| --- | --- | --- |
| `0000` | `nop` | Loop padding (`bkrep` end) |
| `0c<u8>` | `rep #imm8` | e.g., `0c0f; 0e85` = 16× `divs [page:0x85], a0` |
| `0e<u8>` / `0f<u8>` | `divs [page:imm8], a0/a1` | Restoring division step |
| `1000..17ff` | `callr rel7, cond` | PC-relative call (`PC + 1 + s7`) |
| `1800..1bff` / `1c00..1fff` | `mov reg, [rn]` / `mov [rn], reg` | With `StepZIDS` (`[rn]`, `[rn++]`, `[rn--]`, `[rn++s]`) |
| `21<u8>` / `31<u8>` | `mov #imm8, a0l` / `a1l` | Bit 12 selects `a0l`/`a1l` |
| `3000..3fff` | `mov ablh, [page:imm8]` | e.g., `3c85` = `mov a1l, [page:0x85]` |
| `4180..41bf <u16>` | `br addr18, cond` | Absolute jump |
| `41c0..41ff <u16>` | `call addr18, cond` | Absolute call |
| `43c0` / `4380` | `dint` / `eint` | Disable / enable interrupts |
| `4580..458f` | `ret cond` | Return from subroutine |
| `47e0..47ff` | `mov [sp], reg` | e.g., `47e2` = `mov [sp], r2` (inspect caller RA) |
| `4980..498f` | `swap` | `4984` = `swap a<->b`, `4982` = `swap a1<->b0` |
| `5000..57ff` | `brr rel7, cond` | PC-relative branch (`PC + 1 + sign_ext_7(s7)`) |
| `5800..5bff` | `mov reg_src, reg_dst` | e.g., `584d` = `mov sp, r2`, `5bfa` = `mov a0l, sv` |
| `5c<u8> <u16>` | `bkrep #imm8, end_addr` | Hardware block repeat (nestable) |
| `5e00..5e1f <u16>` | `mov #imm16, reg` | 16-bit immediate / address load |
| `5e20 <u16>` / `5f20 <u16>` | `mov #imm16, b0` / `b1` | 16-bit load into `b0`/`b1` |
| `5e40..5e5f` / `5e60..5e7f` | `push reg` / `pop reg` | Symmetric function prologues & epilogues |
| `61xx`/`62xx`/`71xx`/`79xx` | `mov [page:imm8], ab/ablh` | Direct-page loads (`page` in `st1[7:0]`) |
| `67xx` / `77xx` | `moda4 op, a0/a1, cond` | `60`=clr, `90`=neg (`6795` = `neg a0, lt` = `abs`), `d0`=inc, `e0`=dec |
| `80c0..8fc0 <u16>` | `alu #imm16, a0/a1` | `86c0`/`87c0`=add, `8cc0`/`8dc0`=cmp, `82c0`=and |
| `80e0..8fe0 <u16>` | `alb #imm16, [rn]` / `reg` | `80e2`=set `[r2]`, `82e2`=rst `[r2]`, `8ce2`=cmpv `[r2]`, `8de2`=cmpv `r2`, `87e6`=addv `r7` |
| `9020..9f27` | `tstb [rn], #bit4` | Single-bit test on `[rn]` (`9222`..`9a22` on `[r2]`) |
| `9240..9fff` | `shfi ab_src, ab_dst, s6` | Immediate shift (`9fc1` = `shfi a1, a1, +1`, `9b7f` = `shfi a0, a0, -1`, `9fff` = `shfi a1, a1, -1`) |
| `c000..cfff` | `alu #imm8, a0/a1` | `ccxx`/`cdxx` = `cmp #imm8, a0/a1` |
| `d4b8`/`d5b8 <u16>` | `mov [addr16], a0/a1` | Direct absolute load |
| `d4bc`/`d5bc <u16>` | `mov a0l/a1l, [addr16]` | Direct absolute store |
| `d880..d9ff` / `dc80..ddff` | `mov [r7+s7], a0/a1` / `mov a0l/a1l, [r7+s7]` | Frame-pointer/struct-relative loads & stores |

### 2.4 Notable Disassembled Idioms (`rom748_cg2900.patch`)

- **Caller-return-address dispatch (`0xeaff..0xeb13`):**
  ```asm
  eaff: mov  [sp], r2
  eb00: cmpv 0xab92, r2
  eb02: brr  +4, eq          ; -> eb07 (write 0x0a09 to [0x4f8e + 5])
  eb03: cmpv 0xabc9, r2
  eb05: brr  +9, eq          ; -> eb0f (if r3 == 0x9f11, br 0xeb24)
  eb06: ret  always
  ```
- **Hardware tick-counter delay loop (`0xec7c..0xec88`):**
  ```asm
  ec7f: bkrep 0x27, 0xec88   ; 40 iterations
  ec81: mov  [0x682b], a0    ; 0x682b = free-running hardware tick register
  ec83: mov  [0x682b], a1
  ec85: cmp  a0, a1
  ec86: brr  -4, eq          ; spin until [0x682b] changes
  ```
- **Normalization + 16-bit hardware division (`0xf31d..0xf326`):**
  ```asm
  f31d: cmp  0x7fff, a0
  f31f: brr  +3, lt
  f320: shfi a0, a0, -1
  f321: shfi a1, a1, -1
  f322: brr  -6, always
  f323: mov  a1l, [page:0x85]
  f324: rep  0x0f
  f325: divs [page:0x85], a0
  f326: subh a0h, a0         ; zero remainder in a0h, leaving quotient in a0l
  ```

## 3. Patch Wire Framing & ROM-Patch Engine

### 3.1 `{D1}` and `{D6}` (`rom748_cg2900.patch`)

Each record has the form `{<tag><payload>}<cs>`, where `<tag>` is `D1` or `D6`,
`<cs>` is a 2-hex-digit checksum, and `<payload>` encodes **6 bits per ASCII
character** using `val = ord(ch) - 0x30`. Every record's raw bit length
satisfies `len(bits) % 8 == 2`.

`{D1}` uses a **26-bit header**:

```text
bits[0..7]    count/flag byte (0x80 | (n - 1) for block writes)
bits[8..9]    2-bit mode/flag:
                00 = code/data block (112 records, 3,552 words)
                01 = single 16-bit word write (24 records)
                10 = short descriptor/control write (10 records)
bits[10..25]  16-bit word address (big-endian)
bits[26..]    big-endian 16-bit data words (optional trailing 00000000 pad)
```

`{D6}` records (`9` total) wrap initialization/commit phases in matching pairs:
`3e5fffffc0` (`L1`, `L155`), `7781` (`L4`, `L5`), `77ac` (`L24`, `L32`),
`1427000000` (`L128`), `77b1` (`L141`, `L154`).

### 3.2 Memory Map, Metadata & Two-Stage Patch Commit (`rom748_cg2900.patch`)

- **Patch code & data (`fl=0`):** `0xeafc..0xf762` (`3,175` words, `L6..L124`).
  - `0xeafc..0xeafe`: header pointers `fe00 fe80 fe00`.
  - `0xebef..0xec12`: wide-char version & constant block:
    - `0xebef..0xebf2`: `"?BC\0"`
    - `0xebf3..0xec01`: `" E748A013 1   \0"`
    - `0xec02..0xec08`: `3, 1, 2012, 10, 17, 58, 13` (build date `2012-10-17`)
    - `0xec09..0xec12`: `floor(5120 / k)` reciprocal table for `k = 1..10`
      (`5120, 2560, 1707, 1280, 1024, 853, 731, 640, 569, 512`).
- **Entry jump (`L126..L127`):** `0xe700..0xe701` = `4180 e240` (`br 0xe240`).
- **Patch descriptor commit buffer (`0xfe00..0xfec3`):**
  The patch writes two separate `(addr, val)` descriptor sets (each sent twice
  in the file) using the same 4-word header at `0xfe00..0xfe03`:
  - `0xfe02`: end address of **P-space** `(addr, val)` pair list (starting at `0xfe04`).
  - `0xfe03`: end address of **D-space** `(addr, val)` pair list (starting right after `0xfe02`).
  - `0xfe01`: pointer to trailer/checksum word(s).
  - `0xfe00`: commit/header word written last (`0x8867` in stage 1, `0x45a0` in stage 2).

#### Stage 1 (`L17..L23`, repeated `L25..L31`)
- P-space (`0xfe04..0xfe11`): sets `[0xeafa] = 0xebef` (version header ptr),
  `[0xeafb] = 0xf762` (patch end), `br 0xeaff` at `0xeac2`, `br 0xeb41` at
  `0xeabe`, and `[0xe992] = 0xeb14`.
- D-space (`0xfe12..0xfe17`): `[0xfa47] = 0x00ef`, `[0xfa48] = 0x0001`,
  `[0x34bc] = 0x0003`.

#### Stage 2 (`L129..L140`, repeated `L142..L153`) — Hardware ROM-Patch CAM
- P-space (`0xfe04..0xfea5`): patches ~40 RAM jump/vector entries in
  `0xe75c..0xeacd` (either direct target words or `4180 <target>` branches) plus
  the RAM-side ROM-patch dispatch table (`0xe725..0xe72e` = handlers,
  `0xe735..0xe73e` & `0xe743..0xe744` = intercepted ROM addresses).
- D-space (`0xfea6..0xfec1`): programs **11 hardware ROM-patch CAM breakpoint
  registers** in `0x6500..0x651f` with the exact matching ROM addresses, plus
  `[0xf9ea] = 0x0001`, `[0x509c] = 0x0000`, `[0x34bc] = 0x0007`:

| D-space CAM Reg | Intercepted ROM Addr | RAM Dispatch Slot | Patch Handler |
| --- | --- | --- | --- |
| `0x6502` | `0x48a5` | `0xe735` / `0xe725` | `0x48b2` |
| `0x6503` | `0x2902` | `0xe736` / `0xe726` | `0xf39b` |
| `0x6504` | `0x23bb` | `0xe737` / `0xe727` | `0xf130` |
| `0x6506` | `0x5b68` | `0xe739` / `0xe729` | `0xecf8` |
| `0x6507` | `0x4eca` | `0xe73a` / `0xe72a` | `0xef9c` |
| `0x6508` | `0x13c3` | `0xe73b` / `0xe72b` | `0xf26d` |
| `0x6509` | `0x47e6` | `0xe73c` / `0xe72c` | `0xf3d9` |
| `0x650a` | `0x482e` | `0xe73d` / `0xe72d` | `0xf3ef` |
| `0x650b` | `0x1087` | `0xe73e` / `0xe72e` | `0xf514` |
| `0x6510` | `0x0fdc` | `0xe743` | *(see `L134`)* |
| `0x6512` | `0x0f94` | `0xe744` | *(see `0xfea2`)* |

### 3.3 `#COMD 6` (`patch_748.txt`)

Format: `#COMD 6 <word_count> <hex_addr> <w0> <w1> ... &<cs>`.
Merged segments (`5,400` total words across 366 commands): `0xe700..0xe701`
(`2`), `0xeb12` (`1`), `0xeb14..0xeb17` (`4`), `0xeb1a..0xfe32` (`4,889`),
`0xfe48..0xfef8` (`177`).

## 4. Data-Space (`D:`) & Hardware MMIO Register Map

Mapped statically from all direct `[0xXXXX]`, pointer-dereferenced `[rN]`, and
D-space patch-table accesses across both `rom748.dis` and `patch748.dis`.

### 4.1 High-Level `D:` Address Map

| `D:` Range | Classification | Evidence / Notes |
| --- | --- | --- |
| `0x0000..0x2bff` | **44-Channel Tracking Table** (`44 × 0x100` words; Page `0..43`) | Each channel occupies one 256-word Teak data page (`r7 = ch * 0x100`, `page = ch`), iterated with `bkrep 0x2b` (`rom748` `0xf16c`, `0xf28d`). Note `0x0040..0x0081` is also reused as a 66-word scratch sum buffer during `0xec8c` init sweep |
| `0x2f00..0x5fff` | Main internal Data RAM | Globals, structs, stack (`0x34bc` patch stage, `0x34d2..0x34d5` PLL/DLL loop gains, `0x4f8e`/`0x5820` struct bases, `0x5eb6` Doppler seed, `0x5f4a` GNS7560 status flags) |
| `0x6000..0x6fff` | **Core Hardware MMIO** | Shared peripheral space across both `GNS7560` and `CG2900 G6_20_C1` (detailed below) |
| `0x7800..0x7fff` | **Correlator / Baseband Output SRAM** | 2,048-word (`32 × 64`) hardware output matrix read in `rom748` `0xec99..0xecab` |
| `0xe384..0xea47` | Scratch / I-Q Ring / Bin RAM (`rom748`) | `0xe384..0xe3c3` = 64-word RF/VCO calibration histogram (`0xeb4d`); `0xe444..0xe543` & `0xe544..0xe643` = **dual 256-word circular I/Q ring buffers** (`0xf376..0xf394`); `0xea00`/`0xea18`/`0xea30` = 3×24-word (`0x18` stride) bin buffers averaged & peak-searched (`0xf3bf`, `0xf551`) |
| `0xe6c0..0xefc8` | Extended Buffer / I-Q Ring RAM (`patch748`) | `0xedc6..0xeec5` & `0xeec6..0xefc5` = **dual 256-word circular I/Q ring buffers** (zeroed via `rep 0xff` at `0xf038..0xf03f`, integrated at `0xf102..0xf121`) |
| `0xf600..0xfa5f` | **High Data RAM** (`rom748` globals, *not* MMIO) | Proven by `0xf5fc..0xf600` copying the 6-word patch build date (`3, 1, 2012, 10, 17, 58`) from `P:0xec02` into `D:0xfa3c..0xfa41`; also holds flag word `0xfa29` and period/rate values (`60000`/`32000`/`16000`) at `0xfa58` |

### 4.2 Hardware MMIO Blocks (`D:0x6000..0x7fff`)

#### `0x6030..0x603a` — Interrupt / Event Controller
| `D:` Addr | Access | Observed Bits / Behavior | Source |
| --- | --- | --- | --- |
| `0x6030` | RMW (`set`) | Bit 15 (`0x8000`) set before starting `0x6050` calibration | `rom748` `0xf485` |
| `0x6032` | RMW (`set`) | Bit 13 (`0x2000`) set alongside `0x6030` | `rom748` `0xf489` |
| `0x6036` | R | Status register; bit 2 (`0x0004`) dispatches `0xe8d7`, bit 6 (`0x0040`) branches `0x0adb`/`0x0ad4` inside ISR | `patch748` `0xed86`, `0xed8c` |
| `0x603a` | RMW (`set`) | Bit 1 (`0x0002`) set at ISR entry (`push st2; rst 0x80, st2`) — IRQ ack/clear | `patch748` `0xed82` |

#### `0x6050..0x605a` — Dual 32-bit Clock / RTC-vs-TCXO Calibration Unit
Driven in `rom748` `0xf47f..0xf4f9`: resets, configures 10 cycles, triggers two
snapshots, and subtracts the two 32-bit latched counters against `[0x3b29]` /
`[0x3b2b]`.

| `D:` Addr | Access | Observed Bits / Behavior |
| --- | --- | --- |
| `0x6050` | R/W/RMW | Control/Status: write `0x0000` (stop/reset), write `0x0006` (start), `set 0x0600` (trigger bits 9–10); polls bit 4 (`0x0010`) and bits 11–12 (`0x0800`/`0x1000`) in a 256-iteration timeout loop |
| `0x6051` | W | Cycle/interval count (written `0x000a` = 10) |
| `0x6053..0x6054` | R (32-bit) | 32-bit counter/result word (`lo` at `0x6053`, `hi` at `0x6054`) |
| `0x6055..0x6056` | R (32-bit) | 32-bit latched counter A (delta stored via `[0x3b29..0x3b2a]`) |
| `0x6057..0x6058` | R (32-bit) | 32-bit latched counter B (delta stored via `[0x3b2b..0x3b2c]`) |
| `0x6059..0x605a` | R/W (32-bit) | 32-bit target/seed register (written from `0x3249()` return, read back on early exit) |

#### `0x6400..0x64ff` — GPIO / Pin Status, Semaphore & Control
| `D:` Addr | Access | Observed Bits / Behavior | Source |
| --- | --- | --- | --- |
| `0x6408` | R | Input status; bit 4 (`0x0010`) inverted/masked and edge-compared against RAM `[0x48d4]` | `patch748` `0xf35b`, `0xf3e1` |
| `0x6414` | R/W | Hardware semaphore / output mask: spins while `([0x6414] & mask) != 0`, then `|= mask` (`0xeea9`); release clears via `([0x6414] \| mask) ^ mask` (`0xeeb6`) | `patch748` `0xeea6..0xeeba` |
| `0x6451` | RMW (`rst`) | Bit 0 (`0x0001`) cleared in lockstep with RAM shadow `[0xf988]` | `rom748` `0xec35..0xec3e` |

#### `0x6500..0x651f` — Hardware ROM-Patch CAM / Breakpoint Bank
- 16+ word registers (`0x6502..0x650b`, `0x6510`, `0x6512` used in `rom748` stage
  2) holding intercepted ROM `P:` addresses; paired with software dispatch table
  at `P:0xe725..0xe744` (also verified by `patch748` `0xedab..0xedba`, which
  reads `P:0xe733 + slot` via `mov p->r` and compares against caller RA `[sp+7]`).

#### `0x6800..0x68ff` — Baseband Clocks & Free-Running Timer
| `D:` Addr | Access | Observed Bits / Behavior | Source |
| --- | --- | --- | --- |
| `0x6802` | R (`tst0`) | Tested with mask `0xdfee` (`~0x2011`) to select between `[0xf9c7]` and `[0xf9c6]` clock/scaling constants | `rom748` `0xf20e` |
| `0x6803` | R (`tstb`) | Bit 0 (`0x0001`) tested right before `0x6802` | `rom748` `0xf20a` |
| `0x681c` | R/W | Checked `== 6`, else written `6` (divider/config) | `patch748` `0xeda3` |
| `0x682b` | R | Free-running hardware tick counter; polled for edge changes in 40-tick `bkrep` wait loop (`0xec7f..0xec88`) and time-diff check (`patch748` `0xeb23..0xeb2e`) | `rom748` `0xec7c`, `patch748` `0xeb23` |

#### `0x6c00..0x6d7f` + `0x7800..0x7fff` — Hardware GPS Correlator / Acquisition Engine
Programmed in `rom748` `0xec5f..0xec8b` and drained in `0xec8c..0xecb2`:

| `D:` Addr | Access | Observed Bits / Behavior |
| --- | --- | --- |
| `0x6c00` | R/W | Global correlator control/mode (written `3` at `0xec62`; compared `<= 3` at `0xefa0`) |
| `0x6c20 + ch*0x20` (`ch=0..10`) | W | Channel NCO / Doppler frequency (`-base + ch * 0x04a8` across 11 channels, stride `0x20` words) |
| `0x6c22 + ch*0x20` | W | Channel tap / dwell count (`0x0063` = 99) |
| `0x6c24 + ch*0x20` | W | Channel mode/config (`0x0004`) |
| `0x6c26 + ch*0x20` | W | Channel shift/gain config (`0x0003`) |
| `0x6c28..0x6c29 + ch*0x20` | W | Cleared to `0x0000` |
| `0x6c2a + ch*0x20` | R (`tst0`) | Channel busy/remaining status: polled `([r4] & 0x0fff) == 0` before reading SRAM |
| `0x7800..0x7fff` | R | **2,048-word (`32 × 64`) Correlator Output SRAM**: per channel, reads 3 taps (`+2` words each) across 31 rows (`+0x40` word row stride), summing adjacent word pairs `[r1++]` + `[r1++]`, shifting `>> 2`, and storing 32-bit sums to `D:0x0040..0x0081` |

### 4.3 RF / PLL Calibration Table (`P:0xeb9b..0xebee`, `rom748`)
In `rom748` `0xeb49..0xeb9a`, `P:0xeb9b..0xebee` (84 words = 14 × 6 words of
`0x20xx, 0x22xx, 0x24xx, 0x26xx, 0x28xx, 0x2a00`) is swept via ROM routine
`0xac76(ptr, 6)` (RF register write), while `0xe961()` is sampled 20× into a
64-bin histogram at `D:0xe384..0xe3c3` to find the mode (`max_gt` + `mixp`).

### 4.4 Hardware vs. Software Correlation Split

Static inspection of all DSP loops (`bkrep`, `rep`, `mpy`, `mac`, `maa`, `msu`,
`sqr`, `bitrev`) across both patches shows a clear two-stage baseband split:

- **Chip-rate (1.023 MHz C/A PRN) correlation is hardware-only:** there are
  `0` `mac`/`maa`/`msu`/`sqr`/`bitrev` instructions in `rom748` code (and no
  chip-rate FFT/PRN loop in `patch748`). Raw carrier/PRN despreading runs in
  the `D:0x6c00..0x6d7f` hardware correlator engine and lands in the `32 × 64`
  SRAM at `D:0x7800..0x7fff`.
- **Post-correlation (ms-rate) coherent I/Q integration & tracking run in Teak
  DSP software:**
  - **Software coherent I/Q bit-wiping integrator** (`rom748` `0xf362..0xf39a`,
    `patch748` `0xf102..0xf121`): walks backwards (`[r1--]`, `[r2--]`) through
    **two 256-word circular I/Q ring buffers** (`D:0xe444`/`0xe544` in `rom748`;
    `D:0xedc6`/`0xeec6` in `patch748`), tests navigation-bit hypotheses in `r0`
    (`tstb r0, 0` -> `neg a0; neg a1` when 0), accumulates 32-bit `(I, Q)` in
    `(b0, b1)` over nested `bkrep` loops (`4 × 5 = 20` epochs in `rom748`,
    `8 × 5 = 40` epochs in `patch748`), and calls ROM magnitude `0xbc9f`
    (`patch748`: `0xb526`).
  - **44-channel tracking pages (`D:0x0000..0x2bff`):** `ch = 0..43`, `256`
    words/channel (`+0x03` PRN `<= 32`, `+0x04` state `3` = tracking, `+0x15`
    lock/quality `>= 0x40`, `+0x16` metric/SNR, `+0x4a/+0x4b` substate/10-bit
    mask, `+0x0b..0x0c` 32-bit NCO/phase accumulator, `+0x87..0x8f` loop filter
    & lock-detector state).
  - **Software PLL/DLL loop filter** (`rom748` `0xef40..0xef90`): multiplies by
    4 loop gains at `D:0x34d2..0x34d5` (`mpy y0, [r0], a0; shfi -12; lim`),
    updates `[page:0x0b..0x0c]`, and filters a lock metric at `[page:0x8e]`
    against threshold `0x1777` (`6007`).

## 5. `COMD 14 0 4` Read-Only Diagnostic Dump

In a pre-patch read-only probe (`#STAT 0009 748` / `#STAT 0209 748`), issuing
`#COMD 14 0 4 &6C` returned `ACK=1` followed by **9,708 bytes** across 3,508
H:4 DATA chunks (draining through subsequent reads during `COMD 15..29` and
`COMD 31`, ending just before `COMD 32` ACKed).

### 5.1 Observed Sections

1. **16 entries `0..F` + `S`** (all `0000` in idle pre-patch state):
   ```text
   0 0000 .. F 0000
   S 0000
   ```
2. **33 16-bit entries labeled `F0..FF` then `00..10`** (signed-offset window
   `-16..+16` or wrapped table):
   ```text
   F0 FEE7  F1 FFBE  F2 DCE7  F3 F1CE  F4 03EA  F5 F672  F6 1DCA  F7 0178
   F8 060E  F9 F6F3  FA F6E9  FB F0A7  FC EB4B  FD F59B  FE EB33  FF EE13
   00 D94E  01 0AB8  02 0E8A  03 F993  04 33ED  05 F9BB  06 B74F  07 ECEF
   08 0269  09 FA93  0A 2126  0B FB0B  0C 06B9  0D FB90  0E FEFD  0F 1640
   10 EF1E
   ```
3. **4 labeled entries (`E3`, `E8`, `EA`, `E9`)**:
   ```text
   E3 E173   (16-bit)
   E8 04     (8-bit)
   EA FFFF   (16-bit)
   E9 17     (8-bit)
   ```
4. **2,201 `00 ` chunks / 1,117 `\r\n` rows** (zeroed rows filling most of the
   9.7 KB output).
5. **18 non-ASCII binary fragments** at the tail (logged during `COMD 31`),
   immediately before `COMD 32` ACKed.

What `COMD 14 0 4` dumps has **not** yet been correlated with Teak registers or
baseband channel state; comparing idle vs. post-patch/tracking or varying the
`COMD 14` arguments would clarify whether `0..F`+`S` and `F0..10` are
correlator/channel slots, RF/DSP calibration tables, or CPU/peripheral state.

## 6. Other Verified CG2900 Notes (Cross-Reference)

- `LbsPltConfig.cfg[0x32] = 0x0005` enables the external LNA (bit 2).
- `COMD 30` and `COMD 41` take hexadecimal arguments (`COMD 41 1 13` =
  `AntSel=2` High, decimal 19); `COMD 1, 4, 5, 8, 11, 12, 43, 44` take decimal
  arguments.
- `COMD 2/7/9/10/13` returned `#STAT 0209 748 &0A`; `COMD 3` returned
  `#STAT 0009 748 &08`.
- See `device/sony/kumquat/linux/README.md` and
  `soc/stericsson/u8500/linux/gps/cg2900-gnss.c` for the working userspace
  GNSS protocol and PVT solver notes.
