# SK memory allocator, bounce buffers, and the "tell SK about the
# memory via SMC" hypothesis

Analysis date: 2026-12-15. Question addressed: where does SK
allocate the SPI DMA bounce buffers, can NWd impact that area,
and is a normal-world SMC call supposed to register those areas
with SK?

## SK allocator (from Ghidra, corrected image sk-full2.bin)

Region table (protected by a mutex at VA 0x52760):

- `VA 0x52770`: region count (max 8).
- Entries are 64 bytes each, starting at `0x52788`, fields:
  - `+0x00` physical base (page-aligned),
  - `+0x08` SK virtual base (bump-allocated),
  - `+0x10` aligned size,
  - `+0x18` usable size (clamped),
  - `+0x20/+0x28...` bitmap pointer / allocator state.
- The table itself is `.bss`: all zeros in the BL dump, so the
  ranges are supplied at SK boot time (see below).

Functions:

- `0x131ec(phys)` — find region containing a physical address
  (range check `[base, base+size)`).
- `0x137a0(phys)` — physical→SK-virtual translation using the
  table; `0x13730(va)` — SK-virtual→physical.
- `0x13994(count, flags, ...)` — page allocator entry (zone/flag
  driven); calls `0x13240`, the bitmap allocator over an entry.
- `0x138f0` — accounting against a per-system limit.
- `0x4180` — `dc civac` cache clean + `dsb sy` (used on
  descriptor/buffer memory before DMA).

## Bounce buffers on the SPI path

`WriteRead` core `0x363c`, DMA branch (per-port ctx `+0x18` == 1):

- Allocates two buffers through `0x13994`: one RX, one TX,
  each `ceil(len/4096)` pages. For prep41/prep42 (3–6 bytes)
  that is **1 page each**.
- Converts SK virtual to physical via `0x13730` for the
  descriptor, cache-cleans with `0x4180`, copies the WSM input
  in via `thunk_FUN_1d830` (CPU memcpy), and rings the SPDMA
  doorbell.
- The descriptor itself lives in SK hwctx/BSS memory
  (`0xfffffffff00489b8` area), not in the bounce page.

## Where the region ranges come from (boot-time only)

- SK boot init `f9d4` → `0xb4c`.
- `0x0af8` copies 136 bytes of memory descriptors from the
  S-Boot boot-info structure (`*DAT_47c00`, reached through
  `DAT_42198`) into SK data at `0x4d068`.
- `0xb4c` page-aligns these descriptors, maps one region at SK
  VA `0xffffffffe0000000`, then registers each region via
  `0x13c60`, which creates the 64-byte table entries and maps
  their physical range into SK VA space. Max 8 regions.
- Xrefs: `0x13c60` and `0x133d4` (the table builder) are called
  only from this boot path (`0x13bfc`/`0x13c60` ← `0xb4c`).
  There is **no SMC handler or later runtime path** that adds
  regions to the SK allocator.

## Memory-map check: can NWd allocate over SK's heap?

S-Boot's runtime DTB (`~/tmp/s10e/fdt.bin`, dumped from the
bootloader FDT partition) gives Linux exactly:

| Window | Range |
|---|---|
| low 1 | `0x80000000..0xbab00000` |
| low 2 | `0xc0000000..0xe0000000` |
| low 3 | `0xe1900000..0x100000000` |
| high 1 | `0x880000000..0x900000000` |
| high 2 | `0x900000000..0x980000000` |

Our mainline board DTS memory nodes match this exactly, and
mainline `/proc/iomem` shows the same System RAM windows plus
the same reserved-memory nodes (secure_camera, el2_code,
el2_earlymem, modem_spare, ramoops, …). Therefore:

- The gaps `0xbab00000..0xc0000000` (85 MiB) and
  `0xe0000000..0xe1900000` (25 MiB) are not in either kernel's
  memory map; they are the likely secure/SK carveouts.
- NWd's buddy allocator can only hand out pages from the DT
  System RAM windows, so it cannot allocate SK's heap or the
  one-page SPI bounce buffers under normal operation.
- Exact runtime ranges are only in the S-Boot boot-info (not in
  the BL image), so the precise carveout used by SK was not
  dumped; the map comparison above is the strongest available
  evidence short of reading protected boot-info memory.

## SMC "register the area with SK" hypothesis — ruled out

Vendor tzdev's memory-related SMC surface:

- `TZDEV_SMC_MEM_REG` (14): called by `tz_mem.c` (per-fd world
  shared memory, i.e. the WSM/IOBUF path) and by `tz_cma.c`.
- `TZDEV_SMC_SHMEM_LIST_REG/RLS` (6/7): tz_mem WSM page lists.
- `SMC_RESERVED_RANGE_START/END`: unused constants in
  `tzdev_smc.h` (no call site).

The one mechanism that registers a *kernel-allocated memory
area* with SK is `tz_cma.c` (`SMC_MEM_REG` for a CMA region),
but **stock's `exynos9820-beyond0lte_defconfig` (and the magisk
variant) sets `# CONFIG_TZDEV_CMA is not set`**. Stock therefore
never performs this call on this device either; it is not a
missing step in our flow.

Additionally, SK's own allocator cannot be extended by SMC at
all (boot-only population, xrefs above), and the WSM path we do
use is demonstrably working (TA deploy/open, cmd1/cmd16
invokes, keymaster, ACSD, SRPMB). If a memory-registration SMC
were missing, failures would be TEE-wide (copy faults, WSM
errors), not "SPDMA doorbell accepted, engine never busy".

## Conclusion

- The bounce buffers are one-page allocations from SK's own
  boot-configured heap; NWd neither owns nor registers that
  area.
- There is no SMC that tells SK about these areas; the only
  such vendor call (tz_cma) is compiled out in stock on this
  board.
- Overlap/interference with NWd memory does not fit the observed
  failure either: corruption would change data, not keep the
  SPDMA engine from starting; the 1001 ms never-busy poll is a
  start/clock/secure-state problem, not a wrong-buffer problem.
