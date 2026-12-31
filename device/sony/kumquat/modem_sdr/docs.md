# Sony Xperia U (kumquat / U8500) Cellular Modem RX-Only SDR

This directory documents the built-in cellular baseband RX I/Q capture interface
discovered inside the NovaThor U8500 modem firmware (`RFHAL.do` / `l1.out` /
`l23.out`) on the Sony Xperia U (`ST25i`, `kumquat`), and provides a standalone
ARMv7 C tool ([modem_sdr.c](modem_sdr.c)) that runs directly on the phone to
sweep cellular bands and decode live **4G LTE**, **5G NR (DSS / NSA or SA)**,
and **3G UMTS** neighbor base-station beacons — on a 2012 3G-only handset,
strictly **RX-only** and with **zero writes to eMMC**.

---

## 1. Safety & Operational Rules

- **Strictly RX-only:** Never send TX control sub-blocks (`0x0072`, `0x0074`,
  `0x0002`, `0x00F7`, or CW TX modes) over `PN_DSP_COMMON_TEST (0xEC)`.
  Only `C_TEST_ACTIVE_BAND_SET_REQ (0x11)`, `C_HAL_SB_WCDMA_RX_CONTROL (0x0073)`,
  `C_HAL_RF_TEST_INFO_REQ (0x2B)`, `C_TEST_SB_READ_RX_IQ_SAMPLES (0x00B8)`, and
  `C_HAL_RF_TEST_CONTROL_STOP_REQ (0x29)` are used.
- **Zero eMMC writes:** [boot-mce-local.sh](boot-mce-local.sh) mounts `/system`
  (`mmcblk0p10`) and `/modemfs` (`mmcblk0p6`) read-only, copies `/modemfs`, TA
  (`mmcblk0p2`), `mmcblk0boot0`, and `mmcblk0` headers into tmpfs (`/run/modem`
  and `/modemfs`), and flips only the RAM copy of `/modemfs/CONF/MCE/MCE.CFG`
  from `0x00` (`MCE_NORMAL`) to `0x01` (`MCE_LOCAL`).

---

## 2. Firmware Reverse-Engineering Findings

Dumping `/dev/mmcblk0p5` (8 MiB unencrypted ARM ELF, entry `0x06000000`) yields
three embedded modem modules:

| Embedded Module | Offset | Size | Notes |
|---|---:|---:|---|
| `l1.out` | `0x001837` | 1.3 MiB | Layer 1 DSP/ARM controller |
| `RFHAL.do` | `0x13e00b` | 2.3 MiB | **Unstripped ELF** with full `.symtab`, DWARF `.debug_info`, and `.debug_macinfo` |
| `l23.out` | `0x376667` | 3.6 MiB | Layer 2/3 stack including MCE boot config parser (`0x0f0f147c`) |

### 2.1 `MCE_LOCAL` Boot Switch

In `MCE_NORMAL` (`MCE.CFG = 0x00`), sending `C_HAL_RF_TEST_CONTROL_REQ (0x27)`
triggers an immediate `modem SW reset` because the modem is in normal `RF_OFF`
state. In `l23.out` (`0x0f0f147c`), MCE reads `/CONF/MCE/MCE.CFG` as a **single
raw binary byte**:

- `0x00` = `MCE_NORMAL`
- `0x01` = `MCE_LOCAL` (enables RFHAL factory/test RX commands on `0x64:0xEC`)

### 2.2 PhoNet / ISI Wire Protocol (`shrm0`, `dev=0x64`, `res=0xEC`)

All ISI payloads are big-endian, sent over `AF_PHONET` (`SOCK_DGRAM`, local
address `0x00` bound on `shrm0`) to `spn_dev = 0x64` (Modem L1),
`spn_resource = 0xEC` (`PN_DSP_COMMON_TEST`):

| Message | Msg ID | Sub-block | Wire Format / Notes |
|---|---:|---:|---|
| `C_TEST_ACTIVE_BAND_SET_REQ` | `0x11` | `0x001B` (len 8) | `[tid, 0x11, 0x00, 0x01, 0x00, 0x1B, 0x00, 0x08, band_mask_be32]` — WCDMA masks: B1=`0x00000001`, B2=`0x00000002`, B5=`0x00000010`, B8=`0x00000080` |
| `C_HAL_RF_TEST_CONTROL_REQ` | `0x27` | `0x0073` (len 20) | `C_HAL_SB_WCDMA_RX_CONTROL`: `band_mask_be32`, `dl_uarfcn_be16`, `afc_tbl_be16`, `manualAfc_be32`, `agc_mode_be16`, `rx_level_q88_be16` (signed Q8.8 dBm, e.g. `-75 dBm = 0xB500`) |
| `C_HAL_RF_TEST_INFO_REQ` | `0x2B` | — | `[tid, 0x2B, 0x00, 0x00]` -> reply `0x2C`, bytes `[4..5]` = signed Q8.8 dBm RSSI. Sentinel `0x0080` (`+0.50 dBm`) means measurement not yet updated; poll for ~10–30 ms after tune. |
| `C_TEST_TUNING_REQ` | `0x1D` | `0x00B8` (len 8) | `C_TEST_SB_READ_RX_IQ_SAMPLES`: `[tid, 0x1D, 0,0,0,0, 0,1, 0x00,0xB8, 0x00,0x08, sys_be16, is_new, rx_path]`. `sys=2` (WCDMA), `rx_path=1`: first call `is_new=1` captures 1,024 pairs (`wcdma_iq_samples_nbr = 1024`, `max_l1_iq_samples = 441` per ISI reply), followed by two `is_new=0` reads (`441 + 441 + 142 = 1024` pairs). Reply `0x1E` / `0x00B9` carries `sample_freq` at `[18..19]` (`0x2580` = `9600` kHz), `nbr_pairs` at `[26..27]`, and big-endian 12-bit signed left-aligned `(I, Q)` pairs starting at byte 28. |
| `C_HAL_RF_TEST_CONTROL_STOP_REQ` | `0x29` | — | `[tid, 0x29, 0x00, 0x00]` -> stops active RX (`rhtc_stop(1, 1)`). |

*(The GSM path `sys=1` + `0x0071` `C_HAL_SB_GSM_RX_CONTROL` also works on GSM
850/900/1800/1900, returning 312 pairs at `541.67 kS/s` — sufficient for GSM and
RSSI, but narrower than the 930 kHz LTE PSS/SSS core.)*

---

## 3. Verified Hardware Baseband Characteristics

Verified on live off-air captures on `BX9030V0CX`:

- **Sample rate:** **9.600000 MS/s** exact (`2.5 × 3.84 Mcps`, `5 × 1.92 MS/s`),
  independently confirmed by live LTE OFDM cyclic-prefix autocorrelation peaking
  at **`L = 640` samples** (`640 / 66.6667 µs = 9.600 MS/s`).
- **Sample format:** 12-bit signed left-aligned complex `(I, Q)` in `int16_t`.
- **Analog passband:** **~4.2 MHz** (-3 dB) with ~25 dB stopband rejection
  outside ±2.4 MHz (WCDMA channel filter — 4.5× wider than 930 kHz LTE PSS/SSS
  and 2.2× wider than 1.905 MHz 5G NR 15 kHz-SCS PSS/SSS).
- **Snapshot window:** **1,024 samples = 106.67 µs** per capture.
- **Pacing / Stability:** Adding `2.5 ms` pacing between snapshots avoids modem
  SW resets (>6,400 consecutive snapshots captured without a single reset) and
  prevents beat-aliasing with the 5 ms LTE / 20 ms 5G NR sync cadence.

### Band Overlap & Physical-Layer Capability

| Radio Tech | Supported Bands (U8500 RF) | Decodable from 106.67 µs Snapshots | Not Decodable (Why) |
|---|---|---|---|
| **4G LTE FDD** | **Band 1** (`2110–2170 MHz`), **Band 8** (`925–960 MHz`), *(B2/B5)* | **PSS (`N_ID_2`)**, **coherent partial-SSS (`N_ID_1`, `sf=0/5` -> full `PCI 0..503`)**, **EARFCN**, **RSSI**, **CFO/TCXO ppm**, **CRS `v_shift` (`PCI mod 6`)** | MIB/PBCH (285 µs × 40 ms), SIB1, MCC/MNC, eNB Cell ID (exceed 106.67 µs buffer) |
| **5G NR FR1 FDD** (15 kHz SCS) | **Band n1** (`2110–2170 MHz`), **Band n8** (`925–960 MHz`), *(n2/n5)* | **NR PSS (127-SC M-sequence, `N_ID_2`)** on 3GPP GSCN raster, **GSCN**, **RSSI**, **CFO**, **DSS pairing** with co-channel LTE; differential **NR SSS** (`PCI 0..1007`) when caught | **NSA (EN-DC) vs SA distinction** (lives in LTE SIB2 `upperLayerIndication-r15` / NR MIB `pdcch-ConfigSIB1` & SIB1, requiring >20 ms continuous capture); bands **n28 (700 MHz)** and **n78 (3.5 GHz)** are outside U8500 RF hardware |
| **3G UMTS/WCDMA** | **B1 / B8** *(B2/B5)* | 3.84 MHz non-OFDM spectral mask + 256-chip P-SCH Golay correlation | Full BCH/SIB decode |

#### Why Full LTE `PCI` (PSS + SSS) Fits Inside 106.67 µs

At 9.600 MS/s, one 15 kHz OFDM symbol is `640` samples (`66.67 µs`) with a
normal cyclic prefix of `45` samples (`4.69 µs`, total `685` samples = `71.35 µs`).
In LTE FDD, **SSS (symbol 5)** immediately precedes **PSS (symbol 6)**. Whenever
a 1,024-sample snapshot catches PSS starting at `pos ∈ [125..384]`, the
immediately preceding `pos - 45` samples (`80–339` samples = `12%–53%` of SSS)
sit inside the exact same snapshot. Using the 62-subcarrier complex channel
estimate `H(k)` recovered from the known Zadoff-Chu PSS, coherent matched
filtering of that partial SSS tail against all `168 × 2 = 336` `(N_ID_1, sf)`
hypotheses yields **4–7σ** identification of the full Physical Cell ID (`PCI = 3·N_ID_1 + N_ID_2`).

---

## 4. Building & Running Live on `kumquat`

```sh
# Cross-compile static ARMv7 binaries (no glibc version mismatch on target)
make CROSS_COMPILE=arm-linux-gnueabihf-

# Optional: host offline analyzer for saved raw IQ dumps
make modem_sdr_host
```

On the device (after booting mainline Linux with `u8500-shrm`):

```sh
# 1. Boot U8500 modem into RAM-only MCE_LOCAL (0x01)
/usr/local/bin/boot-mce-local.sh

# 2. Launch the fullscreen 480x854 Weston/Wayland live spectrum & neighbor UI
XDG_RUNTIME_DIR=/run/weston WAYLAND_DISPLAY=wayland-1 /usr/local/bin/modem_sdr_ui

# Or run the CLI tools directly:
modem_sdr sweep                       # fast RSSI sweep of B1 (2112-2167) & B8 (927-957)
modem_sdr scan --snaps 160            # full live LTE + 5G NR + UMTS neighbor scan
modem_sdr focus 1 2133.8 400          # deep-dive on a single frequency
modem_sdr capture 0x1 10737 -70 300 /tmp/b1_2147.bin
```

`modem_sdr_ui` ([modem_sdr_ui.c](modem_sdr_ui.c)) is a self-contained pure C11
Wayland `wl_shm` + `xdg_wm_base` + `wl_seat` (touchscreen/pointer) client that
speaks the Wayland Unix socket protocol directly (zero external runtime library
dependencies) and renders anti-aliased DejaVu typography via
[font_atlas.h](font_atlas.h) (generated by [gen_font_atlas.py](gen_font_atlas.py)).
It displays live Band 1/n1 and Band 8/n8 RF spectra with an animated scan
cursor, pinned carrier markers, real-time 5G NR (DSS) / 4G LTE / 3G neighbor
antenna cards, subtle AS3676 RGB lightbar status feedback, and bottom touch
controls (`ALL`, `B1 / n1`, `B8 / n8`, `RESCAN`).

---

## 5. Live On-Device Verification Results (`BX9030V0CX`)

Full live Band 1 / n1 + Band 8 / n8 scan executed directly on `BX9030V0CX`
(`modem_sdr scan --snaps 160` + `modem_sdr focus` follow-ups, zero modem resets
across >6,400 snapshots):

| Band | Block (MHz) | RAT | Center Freq | Channel | RSSI | Decoded **PCI** | Peak Corr / CP | TCXO CFO | Verification |
|---|---|---|---|---|---:|---|---:|---:|---|
| **B1** | `2110–2125` | **4G LTE** | `2117.80 MHz` | EARFCN `78` | `-79.6 dBm` | **`442`** (`N1=147, N2=1`) | `0.819` / `0.83` | `+6.0 kHz` (`+2.83 ppm`) | 2 independent PSS+SSS hits (`5.2σ`, `4.8σ`, `sf5`) |
| **B1** | `2125–2140` | **4G LTE** | `2132.70 MHz` | EARFCN `227` | `-70.8 dBm` | **`207`** (`N1=69, N2=0`) | `0.698` / `0.92` | `+6.0 kHz` (`+2.81 ppm`) | 2 independent PSS+SSS hits (`5.5σ`, `sf0+5`); **4G/5G DSS anchor** |
| **n1** | `2125–2140` | **5G NR (DSS / NSA or SA)** | `2133.75 MHz` | GSCN `5334` | `-70.8 dBm` | `N2=0` *(NR-PSS)* | **`0.950`** / **`0.97`** | `+7.0 kHz` (`+3.28 ppm`) | **7 independent 127-SC 5G NR PSS hits** across 3 runs (`+1.05 MHz` offset from EARFCN 227 -> live 4G/5G DSS) |
| **B1** | `2140–2155` | **4G LTE** | `2147.50 MHz` | EARFCN `375` | `-75.7 dBm` | **`465`** (`N1=155, N2=0`) | **`0.980`** / **`0.99`** | `+6.0..+6.5 kHz` (`+2.8..+3.0 ppm`) | 9+ independent PSS+SSS hits (up to **`7.0σ`**, `sf0+5`) + CRS `v_shift = 465 mod 6 = 3` confirmed across 55 sparse OFDM symbols |
| **B1** | `2155–2170` | **4G LTE** | `2162.40 MHz` | EARFCN `524` | `-70.0 dBm` | **`391`** (`N1=130, N2=1`) | `0.717` / `0.94` | `+6.0..+6.5 kHz` (`+2.8..+3.0 ppm`) | 4+ independent PSS+SSS hits (up to **`6.2σ`**) + CRS `v_shift = 391 mod 6 = 1` confirmed across 23 sparse OFDM symbols |
| **B8** | `928–932` | **3G UMTS / non-OFDM** | `930.00 MHz` | UARFCN `2950` | `-66.6 dBm` | — | 40 dB 3.9 MHz mask | — | 0/250 OFDM CP hits; clean 3.9 MHz WCDMA spectral plateau + P-SCH peak at `930.0 MHz` |
| **B8** | `940–950` | **4G LTE** | `945.00 MHz` | EARFCN `3650` | **`-59.1 dBm`** | **`465`** (`N1=155, N2=0`) | **`0.952`** / **`0.96`** | `+2.5 kHz` (`+2.65 ppm`) | 7 independent PSS hits + SSS **`5.8σ`** (`sf0`); same sector (`PCI 465`) as Band 1 EARFCN 375 |
| **B8** | `953–958` | **Non-OFDM (3G/2G)** | `955.00 MHz` | — | `-72.7 dBm` | — | 0/250 OFDM CP | — | Non-OFDM carrier |
