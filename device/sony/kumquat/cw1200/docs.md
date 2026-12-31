# ST-Ericsson CW1200 (Cut 2.2) Wi-Fi Architecture, Firmware & RF/PHY Reverse Engineering (Sony Xperia U / `kumquat`)

Hardware, Mask ROM, `wsm_22.bin` firmware, RF synthesizer, and baseband capture notes for the **ST-Ericsson CW1200 Cut 2.2** SDIO Wi-Fi IC (`0020:2280`, `cut2_id = "0.1220.053"`, `chip_id = 0x1600a037`) on Sony Xperia U (`kumquat`, ST25i).

All register addresses, formulas, and live hardware readings below were verified against:
- Stock Sony firmware `/system/etc/firmware/wsm_22.bin` (`97,824` bytes, build `WSM_A30.02.0395_PTA4W Jun 18 2012 10:13:51`).
- A bit-exact 128 KiB dump of the on-chip Mask ROM (`0xFFF00000..0xFFF1FFFF`, `"ROM CW1200_WSM_R21.00.0253"`) and live SDIO AHB MMIO reads captured on `BX9030V0CX` (`mmc1:0001:1`).

---

## 1. Core Architecture & Boot Handshake

| Property | Value |
| --- | --- |
| **ISA** | **ARMv5TE + Thumb-1** (little-endian), ARM926/946/968 class with CP15 (`0xFFF00018: mcr p15, 0, r2, c1, c0, 0`) |
| **Mask ROM** | `0xFFF00000..0xFFF1FFFF` (`128 KiB`, `"ROM CW1200_WSM_R21.00.0253"`) |
| **ITCM / Low Code SRAM** | `0x00000000..0x00007FFF` (`32 KiB`) |
| **DTCM / Data + Patch Jump Table** | `0x04000000..0x04006FFF` (`28 KiB`; `0x04000000..0x0400120B` = 1,155-entry ROM hook table) |
| **High SRAM** | `0xFFF20000..0xFFF27FFF` (`32 KiB`, firmware entry `0xFFF20000`) |
| **PAC Shared SRAM** | `0x09000000..0x0900FFFF` (`64 KiB`; download FIFO `0x09004000`, ctrl `0x0900FF80`, TX/RX descriptors `0x09009000..`) |
| **RX Packet Buffer SRAM** | `0x09400000..0x09407FFF` (`32 KiB`) |
| **Reference Clock (`kumquat`)** | **26 MHz TCXO** (`0x0AC8000C = 52000` [52 MHz], `0x0AC80010 = 2600` [26 MHz], DPLL `0x0EC4F121`) |
| **Firmware Signing / Encryption** | **None.** Completely unsigned and unencrypted `STE0` container protected only by a 32-bit additive checksum. |

### Reset Vector & ROM Downloader
- At reset (`0xFFF00000`), the Mask ROM reads `*(u32 *)0xFFF20000` and compares it against `0xEAFFFFFE` (ARM `b .`).
- When equal, the ROM stays in its SDIO/SPI host download loop reading chunks through PAC Shared SRAM (`0x09004000` FIFO, `0x0900FF80` control). Mainline `drivers/net/wireless/st/cw1200/fwio.c` writes `0xEAFFFFFE` to `0xFFF20000` before releasing CPU reset for exactly this reason.
- **SDIO AHB Read Quirk:** `ST90TDS_AHB_DPORT_REG_ID` prefetches **only 4 bytes (1 `u32` word)** per `ST90TDS_CONFIG_AHB_PRFETCH_BIT` pulse. Multi-word reads without re-pulsing prefetch return `0xFFFFFFFF` after bytes `0..3`. All SDIO transfers must also use DMA-coherent/kmalloc bounce buffers on `ste_dma40` (`CONFIG_VMAP_STACK=y`).

### ROM Patching Mechanism
- The Mask ROM executes almost all internal calls indirectly through a **1,155-entry function-pointer table** placed in DTCM (`0x04000000..0x0400120B`), initialized by `wsm_22.bin` segment 5.
- Every ROM module can therefore be selectively overridden at function granularity in ITCM (`0x00000000`) or High SRAM (`0xFFF20000`).
- **ROM modules identified by embedded source-file strings:** `irq.c`, `enc.c`, `hif.c`, `hi_msg.c`, `mib.c`, `wsmlmac.c`, `lmc.c`, `lmc_rx.c`, `mgt.c`, `mic.c`, `scheduler.c`, `pac_bab.c`, `pac_phy.c`, `tx_ptcs.c`, `pas.c`, `pas_rates.c`, `tx_beacon.c`, `phy_mgt.c`, `pwr.c`, `qos.c`, `rx_fifo.c`, `rx_handler.c`, `main.c`, `wsmbeaconfilter.c`, `syn_start.c`, `tx_enc_que_07.c`, `tx_wsm_req_01.c`, plus a built-in `CMD_LINE` debug monitor (`0xFFF1E76C`: `mem`, `fill`, `stop`, `wake`, `go`, `dumptr`, `dumpplat`).

---

## 2. `STE0` Firmware Container Format

`wsm_22.bin` (`97,824` bytes) uses a flat little-endian TLV stream starting with ASCII magic `"STE0"` and ending with a 32-bit additive checksum such that the 32-bit sum of every `u32` word in the file is `0` (`csum = (-sum32(file[:-4])) & 0xFFFFFFFF`; for `wsm_22.bin`, `csum = 0xbff40eb5`):

| Opcode | Name | Payload Layout | Action |
| --- | --- | --- | --- |
| `0` | `LOAD` | `u32 addr`, `u32 byte_len`, `u8 data[byte_len]` | Copy `data` to `addr` |
| `1` | `FILL` | `u32 addr`, `u32 value`, `u32 byte_len` | Zero/word-fill `[addr, addr + byte_len)` |
| `2` | `REGLIST` | `u32 byte_len`, `{ u32 addr, u32 value }[byte_len / 8]` | Write MMIO `(addr, value)` pairs |
| `4` | `EXEC` | `u32 entry_addr` (followed by trailing `u32 csum`) | Jump to `entry_addr` |

### `wsm_22.bin` Segment Table (15 segments, 0 trailing bytes)

| Seg | Opcode | Address | Length | Purpose |
| --- | --- | --- | --- | --- |
| 0 | `LOAD` | `0xFFF20000` | `0x663C` (26,172 B) | High SRAM patch code (`wsmlmac.c`, RF/PLL/IQ-cal patches) |
| 1 | `LOAD` | `0xFFF2663C` | `0x0080` (128 B) | Firmware build banner (`WSM_A30.02.0395_PTA4W Jun 18 2012 10:13:51`) |
| 2 | `LOAD` | `0xFFF266BC` | `0x186C` (6,252 B) | High SRAM data / constants |
| 3 | `FILL` | `0xFFF27F28` | `0x00D8` (216 B) | High SRAM BSS |
| 4 | `LOAD` | `0x00000000` | `0x7F74` (32,628 B) | ITCM hot patch code (`rx_handler.c`, `tx_ptcs.c`, `syn_scan.c`, synth/AuxADC) |
| 5 | `LOAD` | `0x04000000` | `0x120C` (4,620 B) | DTCM ROM patch jump table (1,155 `u32` function pointers) |
| 6 | `LOAD` | `0x0400120C` | `0x0228` (552 B) | DTCM initialized tables |
| 7 | `LOAD` | `0x04001434` | `0x5BBC` (23,484 B) | DTCM initialized globals & PHY/RF state (`0x040063E4`+) |
| 8 | `FILL` | `0x04006FF0` | `0x000C` (12 B) | DTCM tail BSS |
| 9 | `REGLIST` | — | `0x0148` (41 pairs) | Digital PHY init (`0x0AB8xxxx`, `0x0AB90008`, `0x0ABA8xxx`, `0x0ABB0xxx`) |
| 10 | `LOAD` | `0x0AB81000` | `0x0400` (1,024 B) | 802.11a/g/n OFDM/HT rate & MCS parameter LUT (`N_DBPS`/`N_CBPS`) |
| 11 | `LOAD` | `0x0AB88400` | `0x0330` (816 B) | OFDM frequency-domain MMSE channel smoothing matrix (bank 0, 204 `s16`) |
| 12 | `LOAD` | `0x0AB88800` | `0x0330` (816 B) | OFDM frequency-domain MMSE channel smoothing matrix (bank 1, 204 `s16`) |
| 13 | `LOAD` | `0x0AB88C00` | `0x0330` (816 B) | OFDM frequency-domain MMSE channel smoothing matrix (bank 2, 204 `s16`) |
| 14 | `EXEC` | `0xFFF20000` | — | Firmware entry point |

Because `STE0` has no cryptographic signature, custom bare-metal ARMv5TE/Thumb-1 firmware can be loaded and executed natively on the CW1200 ARM9 core over SDIO.

---

## 3. Complete Memory & Live-Probed MMIO Map

All 14 peripheral blocks responded over SDIO AHB on `BX9030V0CX` (`cfg=0x02005600`, `dpll=0x0EC4F121`, `ctrl=0x00003000`, `cut2_id="0.1220.053"`):

| Base Address | Size / Span | ROM / FW Modules | Live Probe Sample (`+0x00..`) | Subsystem |
| --- | --- | --- | --- | --- |
| `0x00000000` | 32 KB | `wsm_22` seg 4 | — | ITCM / Low Code SRAM |
| `0x04000000` | 28 KB | `wsm_22` segs 5–8 | — | DTCM / Data RAM + ROM patch jump table |
| `0x09000000` | 64 KB | `hif`, `rx_fifo`, `tx_ptcs` | Shared RAM | **PAC Shared SRAM** (download FIFO `0x4000`, ctrl `0xFF80`, descriptors `0x9000..`) |
| `0x09400000` | 32 KB | `rx_fifo.c` | — | **RX Packet Buffer SRAM** |
| `0x09C00000` | `..14FF` | `pac_bab`, `pac_phy`, `pas`, `qos`, `enc` | `8000ffd4 8000ffc4 8000ffb4 8000efe4` | **PAC 802.11 MAC Engine** (TX/RX queue rings, backoff, NAV/TSF) |
| `0x09C10000` | — | `enc.c`, `tx_ptcs.c` | — | **Hardware Crypto Engine** (WEP / TKIP / AES-CCMP) |
| `0x09C40000` | — | `mic.c` | — | **TKIP Michael MIC Accelerator** |
| `0x09C50000` | — | `enc.c`, `irq.c` | `0x00002009` | **PAC IRQ / IP Revision (`2009`)** |
| `0x09C60000` | `..01FF` | `tx_ptcs.c` | `+0x0c=0x7080 +0x10=0x54` | **TX PTCS Sequencer** |
| `0x0A880000` | — | `irq.c`, ROM boot | `+0x00=1 +0x08=0x10000000 +0x18=0x1600a037` | **System Ctrl / Chip ID (`0x1600a037`) / INTC** |
| `0x0A980000` | — | `irq.c`, `mib.c` | `0` (idle) | **Timer / Watchdog** |
| `0x0AA80000` | — | `irq.c`, `mib.c`, `phy_mgt.c` | `+0x18=0xbb +0x1c=0xb7b7b7b0` | **GPIO / BT Coex PTA / Aux Ctrl** |
| `0x0AB00000` | `+0x100/140` | `hif.c` | `0` | **Host Interface (SDIO / SPI HIF)** |
| **`0x0AB80000`** | `..8FFF` | `phy_mgt.c`, `wsm_22` segs 9–13 | `001e0fff 00000023 0000003f 00000018 ...` | **802.11b/g/n Baseband Digital PHY Modem + LUTs** |
| **`0x0AB90000`** | — | `wsm_22` seg 9 | `*0x0AB90008 = 0xa2909330` | **Digital PHY Sub-block** |
| **`0x0ABA2000`** | `..2100` | `phy_mgt.c` (`0xFFF145CC`) | — | **65-entry OFDM Subcarrier Weight Table** (`0x00ed00ed`) |
| **`0x0ABA8000`** | `..8574` | `phy_mgt.c`, `wsm_22` seg 9 | `*0x0ABA8040 = 0x00077bbd` | **OFDM / DSSS Front-End Demod Config** |
| **`0x0ABB0000`** | `..0078` | `wsm_22` seg 9 | `+0x08=0x26d +0x78=0x00480035` | **DFE / Modem Interface** |
| **`0x0ABB8000`** | `..86FF` | `phy_mgt.c`, `wsm_22` | `+0x04=0x20000004 +0x08=0x001f0044 +0x0c=0x00e40000 +0x1c=0x1ff` | **AFE / Baseband Sample Capture RAM (`0x0ABB81C4..0x0ABB82C0`) / IQ Cal / AuxADC** |
| **`0x0ABC0000`** | `..00FF` | `phy_mgt.c`, `wsm_22` | `0` (radio off) | **RF Transceiver & Fractional-N Channel PLL** |
| **`0x0ABC8000`** | `..807F` | `phy_mgt.c`, `pwr.c` | `+0x04=0x10c +0x08=0x1b8 +0x0c=1 +0x1c=1` | **RF Power / PA Ramp Table (`+0x4C..+0x70`) / LNA / PMU** |
| **`0x0ABD0000`** | — | `phy_mgt.c` | `+0x08=0x7` | **RF Aux / Mode / Sense Control** |
| **`0x0AC80000`** | `..00FF` | `irq.c`, `phy_mgt.c`, `pwr.c` | `+0x04=500 +0x0c=52000 +0x10=2600` | **Clock / DPLL / Low-Power Sleep Timer** |
| `0xFFF00000` | 128 KB | — | `"ROM CW1200_WSM_R21.00.0253"` | **On-Chip Mask ROM** |
| `0xFFF20000` | 32 KB | `wsm_22` segs 0–3 | Entry `0xFFF20000` | **High SRAM** |

---

## 4. RF Synthesizer & Fractional-N Channel PLL (`0x0ABC0000..0x0ABC00FF`)

Disassembled from ROM `phy_mgt.c` (`0xFFF14638`, `0xFFF14CBC`, `0xFFF16420`, `0xFFF16680`) and `wsm_22.bin` patches (`0xFFF24C34`, `0xFFF20728`, `0x00005DAC`).

### Band Architecture (Dual-Band Silicon, 2.4 GHz Front-End on Xperia U)
The CW1200 Mask ROM and RF transceiver registers natively support **both 2.4 GHz (`band = 0`) and 4.9/5 GHz (`band = 1`)**, controlled by the band byte at `phy_ctx + 0x02` (`0x040063E6`):
- **Channel-to-Frequency (`0xFFF14638`, returns `freq_kHz`):**
  - `band == 0` (2.4 GHz): `ch < 14` → `(2407 + 5 * ch) * 1000` kHz; `ch >= 14` → `2484000` kHz.
  - `band == 1` (4.9/5 GHz): `0xFFF16680` selects one of 6 base frequencies from `(ch >> 8) & 0xF` (`5000`, `4000`, `4890`, `4850`, `4937`, `4002` MHz), then returns `(base_MHz + 5 * (ch & 0xFF)) * 1000` kHz.
- `0xFFF14CBC` programs two distinct RF transceiver register profiles into `0x0ABC0000..0x0ABC0068` depending on `band == 1` vs `band == 0`. On Sony Xperia U (`kumquat`), the external RF switch/filter/antenna path is 2.4 GHz single-band, so only `band == 0` has an RF front-end path.

### Exact Fractional-N Divider Formula (`0x0ABC00B4`)
The PLL divider register is **`0x0ABC00B4`** (`0x0ABC0080 + 0x34`), packed as an **11-bit integer** + **21-bit fractional** word:

```c
*(u32 *)0x0ABC00B4 = (N_int << 21) | (N_frac & 0x1FFFFF);
```

- **Reference clock (`f_ref_eff`):** Computed in `0xFFF24C4E` from nominal TCXO `f_ref_kHz` (`26000` on `kumquat`) plus signed PPM trim `*(s16 *)0x04006424`:
  $$f_{\text{ref,eff}} = 1000 \cdot f_{\text{ref,kHz}} + \frac{\text{ppm\_trim} \cdot f_{\text{ref,kHz}}}{1000} \quad [\text{Hz}]$$
- **2.4 GHz (`band == 0`):** VCO runs at $2 f_{\text{RF}}$ (~4.8–5.0 GHz) against a $1.6 \times f_{\text{ref}}$ effective PFD ratio (`0xFFF16434`: `r6 = (f_ref << 4) / 10`; `0xFFF24C78`: `num = (u64)freq_kHz * 1250`, since $2000 / 1.6 = 1250$):
  $$N = N_{\text{int}} + \frac{N_{\text{frac}}}{2^{21}} = \frac{1250 \cdot f_{\text{RF,kHz}}}{f_{\text{ref,eff}}} = \frac{1.25 \cdot f_{\text{RF}}}{f_{\text{ref}}}$$
  - Example (Wi-Fi Ch 1, `2412 MHz`, `26 MHz` TCXO):
    $N = 1.25 \times 2412 / 26 = 115.96153846\ldots \Rightarrow$ `N_int = 115 (0x73)`, `N_frac = 2,016,492 (0x1EC4EC)`, **`0x0ABC00B4 = 0x0E7EC4EC`**.
  - **Step size:** $\Delta f = \frac{f_{\text{ref}}}{1.25 \cdot 2^{21}} \approx \mathbf{9.92\text{ Hz}}$ at `26 MHz` TCXO — arbitrary non-Wi-Fi frequencies (ISM 2.400–2.500 GHz, BLE, Zigbee, RC, 2.3/2.4 GHz amateur, up to VCO lock limits) can be programmed directly!
- **5 GHz (`band == 1`):** `0xFFF16450` omits the `×2` and `/1.6` factors:
  $$N = \frac{f_{\text{RF}}}{f_{\text{ref}}}$$
- **Fine frequency offset helper (`0x00005DAC`):** Reads `0x0ABC00B4`, adds a signed frequency offset (used during IQ calibration to shift LO slightly off-carrier), re-packs `(N_int << 21) | N_frac` into `0x0ABC00B4`, and triggers the PLL strobe.

### PLL Load & VCO Calibration Strobe (`0xFFF20728`)
Writing `0x0ABC00B4` alone does not retune the VCO; firmware immediately calls `0xFFF20728`:
1. Clear bit 13 (`0x2000`) of **`0x0ABC00B8`** (`0x0ABC0080 + 0x38`), wait `1 µs`.
2. Set bit 13 (`0x2000`) of **`0x0ABC00B8`**, wait `120 µs` (if settling flag `*(u8 *)0x0400649C != 0`).
3. Cut 2.2 2.4 GHz post-pulse (`band == 0`): clear bit 6 (`0x40`) of **`0x0ABC0084`** and bit 9 (`0x200`) of **`0x0ABC0050`**, wait `10 µs`, set both bits back, wait `10 µs`.

### Live-Measured VCO/PLL Lock Width & Status Readback (`BX9030V0CX`)
Probed directly over SDIO AHB (`cw1200_dump.ko`, receive-only, no firmware running, 26 MHz TCXO):

| Register | Live Meaning |
| --- | --- |
| `0x0ABC00C8[7:0]` | **8-bit VCO Capacitor Bank Code** (`0xFF` = max C / lowest freq, `0x00` = min C / highest freq) |
| `0x0ABC00C8[13:8]` | VCO coarse band / amplitude trim (`0x31`→`0x24` in 2.4 GHz, `0x45`→`0x34` in 5 GHz) |
| `0x0ABC00CC` | PLL lock status (`0x00000001` in 2.4 GHz, `0x00040004` in 5 GHz) |
| `0x0ABC00E8[31:16]` | **Hardware VCO Frequency Counter** (`f_RF ≈ cnt * 26/20` MHz in `band=0`; `cnt * 26/16` MHz in `band=1`) |
| `0x0ABC00E8[15:0]` | Adjacent binary-search cap-bank trial codes (`cap+1`, `cap`) |

- **2.4 GHz mode (`band = 0`, `0x0ABC00AC = 0x03FB30FB`, `0x0ABC00B0 = 0x0035723D`, `0x0ABC00B8 = 0x00202412`):**
  - Continuous VCO lock from **`2163 MHz`** (`cap=0xFF`, `cnt=0x0680`) to **`2753 MHz`** (`cap=0x00`, `cnt=0x0846`) — **`590 MHz` continuous span** (covers 2.2 GHz S-band, 2.3 GHz, 2.4 GHz ISM/Wi-Fi/BLE/Zigbee, and 2.5–2.7 GHz LTE).
- **5 GHz mode (`band = 1`, ROM `0xFFF147C4`: `0x0ABC00AC = 0x03FB71FB`, `0x0ABC00B0 = 0x0035823D`, `0x0ABC00B8 = 0x00202029`):**
  - Continuous VCO lock from **`4477 MHz`** (`cap=0xFF`, `cnt=0x0AC3`) to **`6359 MHz`** (`cap=0x00`, `cnt=0x0F49`) — **`1,882 MHz` continuous span** (covers 4.9 GHz, all 5 GHz Wi-Fi/FPV, and up to 6.35 GHz Wi-Fi 6E).
  - Note: Xperia U's `sdd_22.bin` leaves all 5 GHz calibration IEs (`0x43`, `0x45`, `0x47`) zeroed and the PCB has only a 2.4 GHz RF front-end/antenna path.

---

## 5. AFE Baseband Sample Capture Engine (`0x0ABB8180..0x0ABB82C0`) — SDR Primitive

Disassembled from ROM `phy_mgt.c` (`0xFFF14FC8`, `0xFFF15E18..0xFFF16034`) and `wsm_22.bin` (`0xFFF24584..0xFFF24BC4`).

The CW1200 AFE/DFE contains a **hardware 64-sample baseband capture RAM** used internally by the ROM and firmware for IQ imbalance and DC-offset calibration, where the ARM9 core captures 64 raw 12-bit signed samples directly from MMIO and runs a software 64-point DFT (`cos`/`sin` correlation at `0xFFF15E18`).

### Register Map (`0x0ABB8180..0x0ABB82C0`)

| Address | Offset | Function |
| --- | --- | --- |
| `0x0ABB81A0` | `+0x20` | Test/calibration bypass mode clear (`0xFFF165AE` writes `0` when enabling test mode) |
| `0x0ABB81A4` | `+0x24` | Calibration / test NCO control (`0xFFF14FC8`: `0x40 \| (val & 0x3F)` to enable, `0` to disable; `0x56` during IQ cal) |
| `0x0ABB81A8` | `+0x28` | **Capture input mux select** (saved/restored around cal; written `2` at `0xFFF24764`) |
| **`0x0ABB81AC`** | `+0x2C` | **Capture Control & Status Register** (see bitfields below) |
| **`0x0ABB81C4..0x0ABB82C0`** | `+0x44..+0x140` | **64 × 32-bit Hardware Sample Capture Buffer** (12-bit signed baseband samples, read by `0xFFF15FAC` & `0xFFF24644`) |

### `0x0ABB81AC` Bitfields
| Bits | Mask | Meaning |
| --- | --- | --- |
| `[7:0]` | `0x000000FF` | Capture decimation / sample step (`0xFFF247D8`, `0xFFF15E62`) |
| `8` | `0x00000100` | **START CAPTURE** strobe (`0xFFF15FD8` / `0xFFF24660`: write `cfg \| 0x100`) |
| `[14:13]` | `0x00006000` | Sample mode / channel select (`0xFFF15E44`: `((reg >> 13) & 3) + 1`) |
| `15` | `0x00008000` | **BUSY** status flag (`0xFFF15F9A` / `0xFFF24632`: poll until `0`) |
| `[21:16]` | `0x003F0000` | Capture length minus 1 (`0x3F` = **64 samples**, `0xFFF2481E`) |
| `[31:22]` | `0xFFC00000` | Synchronous block averaging count (`0` = single 64-sample snapshot, up to `1023` blocks; sample scaling shift computed at `0xFFF15E6C`) |

### Capture Sequence (`0xFFF15FD4` + `0xFFF15F7C` / `0xFFF2461A`)
1. Configure mux (`0x0ABB81A8`, bit 1 enables capture; live-tested `2`, `6`, `10`, `14` all update the buffer) and capture parameters in `0x0ABB81AC` (with bits `[21:16] = 0x3F` for 64 samples).
2. Trigger capture by writing `*(u32 *)0x0ABB81AC = cfg | 0x100` (e.g. `0x003F0100` for single-shot 64-sample snapshot).
3. Poll `*(u32 *)0x0ABB81AC & 0x8000` until clear.
4. Read 64 words from `0x0ABB81C4 + 4*i` (`i = 0..63`); live samples are **22-bit sign-extended two's complement** (`0x000000..0x3FFFFF`, i.e. 12-bit signed ADC samples before averaging shift: `v = (w & (1<<21)) ? w - (1<<22) : w`).

### Live-Verified RX ADC & Front-End Controls (`BX9030V0CX`)
- **`0x0ABB8004 = 0x00198600`** enables the AFE RX ADC clock/path.
- **RF FSM State Tables (`0x0ABC0034..0x0ABC0098`):** 4 parallel per-state banks (`Bank A: 0x34..0x4C`, `Bank B: 0x50..0x68`, `Bank C: 0x6C..0x80`, `Bank D: 0x84..0x98`) indexed by the hardware RF FSM (or forced to State 0 via `0x0ABC0004 |= 2`, `0x0ABC0008 = 0x8000`, `0x0ABC0028 = 0x09001F01`, `0x0ABD0000 = 0x4000`).
  - **`0x0ABC0050` bit 16 (`0x00010000`):** RX ADC mute/reset (`1` = exact `0` output, `0` = active RX ADC).
  - **`0x0ABC0050` bit 21 (`0x00200000`):** RX DC-offset servo (`0` = rails ADC to `+2031`/`-2032`, `1` = settles near `0`).
  - **`0x0ABC0034` bit 10 (`0x00000400`)** (and corresponding Bank A state entries `0x0ABC0038..0x0ABC004C`): **~18 dB RX gain step** (`0x1FFF`/`0x04FF` → `~10` LSB RMS; `0x00FF` → `~80` LSB RMS with the Sigma-Delta ADC's shaped quantization-noise hump clearly visible at 64-pt FFT bins 19–22).
- **Hardware I/Q DC Accumulator (`0x0ABB80F0`, ROM `0xFFF146A8`):** Write `(1 << (16 + log2_N)) | 0x9` to `0x0ABB80F0`, poll bit 4 (`0x10`) until set, then read 23-bit signed accumulators from `0x0ABB810C` (`I`) and `0x0ABB8110` (`Q`).
- **PAC RX Enable & Hardware RSSI / 11-Bin RPI Histogram (`0x09C00600` & `0x0ABC8000`, ROM `0xFFF0F86C` & `0xFFF14008..0xFFF14090`):**
  - Setting **`*(u32 *)0x09C00600 |= 1`** asserts `PAC RX_EN` (status bit 19 rises, `0x09C00600 = 0x000C0001`), advancing the RF FSM into RX mode and clocking the Digital PHY & RSSI engine.
  - **`0x0ABC8010`:** Instantaneous RSSI (poll bit 16 until clear, read `[7:0]`).
  - **`0x0ABC8014 / 0x0ABC8018 / 0x0ABC801C / 0x0ABC8020`:** Hardware averaged RSSI (`0x0ABC801C` = duration, `0x0ABC8014 = 1` start, poll `0x0ABC8018` bit 0, read `0x0ABC8020`).
  - **`0x0ABC8024 / 0x0ABC8028 / 0x0ABC802C` + `0x0ABC8074..0x0ABC809C`:** Hardware **11-bin 802.11k RPI/RSSI histogram** using the signed dBm bin thresholds at `0x0ABC8030..0x0ABC8070` (reset defaults `-87, -82, -77, -72, -67, -62, -57 dBm`, etc.).
- **Note on bare-AHB vs firmware-initialized RX:** Over bare AHB without loading the 80-entry RX AGC table (`0x0AB80400`/`0x0AB80800`) and full `sdd_22.bin` FEM switch setup (`IE 0xEA`/`0xEB` → `0x0AA80000`), short 64-sample (`~1.6 µs`) snapshots show live RX ADC + analog baseband noise (`~80` LSB RMS) without catching strong OTA Wi-Fi spikes. Also note that mainline Linux `cw1200_sdio_disconnect()` unsubscribes SDIO IRQs before calling `cw1200_core_release()`, which causes a hang/watchdog reboot if `cw1200_wlan_sdio` is unbound via sysfs.

### Related AFE Calibration & AuxADC Registers (`0x0ABB8000..0x0ABB86FF`)
- **TX / RX IQ & DC-Offset Compensation:**
  - `0x0ABB8068` and `0x0ABB80A8` (read at `0xFFF24746`/`0xFFF2474E`, written via `0xFFF15FF4`): packed dual 12-bit signed compensation pairs (`I` in `[11:0]`, `Q` in `[27:16]`).
  - `0x0ABB8600` (`0xFFF15060`): 12-step dual 9-bit compensation table (`[8:0]` and `[24:16]`).
- **AuxADC (VBAT, Die Temperature & TX Power Detector / TSSI):**
  - `0x0ABB800C` bits `[15:14]` select AuxADC channel (`0x3 << 14` = ch 3, `0x2 << 14` = ch 2 with `0x0ABC0084 |= 3 << 20`).
  - `0x0ABB82D8` (`0x0ABB82C0 + 0x18`): single-shot AuxADC readout (`0x00006BFC`, scaled by slope/offset at `0x0400642C`/`0x0400642E`; default VBAT `38000` = `3.800 V`).
  - `0x0ABB8440..0x0ABB844C`: 4 averaging/delay control registers (`0x001400C8` = settling delay `20`, averaging window `200`).
  - `0x0ABB8450` & `0x0ABB8454`: dual 20-bit hardware-averaged AuxADC accumulators (`0x00006C66`, `0x00006CAC`), done bit at `0x0ABB800C` bit 5.
  - `0x0ABB801C + 4*idx` and `0x0ABB8400 + 4*idx` (`0xFFF256C4`): TX closed-loop TSSI gain & reciprocal scale tables.

---

## 6. 802.11 Digital PHY Modem Registers (`0x0AB80000..0x0ABA8574`)

| Address | Function |
| --- | --- |
| `0x0AB80000..0x0AB80110` | Digital PHY core control & thresholds (initialized by `wsm_22.bin` seg 9 `REGLIST`, e.g. `+0x00 = 0x001E27FF`) |
| `0x0AB80068`, `0x0AB8006C` | Test/cal RX bypass parameters (`0xFFF16598`: `0x00000F4D` on 2.4 GHz, `0` on 5 GHz) |
| `0x0AB80400`, `0x0AB80800` | **80-entry RX AGC Gain Table** (`-85 dBm` to `-6 dBm` in 1 dB steps, built by `0xFFF14258` from a 22-entry LNA+PGA step table) |
| `0x0AB80C00..0x0AB80C54` | OFDM/DSSS RX timing & control (`0x0AB80C38` bits `[12:11]` = test/cal bypass mode; `0x0AB80C00` bit 0 = soft reset toggle at `0xFFF14524`) |
| `0x0AB81000` (1 KB) | **802.11a/g/n MCS / Rate Parameter LUT** (`N_DBPS` 26..260 [20 MHz] / 52..520 [40 MHz], `N_CBPS`, modulation, coding rate) |
| `0x0AB88020` | **CFO-to-SCO Ratio Register** (`0xFFF14550`): $-\lfloor \frac{f_s \cdot 2^{14}}{f_{\text{RF,MHz}}} \rfloor$ with $f_s = 20$ MHz (`band 0`) or $10$ MHz (`band 1`) |
| `0x0AB88400`, `0x0AB88800`, `0x0AB88C00` | 3 × 816 B symmetric `s16` MMSE OFDM frequency-domain channel smoothing matrices |
| `0x0ABA2000..0x0ABA2100` | 65-entry OFDM subcarrier weighting table (`0xFFF145CC`, filled with `0x00ED00ED`) |

---

## 7. SDR & Spectrum-Analysis Assessment (Receive-Only)

Compared with the CG2900 Cobra FM DSP (which streams continuous stereo I/Q over MSP3 I2S at `384 kS/s`), the CW1200 has a very different trade-off:

- **What CW1200 *can* do:**
  1. **Arbitrary ~10 Hz-step 2.4 GHz tuning:** Direct fractional-N programming of `0x0ABC00B4` + `0x0ABC00B8` bit 13 strobe (outside standard 802.11 channels: full 2.4 GHz ISM, BLE, Zigbee, RC, and whatever out-of-band VCO lock width the silicon tolerates).
  2. **Raw 12-bit 64-sample baseband snapshots:** Hardware capture RAM at `0x0ABB81C4..0x0ABB82C0` controlled by `0x0ABB81AC`, directly readable by either custom ARMv5TE firmware or over SDIO AHB.
  3. **On-chip unsigned ARMv5TE DSP:** Because `STE0` is unsigned and the CW1200 ARM9 has 32 KB ITCM + 28 KB DTCM + 32 KB High SRAM + 64 KB PAC Shared SRAM, a custom receive-only firmware can sweep `0x0ABC00B4`, trigger 64-sample captures, run 64-point FFTs on-chip, and push wideband 2.4 GHz waterfall / spectrum-analyzer frames over SDIO at hundreds of sweeps/second.
- **What CW1200 *cannot* easily do:**
  - There is **no continuous raw-ADC streaming DMA** to host RAM: `0x0ABB81C4..0x0ABB82C0` is a **64-sample snapshot buffer**, not a double-buffered continuous I/Q ring. Thus CW1200 is well-suited for **2.4 GHz wideband spectrum analysis, burst/energy hunting, and short baseband snapshots**, rather than continuous wideband I/Q recording.
  - **5 GHz passive scan check (Xperia U hardware):** A strictly passive (`IEEE80211_CHAN_NO_IR`) 5–6 GHz scan across 37 channels (`5170–6080 MHz`) with the stock `cw1200` driver completed cleanly (`err=0`, firmware capability `0x000B`), returning **0 APs** while a 2.4 GHz control scan returned 8 APs (up to `-48.0 dBm`), confirming the Xperia U board has no populated 5 GHz RF front-end/antenna path despite the silicon 5 GHz VCO locking across `4477–6359 MHz`.

---

## 8. Custom Unsigned `STE0` Wideband Spectrum Sweeper (`sweep/`)

Implemented and verified live on `BX9030V0CX` under `device/sony/kumquat/cw1200/sweep/`:

- **[sweep/sweep_fw.c](sweep/sweep_fw.c) + [sweep/sweep_fw.ld](sweep/sweep_fw.ld):** Freestanding ARMv5TE receive-only firmware (`~1.9 KiB`) linked at PAC Shared SRAM `0x0900C000`.
- **[sweep/mk_ste0.py](sweep/mk_ste0.py):** Patches stock `wsm_22.bin` at `0xFFF23C34` (called at the end of `0xFFF23A88` hardware/HIF init, just before entering the ROM scheduler loop `0xFFF0DFC4`) with an 8-byte Thumb-1→ARM32 trampoline (`ldr r0, [pc, #0]; bx r0; .word 0x0900C000`), appends `LOAD 0x0900C000` (`sweep_fw.bin`) and `LOAD 0x0900C800` (board `sdd_22.bin`), and recomputes the exact `-sum32` `STE0` checksum.
- **[sweep/kmod/cw1200_dump.c](sweep/kmod/cw1200_dump.c):** Standalone SDIO AHB/APB probe and ROM-bootloader `STE0` downloader (`/sys/kernel/debug/cw1200_dump/load_ste0`), cleanly resetting the ARM9 on `rmmod`.
- **[sweep/cw1200_sweep_view.py](sweep/cw1200_sweep_view.py):** Live host/on-device CLI configurator and ASCII spectrum viewer.

### Boot, Calibration & Retuning Notes
1. **HIF Mode Handoff:** `wsm_22.bin`'s early init (`0xFFF23A88`) waits for the host to clear `ST90TDS_CONFIG_ACCESS_MODE_BIT` (`BIT(10)`) before reaching `0xFFF23C34`. Pulsing `ACCESS_MODE = 0` for ~200 ms after `DOWNLOAD_SUCCESS` lets `sweep_entry()` start, after which `ACCESS_MODE = 1` can be restored permanently so the host reads/writes `0x09004000..0x09004FFF` via APB while the ARM9 sweeps at full speed.
2. **Full Multi-Section SDD & Stock PHY Init:** Calling `0xFFF19AF5(0x0900C800)` dispatches all SDD sections via DTCM handler table `0x0400140C` (Section 0 `0xFFF1DA31` TCXO/FEM, Section 1 `0xFFF1D951` MAC, Section 3 `0xFFF24223` Cut 2.2 PHY RX/RSSI calibration). Following it with `phy_init(2)` (`0xFFF23D89`) → `phy_wake()` (`0xFFF23D5D`) → `phy_resume()` (`0xFFF23E03`) initializes the 26 MHz refclk, 80-entry RX AGC table, IQ/DC calibration, and Cut 2.2 RF/PHY register lists.
3. **Clean AGC Retuning:** De-asserting `PAC RX_EN` (`0x09C00600 &= ~1`) around each `0x0ABC00B4` + `0xFFF20729()` PLL retune prevents the Digital PHY AGC from locking onto VCO unlock transients.
4. **Shared SRAM Layout (free after `STE0` `EXEC`):**
   - `0x09004000`: live `struct sweep_cfg` (`magic="CFG1"`, `start_mhz`, `step_mhz`, `n_bins`, `dwell_loops`, `flags`) — reconfigurable on the fly without reloading firmware.
   - `0x09004100`: `struct sweep_hdr` (`magic="SWP1"`, `stage=1..5`, `seq`, range, last `0x0ABC00C8`/`0x0ABC00E8`) followed by up to 140 × 24-byte `struct sweep_bin` entries (11-bin hardware RPI histogram `0x0ABC8074..0x0ABC809C` with thresholds `-92..-55 dBm`, instantaneous/averaged RSSI, 64-sample 12-bit RX ADC RMS, and VCO cap code).

### Live Hardware Results (`BX9030V0CX`)
- **2.4 GHz ISM (`2400–2486 MHz`, `2 MHz` step):**
  - Wi-Fi Ch 1 (`2402–2422 MHz`): avg up to `-71.6 dBm` (`2418 MHz`, `32.2% > -65 dBm`), peaks `> -55 dBm`, raw RX ADC bursts up to `480` LSB RMS (`2402 MHz`).
  - Quiet mid-band (`2428–2448 MHz`): drops to `-86.4 dBm` (`0.0% > -65 dBm` at `2442 MHz`).
  - Wi-Fi Ch 11 (`2452–2474 MHz`, centered at `2462 MHz`): avg up to `-59.7 dBm` / `83.5% > -65 dBm` (`2454–2456 MHz`), `-68.9` to `-71.5 dBm` across `2462–2468 MHz`, dropping back to `-85..-88 dBm` above `2476 MHz`.
- **Wideband `2170–2740 MHz` (`10 MHz` step, `580 MHz` span):**
  - `2170–2340 MHz`: flat `-94.0 dBm` noise floor (`bb = 5/6` LSB RMS).
  - `2400–2480 MHz`: live 2.4 GHz Wi-Fi/BLE (`-84.1` to `-72.9 dBm`).
  - `2580–2610 MHz`: flat `-93.9 dBm` guard band (`bb = 5/6`).
  - **`2620–2690 MHz` (3GPP LTE Band 7 Downlink):** rises cleanly from `-92.9 dBm` at `2620 MHz` to **`-74.9 dBm`** (`bb` up to `38/42` LSB RMS) across the entire 70 MHz downlink allocation, then drops sharply back to **`-94.0 dBm`** at `2700–2740 MHz`.

