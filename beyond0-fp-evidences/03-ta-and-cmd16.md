# FINGER trustlet: command surface, cmd16 dispatch, sensor selection

Binary: `/vendor/tee/00000000-0000-0000-0000-46494e474552` (1.1 MB,
SEC2 container, ELF at +8). Disassembly: host `fp-ta.elf` / `ta.dis`.
DT_NEEDED: libmath.so, libteesl.so, libtzsl.so.

## Invoke protocol (all commands)

IW param0 must be MEMREF_TEMP_INOUT (tee_param_types=7), size
exactly `0x20000c`; payload args at buf+4 (word0 @+4, word1 @+8,
word2 @+12…), output at buf+0x100008. (esecom/Samsung Pay TAs
differ — see 07.)

## Command IDs (TA dispatch, decimal)

| Cmd | Function | Notes |
|---|---|---|
| 1 | Prepare | 40 KB template/calibration download; zero payload → error 62 in-band |
| 2–4 | Enroll_Init/Do/Final | |
| 5–7 | Identify_Init/Do/Final | |
| 8 | Set_Password | |
| 9 | Verify_Password | |
| 10 | **Cancel** | arg = operation id to abort (BAuth_Cancel). IDs in TA switch: 0x0f,0x10,0x12,0x13,0x15,0x18,0x1a,0x40. (Earlier "property get/set" label was wrong.) |
| 11 | invalid | returns error 43 |
| 12 | Control_OP | sub-ops in header: 0x43,0x51,0x52,0x25,0x0c (dispatch at 0xd0d8). No 0x41 sub-op exists. |
| 13 | Hat_OP | hardware auth token |
| 14 | Template_Migration | |
| 15 | invalid | |
| 16 | Type_Check | arg = sensor query subcase (below) |
| 17 | status byte | returns initialized flag (global byte at 0x1152a8+687 reader at 0x9828) |
| 18 | no-op | returns 0 |

Session lifecycle: Create/Destroy call `fp_set_poweroff` (eb80)
and log `EXYNOS_GPIO_CONTROL(POWEROFF)`. Open logs
`version://SEC_TA_VERSION:5.1.0.0//`.

## cmd16 (Type_Check) parameters — stock vs ours

Stock (`BAuth_Type_Check`, libbauthtzcommon 0x6630): payload
words [+0]=16, [+4]=16, [+8]=caller struct word0 (sensor-type
enum from bauthserver), output zeroed before invoke. The
opened-flag global byte (+1092) only gates the path.

TA dispatch (`0x8e48`): `arg-2` switch, valid 2..19 via jump
table at `0xa64ac` (u16 offsets ×4 from 0x8f00); out-of-range →
default path (log + 40×1 ms sleep loop). Before the switch,
dispatch at `0xcf3c` unconditionally calls the SPIInit wrapper
`0x89e0` (= `fp_set_poweron_active` pinmux + `TEES_SPIInit(cfg,
port 0)`), then the sub-handler, then SPIExit wrapper `0x8aa0`
(= `fp_set_poweron_inactive` + `TEES_SPIExit`). This runs for
every cmd16 arg including 12 — pinmux setup is arg-independent.

Jump-table map (decoded 2026-12-13):

| Arg | Handler | Behaviour |
|---|---|---|
| 2 | 0x9590 | cmd-0x01-framing read, TX=[01 00..] len 6+6 single WriteRead; checks resp[2]==1, resp[5]==0x28, then FE pattern (shares tail at 0x9624) |
| 3 | 0x9370 | register-write sequence: TX 16B `(ac,reg,af,00)×4` regs 0x10–0x13, SPIWrite+WriteRead loop (1 ms sleep, no re-init), 40 retries waiting resp[3]==0x38 |
| 4,5,8,9,13 | 0x9198 | full ET5xx type-check (arg discarded after dispatch): sleep 20 ms → read reg 0x00 expect 0xAA → read FD/FE/FF + 0x20/0x21/0x23/0x24 → per-chip branches: ET516B FE=0x10 (→0x9698), ET510C reg21=0x66 (→0x9680), ET510D/ET520 FD=3 (→0x96c8), ET520 FE=0x14 (→0x96e0), **ET523 FD=0x00 && FE=0x17 → success 0x97a4** (0x961c–0x962c), other (FE=3 && resp[8]=6 → 0x96a8) |
| 6 | 0x9070 | builds 6-byte TX seq at cfg+16 (`a2 01 b5 36 5d fc`) |
| 7,11,12,17,18 | 0x8f70 | other-family ID check (16-bit pattern compares 0x2507/0x220e/0x4a0f/0x2510) |
| 10 | 0x8f00 | sleep-loop/default-ish |
| 14,15,16 | 0x94a8 | multi-read loop, 0x20-framing (regs 0,1,2…), 9 iterations |
| 19 | 0x9490 | variant of above |

Our tests: arg2 (fast −1), arg3 (retry loop), arg4 (full
type-check → "Sensor is not ready!!"). Stock arg is the
bauthserver enum (service field set at init from sensor config;
exact ET523 integer not pinned statically — candidates
{4,5,8,9,13} are functionally identical, and arg2's handler
shares the ET523 FE=0x17 tail).

## Sensor selection

TA is Egis-only (ET310…ET727 strings; no Goodix/FPC/Synaptics/
ultrasonic code). Chip table at VA 0x2700, stride 24:
`{char *name; params *; 0}` — ET523 entry at 0x28e0.
Selection is runtime: TA reads chip ID over SPI at first use,
matches table, loads per-chip params. Since SK transfers fail
before any response byte, selection never engages in our flow;
the SPI framing (reg read `[0x20,addr,0x00]→rx[2]`, write with
ACK check) is generic ET5xx regardless.

## SPI cfg struct (TA global 0x1152a8, "DAT_002152a8" at +0x100000 base)

`{u32 speed=12500000; u8 [4..8] = 00 00 00 01 01; ... u8 tx[16..]}`.
Head fields (speed/mode/DMA byte7=1) are static .data, never
written by any traced path. Bytes +16.. are TX scratch: cmd16
handlers build command bytes there (e.g. 0x9078 stores
a2 01 b5 36 5d fc), helper 0x98b8 zeroes +16..24 and issues a
9-byte WriteRead (called once from 0x6300 in a sensor-init
function). `TEES_SPISetConfig` copies only head fields
([0],[4],[5],[6],[7],[8]) to SK via ioctl 0; transfers use
ioctl 3 (WriteRead) / 2 (Write). libteesl `TEES_SPIDMAInit`
and `TEES_SPIClockEnable` are stubs (return 0 / −65527).

## extra_control(0x41)

No such TA op exists in dispatch (cmd12 sub-ops are
43/51/52/25/0c; cmd10 IDs listed above; `cmp #0x41` sites in
algo code only). The nearest: cmd10 property-id-style switch
value 0x40 (checks sensor ctx+264==2). Nothing writes the SPI
cfg head fields.
