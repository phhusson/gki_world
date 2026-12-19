# Samsung Exynos9820 (Makalu) NPU Compute Graph & Hardware ISA Reference

Reverse-engineered from `NPU.bin` (v009.094), `libnpuc_backend.so`, `libnpuc_template.so`, and `libnpuc_cmdq.so` on Samsung Galaxy S10e (`SM-G970F`, `beyond0lte`), and verified live on hardware via `drivers/accel/exynos_npu` + `npu-bench`.

---

## 1. Hardware Execution Model

The Exynos9820 Makalu NPU contains:
- **TCU (Task Control Unit)**: ARM Cortex-M7 running `NPU.bin` from 512 KiB `TCUSRAM` (`0x19200000`). Parses NCP compute graphs, executes Thumb-2 **intrinsic** stubs, drives **DMA/CFU** transfers between DRAM and IDP SRAM, and synchronizes with the CMDQ via `R15` / `SWI`.
- **IDP SRAM**: 1 MiB (`0x19300000`), organized as **4 banks × 256 KiB** (`Bank 0..3`), using 16-byte cell addressing (`addr >> 4`) and native `NHWC16` (16-channel-packed) layout.
- **CMDQ (`0x400000`)**: Hardware command-queue processor executing **48-bit instructions** (6 bytes each, padded to 48-byte boundaries) that program and trigger the compute engines without Cortex-M7 involvement.
- **Compute Engines** (driven directly by CMDQ):
  1. **MTC (`0x420000`)** — 4 × 16×16 MAC Arrays (MAAs) = **1024 int8 MACs/cycle** (2048 ops/cycle). Supports **2D Convolution**, **Fully Connected (GEMM)**, and **Channelwise Max**.
  2. **NFU (`0x460000` broadcast / `0x450000` per-IDP)** — Replicated across the 4 IDP banks (selected by `0x460800` 4-bit mask), containing three hardware sub-units:
     - **CU (`0x460100`)**: Programmable **16-lane SIMD vector ALU** executing a 32-bit ISA from IDP SRAM (`ADD`, `SUB`, `MUL`, `SHIFT`, `CMP`, `MASK/SELECT`, `ABS`, `SIGN_RESTORE`, hardware piecewise-polynomial `LUT`, `LOAD_VEC`, `STORE_VEC`). Implements ReLU, ReLU6, LeakyReLU, Sigmoid, Tanh, Power, Scale, Elementwise Add/Sub/Mul/Max/Min, etc.
     - **PU (`0x460200`)**: Dedicated **2D Pooling Unit** (MaxPool & AvgPool, arbitrary kernel/stride/padding, int8/int16).
     - **RU (`0x460300`)**: Dedicated **Reformat Unit** (in-SRAM layout reformatting, padding, cropping).
  3. **DMA + CFU (Cell Formatting Unit)** — Driven by TCU firmware intrinsics (`blob_vector` / `formatter_option`) for DRAM ↔ IDP SRAM transfers with optional on-the-fly `ARGB`/`RGB`/`GRAY8`/`GRAY16` → `NHWC16` cell formatting and tensor shape ops (`crop`, `reshape`, `flatten`, `unflatten`, `permute`).

---

## 2. NCP v9 Compute Graph Container

An NCP binary submitted to `NPU.bin` consists of a 64-byte-aligned header section followed by a body section containing Thumb-2 intrinsic code, 48-bit CMDQ ISA streams, and optional constant/weight blobs.

| Structure | Key Fields | Purpose |
|---|---|---|
| `ncp_header` | `magic1=0x0C0FFEE0`, `hdr_version=9`, `intrinsic_version=8`, `magic2=0xC0DEC0DE`, offsets/counts for all 5 vector tables + `body_offset`/`body_size` | Top-level graph descriptor |
| `address_vector` | `index, m_addr (IOVA), s_addr, size` | Physical/IOVA DRAM buffers (input, output, NCP body, weights) |
| `memory_vector` | `type (0=IFM, 1=OFM, 2=IDP SRAM bank 0..3, 10=NCP body), width, height, stride, channels, cstride, address_vector_index` | Logical tensor/memory bindings |
| `chunk_vector` | `index, offset, size, group_cnt` | Contiguous code/data chunk inside body |
| `group_vector` | `index, type (0=CMDQ+Intrinsic), offset, size, flags (bit 3 = valid), batch, chunk_index, intrinsic_offset/size, isa_offset/size` | Executable compute group: pairs a Thumb-2 intrinsic stub with a CMDQ ISA stream |
| `blob_vector` | `direction (0=DRAM→SRAM, 1=SRAM→DRAM), batch_id, sgid, mark, src_{offset,vector,w/c/n_stride}, dst_{offset,vector,w/c/n_stride}, n, c, h, w` | 4D strided DMA descriptors triggered by `ncp_batch_transfer(batch_id, mark)` |

---

## 3. CMDQ 48-Bit Instruction Set

Each instruction is 48 bits (`uint64_t` little-endian, lower 6 bytes stored). Streams are padded with `NOP` (`0`) to a multiple of 48 bytes (8 instructions).

| Opcode `[47:44]` | Mnemonic | Bit Layout | Semantics |
|---|---|---|---|
| `0x0` | `NOP` | `0x0000_0000_0000` | No-op / alignment padding |
| `0x1` | `BAR` | `0x1000_0000_0000` | Memory/command barrier |
| `0x2` | `WAIT2` / `WAIT3` | `[47:44]=0x2`, `[43:40]=mode` (`0x5/0x9` wait2, `0x7/0xb` wait3), `[39:36]=regA`, `[35:32]=regB`, `[31:0]=mask/imm` | Stall CMDQ until `(R[regA] & mask) == R[regB]` (e.g. `wait3(r15, r1, mask)` waits on TCU `ncp_trigger`) |
| `0x3` | `WAITI2` / `WAITI3` | `[47:44]=0x3`, `[43:40]=0xa`, `[39:36]=irN (0..7)`, `[35:32]=regB`, `[31:0]=mask` | Wait on hardware engine completion interrupt line `irN` (`ir0`=MTC, `ir3`=NFU-CU/PU/RU, `ir6`=DMA) |
| `0x6` | `ADD` | `[47:44]=0x6`, `[43:40]=0x6/0xa`, `[39:36]=dst`, `[35:32]=src`, `[31:0]=imm/reg` | `R[dst] = R[src] + imm` (used for loop/address updates, e.g. `r13`) |
| `0x8` | `SET_CMDQ_IMM` | `[47:44]=0x8`, `[43:32]=(byte_off >> 2)`, `[31:0]=imm32` | Write 32-bit immediate to CMDQ block (`0x400000 + byte_off`) |
| `0x9` | `SET_MTC_IMM` | `[47:44]=0x9`, `[43:32]=(byte_off >> 2)`, `[31:0]=imm32` | Write 32-bit immediate to MTC block (`0x420000 + byte_off`) |
| `0xA` | `SET_NFUBR_IMM` | `[47:44]=0xA`, `[43:32]=(byte_off >> 2)`, `[31:0]=imm32` | Write 32-bit immediate to NFUBR broadcast block (`0x460000 + byte_off`) |
| `0xB` | `SET_INTCOM_IMM` | `[47:44]=0xB`, `[43:32]=(byte_off >> 2)`, `[31:0]=imm32` | Write 32-bit immediate to INTCOM / per-IDP NFU (`0x450000 + byte_off`) |

### CMDQ Block Registers (`0x400000`, opcode `0x8`)
| Offset | Register | Description |
|---|---|---|
| `0x004` | `MTC_TRIG` | MTC engine trigger / done interrupt routing to `ir0` |
| `0x014` / `0x018` | `NFU_RU_TRIG` | NFU Reformat Unit bank mask & trigger/done routing |
| `0x024` / `0x028` | `NFU_PU_TRIG` | NFU Pooling Unit bank mask & trigger/done routing |
| `0x034` | `NFU_CU_TRIG` | NFU Compute Unit bank mask & trigger/done routing (`ir3`) |
| `0x100..0x13C` | `R0..R15` | 16 general-purpose 32-bit sync/counter registers (`R15` = TCU→CMDQ mailbox) |
| `0x180` | `SWI` | Software interrupt register (write bitmask to wake TCU `ncp_wait(bits)`; `0x8000` = end of group) |

---

## 4. MTC — Matrix/Tensor Compute (`0x420000`, opcode `0x9`)

4 MAAs (16×16 MACs each = 1024 MACs/cycle). Supports **int8×int8**, **int16×int8**, **int16×int16** across three modes:

| Offset | Name | Encoding / Role |
|---|---|---|
| `0x004` | `MTC_MODE` | `0x81` = Conv2D, `0x01` = FC (GEMM) or Channelwise Max |
| `0x040` | `MTC_DTYPE` | `[9:8]=0x3` (int8 IFM + int8 W), `bit 0`: `0`=Conv, `1`=FC; `bit 1`: `1`=Channelwise Max (`0x302`); `[13:12]` signedness/precision flags |
| `0x044` | `IDP_ENABLE` | 4-bit mask (`0x1..0xf`) of active IDP SRAM banks |
| `0x048` | `MAA_ENABLE` | 4-bit mask (`0x1..0xf`) of active MAAs (also written per-file) |
| `0x080` | `FC_FILE_SIZE` | FC mode: input elements per file (e.g. `16`); `0` for Conv2D |
| `0x084` | `FC_INPUT_PIXELS` | FC mode: input pixels per bank (e.g. `16`); `0` for Conv2D |
| `0x0A0` | `IFM_ADDR_STRIDE` | `[31:16]` = IFM row stride in 16B units (`W_in`), `[15:0]` = IFM SRAM addr `>> 4` |
| `0x0B0..0x0BC` | `OFM_ADDR[0..3]` | Per-bank OFM: `[31:16]` = OFM row stride in 16B units (Bank 0), `[15:0]` = OFM SRAM addr `>> 4` |
| `0x180` | `IFM_CSTRIDE` | IFM channel-group stride in 16B units (`H * W_in`) |
| `0x190` / `0x194` | `CHMAX_CFG` | Channelwise Max depth/channel configuration |
| `0x19C` | `IFM_MACRO_LOC` | IFM macro-tile spatial offset (`0` for single tile) |
| `0x1A0` | `IFM_SIZE` | `[31:16]` = `IFM_H`, `[15:0]` = `IFM_W` (`(4<<16)\|4` in FC mode) |
| `0x200` | `BATCH_CFG` | `[31:16]` = output channel batches (`C_out_per_maa / 16`), `[15:0]` = channels per batch (`16`) |
| `0x240` | `IFM_MACRO_DEPTH` | Input channels per bank (`16`) |
| `0x300..0x30C` | `WEIGHT_ADDR[0..3]` | Per-MAA weight: `[31:16]` = kernel stride in 16B units, `[15:0]` = weight SRAM addr `>> 4` |
| `0x380..0x38C` | `SHIFT_EXP[0..3]` | Per-MAA right-shift requantization exponent (`[4:0]` = `0..31`) |
| `0x480` | `KERNEL_SIZE` | `[31:16]` = `kH`, `[15:0]` = `kW` (`0x00010001` for 1×1 / Chmax) |
| `0x488` | `KERNEL_WIN_CFG` | `[15:8]` = `(kH + 6) >> 2`, `[7:0]` = `(kW + 6) >> 2` |
| `0x500..0x50C` | `BIAS_ADDR[0..3]` | Per-MAA bias SRAM addr `>> 4` (`0` if no bias) |
| `0x580` / `0x5C0` | `BIAS_PAD_CFG` | Bias enable / zero-point / padding configuration |
| `0x784` | `NUM_FILES` | Number of input channel-group files per folder |
| `0x788` | `OFM_SIZE` | `[31:16]` = `OFM_H`, `[15:0]` = `OFM_W` |
| `0x800..0x80C` | `ACC_PARTIAL_CFG` | Partial-sum accumulation / multi-pass control |
| `0x900..0x90C` | `PAD_STRIDE_CFG` | Padding / stride / dilation parameters |
| `0x980..0x9BC` | `PER_CH_PARAMS` | Per-channel quantization / folder-specific parameters (16 regs) |

---

## 5. NFU — Non-Linear & Feature Units (`0x460000` Broadcast / `0x450000` Per-IDP)

Write the 4-bit IDP bank mask (`0x1..0xf`) to **`0x460800`** before programming `CU`, `PU`, or `RU` registers via `NFUBR` (`0xA`).

### 5.1 NFU-CU: Programmable 16-Lane SIMD Vector ALU (`0x460100..0x4601FC`)

#### Control Registers
| Offset | Name | Encoding / Role |
|---|---|---|
| `0x100` | `CU_CFG` | `[31:24]` / `[23]` precision & broadcast flags, `[15:8]` = instruction count - 1 (`N-1`), `[7:0]` = instruction count (`N`) |
| `0x104..0x110` | `CU_CONST[0..3]` | 8 broadcast 16-bit constants `C0..C7` (2 packed per 32-bit reg: `[15:0]` even, `[31:16]` odd) |
| `0x114` | `CU_STREAM_CFG` | `[31:16]` = total bytes to process, `[15:8]`/`[7:4]`/`[3:0]` = stream & broadcasting modes |
| `0x118` | `CU_ITER_CNT` | `[31:16]` = outer iterations (`1`), `[15:0]` = number of 16-byte vectors (`bytes / 16`) |
| `0x11C` / `0x120` | `CU_SRC0/1_ADDR` | Input stream 0 / stream 1 IDP SRAM address `>> 4` (broadcast mode uses `<< 12` stride) |
| `0x124` / `0x128` | `CU_DST0/1_ADDR` | Output stream 0 / stream 1 IDP SRAM address `>> 4` |
| `0x12C` | `CU_IMEM_LUT` | `[31:16]` = CU IMEM program SRAM addr `>> 4`, `[15:0]` = LUT table SRAM addr `>> 4` |
| `0x130` / `0x134` | `CU_QUANT_SHIFT` | Fixed-point fractional bit / shift nibbles (`8 × 4-bit` fields in `0x134`) and output scaling |
| `0x1FC` | `CU_START` | Write bank mask (`0x1..0xf`) to launch CU execution; wait with `waiti3(ir3, r1, mask)` |

#### 32-Bit CU SIMD Instruction Encoding (stored in IDP SRAM IMEM)
```
 31   28 27    23 22    18 17    13 12     8 7      0
+-------+--------+--------+--------+--------+--------+
|  op   |  mode  |  src0  |  src1  |  dst   |  imm8  |
| 4 bit | 5 bit  | 5 bit  | 5 bit  | 5 bit  | 8 bit  |
+-------+--------+--------+--------+--------+--------+
```
(`imm8` is `0xFF` for all normal instructions.)

**5-Bit Operand / Memory Indexer (`src0`, `src1`, `dst`):**
- `0x00..0x0F`: Vector registers `V0..V15` (16 lanes × int8/int16)
- `0x10..0x17`: Constant registers `C0..C7` (broadcast across all 16 lanes)
- `0x18..0x1B`: Input SRAM streams `IN0..IN3`
- `0x1C..0x1F`: Output SRAM streams `OUT0..OUT3`

**CU Opcodes (`op = [31:28]`):**
| `op` | Mnemonic | `mode` | Operation (per lane) | Example Usage |
|---|---|---|---|---|
| `0x0` | `NOP` | `0` | Dummy / alignment pad | Stream padding |
| `0x1` | `ADD` | `0` | `dst = sat(src0 + src1)` | Eltwise Add, polynomial accumulate |
| `0x2` | `SUB` | `0` | `dst = sat(src0 - src1)` | Eltwise Sub |
| `0x3` | `MUL` | `0` | `dst = fixmul(src0, src1)` | Eltwise Mul, Scale, `x^2`, `c2*x^2`, `c1*x` |
| `0x5` | `SHIFT` | `1` | `dst = src0 >> src1` (arith shift) | Fixed-point alignment in Eltwise |
| `0x6` | `CMP` | `0` | `pred = (src0 > src1)` | ReLU (`V0 > C0=0`), ReLU6 (`V0 > C1=6`), Max/Min |
| `0x7` | `MASK` | `1` | `dst = pred ? src0 : src1` | ReLU (`select(V0, 0)`), ReLU6 clamp, Eltwise Max |
| `0xA` | `ABS` | `1` | `dst = |src0|`, saves `sign(src0)` | Tanh / Sigmoid symmetry folding |
| `0xB` | `SIGN_RESTORE` | `1` | `dst = apply_sign(src0, src1)` | Tanh odd-function sign restoration |
| `0xD` | `LUT` | `tbl` (`3..5`) | `dst = LUT[tbl](src0)` | Piecewise quadratic coeffs `c2(tbl=5), c1(tbl=4), c0(tbl=3)` |
| `0xE` | `LOAD_VEC` | `0` | `dst = *src0++` (`src0` in `0x18..0x1B`) | Stream vector from IDP SRAM |
| `0xF` | `STORE_VEC` | `0` | `*dst++ = src0` (`dst` in `0x1C..0x1F`) | Store vector to IDP SRAM |

### 5.2 NFU-PU: 2D Pooling Unit (`0x460200..0x4602FC`, `0x45021C..0x450220`)
- `0x460200`: Pool mode (MaxPool vs AvgPool, int8/int16, pad mode)
- `0x460204`: Kernel H/W & Stride H/W packed nibbles/bytes
- `0x460208`: Padding (top/bottom/left/right)
- `0x46020C` / `0x460210`: IFM / OFM SRAM base addresses (`>> 4`) and strides
- `0x460214` / `0x460218`: IFM & OFM spatial dimensions (`H`, `W`, channels)
- `0x45021C` / `0x450220`: AvgPool reciprocal scale & shift (per-IDP `INTCOM`)
- `0x4602FC`: Start trigger (bank mask)

### 5.3 NFU-RU: Reformat Unit (`0x460300..0x4603FC`)
- `0x460300`: Reformat mode, data type, direction, padding flags
- `0x460304` / `0x460308`: Source & destination SRAM base addresses (`>> 4`) and strides
- `0x46030C`: Source/destination `H`/`W` dimensions
- `0x4603FC`: Start trigger (bank mask)

---

## 6. Cortex-M7 TCU Firmware Intrinsics (`INTRINSIC_VERSION 8`, `0x1D000 + idx*4`)

Each NCP group's `intrinsic` buffer is raw ARM Thumb-2 code executed on the Cortex-M7 TCU. It calls firmware services via the function pointer table at `0x1D000`:

| Index | Address | Signature | Purpose |
|---|---|---|---|
| `0` | `0x1D000` | `void *ncp_malloc(u32 size)` | Allocate TCU scratch memory |
| `1` | `0x1D004` | `void ncp_free(void *ptr)` | Free TCU scratch memory |
| `2` | `0x1D008` | `void ncp_printf(const char *fmt, ...)` | Log to firmware ring buffer |
| `3` | `0x1D00C` | `int ncp_load(u8 preproc, struct fm_info *info, u8 trig)` | Start DRAM→SRAM DMA (`preproc`: `1`=bypass, `2`=blobs, `3`=CFU formatter) |
| `4` | `0x1D010` | `int ncp_load_done(struct fm_info *info)` | Wait for `ncp_load` completion |
| `5` | `0x1D014` | `int ncp_store(u8 preproc, struct fm_info *info, u8 trig)` | Start SRAM→DRAM DMA |
| `6` | `0x1D018` | `int ncp_store_done(struct fm_info *info)` | Wait for `ncp_store` completion |
| `7` | `0x1D01C` | `void ncp_trigger(u32 bits)` | OR `bits` into CMDQ `R15` (wakes CMDQ `wait3(r15, ...)`) |
| `8` | `0x1D020` | `void ncp_wait(u32 bits)` | Block TCU until CMDQ writes `bits` to `SWI` (`0x400180`) |
| `9` | `0x1D024` | `void ncp_get_cmdq_status(void)` | Read/dump CMDQ status |
| `10` | `0x1D028` | `void ncp_crop(struct crop_params *p)` | 3D tensor crop inside IDP SRAM |
| `11` | `0x1D02C` | `int ncp_reshape(struct ncp_blobs *src, *dst)` | DRAM→SRAM reshape |
| `12` | `0x1D030` | `int ncp_flatten(struct ncp_blobs *src, *dst)` | DRAM→SRAM flatten |
| `13` | `0x1D034` | `int ncp_unflatten(struct ncp_blobs *src, *dst)` | SRAM→DRAM unflatten |
| `14` | `0x1D038` | `int ncp_permute(struct ncp_blobs *src, *dst)` | Tensor axis permutation |
| `15` | `0x1D03C` | `int ncp_batch_transfer(u16 batch_id, u16 wait_mark)` | Execute `blob_vector` entries matching `batch_id` (sync if `wait_mark=1`) |
| `17` | `0x1D044` | `int ncp_trigger_and(u32 bits)` | AND `bits` with CMDQ `R15` |

### Hardware CFU Formatter Modes (`XFER_PP_FORMATTING = 3`, `formatter_option.func`)
| Macro | Value | Function |
|---|---|---|
| `FMT_ARGB_NORMAL` / `STRIDE2` | `0x00034201` / `0x00234103` | ARGB DRAM → 3-plane NHWC16 SRAM (stride 1 / 2) |
| `FMT_RGB_NORMAL` / `STRIDE2` | `0x00033205` / `0x00233107` | RGB DRAM → 3-plane NHWC16 SRAM (stride 1 / 2) |
| `FMT_GRAY16_NORMAL` / `STRIDE2` / `EXPAND` | `0x00012309` / `0x0011220b` / `0x0001240d` | 16-bit grayscale → NHWC16 SRAM |
| `FMT_GRAY08_NORMAL` | `0x0001120f` | 8-bit grayscale → NHWC16 SRAM |
| `DFM_GRAY08_NORMAL` / `GRAY16_NORMAL` | `0x00014001` / `0x00018103` | NHWC16 SRAM → linear DRAM (deformat) |
| `COPY_D2S` / `COPY_S2D` | `0x00011011` / `0x00011005` | Raw DRAM ↔ SRAM copy |
