# MT6739 display / hardware composer

Status: **wired, not lit**. The SoC plumbing, the MM power domain, the mmsys
clock gates, the OVL composer data and the stock-DTB overlay for the DDP
components are in place and boot cleanly. The DSI controller/PHY and the panel
node are the remaining blockers before the pipeline can bind and scan out.

## Hardware

The MT6739 display subsystem (`0x14000000`) is a classic MediaTek DDP:

| Block | Base | Role |
|-------|------|------|
| `mmsys_config` | `0x14000000` | routing, resets, GCE/clock gates |
| `disp_mutex` | `0x14001000` | SOF/EOF event mutex |
| `mdp_rdma0` | `0x14004000` | MDP read DMA |
| `disp_ovl0` | `0x1400a000` | **layer composer, 4 layers** |
| `disp_rdma0` | `0x1400b000` | display read DMA |
| `disp_wdma0` | `0x1400c000` | write-back DMA |
| `disp_color0` | `0x1400d000` | color matrix / gamut |
| `disp_ccorr0` | `0x1400e000` | color correction |
| `disp_aal0` | `0x1400f000` | adaptive ambient light |
| `disp_gamma0` | `0x14010000` | gamma LUT |
| `disp_dither0` | `0x14011000` | dither |
| `dsi0` | `0x14012000` | MIPI DSI |

The primary path (vendor `DDP_SCENARIO_PRIMARY_DISP`) is

```
OVL0 -> COLOR0 -> CCORR0 -> AAL0 -> GAMMA0 -> DITHER0 -> RDMA0 -> DSI0
```

The links inside `COLOR..DITHER` are fixed; only the OVL, DITHER, RDMA and DSI
muxes are programmable (`drivers/soc/mediatek/mt6739-mmsys.h`).

## OVL composer

`disp_ovl0` is the hardware composer. `SRC_CON` has four layer enables
(`L0_EN..L3_EN`) plus the cursor layer (`LC_EN`). Each layer has:

| Register | Offset | Contents |
|----------|--------|----------|
| `Lx_CON` | `0x030 + 0x20*x` | alpha, alpha-enable, flips, format, matrix, swap |
| `Lx_SRCKEY` | `0x034 + 0x20*x` | color key |
| `Lx_SRC_SIZE` | `0x038 + 0x20*x` | source width/height |
| `Lx_OFFSET` | `0x03c + 0x20*x` | destination offset |
| `Lx_ADDR` | `0xf40 + 0x20*x` | source address (L0..L3) |
| `Lx_PITCH` | `0x044 + 0x20*x` | source pitch, blend rounding |
| `Lx_TILE` | `0x048 + 0x20*x` | tile/compression |
| `Lx_CLIP` | `0x04c + 0x20*x` | clip window |

The OVL has four internal RDMA channels (`OVL_RDMA0..3_CTRL`), so every layer
fetches independently from memory. `DATAPATH_CON.LAYER_SMI_ID_EN` must be set,
as the vendor driver does.

Mainline `mtk_disp_ovl.c` already implements exactly this model: one DRM plane
per layer, per-plane format, alpha, blend mode, zpos, position and size. The
MT6739 data (`mt6739_ovl_driver_data`) uses four layers, the MT8173 address
layout, RGB565 format 0 and the same `mt8173_formats` list (ARGB/XRGB/RGB565,
YUV).

## Panel

The stock kernel config (`k39tv1_64_bsp_defconfig`, also used by the i9)
selects `CONFIG_CUSTOM_KERNEL_LCM="nt35521_hd_dsi_vdo_truly_nt50358"` with a
720x1280 panel.  The vendor LCM driver gives:

| | |
|---|---|
| Panel | NT35521 (Truly), DSI video mode |
| Resolution | 720 x 1280 |
| Lanes | 4 |
| Format | RGB888, packed 24-bit |
| HS / HBP / HFP | 50 / 50 / 50 |
| VS / VBP / VFP | 2 / 6 / 50 |
| Bit clock | 224 MHz |
| CLK_HS_POST | 36 |

LK leaves this panel initialized and running; the mainline port can either
program only the DSI video timing and reuse the LK PHY/PLL, or port the
MIPITX PHY and replay the panel init sequence.

## Features to expose

- Four OVL layers as DRM planes, with `zpos`, `alpha`, `pixel blend mode`,
  format, source size (scaling) and destination position.
- Atomic modeset and page-flip fences (mainline `mtk_crtc`).
- Vblank / page-flip completion from the DSI or mutex SOF IRQ.
- Color management through CCORR/GAMMA/DITHER and the AAL block.
- Cursor layer (OVL `LC`) as a hardware cursor if the firmware uses one.
- Write-back through `disp_wdma0` for screenshots/recording (later).

## Bring-up order

1. **Power and clocks.** Port the MT6739 MM MTCMOS (SCPSYS) and the mmsys clock
   gates (`clk-mt6739-mm`: `DISP_OVL0`, `DISP_RDMA0`, `DISP_COLOR0`,
   `DISP_CCORR0`, `DISP_AAL0`, `DISP_GAMMA0`, `DISP_DITHER0`, `DISP_DSI`,
   `SMI_COMMON`, `SMI_LARB0`). The display domain is off in the mainline boot;
   reading gated MMIO hangs the bus.
2. **SMI.** Add the MT6739 LARB/SMI data (or use contiguous GEM DMA and bypass
   the IOMMU, as the MSM8909 MDP3 port does).
3. **DT.** Describe mmsys/mutex/OVL/RDMA/COLOR/CCORR/AAL/GAMMA/DITHER/DSI with
   the `mediatek,mt6739-*` compatibles and the display clock provider.
4. **DSI.** Take over the DSI timing left by LK, or port the vendor DSI PHY/PLL
   and the panel init. The K-Touch i9 panel is not described in the stock DTB,
   so its mode must be taken from the LK/vendor configuration.
5. **Validate.** Light the panel with the four OVL layers, then check vblank,
   page flips, alpha/blend, scaling and color blocks.

## Kernel pieces already added

- `drivers/soc/mediatek/mt6739-mmsys.h`: routing table.
- `drivers/soc/mediatek/mtk-mmsys.c`: `mediatek,mt6739-mmsys` data.
- `drivers/gpu/drm/mediatek/mtk_drm_drv.c`: `mt6739_mtk_ddp_main` and
  `mediatek,mt6739-mmsys`.
- `drivers/gpu/drm/mediatek/mtk_disp_ovl.c`: `mediatek,mt6739-disp-ovl` with
  four layers.
- `drivers/pmdomain/mediatek/mtk-scpsys.c` + `mediatek,mt6739-power.h`: the
  `mm` SPM power domain (`DIS_PWR_CON`, status bit 3, top-AXI protect bit 1).
- `drivers/clk/mediatek/clk-mt6739-mm.c`: the mmsys gate bank
  (0x100/0x104/0x108) with `mm_sel` as a fixed placeholder parent until the
  real CLK_CFG_0 mux is modelled.
- `device/ktouch/i9/stock-msdc-overlay.dts`: the stock `scpsys`/`mmsys` nodes
  are re-pointed at the mainline drivers, and OVL0/RDMA0/COLOR0/CCORR0/AAL0/
  GAMMA0/DITHER0/mutex get the mainline compatibles, MM clock and `mm` power
  domain.  The board still boots and records microphone audio with this
  overlay.
