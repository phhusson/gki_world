# MT6739 video decode / encode

Status: **hardware mapped, VDEC/VENC power and clock gates in place, stock
architecture identified.** MT6739 does *not* run the codec on the SCP/VPU
with a firmware image. The VDEC is a register-level block; the vendor kernel
driver is only a power/clock/IRQ/mmap shim and all decode register
programming lives in MediaTek's closed Android userspace libraries. There is
no firmware blob to load, so mainline `mtk-vcodec` cannot drive the block
without reimplementing those register sequences.

## Hardware

| Block | Base | IRQ | Notes |
|-------|------|-----|-------|
| VENC_GCON | `0x17000000` | | `venc_global_con` syscon, 64 KiB; gate bits 0 LARB, 4 VENC, 8 JPGENC, 12 VDEC |
| SMI LARB (VENCSYS) | `0x17010000` | 213/231 | vendor calls it `smi_larb1` / `smi_larb3` |
| VENC | `0x17020000` | 212 | H.264/HEVC encoder; DT node `venc@17020000` |
| JPEG | `0x17030000` | 214 | JPEG encoder |
| VDEC | `0x17040000` | 215 | hardware decoder, 64 KiB window |
| SCP SRAM | `0x10000000` | | *not* used by the codec path |

The stock device DTB describes the blocks as:

```
venc_global_con@17000000 { compatible = "mediatek,venc_global_con","syscon";
                            reg = <0 0x17000000 0 0x10000>; #clock-cells = <1>; };
vdec_gcon@17000000       { compatible = "mediatek,vdec_gcon";
                            reg = <0 0x17000000 0 0x1000>;
                            clocks = <&venc_global_con CLK_VENC_SET3_VDEC>,
                                     <&venc_global_con CLK_VENC_SET1_VENC>,
                                     <&scpsys SCP_SYS_VDE>, <&scpsys SCP_SYS_VEN>; };
vdec@17040000            { compatible = "mediatek,vdec";
                            reg = <0 0x17040000 0 0x10000>; interrupts = <GIC_SPI 215 ...>; };
venc@17020000            { compatible = "mediatek,venc";
                            reg = <0 0x17020000 0 0x1000>; interrupts = <GIC_SPI 212 ...>; };
venc_jpg@17030000        { compatible = "mediatek,venc_jpg";
                            reg = <0 0x17030000 0 0x1000>; interrupts = <GIC_SPI 214 ...>; };
```

VDEC register windows used by the stock driver:

- `MISC = VDEC + 0x0000`, `VLD = VDEC + 0x1000`.
- `VDEC_GCON + 0x10` enable, `+0x20` sub-core select (H.264/VP8/...),
  `+0x24` deblocking.
- IRQ is level-low; the ISR reads `MISC + 0xA4`, tests bit 16
  (`0x10000` dec-done), then clears with `| 0x11` and `& ~0x10`. This is the
  same protocol as mainline `VDEC_IRQ_CFG_REG = 0xa4`, `VDEC_IRQ_CFG = 0x11`,
  `VDEC_IRQ_CLR = 0x10` in `decoder/mtk_vcodec_dec_hw.h`.

## Stock architecture

The vendor kernel source is available from the `k39tv1_64_bsp` BSP:

- `fukehan/kernel-4.4` (and the OrangePi 4G-IOT Android 8.1 BSP,
  `iscle/OrangePi_4G-IOT_Android_8.1_BSP`, `kernel-4.4/`), under
  `drivers/misc/mediatek/videocodec/mt6739/`.
- `videocodec_kernel_driver.c` (2.6 kLOC) is a *shim*: it powers the SMI LARB,
  the `SCP_SYS_VDE`/`SCP_SYS_VEN` SCP-domain clocks and the `VENC_GCON` gates,
  handles the decoder/encoder IRQs, HW-locking, non-cache buffer allocation
  and `mmap()` of the physical `0x17000000` window. It never parses a
  bitstream and never programs a decode register.
- The register programming is in the Android userspace stack:
  `libMtkOmxVdecEx.so` -> `libvcodecdrv.so` (`eVDecDrv*`) ->
  `libvcodec_utility.so` / `libvcodec_oal.so` and the codec cores
  (`libh264dec_sa.ca7.so`, `libHEVCdec_sa.ca7.android.so`,
  `libvp8dec_sa.ca7.so`, `libvp9dec_sa.ca7.so`, `libvc1dec_sa.ca7.so`).
  The H.264/HEVC *encoder* register code is exported there
  (`H264_WriteHW`, `H264_ReadHW`, `H264_WaitVENCDone`, ...).
- **H.264 decode is pure software; HEVC uses the VDEC block.**  The
  `libh264dec_*` cores carry `h264bsdDecodeSliceData_VLD_REC_*`, but those
  are the CPU parse+reconstruct loop (no register access); the decoder
  library `dlopen`s them ("pure sw mode").  HEVC's
  `libHEVCdec_sa.ca7.android.so` carries `LCU_VLD_REC_thread` /
  `hevcd_decode_partition_row_VLD`, but the HEVC decoder path also calls the
  `H265_HAL_*`/VLD register handshake in `libvcodecdrv.so`, so HEVC really
  drives the hardware.  VP8 uses `vp8_sw_dec_*`, VP9 is pure NEON software,
  and MPEG4/VC1 have no HAL call either.  See "H.264 is software-only on
  this SoC" below for the evidence.

There is **no firmware blob**:

- No `scp` partition on the device (`/proc/partitions`, `/dev/block/by-name`).
- No `scp.img`, `vdec_fw.bin` or similar in the stock `vendor`/`system`
  images; `vendor/firmware` only contains WiFi/BT/FM/GPU blobs.
- The stock kernel has no `request_firmware()` for a codec and no VPU
  remoteproc; the only codec driver is the shim above.

## Decompiled stock driver

The real decoder driver is the **32-bit** `libvcodecdrv.so` (875 KB, ARMv7,
stripped). It exports a complete, named register HAL:

- H.264: 64 `H264_HAL_*` functions, ~19.4 KB of Thumb-2 (`ResetHW`,
  `DecStart`, `SetSPSAVLD`, `SetPPSAVLD`, `SetSHDRAVLD1`, `SetPOC`,
  `SetPRefPicListReg`, `SetBRefPicListReg`, `PredWeightTable`,
  `WriteScalingList`, `B1ListSwap`, `InitH264BarrelShifter`, `WaitISR`, ...).
- HEVC: `H265_HAL_*` with the same shape (`SetSPSHEVLD`, `SetPPSHEVLD`,
  `SetSHDRHEVLD`, `SetTilesInfo`, `RPL_Modification`, `PredWeightTable`, ...).
- VP9: `VP9_HAL_*`.

The CPU parses the bitstream (`H264_HAL_UeCodeNum`/`SeCodeNum`,
`GetRealBitStream`, `InitH264BarrelShifter`), then programs the reconstruction
registers. The 64-bit `libvcodecdrv.so` only carries the encoder HAL; the
decode path is the 32-bit one.

### Register blocks (MT6739)

The H.264 HAL's window constants and the stock kernel agree on
`MISC = VDEC + 0x5000`. Base is `0x17040000`:

| Block | Offset |
|-------|--------|
| VLD | `0x0000` |
| VLD_TOP | `0x0800` |
| MC | `0x1000` |
| AVC_VLD | `0x2000` |
| AVC_MV | `0x3000` |
| PP | `0x4000` |
| MISC | `0x5000` |
| HEVC_VLD | `0x8000` (candidate) |
| GCON | separate node at `0x17000000` |

This is the MT8173/MT6797 block set in a **different order**: MT6797 puts
MISC at the base, then VLD `+0x1000`, VLD_TOP `+0x1800`, MC `+0x2000`, ...,
HEVC_VLD `+0x8000`.

### Probe result (first hardware bring-up)

A read-only probe (power MM+VEN, enable the VDEC/LARB gates, read the
signatures) confirms the map on the device:

- SPM `PWR_STATUS = 0x300043cc`: MM (bit 3) and VEN (bit 7) are on.
- `VENC_GCON` status after enabling: `0x1001` (LARB and VDEC gates).
- `MISC+0x04/0x84/0xA4 = 0`, `MISC+0xC8/0xCC/0x178 = 0xffffffff`: the
  MT6797 reset signature, so MISC is indeed at `+0x5000`.
- VLD, VLD_TOP, MC and PP come up at zero.

Two bugs were found and fixed on the way:

- the blind-bring-up early map read a hardcoded `0x5df62000` outside the
  mapped FDT range and aborted the kernel before `start_kernel`; the debug
  read is gone;
- `clk-mt6739-venc` used `mtk_clk_gate_ops_setclr`, but the vendor uses the
  inverted ops (`setclr_inv`).  With the wrong polarity the gates stayed
  off and the VDEC registers read zero.

### The register contract is already recovered

`H265_HAL_ResetHW` writes exactly the same *in-block* offsets as the public
MT6797 driver: `VLD+0x108 = 0x101`, `MISC+0xf4 = 0`,
`MISC+0xc8/0xcc/0x178`, `MISC+0x84`, `MISC+0xec = 1`, `MISC+0x04 = 0x100`.
Only the block bases differ.

### Public reference driver

`ixoo/gemini-pda-mainline` has a working mainline V4L2 **stateless** decoder
for this VDEC generation (`drivers/media/platform/mediatek/mt6797-vdec/`,
patches 0727 HEVC / 0729 H.264 / 0733 VP9, with follow-ups 0731/0738/0740/
0744/0748/0750-0753). It programs the registers in-kernel, decodes bit-exact
on MT6797, and is about 3.9 k lines. Porting it is mostly:

1. a per-SoC block-offset table (above),
2. the MT6739 power/clock/SMI resources (already in this tree),
3. a DT node, and
4. a read-only probe to confirm the block bases and reset values.

## Mainline framework

`drivers/media/platform/mediatek/vcodec/` has a V4L2 stateful/stateless
decoder for MT8173/MT8183/MT8192/MT8195/MT8186/MT8188, but for H.264, HEVC
and VP9 it does **not** touch the codec registers: decode runs on a
coprocessor firmware and the kernel exchanges IPI messages
(`vdec_ipi_msg.h`, `vdec_vpu_if.c`). Only the VP8 decoder
(`decoder/vdec/vdec_vp8_if.c`) programs VDEC registers directly in-kernel,
and that is for the MT8173 register layout:

```
MISC 0x16020000  LD 0x16021000  TOP 0x16021800  CM 0x16022000
AD   0x16023000  AV 0x16024000  PP  0x16025000  HWD 0x16026800
HWQ  0x16027000  HWB 0x16027800 HWG 0x16028400
```

MT6739 exposes a single 64 KiB VDEC window at `0x17040000` with VLD at +0
and MISC at +0x5000 (confirmed by the vendor driver's
`KVA_VDEC_MISC_BASE = KVA_VDEC_BASE + 0x5000`).  The remaining sub-blocks
follow the MT6797 relative layout (VLD_TOP +0x800, MC +0x1000, AVC_VLD
+0x2000, AVC_MV +0x3000, PP +0x4000).

## Options

1. **Stop at the hardware map** (current state). No blob-free hardware
   decode is reachable without the closed register sequences.
2. **Port the MT6797 stateless driver** (`ixoo/gemini-pda-mainline`) with an
   MT6739 block-offset table. This is the realistic route: the in-block
   register contract is identical, and the driver already decodes bit-exact
   on the sibling SoC. On MT6739 only HEVC drives the VDEC block (see
   below), so validate with HEVC first. It needs a read-only probe to fix
   the block bases first.
3. **Port the vendor shim as an out-of-tree driver** and run the vendor
   Android userspace (bionic/ION/ashmem) on top. Works only with the closed
   stack, so it is not mainline-shaped.

## Firmware extraction notes

The stock ROM was dumped through TWRP; `system`, `vendor`, `boot`, `lk`,
`tee`, `md1img`, `spmfw`, `mcupmfw` and the rest of the non-userdata
partitions are available locally. There is nothing codec-firmware-shaped in
them. Keep any future blob under the repo `firmware.yaml`/PROVENANCE rules.

## Status

- `ven` power domain (`MT6739_POWER_DOMAIN_VEN`, SPM `0x300`, status bit 7):
  added to the MT6739 SCPSYS data.
- `clk-mt6739-venc`: `VENC_GCON` gate provider (`mediatek,mt6739-venc-gcon`,
  LARB 0, VENC 4, JPGENC 8, VDEC 12) using the vendor register map
  (`0x0/0x4/0x8`) and the vendor's **inverted** gate ops.
- `mt6739-vdec-probe`: powers MM+VEN, enables the VDEC/LARB gates and reads
  the block signatures.  Confirmed the layout above on the device.
- `mt6739-vdec`: the MT6797 stateless driver ported with the MT6739 block
  table (`drivers/media/platform/mediatek/mt6739-vdec/`, core plus H.264,
  HEVC and VP9).  It probes and registers `/dev/video0`; the VDEC clock is
  the 136.5 MHz `mm_sel` placeholder.
- **H.264 is software-only on this SoC**: the vendor's H.264 decoder is the
  `libh264dec_*` CPU core, and the `H264_HAL_*` register path is dead code.
  The VDEC block is used by HEVC only.  See "H.264 is software-only" below.
- Next: a userspace stateless **HEVC** client (request API) to decode a
  known stream and check the output frame; then the real VDEC clock/parent.

### H.264 bring-up evidence (historical; H.264 is not the hardware codec)

The stateless driver now reaches the VLD fetch but no frame decodes.  The
following vendor behaviours were recovered and are implemented:

- **Codec mux select is mandatory.**  The vendor kernel's `VCODEC_LOCKHW`
  writes `GCON+0x20 = 2` (VCODEC_SEL = decoder) and `GCON+0x10 = 1`.  Without
  it every VLD write still lands but the fetch status stays
  `VLD+0xe8 = 0x80040410`; with it the status changes to `0x81030410`
  (bit 24 appears), so the mux really does reach the decoder.
- **Init order.**  `H264_HAL_InitVDecHW` calls `H264_HAL_ResetHW` first and
  *then* writes `MISC+0x160 = 0x65ff10`; the reset must not overwrite it.
- **Physical addressing.**  The stock kernel does not attach VDEC to the
  M4U.  It resolves buffers with `pmem_user_v2p_video()` and feeds the VLD
  physical addresses.  The driver therefore resolves the IOMMU IOVA with
  `iommu_iova_to_phys()` and retries the fetch with the physical address
  after clearing the per-port LARB translation bit.
- **"Bianco/Zion PDN setting".**  `H265_HAL_GetPDNSetting` returns a table
  the HAL itself labels `Bianco/Zion PDN setting` (MT6739/MT6765):
  `MISC+0xc8=0xff`, `+0xcc=0x77e30180`, `+0x178=0x60`, `+0x84=2`,
  `+0x04=0x100`, and it does **not** write `MISC+0x00`.  The H.264 reset
  hardcodes older masks (`0x1f7 / 0x53e30180 / 0xffffffe1 / 0x10`) and a
  `MISC+0x00` power mask.  Both variants were tried; neither starts the
  fetch.

Current evidence points at an unclocked/unpowered **AVC_VLD** sub-block:
reading `AVC_VLD+0x00` after a failed fetch hangs the interconnect, while
writes to VLD/MISC/GCON and reads of `VLD+0xe8/0xf4` work.  The next useful
measurement is a register trace from a working vendor H.264 decode (stock
`lk` + `boot.img` with ADB), to see which clock/power bit the stock HAL sets
that we still miss.

Additional negative results (all still `e8=0x81030410`, fetch `-110`):

- H.264 masks, the Bianco masks, a mix, and setting all three sub-block
  masks (`c8/cc/178`) to zero.
- Omitting `MISC+0x160` entirely.
- Selecting `clk26m` for `mm_sel` (26 MHz) instead of `vencpll_ck`.
- IOVA + `VLD+0xec` bit 28, and physical address + bit 28 clear, with the
  LARB translation enable both set and cleared.
- Clearing `VLD+0xe8` before the fetch.

The TWRP image (`twrp-uboot.img`) was tried as a way to get a stock-kernel
shell: U-Boot boots it (`musb-hdrc` runs), but the SoC resets and no ADB
appears, even after `gkiw watchdog off` via
`oem uboot-cmd:gkiw watchdog off`.  TWRP also has no media stack, so it is
not a path to a vendor decode.

The register-level search above is now considered closed: the vendor's
H.264 decoder is entirely on the CPU (`libh264dec_*`), so there is no
missing hardware step to find.  See "H.264 is software-only on this SoC".

### Vendor-library trace (qemu-user)

`soc/mediatek/mt6739/vendor-trace/` contains a freestanding ARM harness that
prelinks the stock 32-bit `libvcodecdrv.so` at a fixed base and routes every
`H264_HAL_Write*/Read*` helper through a logging stub.  The reproduced trace
(`h264-trace.txt`) is byte-for-byte the same as the driver's
`mvdec_h264_reset` + `mvdec_h264_bitstream` sequence, and contains **no**
SYS/GCON or clock/power writes.  The GCON mux and the power/SMI setup are
therefore entirely in the vendor kernel shim, which the driver already
mirrors.

The trace is of the register sequence in the `H264_HAL_*` functions, but
those functions are **not** what the i9 decodes H.264 with.  `gH264_DRV_IF`
(`.data:0x74020`) is the *software* H.264 decoder interface: its `init` and
`decode` slots point at `h264_dec_init`/`h264_dec_decode` inside
`libvcodecdrv.so`, which drive the CPU core loaded from
`libh264dec_{sd,sa,se}.ca7.so`.  The only caller of `H264_HAL_InitVDecHW`,
`InitH264BarrelShift`, `DecStart`, `WaitISR`, `GetStartCode`, `parseSliceHeaderHW`
and `Vdec_Drv_setDecPicInfo` is a local function at `0x185a8`, and nothing
references it.  See the next section.

One real SMI fix came out of the vendor source: this SoC uses the `SMI_ZIO`
table, which enables `smi-common-gals0` and `smi-common-gals1` in addition
to the SMI-common gate.  The driver now sets `mmsys+0x104` bits 0, 2 and 3
(status `0xffc04ff0 -> 0xffc04ffd`).  The fetch still times out.

### H.264 is software-only on this SoC (the real blocker)

The VLD fetch cannot be made to start because **MT6739 never runs H.264 on
the VDEC block**.  The H.264 decoder is the H.264 software fallback; the
`H264_HAL_*` register path is dead code in the i9 library.  This was read
out of the stock 32-bit `libvcodecdrv.so` (md5
`2602625b4a60235c5a16847b36d3fd1f`, byte-identical in the i9 `vendor/lib`):

- `eVDecDrvCreate` maps codec id `0x100` to the `gH264_DRV_IF` vtable
  (`.data:0x74020`).  Its decode entry is `h264_dec_decode`, which calls
  `Vdec_Drv_H264_decode`.  Both `eVDecDrvDecode` and `eVDecDrvDecodeEx`
  dispatch through that same `handle+8` slot, so the `Ex` name does not
  select a hardware decoder.
- `Vdec_Drv_H264_decode` and `Vdec_Drv_H264_decodeEx` only call
  `parseSliceHeaderInfo` (which is `RBSPGetUE`/`RBSPGetBits`),
  `FindNextSync`, `H264PutFrameBufferTo*` and `memcpy`.  No `H264_HAL_*`
  call in either function.
- The only code that calls `H264_HAL_InitVDecHW`,
  `H264_HAL_InitH264BarrelShift`, `parseSliceHeaderHW` and
  `Vdec_Drv_setDecPicInfo` is an unnamed local function at `0x185a8`.
  Nothing references it: there is no branch to it and the address never
  appears in the image; `parseSliceHeaderHW` is only reachable from it.
- `H264_CheckHWParameter` and `H264_SetHWModeSel` are only used by the
  H.264 **encoder** (`h264_enc_setParameter`/`H264_WriteHW`), never by a
  decoder; the "HW" in their names is the encoder side.
- `Vdec_Drv_H264_init` `dlopen`s `libh264dec_sd.ca7.so` ("@@ pure sw
  mode: use h.264 dec, so dlopen ..."), `libh264dec_sa.ca7.so` (interlace
  single thread) or `libh264dec_se.ca7.so` (interlace multi-thread), then
  `dlsym`s the software core.  The core libraries contain no VDEC register
  access (`h264bsdDecodeSliceData_VLD_REC_*` is the CPU parse+reconstruct
  loop, not a hardware hand-off).
- The stock vendor `media_codecs_mediatek_video.xml` does advertise
  `OMX.MTK.VIDEO.DECODER.AVC`, but that MTK component is exactly this
  software decoder (`libMtkOmxVdecEx.so` -> `eVDecDrvDecodeEx` ->
  `h264_dec_decode`).  H.264 is "MTK" only in the component name.

By contrast, HEVC really is hardware: `gH265_DRV_IF`'s decode entry
(`h265_dec_decode` -> `Vdec_Drv_H265_decode`) calls `H265_HAL_HWLock`,
`H265_HAL_InitVDecHW`, `H265_HAL_InitH265BarrelShift`,
`H265_HAL_Read_VldRPtr` and `H265_HAL_HWUnLock`, and
`OMX.MTK.VIDEO.DECODER.HEVC` is in the stock XML.  The other decoders are
software too: `gVP8_DRV_IF` uses `vp8_sw_dec_*`, VP9 is the NEON core,
and `mpeg4_dec_decode`/`vc1_dec_decode` have no HAL call.  **HEVC is the
only decoder that drives the VDEC block on this SoC.**

Consequence: the mainline `mt6739-vdec` H.264 path (ported from MT6797)
cannot be validated on this device.  The next hardware target must be
HEVC; the H.264 code is kept for the sibling MT6797 port.

### HEVC bring-up: the MT6739 HAL is not the MT6797 sequence

`soc/mediatek/mt6739/vendor-trace/` was extended to call
`H265_HAL_InitVDecHW` / `H265_HAL_InitH265BarrelShift` through the same
prelinked `libvcodecdrv.so`.  The MT6739 H.265 reset is *not* the MT6797
sequence:

| register | MT6797 port | stock MT6739 H.265 |
|---|---|---|
| `MISC+0xc8` | `0xfeff` | `0xff` |
| `MISC+0xcc` | `0x77e30182` | `0x77e30180` |
| `MISC+0x178` | `0xfffffa60` | `0x60` |
| `GCON+0x18` | `1` | not written |

`MISC+0x178 = 0xfffffa60` powers the HEVC/VLD sub-blocks down; the port now
uses the stock MT6739 values.  The rest of the fetch already matched:
`HEVCVLD+0x84=1`, `VLD+0xec=0x10000000`, `b4/b8`, `b0=start`,
`110=end&~0x3f`, `108=0x100/0`, `8c=0x100000`, wait `e8` bit0,
`8c=0x800000`.  The HEVC run also selects the VCODEC mux (`GCON+0x20=2`,
`+0x10=1`) itself now.

The HEVC fetch still returns `e8=0x81030410` / `-110` with the domain on
(`SPM 0x300=0x0d`, `SPM 0x180=0x300043cc`), `GCON=0x1111`, mux=2, physical
address, and `mm_sel` forced to `syspll1_d4` (136.5 MHz) as a test.  So the
blocker is below the HAL.  The stock library contains `"HEVC disabled by
eFuse"`, `"DIVX disabled by eFuse"` and `"1080p disabled by eFuse"`; an
eFuse-disabled VDEC (or a TEE/EMI-MPU state) would explain a fetch that never
starts for either codec.  The efuse devinfo is now exposed by the mainline
kernel (next section), and it shows that the decoder is *not* disabled:

* `checkEFUSE()` in `libvcodecdrv.so` (Thumb, `0x102d0`) reads
  `/proc/device-tree/chosen/atag,devinfo`, takes word 3 (file offset 0x10)
  and tests bit 15.  Our word 3 is `0x00000001`, so the `1080p` eFuse limit
  is **not** asserted.
* The `"HEVC disabled by eFuse"` / `"DIVX disabled by eFuse"` strings are
  referenced from the encoder path (`h264_enc_set_Scenario`,
  `H264_CommonMMRSetting_RateCtrl`), not from `Vdec_Drv_H265_decode` or the
  decoder capability query.
* The devinfo itself is 200 words with segment code `0x80` and the HRID in
  words 12..15 (`57a565b2 b8426d78 31f65f2b 884ca8e8`); word 4 is
  `0x00008000`.

So the eFuse data does not explain the VLD fetch stall.  The SMI common QoS
programming was also wrong in the port (`0x1861861`/`0x186` instead of the
stock `0x06186186`/`0x06186`) and the secure M4U bank (`0xf80..`) was left
uncleared; both now match the stock kernel's `smi_basic_common_setting`
table (verified against the i9 `gkiw-stock.elf`), but the fetch is still
`e8=0x81030410` / `-110`.  The remaining suspects are the VDEC core
clock/power state or the secure/EMI/DEVAPC state set up before Linux.  A
stock `logcat` with `mtk.omx.vdec.log=1` (`AVC meDecodeType`,
`InitVideoDecodeHW`) would still tell us which path the stock OMX picked at
runtime.

The vendor userspace headers (`vdec_drv_if_public.h`) confirm
`VDEC_DRV_VIDEO_FORMAT_H264=0x100`, `H265=0x200`,
`VDEC_DRV_DECODER_MTK_HARDWARE=0`, `_MTK_SOFTWARE=1`,
`_GOOGLE_SOFTWARE=2` (the comments in the header are swapped), and the
`VDEC_DRV_QUERY_TYPE_VIDEO_FORMAT` query.  The qemu capability query returns
`eDecodeType=0` for both, but that is a capability, not the runtime path.

### efuse devinfo and preloader/LK logs in mainline

LK reads the MT6739 efuse map and passes the decoded segments to the kernel
in `/chosen/atag,devinfo`.  It also leaves its own device tree at
`tags_addr` (`0x44000000`) and the preloader/LK console in the
`mblock-2-log_store` region (`0x7ff7f000`, 512 KiB).  Both are now available
to mainline Linux:

| Driver | Node | Interface |
|---|---|---|
| `MTK_MT6739_DEVINFO` | `gkiw,mt6739-devinfo` | `/proc/efuse`, `/dev/devmap` (`READ_DEV_DATA` ioctl), efuse_dbg snapshot |
| `MTK_MT6739_LOGSTORE` | `gkiw,mt6739-logstore` | `/proc/lk` (preloader + LK console) |

The devinfo driver first looks for `atag,devinfo` in the device tree Linux
was booted with and otherwise parses the LK FDT at 0x44000000 (reserved as
`lk-fdt@44000000`, 256 KiB, in the board DTS).  `/proc/efuse` prints the
200 words, the segment code, the HRID and the first 256 bytes of
`efuse_dbg@10004000`; `/dev/devmap` keeps the vendor ioctl so existing
userspace efuse helpers can be reused.

The log store is mapped from `/proc/lk` and starts with the preloader
(`Pll init start...`, PMIC/PWRAP init, segment code `0x80`) followed by LK
(`[LK] fdt setup addr:0x44000000`, mblock layout, partition scan).  The
region is outside the 512 MiB bring-up memory node and is reserved by LK, so
Linux does not reuse it.

It also documents the security state that Linux inherits: secure boot
reports `sboot_state=0x0`, `lock_state=0x3`, LK programs EMI MPU regions
only for the modem/secure windows (`0x62000000..0x76bfffff`) and calls
`[DEVAPC] sec_post_init` through ATF.  There is no EMI MPU region covering
the VDEC buffers around `0x5a000000`, so the MPU table itself does not
explain the fetch failure, but DEVAPC and the pre-Linux secure state remain
suspects.

Typical boot output:

```
mtk6739-devinfo 44000000.mtk-devinfo: efuse devinfo: 200 words, segment code 0x00000080, 4 HRID words
mtk6739-logstore 7ff7f000.mtk-logstore: LK/preloader log at 0x000000007ff7f000, 524288 bytes
```

To read the devinfo from userspace:

```sh
cat /proc/efuse
# or, with the vendor ioctl:
#   struct { u32 index; } arg = { 3 };
#   ioctl(fd, _IOR('d', 1, unsigned int), &arg);
cat /proc/lk | head
```

### Kernel init comparison: stock shim vs mainline

| Area | Stock kernel | Mainline driver | Result |
|---|---|---|---|
| Power-on | `smi_bus_enable(SMI_LARB_VENCSYS, 1)`, `clk_MT_SCP_SYS_VDE`, `clk_MT_CG_VDEC` | `pm_runtime` MM+VEN, `venc_gcon` VDEC/LARB/VENC/JPG, SMI/IOMMU | gates read `gcon=0x1111`; no missing gate |
| SMI common/LARB1 | `smi_basic_common_setting`, `smi_profile_setting_larb1_init`, `0x40=1` | `smi_common_init`, `larb1_vc`, `0x40=1` | now byte-identical; the QoS words were initially `0x1861861`/`0x186` instead of the stock `0x06186186`/`0x06186`, and the secure M4U bank (`0xf80..`) was not cleared |
| GALS | `smi-common-gals0/gals1` enabled | `mmsys+0x104` bits 0/2/3 (status `ffc04ffd`) | matched (new fix) |
| M4U | no VDEC `iommus`; `pmem_user_v2p_video()` physical; no VDEC ports in the vendor M4U table | originally `iommus 32..42` + LARB MMU_EN | now physical/no IOMMU, LARB 0x7ff bypassed; fetch unchanged |
| Reset | kernel does no MMIO reset; userspace `H264_HAL_ResetHW` | same sequence, `MISC+0x160` after reset | matched (vendor trace) |
| GCON | `GCON+0x20=2`, `+0x10=1` in `VCODEC_LOCKHW` | same, per frame | matched |
| HWLock | `H264_HAL_HWLock` -> `eHalCmdProc`/`VCODEC_LOCKHW` | mux done directly; no ioctl | GCON effect matched |
| SPM/VDE bits | `spm_mtcmos_ctrl_vcodec`: set bit5, wait bit6, set bit1/4, clear bit0/2/3, wait status bit7 | generic `scpsys_power_on` (BIT(2)/BIT(3) on, BIT(4)/BIT(1)/BIT(0) off) | running the vendor bit sequence directly turned the domain off (`spm 300=0x72`, status bit7 clear, `gcon=0`); reverted. The generic domain keeps the gates on, so it is the working state |

The compared kernel init paths therefore match.  For H.264 that is moot:
the VLD is never started because the vendor never runs H.264 on the block
(see above).  The H.264 fetch `e8=0x81030410` / `-110` is therefore not a
missing init step in this driver; it is a dead hardware path.  Validate the
driver with **HEVC**, where `Vdec_Drv_H265_decode` really does program the
VLD and wait for the same `VLD+0xe8` handshake.

### HEVC fetch probe sweep (all negative)

A temporary in-driver probe swept the remaining suspects in single boots
(removed after use).  The fetch still never starts
(`VLD+0xe8=0x81030410` first frame, `0x80040410` later frames, `-110`):

* **Clock parent**: every `mm_sel` parent (CLK_CFG_0[26:24] = 0..7:
  clk26m, vencpll/mfgpll 570 MHz, syspll1_d2, syspll_d5, syspll1_d4,
  univpll_d5, syspll2_d2, univpll2_d2).  All PLLs read enabled with sane
  PCW values (main 1092 MHz, mfg 570 MHz, mm 300 MHz, univ 624 MHz).
* **LARB1 port registers**: NON_SEC_CON (0x380) ∈ {0,1,3}, SEC_CON (0xf80)
  ∈ {0,1,0x40,0x41} (DOMN=4 with/without MMU_EN), the old MMU_EN mask at
  0xf00, OSTDL_EN (0x60) ∈ {0,0x7ff}, port registers (0x200) ∈ {VC,0x1f},
  throttle bits[7:4]=5, EMI_CON (0x2c)=4, sleep handshake on 0xc.
* **GCON**: +0x18 ∈ {0,1} (LK leaves 1), all VENC gates via the SET
  register (only bits 0/4/8/12 exist), clock-gate cycling.
* **SMI common**: BUS_SEL (0x220) ∈ {0, MMU1-for-larb1}, L1_ARB (0x200)=0x1b,
  DCM (0x300) ∈ {0x4f1,0}, DUMMY (0x444) ∈ {0,1}, plus an A/B boot with
  *none* of the SMI-common/LARB1 writes at all (LK defaults only).
* **Clocks/power sequencing**: all MMSYS gates on, all infra CG0-CG3 gates
  on (incl. XIU bit19, DEVICE_APC bit20, DVFSRC), GALS gates written
  before `pm_runtime_resume`, full VEN+MM power cycle
  (`pm_runtime_put_sync` + resume; LARB registers read back identical).
* **Address**: original vb2 buffer (0x5a070000), a fresh
  `dma_alloc_coherent` buffer (0x5a100000) and unused RAM (0x41000000).
* **M4U**: vendor `m4u_hw_init` writes (CTRL TF_PROT_SEL, COHERENCE_EN,
  STANDARD_AXI_MODE=0, IN_ORDER_WR=0, DCM_DIS, TABLE_WALK_DIS) and
  PROG_EN ∈ {0,1,3} (the PROG_EN write does not stick).

Diagnostics gathered along the way (all exonerating their block):

* LARB1 monitor (port 7): exactly one 16-byte request is issued;
  `EXT_ONGOING`/`REQ_MASK`/`MON_REQ` bit7 set, no violation bits anywhere.
* EMI MPU (0x10226000): only LK's modem/ccci regions plus ATF r1 are
  programmed (no AP region 23, which the stock kernel sets via SMC);
  after clearing violations the vendor way, a fetch attempt records
  *no* new violation (`EMI_MPUS` stays 0, `MPUD_ST` all zero).
* DEVAPC (0x10207000): violation status and DBG0/DBG1 unchanged by a
  fetch attempt, with its clock on or off.
* TOPAXI bus protection: DISP ack bit (STA1 bit1) is released; the
  remaining set bits are MD1's, as in stock.
* eMMC DMA works in the same boot (HS200 card, partitions enumerated),
  so XIU→EMI generally works; the hang is specific to the
  VDEC→LARB1→SMI-common path.
* Block map re-verified against the vendor HAL: `Vdec_Drv_H265_open`
  maps VLD+0, VLD_TOP+0x800, MC+0x1000, AVC_VLD+0x2000, HEVC_MV+0x3000,
  PP+0x4000, MISC+0x5000, HEVC_VLD+0x8000 — as the driver has them.

A stock-kernel reference boot (stock 4.4.95 Image + a minimal initramfs
dumper that issues `VCODEC_LOCKHW` for HEVC_DEC) was attempted to capture
the stock register state, but the stock kernel does not reach init in
this environment (dies or stalls during probe; with the 15 s U-Boot
watchdog disarmed via `gkiw_wdt_preboot=off` it stayed hung and needed a
physical power-button reset).  A second dumper version (disables the
TOPRGU watchdog itself via `/dev/mem` once init runs, dumps idle and
locked state, reboots unconditionally without waiting on the LOCKHW
child) with the watchdog left armed reset before init; with it disarmed
the device returned to fastboot in ~15-25 s (init likely ran and
rebooted), but the stock kernel leaves musb-hdrc wedged across warm
reboots, so bulk fastboot transfers (`oem pstore`, `getvar`) hang and
the DRAM log at 0x5c000000 could not be read before a cold reset
scrambled it.  Stock-boot experiments were stopped there; each attempt
cost a physical power-button reset.  Booting the flashed LineageOS
boot.img as-is (the "stock" 4.4.95 elf used above is in fact the
Lineage kernel) fails the same way: it returns to 2ndstage fastboot
without reaching Android init/adb, with or without the watchdog
preboot override, and likewise wedges the musb gadget for data
transfers afterwards.  The 4.4 kernels apparently depend on LK boot
state (load address, ATAGs appended by LK, or similar) that the
2ndstage U-Boot boot does not reproduce.  Flashing the Lineage
boot.img to the boot partition via stock LK fastboot (Vol-Down at
power-on; LK reports serial 0123456789ABCDEF, product K39TV1_64_BSP,
unlocked=yes) and rebooting also fell back to LK fastboot without
reaching Android/adb, as did a temporary `fastboot boot` from LK;
with no UART capture the failure point (AVB/footer rejection vs
early kernel death) is unobservable.  2ndstage was restored to the
boot partition afterwards.  Separately, mainline eMMC writes are
unreliable: a flash from mainline Linux lost dirty pages beyond
~64 KiB on reboot (`Buffer I/O error ... lost async page write`,
fsync failure) — reads work (HS200 enumeration and partition scans
are fine), writes do not persist.  Partition identification from
mainline: `/sys/class/block/mmcblk0pN/uevent` PARTNAME (p25 = boot,
24 MiB; the `partition_name` attribute does not exist on this
kernel).

The mainline IOMMU path was also tried end-to-end (new
`mediatek,mt6739-smi-larb` gen2_general LARB config in `mtk-smi.c` —
NON_SEC_CON MMU_EN + BANK_SEL instead of mt8167's 0xf00/0xfc0 mask,
which is the wrong register generation for MT6739 and likely why the
historical IOVA attempt failed — plus `iommus = <&m4u 32..42>` on the
VDEC node).  The domain attached, buffers got IOVAs (e.g. 0xff7f0000),
LARB1 NON_SEC_CON read back 1, no M4U fault was logged — and the fetch
still timed out identically.  Together with the physical-address
attempts this confirms the hang is in the shared
VDEC→LARB1→SMI-common segment, before the M4U.  The experiment was
reverted; the tree keeps the stock physical-addressing model.

Remaining suspects for the LARB1→SMI-common hang, none yet tested:
SMI-common registers the vendor never writes in its basic/profile
tables (0x200 L1_ARB=0x1b was tried; 0x230/0x234/0x238 FIFO thresholds
and 0x400-series monitor regs are LK defaults in both boots), DVFSRC /
MMDVFS clock sequencing beyond the mm_sel parent sweep (stock
SMI_ZIO params: bus_optimization=0x7, freq-mux allowed, MMDVFS on), and
whatever the stock kernel's `smi_bus_optimization` clock control does
at LOCKHW time that the register-level comparison has not captured.
A working stock register dump (idle and after LOCKHW) remains the
single most direct way to diff against the mainline state.

## Register diff vs vendor (BSP smi_configuration_mt6739 + videocodec driver)

A line-by-line comparison of this driver's SMI/LARB/clock programming
against the OrangePi MT6739 Android 8.1 BSP
(`drivers/misc/mediatek/smi/smi_configuration_mt6739.c`,
`smi_common.c`, `mtk-smi.c` SMI_ZIO variant and
`drivers/misc/mediatek/videocodec/mt6739/videocodec_kernel_driver.c`)
finds no functional delta:

* `smi_basic_common_setting` is copied verbatim into the driver
  (0x100=0xb, 0x220=0, the 0x228/0x22c + 0x308..0x324 throttle/QoS
  pattern 0x06186186/0x6186, 0x300=0x4f1, 0x444=0x1).  The driver adds
  0x104/0x108/0x10c from the vendor profile-common table; harmless.
* LARB1 basic is just `{0x40=1}` in both.  The vendor MMU table for
  LARB1 is NULL (physical addressing, no NON_SEC_CON enables) —
  matching this driver's default with IOMMU off.
* LARB1 profile VC values {3,1,2,1,1,3,2,1,1,1,5} at +0x200 are
  identical.
* The secure M4U bank clear (0xf80..0xffc) this driver does matches
  the stock kernel's common-init behaviour.
* Vendor SMI clocks for LARB1 (SMI_ZIO): `mtcmos-ven`, `venc-larb`,
  `venc-venc`; common: `mtcmos-mm`, `smi-common-gals0/gals1`,
  `smi-common`.  Mainline equivalents (scpsys mm+ven domains,
  venc_gcon gates, MMSYS CG bits 0/2/3) were all swept earlier.
* Vendor `vdec_power_on()` (CLKMGR path) enables exactly
  DISP0_SMI_COMMON + VDEC0_VDEC + VDEC1_LARB.  No extra topckgen or
  SPM register writes specific to VDEC exist in the videocodec
  driver beyond clock/domain control.
* MMDVFS: VDEC votes OPP0 (vencpll 300 MHz) by default, OPP3
  (syspll2_d2 182 MHz) low, via `mmdvfs_set_fine_step(SMI_BWC_SCEN_VP)`;
  the VP profile config is the init table above.  Both parents were
  already swept at the topckgen mux.
* No EMI MPU programming for VDEC exists in the vendor videocodec or
  SMI drivers (no `EMI_MPU` references), consistent with the absence
  of MPU violations on fetch hangs.

Conclusion: the fetch stall is not explained by any SMI/LARB/clock/
power register delta visible in the vendor sources.  Remaining
candidates are below the register-table level: FIFO threshold and
monitor registers the vendor never writes (LK defaults in both
boots), DVFSRC/MM-QoS sequencing at LOCKHW time, or a hardware-state
difference (reset/PLL settling) that only shows up in a live stock
register dump.  Obtaining that dump still requires booting a stock
4.4 kernel (blocked, see above) or replaying the vendor HAL trace
under the qemu harness and diffing the full MMIO write stream
against the mainline driver's, including topckgen/SPM/GCON windows.
