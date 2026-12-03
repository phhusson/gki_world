# MT6739 video decode / encode

Status: **hardware mapped, power domain started**. The VDEC/VENC block exists
and the mainline MediaTek vcodec framework is close, but MT6739 drives the
codec through a coprocessor firmware (VPU/SCP) that is not yet ported and whose
blob is not in the kernel tree.

## Hardware

| Block | Base | IRQ | Notes |
|-------|------|-----|-------|
| VENC_GCON | `0x17000000` | | gate bits: 0 LARB, 1 VENC, 2 JPGENC, 3 VDEC |
| SMI LARB3 | `0x17010000` | 231 | VDEC/VENC local arbiter |
| VENC | `0x17020000` | 212 | H.264 encoder |
| JPEG | `0x17030000` | 214 | JPEG encoder |
| VDEC | `0x17040000` | 215 | hardware decoder |
| SCP SRAM | `0x10000000` | | coprocessor SRAM |
| SCP | `0x10030000` | | coprocessor control |

The vendor `vdec_gcon` node uses `MT_CG_VDEC`, `MT_CG_VENC` (the GCON gates)
and `MT_SCP_SYS_VDE`, `MT_SCP_SYS_VEN` (SCPSYS power/clock domains). The
`venc_global_con` syscon is the clock provider for the three GCON gates.

## Mainline framework

`drivers/media/platform/mediatek/vcodec/` already provides a V4L2 stateful and
stateless decoder for MT8173/MT8183/MT8192/MT8195/MT8186/MT8188. It does not
touch the codec registers directly: the decode runs on a firmware coprocessor
and the kernel exchanges IPI messages (`vdec_ipi_msg.h`, `vdec_vpu_if.c`).

Two coprocessor paths exist upstream:

- **VPU** (`drivers/media/platform/mediatek/vpu/`, `mediatek,mt8173-vpu`) — the
  MT8173-era path, closest to MT6739's generation.
- **SCP** (`drivers/remoteproc/mtk_scp.c`, MT8183+) — the newer path; mainline
  has no MT6739 SCP data.

MT6739 has an SCP at `0x10030000` and SCP SRAM at `0x10000000`, and the vendor
codec stack drives the VDEC through it. The first task is therefore to decide
whether the MT6739 firmware speaks the MT8173 VPU protocol or the MT8183 SCP
protocol; the stock `vdec_fw.bin`/SCP image and the vendor logs are the
evidence.

## Plan

1. **Power/clock.** Add the `ven` (VCODEC) SCPSYS domain (SPM `0x300`, status
   bit 7, SRAM PDN bits 5/6), the `venc_gcon` gate provider (bits 0..3) and the
   SMI LARB3 description.
2. **Coprocessor.** Extract the stock SCP/VDEC firmware from the `vendor`
   partition (TWRP) and bring up the matching remoteproc path. MT6739's SCP
   register layout has to be compared with `mtk_scp.c`; if it is the older
   MT8173 VPU, use `mediatek/vpu`.
3. **Decoder.** Add the MT6739 decoder platform data (`vdec_pdata`, core
   layout, register bases) to `mtk_vcodec_dec_drv.c` and a DT node with the
   `mediatek,mt6739-vcodec-dec` compatible, `mediatek,scp` or
   `mediatek,vpu` phandle, clocks, power domains and SMI.
4. **Validate.** A V4L2 stateful H.264 stream through the decoder, then HEVC/
   VP8/VP9 as the firmware supports them. A small initramfs V4L2 test client is
   enough for the first bring-up.

## Firmware

The SCP image is not part of the kernel tree.  On the stock device it lives in
the `scp` partition (or `/vendor/firmware/scp.img`); the VDEC task is part of
that image on MTK's SCP design.  Extract it from TWRP with:

```sh
ls -l /vendor/firmware /system/etc/firmware
cat /proc/partitions            # find the scp partition
dd if=/dev/block/by-name/scp of=/tmp/scp.img
```

Keep the blob under the gki_world `firmware.yaml`/PROVENANCE rules.

## Status

- `ven` power domain: added to the MT6739 SCPSYS data.
- `clk-mt6739-venc`: VENC_GCON gate provider (LARB 0, VENC 4, JPGENC 8,
  VDEC 12) using the vendor register map (`0x0/0x4/0x8`).
- VDEC decoder platform data, SCP/VPU remoteproc, firmware and the V4L2 test:
  not yet.  The MT8173 decoder sub-block offsets (misc/ld/top/cm/ad/av/pp/
  hwd/hwq/hwb/hwg) are the likely layout for the `0x17040000` window and
  should be verified against the vendor register headers.
