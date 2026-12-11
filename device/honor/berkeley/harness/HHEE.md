# HHEE on the Honor View 10 (BKL)

This note records what is known about Huawei's HHEE hypervisor on the Kirin
970 / Honor View 10, and what it would take to get Linux into EL2.

## Why HHEE is in the way

The stock first stage loads HHEE, BL31 and the secure OS before it jumps to the
kernel.  HHEE runs at EL2 and the kernel/U-Boot run at EL1.  HHEE:

- owns the second translation stage (stage 2).  EL1 physical addresses are IPAs
  and are translated by HHEE's stage-2 tables;
- traps `SCTLR_EL1`, `TTBR0_EL1`, `TTBR1_EL1`, `TCR_EL1`, `MAIR_EL1`,
  `AMAIR_EL1`, `CONTEXTIDR_EL1` and the fault registers.  The early kernel
  breadcrumbs showed that `MRS TCR_EL1`/`TTBR_EL1`/`MAIR_EL1` before the MMU is
  enabled are trapped; that is exactly where the first BKL bring-up stopped;
- locks the first valid `TTBR1_EL1` it sees when EL1 enables the MMU.  This is
  why U-Boot's stock kernel-style `TTBR1` is rejected and why the kernel cannot
  simply install a normal page table later;
- redirects the HHEE image, the secure OS, BL31 and other firmware ranges in
  stage 2.  EL1 accesses to those IPAs are redirected to physical address 0
  instead of faulting, so they silently read/write the wrong memory.

The result is that a normal Linux `TCR_EL1`/`TTBR1_EL1` setup does not work,
and KVM cannot start because EL2 is already occupied.

## Stock HHEE is encrypted at rest

The `hhee_a` partition is on UFS LUN 3.  The kernel partition table places it at
`370 * 1024` KiB (`0x17200000`).  Reading that LBA from U-Boot returns
high-entropy data with no header or ARM64 instructions: the image is encrypted
and/or authenticated.  The stock fastboot and the other early images are in
the same state.

The *decrypted* HHEE is the copy running in DRAM at `0x14000000`, but HHEE
redirects its own IPA range in stage 2, so EL1 cannot read it directly.  That is
why a runtime EL1 -> EL2 primitive is the practical way to analyze it, unless
the bootROM/xloader exploit is used to decrypt the partition offline.

## The HHEE log interface

HHEE exposes the shared log buffers over HVC.  On the BKL they are:

| HVC | Name | Address | Size |
|-----|------|---------|------|
| `0xC9000009` | `HHEE_LOGBUF_INFO` | `0x147e0000` | `0x10000` |
| `0xC900000A` | `HHEE_CRASHLOG_INFO` | `0x147f0000` | `0x1000` |
| `0xC9000011` | `HHEE_PMFBUFLOG_INFO` | `0x147d4000` | `0xc000` |
| `0xC900000B` | `HHEE_MONITORLOG_INFO` | `0x147f1000` | `0xf000` |
| `0xC900000F` | `HHEE_IRQ_INFOBUF` | `0x147d0000` | `0x4000` |

These are identity-mapped in HHEE's stage-2 tables, so EL1 can read and write
them.  The normal log control block at `0x147e0000` is:

```
0x00  u64 data_size
0x08  u64 head_size
0x10  u64 curr_off
0x18  u64 unknown
0x20  u64 data_ptr
0x28  ... data
```

HHEE's logging path trusts those fields.  Writing a character computes
`data_ptr + curr_off - head_size` and stores the character there.  The kernel
can therefore make HHEE write into HHEE's own address space.

## CVE-2021-39979 is present

The vulnerability described by Impalabs for HHEE is reproducible on the BKL.
Using U-Boot's `hvc` command with the normal log control block:

1. set `data_size = 1`, `head_size = 0x28`, `curr_off = 0x28`;
2. set `data_ptr` to a chosen target;
3. execute `HVC 0x8400FF03` (`ARM_STD_HVC_VERSION`), which logs
   `PMF:cpu %lu\tid %u\tts %llu\n`.

HHEE follows the forged `data_ptr` and writes the log string at the target.
This was verified by pointing `data_ptr` at the PMF log buffer and observing
the new line there.  With `data_size = 1` the final `'\n'` (`0x0A`) is left at
the target, giving a single-byte write.  With a normal `data_size` the whole
53-character line is written.

This is the same primitive used by Impalabs: a constrained write from EL1 into
HHEE's EL2 address space, with no stage-2 translation in between.

## Heap layout

The PMF log leaks the allocator offset:

```
heap_offset 0x10.
heap_offset 0x1240.
heap_offset 0x2240.
...
```

The addresses line up with the P40 HHEE layout shifted by `+0x1300000`:

- HHEE heap start: `0x14214c00`
- heap size: `0x5ba400`
- heap end: `0x147cf000`
- first allocation after overflow: `0x147d0000`, i.e. the IRQ info buffer,
  which is mapped into EL1.

This matches the Impalabs exploit: after the allocator is pushed past
`HEAP_SIZE`, the next stage-2 page table is allocated in the shared IRQ/log
window.  The page table can then be edited from EL1, double-mapping HHEE's
physical memory and making it writable.

## Other HHEE interfaces

`HHEE_HVC_TOKEN` (`0xC6001089`) returns a stable token
(`0x4ef411fb724a` in the current boot).  `HHEE_HVC_LIVEPATCH`
(`0xC6001088`) writes one instruction at `place` when the token matches.  It
accepted a U-Boot text address (`0x81000`) but rejected the log buffer
(`0x147e0028`), so the handler validates the target range.  It is not a direct
HHEE write primitive.

`HHEE_LKM_UPDATE`, `HHEE_HVC_VMMU_ENABLE`, `HHEE_HVC_ENABLE_TVM`,
`HHEE_HVC_ROX_TEXT_REGISTER` either return `-1`/`8` with the arguments tried or
are inert in this firmware.  They do not disable stage 2 on demand.

The HKIP PRMEM HVCs (`0xC6001030` etc.) walk the *kernel* page tables via
`TCR_EL1`/`TTBR1_EL1` and then change stage-2 attributes for the resulting IPA.
They can be used to force stage-2 page-table allocations if EL1 has a valid
kernel page table that maps a high, unmapped IPA.  They cannot change a
descriptor's output address, so they are not by themselves a way around the
redirect.

## Proposed exploit: do it in the U-Boot prelude

The best place to run the CVE is before U-Boot turns on its own MMU:

- with the MMU off, EL1 accesses to the HHEE log window are still translated by
  HHEE stage 2, and those pages are identity-mapped.  U-Boot can read/write the
  control block with plain physical stores;
- U-Boot has not yet installed a `TTBR1_EL1`/`TCR_EL1` that HHEE will lock, so
  it is free to install a minimal fake kernel page table that maps a chosen
  high IPA (for example `0x200000000`) purely to drive the PRMEM HVC;
- once the exploit has patched HHEE, U-Boot can install a normal MMU table and
  boot Linux at EL2 without HHEE's traps.

The chain would be:

1. From the prelude, read the normal log control block at `0x147e0000`.
2. Install a minimal `TTBR1_EL1`/`TCR_EL1` mapping a kernel VA to a high IPA
   that HHEE stage 2 does not map.
3. Call the PRMEM HVCs repeatedly, watching the PMF log, until `g_heap_offset`
   is close to `HEAP_SIZE`.
4. Use the log write to bump `g_heap_offset` past `HEAP_SIZE` (the single-byte
   `0x0A` write is enough if applied to the right byte).
5. Trigger one more allocation.  It lands at `0x147d0000`, the IRQ buffer,
   which EL1 can edit.
6. Rewrite the stage-2 descriptor to map HHEE's physical range writable at an
   IPA that EL1 can read.
7. Patch HHEE's exception return / HVC path to enter Linux at EL2, or to
   disable its stage 2 and traps and return to EL1 with EL2 free for KVM.
8. Continue the normal U-Boot/Linux boot with a clean `TCR_EL1`/`TTBR1_EL1`.

## The remaining unknown

The only missing address is the location of HHEE's `g_heap_offset` global (and,
for the final patch, the EL2 entry point/ERET path).  Everything else is
already observable from EL1.

**Resolved 2026-12-11:** `g_heap_offset` is at `0x14010090`; see
"Decrypted HHEE image" below.  The EL2 entry path is also known now: the
engineering fastboot runs at EL3 and can `eret` to non-secure EL2 with
`SCR_EL3.NS=1`, `SCR_EL3.RW=1`, `SPSR_EL3=0x3c9`.

There are three ways to get it:

- **U-Boot scanner.**  With the log write primitive, write `0x0A` to
  candidate+3 in HHEE's BSS, trigger an allocation, and read the PMF log.  If
  the reported offset jumps to `0x0A000000`, the candidate is
  `g_heap_offset`.  The scan can run entirely in a U-Boot C command, at CPU
  speed, so a few tens of KiB of BSS is feasible.  The risk is corrupting
  unrelated BSS globals; scan the end of the image (just below the heap at
  `0x14214c00`) first.
- **BootROM/xloader exploit.**  The Kirin 970 bootROM is vulnerable to the
  TASZK head-resend class of bugs.  That gives EL3 control, the firmware
  decryption key/decryption oracle, and a decrypted HHEE image for static
  analysis.  It also allows patching the stock fastboot to skip HHEE entirely.
- **A leaked/decrypted HHEE image.**  The Impalabs work used P40/Mate 40 images,
  which differ in addresses but share the code structure.  The heap/log layout
  already matches after the `+0x1300000` shift, so a matching Kirin 970 image
  would immediately give the offsets.

## U-Boot scanner

`0103-berkeley-hhee-scan.patch` adds an `hhee` command to the BKL U-Boot:

```
hhee regs                 - dump TTBR0/TTBR1/TCR/MAIR and the fake table
hhee pmf                  - report the last heap_offset in the PMF buffer
hhee poke <addr>          - write 0x0a at <addr> through the log bug
hhee alloc <va> [ipa]     - forge a TTBR1 mapping and call HKIP RO_REGISTER
hhee t48 <va> [ipa]       - same, with a 48-bit TCR/TTBR1 layout
hhee scan <start> <end> [step] - scan HHEE BSS for g_heap_offset
```

The command builds a fake three-level TTBR1 table, installs it, and calls
`0xC6001030`.  HHEE accepts the TTBR1/TCR writes and the table walk works: a
page mapped to U-Boot text (`IPA 0x80000`) returns 0 from the HVC.

The heap-fill step is the problem.  On this HHEE the PRMEM register HVC returns
`9` for block-mapped IPAs and `0` for page-mapped IPAs, but the PMF
`heap_offset` does not move.  IPAs outside the DRAM banks return `-1`.
Fuzzing the whole `0xC60010xx` range shows only these implemented handlers:

| HVC | Result |
|-----|--------|
| `0xC6001030`, `1032`, `1033`, `1040`, `1050` | `9` (PRMEM handlers, but the requested range is rejected) |
| `0xC6001082`, `0xC6001088` | `8` |
| `0xC6001089` | `0` (token) |

So the Impalabs "fill the heap with PRMEM HVCs" step does not work unchanged on
the Kirin 970 HHEE.  The likely replacement is the first-MMU-enable path:

1. In the U-Boot prelude, before `mmu_setup`, build a large fake TTBR1 table
   mapping thousands of 2 MiB blocks of valid RAM with 4 KiB pages (or with
   block descriptors that force HHEE to split them).
2. Install TTBR1/TCR and let `mmu_setup` enable the MMU.  HHEE's
   `check_sctlr_el1` / page-table processing walks the kernel table and
   allocates stage-2 page tables for the new mappings, which fills the heap.
3. Reserve one 2 MiB block in the fake table; after the log-write bump, map it
   and trigger one more processing pass (or use a stage-2 fault) to allocate
   the final table into the shared IRQ buffer at `0x147d0000`.

The `hhee` command is the scanner half of that; it can be run as soon as the
prelude fill exists.

### Prelude fill result

The first prelude attempt did not fill the heap.  `hhee_prelude_fill()` builds
64 (later 1400) 2 MiB blocks with 4 KiB pages, installs TTBR1 and lets
`mmu_setup`/`mmu_enable` run.  The prelude prints the intended TTBR1 value, but
after boot `hhee regs` reads TTBR1 back as `0`: HHEE ignores/clears the TTBR1
write while the MMU is off.  Writing SCTLR_EL1 again from the running command
(`hhee fill`) does not make HHEE process the table either, and the PMF offset
stays at `0x30240`.

The PRMEM HVC was also tested with several sizes against a 2 MiB block mapped
with 4 KiB pages:

| Size | Result | Heap offset |
|---|---|---|
| `0x2000` | `0` | unchanged |
| `0x200000` | `0` | unchanged |
| `0x40000000` | `9` | unchanged |

So the handler accepts the request but does not allocate/split in this HHEE.
The Impalabs heap-overflow route (PRMEM fill, then a single overflow
allocation) appears closed on this firmware.  The remaining options are the
bootROM/xloader exploit for EL3 (decrypt HHEE, patch fastboot, skip HHEE) or a
different HHEE bug that gives a stage-2 PTE write.

## Current local state

The harness config enables `CONFIG_CMD_HVC` so HHEE can be queried from U-Boot.
`0102-berkeley-hhee-log-map.patch` maps the log window in U-Boot's stage-1
tables so `md`/`mw` work on it.  `0103-berkeley-hhee-scan.patch` adds the
`hhee` command.  The raw HHEE partition dump is high-entropy; the image has
now been decrypted at runtime through the engineering fastboot (see below).

## Decrypted HHEE image (2026-12-11)

The image was decrypted without disassembly or testpoint, through the
engineering fastboot loaded over VCOM.  That fastboot runs at EL3
(`CurrentEL = 3`).

The stock `load_hhee` fails in fastboot mode because `dts_a`/`dto_a` are
encrypted at rest (first bytes `ed 43 52 3c`, the same `0x3c5243ed` magic the
`dtimage` code complains about), so `get_operators("dts")` returns NULL.
Instead, an `oem get_socid` hook called the two primitives that `load_hhee`
uses after resolving `/reserved-memory/hhee`:

```c
storage_read("hhee", 0, 0x14000000, 0x400000);
secboot_preload_verification(0x14000000, "hhee");
```

Both returned 0.  The plaintext image is `0x10700` bytes at `0x14000000`;
the remaining 4 MiB of the partition is zero.  A copy is kept as
`/tmp/bklswtp/hhee_plain_exact.bin`.

Addresses:

| Item | Address |
|---|---|
| entry | `0x14000000` |
| `VBAR_EL2` | `0x14006800` |
| common exception entry | `0x14007800` |
| HVC/SMC dispatch | `0x1400236c`, `0x14002464` |
| OEM HVC handler | `0x14002588` |
| HVC ID jump table | `0x14007ab0` |
| `0x8400ff03` PMF log handler | `0x140024d8` |
| log path | `0x14002d04` |
| heap allocator | `0x140008e8` |
| **`g_heap_offset`** | **`0x14010090`** |
| heap base/end variables | `0x14207db8`, `0x14207dc0` |

The HVC log window mapping matches the earlier dynamic table:

| HVC | buffer | size |
|---|---|---|
| `0xC9000009` | `0x147e0000` | `0x10000` |
| `0xC900000A` | `0x147f0000` | `0x1000` |
| `0xC900000B` | `0x147f1000` | `0xf000` |
| `0xC900000F` | `0x147d0000` | `0x4000` |
| `0xC9000011` | `0x147d4000` | `0xc000` |

The allocator reads `[0x14010090]`, aligns it, compares against the end at
`0x14207dc0`, and updates it with `ldxr`/`stxr`.  The `heap_offset 0x%lx.`
string at `0x14007970` is printed from `0x14000990`.

### EL2 entry primitive

The engineering fastboot at EL3 enables a direct `eret` to non-secure EL2:

```asm
mrs  x0, scr_el3
orr  x0, x0, #0x400      /* RW=1 */
orr  x0, x0, #0x1        /* NS=1 */
msr  scr_el3, x0
msr  hcr_el2, xzr
msr  sctlr_el2, xzr
msr  vbar_el2, xzr
msr  cptr_el2, xzr
msr  mdcr_el2, xzr
msr  cnthctl_el2, xzr
msr  sp_el2, <stack>
msr  elr_el3, <payload>
mov  x0, #0x3c9          /* EL2h, DAIF masked */
msr  spsr_el3, x0
eret
```

Secure EL2 is not usable on this SoC; `NS=0` does not enter EL2.  With
`NS=1` a payload at non-secure EL2 ran and wrote a persistent marker.  This
bypasses HHEE entirely and is the path to replacing it with a custom EL2
shim.
