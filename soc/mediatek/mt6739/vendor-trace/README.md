# Vendor H.264 register trace (qemu-user)

This directory reproduces the H.264 register writes of the stock 32-bit
`libvcodecdrv.so` without booting Android.  It uses a freestanding ARM
harness (`trace.c`) and a host-side prelinker (`prelink.py`); no bionic
runtime is needed (bionic's dynamic linker deadlocks under qemu-user).

## Requirements

- `qemu-arm-static`
- an Android NDK with `clang` and `ld.lld`
- the stock 32-bit runtime/codec libraries extracted to:

```
/tmp/aosp/system/bin/linker          (not actually used by the harness)
/tmp/aosp/system/lib/libc.so ...     (only needed to identify the ABI)
/tmp/aosp/vendor/lib/libvcodecdrv.so
/tmp/aosp/vendor/lib/libvcodec_utility.so
/tmp/aosp/vendor/lib/libvcodec_oal.so
...
```

`prelink.py` uses `/tmp/aosp/vendor/lib/libvcodecdrv.so` as its input and
writes `/tmp/vcodec-image.bin`, `/tmp/vcodec-relocs.txt` and
`/tmp/vcodec-syms.h`.

## Build and run

```sh
python3 prelink.py

NDK=/path/to/ndk/toolchains/llvm/prebuilt/linux-x86_64/bin
clang --target=armv7a-none-eabi -fuse-ld=$NDK/ld.lld \
      -nostdlib -ffreestanding -fno-builtin -O1 \
      -Wl,-Ttext=0x10000 -Wl,-e,_start \
      -o trace trace.c

qemu-arm-static ./trace
```

The harness maps the prelinked image at `0x50000000`, a fake VDEC window at
`0x30000000`, and calls:

1. `H264_HAL_InitVDecHW` (which itself runs `H264_HAL_ResetHW` then writes
   `MISC+0x160`);
2. `H264_HAL_InitH264BarrelShift` (the bitstream fetch);
3. `H264_HAL_GetStartCode_8530`.

Every `H264_HAL_Write*`/`Read*` helper is routed through a logging stub, so
`h264-trace.txt` is the exact ordered register sequence.

## What the trace shows

The open/fetch sequence is byte-for-byte the same as the mainline driver's
`mvdec_h264_reset` + `mvdec_h264_bitstream`:

```
VLD+0x108 = 0x101, MISC+0x84 = 2, MISC+0x00 = 0x00801ff0,
MISC+0xc8 = 0x1f7, MISC+0xcc = 0x53e30180, MISC+0x178 = 0xffffffe1,
MISC+0xf4 = 0, MISC+0x84 = 2, VLD+0x108 = 0, MISC+0xec = 1,
MISC+0x04 = 0x10, MISC+0x160 = 0x65ff10,
VLD+0xc0 = 0x40000, AVC_VLD+0x84 = 0xae00e007, VLD_TOP+0x54 |= 1,
MC+0x24 = 6, VLD+0xb4/0xb8 = start/end >> 6, VLD+0xec |= 0x10000000,
VLD_TOP+0x28 = pred, AVC_VLD+0x28c = 1/0,
VLD+0x110 |= 1, VLD+0xb0 = pa, VLD+0x110 = end, AVC_VLD+0x28c = 1,
VLD+0x108 = 0x100/0, VLD+0xcc = 0, VLD+0x8c = 0x100000,
VLD+0x8c = 0x800000, AVC_VLD+0x28c = 0.
```

No `SYS`/GCON or clock/power write appears in this path; the GCON mux and
the power/clock setup are done by the vendor kernel shim, which the mainline
driver already mirrors (`GCON+0x20 = 2`, `GCON+0x10 = 1`, the VENC gates and
the SMI LARB/common clocks).

## Architecture conclusion

`libvcodecdrv.so` exports a `gH264_DRV_IF` table at `0x74020`.  Its entries
are the **software** decoder functions from `libh264dec_sa.ca7.so`:

```
h264_dec_init, h264_dec_decode, h264_dec_decodeEx, h264_dec_getFreeBuffer,
h264_dec_getDisplayBuffer, h264_dec_setParameter, ...
```

The H.264 entry points therefore drive the `h264bsd` software decoder
(`libh264dec_sa.ca7.so` exports `h264bsdDecode`, `h264bsdDecodeNalUnit`,
`h264bsdDecodeSliceData_VLD_REC_CleanUp`, ...).  The `H264_HAL_*` VLD and
barrel-shifter functions are exported but are not part of that interface;
the AVC_VLD block is not clocked by the stock H.264 path, which is why the
in-kernel stateless H.264 path never sees `VLD+0xe8` bit 0 set.

The hardware VDEC may still be used for reconstruction in the hybrid path
(the software core talks to the OAL/utility libraries), but the entropy/VLD
stage is software.  A blob-free mainline H.264 decoder would have to port
that hybrid split (or run the software core), not simply program the
MT6797-style hardware VLD.
