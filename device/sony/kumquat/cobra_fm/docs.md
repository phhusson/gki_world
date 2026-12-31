# CG2900 / Catena Cobra FM DSP Firmware Analysis

Factual static analysis of the ST-Ericsson CG2900 (and CG2910) FM radio DSP
firmware files pulled from Sony Xperia U (`kumquat`, CG2900 PG2 `0x0200 0x0000`).

> [!NOTE]
> Unlike the CG2900 GPS core (masked CEVA-Teak ROM + `{D1}`/`{D6}` RAM patch),
> the CG2900 PG2 FM subsystem runs a **100% RAM-loaded 48-bit VLIW DSP image**
> (`R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw`, 8,147 instructions) plus a separate
> Q15 filter/LUT coefficient image (`R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw`, 1,558
> words) designed by **Catena** (Catena Radio Design / Catena DSP, "Cobra"
> configurable 48-bit VLIW DSP core).

## 1. Firmware Files & Container Format

### 1.1 Files Observed on `kumquat` (`/system/etc/firmware/`)

| File | Size | `type` | `crc16` | Payload | Role |
| --- | ---: | ---: | --- | --- | --- |
| `R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw` | 48,890 B | `0x0004` | `0x6c26` | 48,882 B (`8,147 × 6 B`) | **Complete** CG2900 PG2 FM 48-bit VLIW program RAM (`P:0x0000..0x1fd2`) |
| `R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw` | 3,124 B | `0x0005` | `0x32a1` | 3,116 B (`1,558 × 2 B`) | CG2900 PG2 Q15 FIR filter taps & sine/LUT tables (`D:0x1000..0x1615`) |
| `FM_FW_CG2910_1_0_P1_4_prog.fw` | 7,502 B | `0x0009` | `0x3fa2` | 7,494 B (`1,249 × 6 B`) | CG2910 FM ROM patch (same 48-bit VLIW ISA; calls/jumps into CG2910 ROM `0x3080..0x33c5`) |
| `FM_FW_CG2910_1_0_P1_4_lut.fw` | 264 B | `0x000a` | `0x8444` | 256 B (`128 × 2 B`) | CG2910 sorted 128-entry ROM breakpoint/patch address LUT (`0x4044..0x6xxx`) |
| `R2c.2_SoC2v06_EXT_src_coeff_1.1.fw` | 2,056 B | `0x0007` | `0xb346` | 2,048 B (`1,024 × 2 B`) | External I2S SRC filter coefficients (identical payload to BT SRC) |
| `R2c.2_SoC2v06_BT_src_coeff_1.1.fw` | 2,056 B | `0x0008` | `0xb346` | 2,048 B (`1,024 × 2 B`) | Bluetooth SRC filter coefficients |

### 1.2 Verified 8-Byte Binary Header

All six `.fw` files share the same little-endian header:

```c
struct cobra_fm_fw_hdr {
    uint16_t type;    /* 4=CG2900 prog, 5=CG2900 coef, 7=EXT SRC, 8=BT SRC, 9=CG2910 prog, 10=CG2910 LUT */
    uint16_t crc16;   /* CRC-16/CCITT-FALSE (poly=0x1021, init=0xFFFF) over file[4..] */
    uint32_t length;  /* file_size - 4 (byte length of file[4..], including this field) */
};
```

Verified exact CRC-16/CCITT-FALSE match over `file[4..]` on all four CG2900 PG2
files (`prog.fw` `0x6c26`, `coef.fw` `0x32a1`, `EXT_src` `0xb346`, `BT_src`
`0xb346`) plus CG2910 `lut.fw` (`0x8444`).

Uploaded over HCI H:4 channel `0x08` via `FM_CATENA_OPCODE` (`0xFE`),
`FM_WRITE` (`0x00`), `FM_FN_FW_DOWNLOAD` (`0x30`) in 250-byte blocks (see
`soc/stericsson/u8500/linux/fm/cg2900-fm-ctl.c`).

## 2. Catena Cobra 48-Bit VLIW ISA

Each instruction is **48 bits = three little-endian 16-bit slots `(w0, w1, w2)`**
(word-indexed: `P:0x0000..0x1fd2` in `Cobra_FM_SOC2_prog.fw`).

### 2.1 Slot Organization & VLIW Parallelism

- **All-NOP word:** `f000 7000 f000` (`w0=0xf000`, `w1=0x7000`, `w2=0xf000`).
- **Register file:** 16 registers (`r0..r15`):
  - `r0..r7`: general-purpose / data / argument / return registers (`r0` holds
    command response header on return).
  - `r8..r15`: pointer / address registers (base pointers for load/store).
- **16-bit immediate borrowing:**
  - `w2 = 0x6000..0x600f` loads `r(w2 & 0xf) = w1`, freeing `w0` for a parallel
    ALU/load/store op.
  - `w1 = 0x6000..0x600f` loads `r(w1 & 0xf) = w0`, freeing `w2` for a parallel
    branch/call/return op.
- **Dual load/store pipeline:** `0x2000..0x2fff` (load) and `0x3000..0x3fff`
  (store) execute in **either `w0` or `w1` (and occasionally `w2`)** in parallel.

### 2.2 Decoded Instruction Encodings

| Slot | Encoding | Semantics | Confidence |
| --- | --- | --- | --- |
| `w0` / `w2` | `f000` | Slot NOP | Verified |
| `w1` | `7000` | Slot NOP | Verified |
| `w1` or `w2` | `600<r4>` | `mov #<prev_slot>, r<r4>` (16-bit immediate load into `r0..r15`) | Verified |
| `w0` / `w1` | `0010 <off5><base3><reg4>` (`2xxx`) | `ld r<reg4>, [r(8+base3) + sext5(off5)]` (`-16..+15`) | Verified |
| `w0` / `w1` | `0011 <off5><base3><reg4>` (`3xxx`) | `st [r(8+base3) + sext5(off5)], r<reg4>` (`-16..+15`, e.g., `3b81` = `st [r8-9], r1`) | Verified |
| `w0` / `w1` | `0100 <imm8><reg4>` (`4xxx`) | `mov #<imm8>, r<reg4>` (e.g., `4010` = `mov #1, r0`, `4040` = `mov #4, r0`, `4203` = `mov #0x20, r3`) | Verified |
| `w0` | `<op7><dst3><src1_3><src2_3>` (`8xxx..dxxx`) | 3-operand ALU/MAC on `r0..r7`: `8200`/`8249`/`8292`/`83b6`/`83ff` = `sub rX, rX, rX` (`rX = 0`), `9000`/`9041`/`9082` = test/cmp, `c2xx` = AND, `c4xx` = OR, `axxx`/`bxxx` = MAC/multiply | High |
| `w2` | `8<s12>` (`8000..8fff`) | `br PC + 1 + sign_ext_12(s12)` (unconditional relative branch) | Verified |
| `w2` | `9<c2><s10>` (`9000..9fff`) | `br.<cond> PC + 1 + sign_ext_10(s10)` (2-bit cond in `[11:10]`) | Verified |
| `w2` | `a<s12>` (`a000..afff`) | `call PC + 1 + sign_ext_12(s12)` (relative call; also used to call per-module 1-word `d008` stub hooks) | Verified |
| `w2` | `c<...>` (`c006`, `c012`, `c016`, `c883`, `c887`) | Zero-overhead hardware loop / repeat (e.g., `c012` = 18-cycle wait, `c016` = 22-tap FIR loop at `0x0ef9`, `c887` = 8-sample FIFO loop) | High |
| `w2` | `d080` (target in `w1`) | `jmp <w1>` (116/116 targets `< 0x1fd3`) | Verified |
| `w2` | `d280` (target in `w1`) | `call <w1>` (659/659 targets `< 0x1fd3`) | Verified |
| `w2` | `d180`/`d380`/`d580`/`d780` (`w1`) | Conditional absolute `jmp`/`call <w1>` (100% targets `< 0x1fd3`) | High |
| `w2` | `d008` | `ret` (557×) | Verified |
| `w2` | `d009`/`d409`/`d809`/`dc09` | Conditional `ret` (2-bit cond in `[11:10]`) | High |
| `w2` | `d070` | `reti` (follows full `r0..r9, r15` restore at `0x09fc..0x0a0a`) | High |

### 2.3 Verified Idioms

- **Boot RAM BIST/clear (`0x0a1b..0x0a26`):** loads `0xDEAD` into `r0` and
  `0xBABE` into `r1`, calling `0x0a23` twice via `a005`/`a003` over
  `D:0x0000..0x07ff` (`len = 0x0800`) and `D:0x1680..0x17ff` (`len = 0x0180`).
- **1-cycle hardware FIR MAC loop (`0x0ef8..0x0eff`):** called from
  `0x0eee`/`0x0ef2`/`0x0ef6` with Q15 scaling `0x7000`, executes `c016` (22
  taps) with dual data/coefficient post-increment fetches (`0811 0800`) and MAC
  (`a009`).
- **Top-level scheduler (`0x0000..0x0029`):** branches on boot vs. run state
  (`0001: 9014 -> 0016`) to execute 14 module init calls (`0007..0014`) or 14
  per-tick module run calls (`0018..0025`).

## 3. Data-Space (`D:`) & Hardware MMIO Map

| `D:` Range | Size | Classification | Notes |
| --- | --- | --- | --- |
| `0x0000..0x07ff` | 2,048 words | **Main Data RAM** | Tested/initialized at boot (`0x0a1c`, `0xDEAD`/`0xBABE`). Holds module state structs (`0x01e8`, `0x0245`, `0x0271`, `0x02e3`, `0x06ed`, `0x0749`, `0x07a9`, `0x07ba..0x07c3`). |
| `0x0800..0x09ff` | 512 words | **Hardware MMIO & Host Mailbox** | Detailed below (`71` distinct base addresses referenced). |
| `0x1000..0x1615` | 1,558 words | **Coefficient RAM (`coef.fw`)** | Confirmed by direct pointer matches: e.g., `D:0x1018` = 8-tap FIR at word `0x018` of `coef.fw`, `D:0x147d` = 30-tap half-band FIR at word `0x47d` of `coef.fw`. |
| `0x1680..0x17ff` | 384 words | **Secondary Data RAM** | Tested/initialized at boot (`0x0a1e`, `len = 0x0180`). |

### 3.1 Hardware MMIO Blocks (`D:0x0800..0x09ff`)

| `D:` Block | Observed Role | Evidence |
| --- | --- | --- |
| `0x0840..0x0843` | **Hardware CORDIC / Divider Coprocessor** | Written `+0`, `+1`, `+3` (mode `0x0902` + 18-cycle loop `c012` for PLL division at `0x0452..0x0472`, result read at `+2`; mode `0x0501` in FM RX I/Q demod loop `0x0e2a..0x0e44`, results read at `+0`/`+1`). |
| `0x0844..0x0847` | **Hardware VCO Frequency Counter** | `0x0844..0x0845` = 32-bit count (`0x1c8b`), `0x0846` = strobe (`0x20`/`0x08`, `0x1e34`), `0x0847` = ready flag (`0x1c9d`). |
| `0x0850..0x085f` | **RDS / Data Hardware Block** | Used by both FM RX RDS (`Mod 8`, `0x0b80..0x0c47`) and FM TX RDS (`Mod 12`, `0x14c1`). |
| `0x0864`, `0x0878..0x087b` | **Interrupt / Sleep / Core Control** | Set/cleared at `0x0a27..0x0a45` right above the ISR table (`0x0a47..0x0a55`). |
| `0x0891..0x089d`, `0x08c0..0x08c7` | **RF / Analog Frontend / Synth Control** | Driven by `Mod 1` (`0x04ba..0x04e5`) and FM RX baseband (`0x0fb9..0x10ff`). |
| `0x08a0..0x08a9` | **FM TX / Chip ID Registers** | `0x08a6..0x08a7` used by `Mod 10` (`FMT_RP`); `0x08a8..0x08a9` read by `CMD_GEN_GET_VERSION` (`0x085b`). |
| `0x08e0..0x08eb` | **Baseband IF / I-Q Sample FIFOs** | `0x08e5` popped 8× in `c887` loop (`0x0e1f..0x0e26`), `0x08e2` popped 4× (`0x0e34..0x0e39`) and pushed 8× in both FM RX (`0x0e5b..0x0e60`) and FM TX (`0x145e..0x1464`, with `0x08e0` trigger). |
| `0x0908..0x0927` | **Host HCI Command / Response Mailbox** | `[0x0908+0]` = rsp header `(cmd_id<<3)\|nparams`, `[0x0908+1..7]` = rsp params, `0x0910` = IRQ/event reg, `[0x0908+0x18]` (`0x0920`) = cmd header, `0x0921..` = cmd params. |
| `0x0940..0x097f` | **RF / PLL / Clock / Chip-Rev Registers** | `0x0941..0x095d` & `0x0970` used heavily by `Mod 1` RF/PLL & `Mod 11`; `0x097f` read by `CMD_GEN_GET_VERSION` (`0x085c`). |
| `0x098c`, `0x09cc` | **Audio Port / I2S / SRC DMA Banks** | `0x098c` (`+0..+0x14`) & `0x09cc` (`+0..+0x17`) driven by `Mod 7` (`AUP`) and `Mod 11` (Group 6). |

## 4. Coefficient RAM Contents (`R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw`)

1,558 signed 16-bit Q15 words loaded at `D:0x1000..0x1615`:

- **Symmetric Linear-Phase FIR Filters (Q15, `sum ≈ 32768`):**
  - `0x000` (`D:0x1000`, 24 taps, `sum = 32772`): low-pass / channel filter
  - `0x018` (`D:0x1018`, 8 taps, `sum = 32728`): decimation/interpolation LPF
  - `0x020` (`D:0x1020`, 16 taps), `0x030` (`D:0x1030`, 16 taps), `0x050` (`D:0x1050`, 16 taps)
  - `0x471` (`D:0x1471`, 12 taps, `sum = 32766`): half-band / stereo filter (alternating signs)
  - `0x47d` (`D:0x147d`, 30 taps, `sum = 32768`): sharp half-band / IF channel filter
- **64-Point Sine / Cosine LUT (`0x4df..0x55f`):** Q15 `sin(2πk/64) * 32767`
  (`0, 3222, 6412, 9540, 12574, 15487, 18248, 20833, 23215, ...`) for 19 kHz
  pilot / 38 kHz stereo / 57 kHz RDS NCO synthesis and demodulation.

## 5. Host Command Dispatcher (`P:0x0840..0x09ee`, 138 Commands)

The firmware implements **138 commands** across 6 groups (compared to ~55
defined in the stock Linux header `cg2900_fm_driver.h`). Command word encoding
is `(cmd_id << 3) | nparams`, with `cmd_id & 7` selecting the group:

| Group | `cmd_id & 7` | Count | Subsystem | Highlights |
| --- | ---: | ---: | --- | --- |
| `GEN` | `1` | 20 | General / System | `0x00c1` `GET_VERSION` (`0x085b..0x0868`, returns 7 words incl. HW regs `0x08a8`/`0x097f` and constants `0x0104, 0x8002, 0xc206, 0x0008, 0x0012`); **`0x00e1` `GET_REGISTER_VALUE`** (`0x0869..0x086c`, reads any 16-bit `D:` address `[param0]`); **`0x0101` `SET_REGISTER_VALUE`** (`0x086d..0x086f`, writes `[param0] = param1`); plus 9 undocumented `0x0181..0x0341` commands. |
| `AUP` | `2` | 16 | Audio Processing | Volume, balance, mute, BT/Ext audio routing (`0x071b..0x07aa`). |
| `FMR` | `3` | 53 | FM Receiver | Band/grid, tune/search/scan/block-scan (`0x0683`/`0x06a3`), RSSI/state, stereo blending, deemphasis, RDS buffer (`0x0b14..0x0b79`), antenna (`0x0663`), plus ~25 extra commands. |
| `FMT` | `4` | 25 | FM Transmitter | Full FM TX support (band/grid, tune, PA control/mode, pilot & RDS deviation, preemphasis, limiter, TX RDS buffer). |
| *(Group 6)* | `6` | 13 | Audio / SRC / Limiter *(undocumented in driver)* | `0x0046..0x01e6`, handlers at `0x0039..0x0162` touching `0x01e8`/`0x0216` structs, `D:0x0942`, and `D:0x098c`. |
| `TST` | `7` | 11 | Test / Diagnostics | `0x0027`/`0x0047`/`0x0067` test tone (`0x1f04..0x1f19`), plus 8 undocumented `0x0087..0x0167` test commands (`0x1ac0..0x1ad8`, `0x1b87`, `0x1a62`). |

## 6. 14 Main-Loop DSP Modules (`0x0007..0x0014` Init / `0x0018..0x0025` Run)

| Mod | Init PC | Run PC | Identified Role |
| ---: | --- | --- | --- |
| 0 | `0x1b10` | `0x1b0d` | Tuner / Channel & Band (`FMR_TN`/`FMT_TN`/`SP_TUNE`) |
| 1 | `0x022a` | `0x024b` | Analog RF / PLL / Synth Control (`0x0840`, `0x0892..0x089d`, `0x0941..0x0970`) |
| 2 | `0x152b` | `0x152f` | Search / Scan state (`0x06e3`) |
| 3 | `0x15e6` | `0x1604` | Seek / AF / Block Scan engine (`0x06ed..0x0738`) |
| 4 | `0x07ed` | `0x07f1` | Auxiliary control (`0x0068`, `0x006b`) |
| 5 | `0x133e` | `0x1340` | Auxiliary state (`0x007f`) |
| 6 | `0x0d27` | `0x0d2e` | **FM RX Baseband / IF Demod / Stereo / RSSI** (`0x0840` CORDIC, `0x08e2`/`0x08e5` I-Q FIFOs, `0x0ef8` FIR) |
| 7 | `0x070c` | `0x070f` | Audio Processing (`AUP`, `0x098c`/`0x09cc`) |
| 8 | `0x0b02` | `0x0b10` | FM RX RDS Data Processor (`FMR_DP`, `0x0850`/`0x085c`) |
| 9 | `0x147e` | `0x147e` | FM TX Audio/Baseband (`0x0667`, `0x14b9`) |
| 10 | `0x1369` | `0x1371` | FM TX Stereo / Pilot / RDS Modulator (`FMT_RP`, `0x08a6`) |
| 11 | `0x002a` | `0x002d` | Group 6 Audio / SRC / Limiter (`0x01e8`, `0x0942`, `0x098c`) |
| 12 | `0x14c1` | `0x14ca` | FM TX RDS Buffer (`FMT_DP`, `0x085c`) |
| 13 | `0x0aa9` | `0x0aab` | System / Power / Mode helper |

## 7. Live Hardware Verification (`BX9030V0CX`, `CMD_GEN_GET_REGISTER_VALUE`)

Verified live on CG2900 PG2 via `/dev/cg2900_fm` after uploading all 4 PG2
firmware files, running `CMD_GEN_POWERUP`, entering RX mode (`GOTO_MODE(0)` ->
`GOTO_MODE(1)`), and querying `CMD_GEN_GET_REGISTER_VALUE (0x00e1)`:

- **`CMD_GEN_GET_VERSION (0x00c1)`:** `0104 245e 0c01 8002 c206 0008 0012`
  (matches `D:0x08a9 = 0x245e`, `D:0x097f = 0x000c`, `D:0x08a8 = 0x0001`).
- **Coefficient RAM (`D:0x1000..0x1615`) confirmed live:**
  - `D:0x1000..0x1003` = `ffe8 ffa6 ff2f fe91` (first 4 taps of `coef.fw`).
  - `D:0x15c0..0x15c1` = `06d6 (1750), 019a (410)` (EU/US band: `87.500 MHz` +
    `20.5 MHz` in 50 kHz units; `coef.fw` also holds `1520/280` = Japan
    76–90 MHz, `1400/760` = China 70–108 MHz, and hardware MMIO init tables at
    `D:0x1590..0x15ad` and `D:0x15f0..0x1615`).
- **RF Synthesizer / Low-IF PLL register map verified live (`0x1cd1..0x1ec0`):**
  - `D:0x0944`: PLL lock & window comparator (`0x0001` = locked, `0x0005` bit 2 = VCO too low, `0x0009` bit 3 = VCO too high).
  - `D:0x0945`: **10-bit VCO capacitor bank** (`0x0000..0x03ff`; `0` = highest VCO ~822 MHz, `1023` = lowest VCO ~630 MHz; firmware shadow at `D:0x0796`).
  - `D:0x0946`: VCO fine trim (`0x000f`; firmware shadow at `D:0x0797`).
  - `D:0x0947`: VCO bias/amplitude DAC (`0x0e00 | bias7`, normally `0x0e1c..0x0e30`; shadow at `D:0x0798`; dropping below ~`0x0e10` stalls VCO oscillation and triggers `hci0` hardware error `0x20`).
  - `D:0x094b`: PLL reference divider `R` (`0x0082` = 130 -> `26 MHz / (4 × 130) = 50 kHz` channel step).
  - `D:0x094c`: **12-bit LO frequency** in 50 kHz units (`0..4095` = `0..204.75 MHz`); stock firmware sets `f_LO = f_RF ± 200 kHz` (dynamic low/high-side Low-IF injection).
  - `D:0x094e`: **4-bit shared VCO-to-LO quadrature divider `N_div`** (`f_VCO = N_div × f_LO`). Stock `coef.fw` tables (`D:0x15d2..0x15ef`) only select `N_div ∈ {7, 8, 9, 10, 11}`, while silicon supports **`N_div ∈ {4, 5, 6, 7, 8, 9, 10, 11}`**.
  - `D:0x094f`: **4-bit RF LNA/preselector band code** (`7..15`, shadow `D:0x079a`). Stock `coef.fw` (`D:0x15d7..0x15db`) steps it *upwards* (`7` `<74 MHz`, `8` `74–83.2 MHz`, `9` `83.25–92.45 MHz`, `10` `92.5–101.7 MHz`, `11` `≥101.75 MHz`); values `12..15` continue tuning the high-VHF front-end tank above `112 MHz` (verified live: raising `0x094f` from `7` to `11–13` boosted `91.7 MHz` RSSI `104 -> 345` and `107.1 MHz` `94 -> 206`, and dropped the `144–174 MHz` noise floor from `16 -> 11`).
- **Measured VCO & PLL tuning width (`BX9030V0CX`, receive-only):**
  - **Stock firmware (`N_div = 7..11`, China band widened via `D:0x15c4=800, D:0x15c5=3200`):** clean auto-cal lock across **`58.00 .. 116.00 MHz`** (1 full octave).
  - **Direct hardware VCO range (`D:0x0945 = 0..1023`):** **`630.0 .. 822.9 MHz`** (`192.9 MHz` span, `±13.3%` fractional bandwidth).
  - **Verified hardware LO lock spans across `N_div = 4..11` (`57.45 .. 204.75 MHz` continuous, zero gaps, 147.3 MHz / 3.56:1 ratio):**

| `D:0x094e` (`N_div`) | Verified LO Lock Span | Corresponding VCO Span | Notes |
| ---: | --- | --- | --- |
| `11` | `57.45 .. 74.65 MHz` | `631.95 .. 821.15 MHz` | Stock FW (`N = 12..15` do not lock) |
| `10` | `63.00 .. 82.00 MHz` | `630.00 .. 820.00 MHz` | Stock FW (OIRT / Japan FM) |
| `9` | `70.25 .. 91.00 MHz` | `632.25 .. 819.00 MHz` | Stock FW (Japan / EU-US FM) |
| `8` | `79.00 .. 102.85 MHz` | `632.00 .. 822.80 MHz` | Stock FW (FM broadcast) |
| `7` | `90.10 .. 117.25 MHz` | `630.70 .. 820.75 MHz` | Stock FW (FM broadcast / lower Airband) |
| `6` | `105.15 .. 137.15 MHz` | `630.90 .. 822.90 MHz` | **Unexposed in FW** (VHF Airband `108–137 MHz`) |
| `5` | `126.25 .. 164.50 MHz` | `631.25 .. 822.50 MHz` | **Unexposed in FW** (NOAA `137 MHz`, 2m `144–148 MHz`, Marine/AIS `156–162 MHz`) |
| `4` | `157.75 .. 204.75 MHz` | `631.00 .. 819.00 MHz` | **Unexposed in FW** (VHF Band III / DAB; top hits 12-bit `0x094c = 4095` ceiling; `N = 1..3` do not lock) |

  - **Real-RF mixer verification (`N_div = 7` vs `N_div = 6` overlap at `107.10 MHz`, `LO = 107.30 MHz`):**
    - Stock `N = 7` (`VCO = 751.1 MHz`): `RSSI = 488`
    - Custom `N = 6` (`VCO = 643.8 MHz`, `D:0x0945 = 927`): `RSSI = 446` (with adjacent broadcast peaks matching at `106.70 MHz` `RSSI = 246` vs `241` and `107.50 MHz` `RSSI = 125` vs `126`; `7/6·LO = 125.15 MHz` alias flat at `RSSI = 81`), confirming `D:0x094e` physically drives the RF quadrature mixer LO divider.
- **Audio Output Pointer Table (`D:0x02b5..0x02ba`) & I2S Output verified live:**
  - `D:0x02b5..0x02b6` = `0x02aa`, `0x02ab` -> copied by `Mod 7` (`0x077e`) to
    BT-SRC port `D:0x0982..0x0983` (`0x098c - 10 / -9`; `2xxx`/`3xxx` 5-bit offsets are signed `-16..+15`).
  - `D:0x02b7..0x02b8` = `0x02b3`, `0x02b4` -> copied to Ext I2S port
    `D:0x09c2..0x09c3` (`0x09cc - 10 / -9`, write-only FIFO registers; `D:0x02b7` maps to `AB8500 IF1 SLOT25`, `D:0x02b8` maps to `AB8500 IF1 SLOT24`).
  - `D:0x02b9..0x02ba` = `0x02a1`, `0x02a2` -> copied to `D:0x08a6..0x08a7`.

## 8. Raw Complex Baseband `(I, Q)` DDC, Digital ALSA Capture & Custom VLIW Firmware Patching

Verified live on `BX9030V0CX` (receive-only):

### 8.1 Hardware Raw Baseband `(I, Q)` DDC Mode (`D:0x08e0[1:0]`)

`D:0x08e0` is a **write-only** hardware baseband/DDC control register (reads back `0x0000`; firmware maintains a shadow copy at **`D:0x048a`**, normally `0xac63` in FM RX). Always update both `D:0x048a` and `D:0x08e0`:

- **Bit 15 (`0x8000`):** Hardware baseband/DDC enable (clearing it zeroes all three FIFOs `0x08e1`/`0x08e2`/`0x08e5`).
- **Bits `[1:0]` (`0..3`):** Hardware demodulator/DDC output mode feeding the three `384 kS/s` FIFOs (`0x08e1`, `0x08e2`, `0x08e5`):
  - **Mode `0` (`0xac60`):** **Raw Complex Baseband `(I, Q)` + Instantaneous Envelope `|I + jQ|`**
    - `D:0x08e1` (`384 kS/s` ring `0x0000..0x001f`, anti-aliased 22-tap FIR decimated output at **`D:0x0447`**): **Raw Complex `I` (`cos`)**.
    - `D:0x08e2` (`384 kS/s` ring `0x0020..0x003f`, anti-aliased 22-tap FIR decimated output at **`D:0x0449`**): **Raw Complex `Q` (`sin`, verified exact 90° quadrature sample-by-sample)**.
    - `D:0x08e5`: **Instantaneous Envelope `|I + jQ|`** (hardware AM demodulator).
    - Verified live on `104.00 MHz` (`RSSI = 185`): `0x08e1[0..7] = -54,-47,-26,+4,+35,+53,+59,+47`, `0x08e2[0..7] = -9,-38,-53,-56,-41,-14,+17,+43` (constant envelope `hypot ≈ 57`, `+30°/sample` phase progression, `0x08e5 = +47`) vs `104.50 MHz` noise `rms = 1..2` (`+29.5 dB` SNR).
  - **Mode `1` (`0xac61`):** `0x08e1` = wrapping phase `atan2(Q, I)` (`-32768..+32767`), `0x08e5` = `|I + jQ|`.
  - **Mode `2` (`0xac62`):** `0x08e1` = FM discriminator MPX, `0x08e5` = `|I + jQ|`.
  - **Mode `3` (`0xac63`, default):** Stock FM RX (MPX + stereo/RDS demod).

### 8.2 Bit-Exact Zero-Analog Digital Capture Path into Linux ALSA

Rather than routing FM audio through analog DAC/ADC paths, CG2900 Ext I2S (`PORT_0_I2S`) can be captured **100% digitally** into Linux `/dev/snd/pcmC0D1c` (`48 kS/s S16_LE`) via AB8500's internal digital slot-matrix loopback:

```
CG2900 Cobra DSP (Mod 7: D:0x02b8 -> 0x09c3 [SLOT24], D:0x02b7 -> 0x09c2 [SLOT25])
  -> Hardware EXT_SRC (R2c.2_SoC2v06_EXT_src_coeff_1.1.fw)
  -> CG2900 PORT_0_I2S (HCI VS 0xFD64/0xFD66/0xFD68: FM_RX_1 -> PORT_I2S)
  -> AB8500 IF1 (32-BCLK I2S) -> DA7 (SLOT24) & DA8 (SLOT25)
  -> AB8500 DAI7TOADO1 / DAI8TOADO2 ("Digital Interface AD 1/2 Loopback Switch")
  -> AD_OUT1 (IF0 Slot 0) & AD_OUT2 (IF0 Slot 1)
  -> AB8500 IF0 (256-BCLK TDM) -> DB8500 MSP3 -> /dev/snd/pcmC0D1c
```

- **Required CG2900 commands:** `CMD_AUP_EXT_SET_MODE (0x0162) = 2`, `CMD_AUP_EXT_SET_CTRL (0x0182) = 0`, plus HCI Audio Manager VS stream `FM_RX_1 (0x08) -> PORT_I2S (0x01)`.
- **Required AB8500 ALSA controls (`controlC0`):**
  - `"Digital Interface DA 7 From Slot Map" = "SLOT24"`, `"Digital Interface DA 8 From Slot Map" = "SLOT25"`
  - `"Digital Interface AD 1 Loopback Switch" = 1`, `"Digital Interface AD 2 Loopback Switch" = 1`
  - `"Digital Interface AD To Slot 0 Map" = "AD_OUT1"`, `"Digital Interface AD To Slot 1 Map" = "AD_OUT2"`
  - Silent DAPM clock-enablers: `"Headset Source" = "Audio Path"`, `"IF1 Headset Playback Switch" = 1`, `"Headset Left/Right" = 1` with `"Headset Master Volume" = 0` / `"Headset Volume" = 0`, and `"LineIn Left" = 1` / `"AD1 Source Select" = "LineIn Left"`.
- **Stock linearity & `EXT_src_coeff_1.1.fw` response (verified live on `D:0x02b8 -> D:0x07f1`):**
  - `0 -> 0`, `+1000 -> +884`, `+4096 -> +3621`, `+16384 -> +14484`, `-8192 -> -7243` -> exact **`0.88405×`** (`-1.07 dB`), zero DC offset, `< 1 LSB` noise.
  - Matches `R2c.2_SoC2v06_EXT_src_coeff_1.1.fw` (type `7`, CRC-16/CCITT-FALSE `0xb346`): an 84-tap symmetric 2×-oversampled FIR (`vals[0..83]`, DC sum `1.7805`) cascaded with a 64-phase × 8-tap polyphase interpolator (`vals[512..1023]`, phase sum `0.9931`), giving theoretical DC gain `1.7805 / 2 × 0.9931 = 0.88411` (`0.006%` match), a **flat passband across `0..19.2 kHz` (`±19.2 kHz` = `~38 kHz` complex bandwidth)**, and **`-87.3 dB` alias rejection at `24 kHz`**.
- **2-channel simultaneous `(I, Q)` stereo capture (verified live on `BX9030V0CX`):**
  - `device/sony/kumquat/linux/board.dts` configures `codec_capture` and `msp3_endpoint` with `dai-tdm-slot-rx-mask = <1 1>` (Slots 0 & 1 = `AD_OUT1` + `AD_OUT2`), unlocking simultaneous 2-channel `48 kS/s S16_LE` stereo `(I, Q)` capture on `/dev/snd/pcmC0D1c` (`"LineIn Right" = 1`, `"Mic 2 or LINR Select" = "LineIn Right"`, `"AD2 Source Select" = "LineIn Right"`).
  - Because AB8500 drives `IF0` TDM clocks continuously (`continuous-clock`), DB8500 `MSP3` RX can occasionally start on Slot 1 instead of Slot 0 if restarted (`DROP`/`PREPARE`). `soc/stericsson/u8500/linux/fm/cg2900-sdr.c` starts capture once without `DROP`/`PREPARE`, probes `(+500, -500)` via `D:0x07f1`/`D:0x07f2`, and hardware-swaps `D:0x02b8`/`D:0x02b7` if inverted — guaranteeing bit-exact `(I, Q)` channel order (`±1 LSB` across all 5 test vectors on both channels).
  - Live stereo `(I, Q)` capture on `91.70 MHz` (`cg2900-sdr -f 91.7M -m iq -F cs16 -n 1.0`, `48,000` frames): `I_rms = 5436.8`, `Q_rms = 5264.0` (`0.28 dB` balance), `corr(I, Q) = +0.038` (90° quadrature), `+10.8 dB` complex single-sideband asymmetry (`+6..+9 kHz = -26.2 dBFS` vs `-9..-6 kHz = -37.0 dBFS`), `-108 dBFS` stopband at `±21..24 kHz`, and clean software polar FM demodulation (`+298 Hz` carrier offset, `5689 Hz` RMS audio in `0.3..4 kHz`, `1011 Hz` RMS `19 kHz` stereo pilot).
  - `cg2900-sdr` also supports continuous `57.45..204.55 MHz` VCO/PLL tuning (`N_div = 4..11`, `D:0x094f` LNA tracking `7..15`, fast incremental VCO locking on `D:0x0945`), raw `cs16`/`cf32`/`cu8` stdout streaming, ASCII complex spectrum, multi-pass RSSI burst hunting (`-m sweep`), real-time stereo I/Q squelch/burst recording (`-m hunt`), and an `rtl_tcp` server (`-m rtl_tcp -p 1234`). Complex quadrature image rejection verified out-of-band at `120.00 MHz` (`N_div = 6`, `+13.5 dB` SSB peak at `+10 kHz`) and `159.90 MHz` (`N_div = 5`, `+20.7 dB` SSB peak at `-7.5 kHz`, `corr(I, Q) = -0.032`).

### 8.3 Custom 48-bit VLIW Firmware Patching (`prog_iq32_v2.fw`)

Because Mode-0 baseband `I`/`Q` (`D:0x0447`/`D:0x0449`) sits ~30 dB below 16-bit full scale (`rms ≈ 1..60`), we built and ran custom 48-bit VLIW machine code on the CG2900 Cobra DSP to amplify both I2S channels by `32×` (`+30.1 dB`) in hardware before `EXT_SRC`:

- **Firmware container & CRC:** `R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw` has an 8-byte header `<u16 type=4, u16 crc16, u16 len, u16 start_addr=0>` followed by `len - 4` bytes of 6-byte (`3 × u16`) VLIW words (`pc = (offset - 8) / 6`). `crc16` is standard **CRC-16/CCITT-FALSE** (`poly = 0x1021`, `init = 0xffff`, no reflection/xorout) over bytes `[4..end]` (stock `0x6c26`). Stock program ends at `pc = 0x1fd2` (`8147` words), leaving **45 free instructions (`0x1fd3..0x1fff`)** inside the 8K-word PROG SRAM.
- **Verified Cobra VLIW ISA & pipeline rules:**
  - `2xxx` (`ld`) has a **2-cycle latency (1 delay slot)** before the loaded register is visible to `w0` ALU or `w1` store (`3xxx`).
  - `w0` shift encodings: `0xd000..0xd3ff` = **Arithmetic Shift (`ash dst, src, #sh4`)**, `0xd400..0xd7ff` = **Logical Shift (`lsh dst, src, #sh4`)**, with signed 4-bit shift count `-8..+7` in `bits[9:6]`, `dst` in `bits[5:3]`, `src` in `bits[2:0]` (1-cycle ALU latency).
  - `w2 = 0xd280` (`jmp imm16` in `w1`) and `w2 = 0xd008` (`ret`) have **0 delay slots**.
- **Verified `+30.1 dB` (`32×`) Ext-I2S gain trampoline (`0x078e -> 0x1fd3..0x1fd5`, `len = 0xbf08`, CRC `0x5a69`):**
  - Replace `0x078e` (`f000 3b50 f000`) with `f000 1fd3 d280` (`jmp 0x1fd3`).
  - Append 3 instructions at `0x1fd3..0x1fd5`:
    - `0x1fd3`: `d140 7000 f000` (`ash r0, r0, #5`)
    - `0x1fd4`: `d149 3b50 f000` (`ash r1, r1, #5` ; `st [a5 - 10], r0`)
    - `0x1fd5`: `f000 3bd1 d008` (`st [a5 - 9], r1` ; `ret`)
  - **Live verification on `BX9030V0CX`:** `CMD_GEN_POWERUP -> 0`; both `SLOT24` (`D:0x02b8 -> 0x07f1`) and `SLOT25` (`D:0x02b7 -> 0x07f2`) measured `0 -> 0`, `+50 -> +1414`, `+100 -> +2829`, `+500 -> +14145`, `-250 -> -7073` (**exact `28.290×` = `32 × 0.8841`**). Live Mode-0 capture on `104.00 MHz` (`RSSI = 186`): `I = -1556`, `Q = -1481` (`+35.7 dB` SNR above the flat `0..18 kHz` white noise floor `rms = 35.2` at `104.50 MHz`).
