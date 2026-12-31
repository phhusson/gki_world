# U8500 Open-Source Modem Daemons (`u8500-msa` + `u8500-copsd`)

Standalone, zero-Android-dependency C11 replacements for the proprietary 2012
Android userspace modem boot stack on Sony Xperia U (`kumquat`, ST25i, NovaThor
U8500 / DB8500) running mainline Linux (`6.18.y` with `u8500-shrm` and
`ux500-tee`).

## What Is Replaced

Previously, booting the U8500 cellular modem on mainline Linux required mounting
the stock Android `/system` partition read-only and running three proprietary
bionic binaries plus seven proprietary shared libraries and two helper shims:

| Legacy Proprietary Component | Replaced By |
|---|---|
| `/system/bin/msa` | `u8500-msa` (`u8500-msa.c`) |
| `/system/bin/tad` + `sock-exec` | Built-in read-only Sony Trim Area parser in `u8500-copsd` |
| Patched `/system/bin/copsdaemon` + `u8500-modem-data --patch-cops` | `u8500-copsd` (`u8500-copsd.c`) |
| `libtee.so`, `libcops.so`, `libta.so`, `libmiscta.so`, `libS1SL.so`, bionic `/system/lib` | Direct kernel ABI (`/dev/rpc`, `/dev/sec`, `/dev/tee`, `/dev/mmcblk0p2`) |

The only remaining binary blob is `cops_ta.ssw` (50,264 bytes), which is the
RSA-signed ISSW TrustZone Trusted Application executed in Secure World by the
SoC boot ROM bridge (`ux500-tee`). No `/system` mount and no eMMC writes are
required.

---

## 1. `u8500-msa` — Modem Storage Agent (`/dev/rpc`)

`u8500-msa` serves the modem's filesystem (typically a RAM copy of
`/dev/mmcblk0p6` `/modemfs`) over the SHRM RPC character device (`/dev/rpc`,
`L2_HEADER_RPC`) using the stateless NFSv2-like ST-Ericsson **FSA** (File System
Access) RPC protocol.

### Wire Format (Little-Endian, 32-bit Word Aligned)

- **Maximum packet size:** `0x20000` bytes (128 KiB), maximum payload `0x1FFF8`.
- **8-byte header (two LE `uint32_t` words):**
  - `word0 = (payload_words & 0x3FFFFF) | ((transaction & 0x3FF) << 22)`
  - `word1 = (procedure & 0xFFFF) | ((library & 0xFFFF) << 16)`
  - `library` is always `1`; `transaction` is echoed verbatim in the response.
- **Filenames (`fsa_filename`):** `uint32_t len` (`1..12`, no `'/'`) followed by
  `len` bytes padded to a 4-byte boundary with `0x01`.
- **File attributes (`fsa_fattr`, 24 bytes packed LE):**
  - `uint64_t size`
  - `uint32_t mode` (`st_mode & 0700`)
  - `uint32_t ctime_sec`
  - `uint32_t ctime_usec` (`0`)
  - `uint32_t type` (`0` = other, `1` = regular file, `2` = directory)
- **Set attributes (`fsa_sattr`, 20 bytes packed LE):**
  - `uint64_t size` (`0xFFFFFFFFFFFFFFFF` = ignore)
  - `uint32_t mode` (`0xFFFFFFFF` = ignore)
  - `uint32_t ctime_sec` (`0xFFFFFFFF` = ignore)
  - `uint32_t ctime_usec`
- **Status codes (`uint32_t`):**
  `0=FSA_OK`, `1=ERR_ACCESS`, `2=ERR_NOENT`, `3=ERR_IO`, `4=ERR_EXIST`,
  `5=ERR_NOTDIR`, `6=ERR_ISDIR`, `7=ERR_FBIG`, `8=ERR_NOSPC`,
  `9=ERR_NAMETOOLONG`, `10=ERR_NOTEMPTY`, `11=ERR_STALE`.

### Implemented Procedures (`0..13`)

| ID | Procedure | Request Payload | Response Payload (when `status == 0`) |
|---:|---|---|---|
| 0 | `PROC_NULL` | *(empty)* | *(empty)* |
| 1 | `PROC_GETATTR` | `handle` | `status`, `fattr` |
| 2 | `PROC_SETATTR` | `handle`, `sattr` | `status`, `fattr` |
| 3 | `PROC_ROOT` | *(empty)* | `status`, `handle`, `fattr` |
| 4 | `PROC_LOOKUP` | `dir_handle`, `filename` | `status`, `handle`, `fattr` |
| 5 | `PROC_READ` | `handle`, `u64 offset`, `u32 count` | `status`, `fattr`, `u32 len`, `data[len]`, `pad4` |
| 6 | `PROC_WRITE` | `handle`, `u64 offset`, `u32 len`, `data[len]` | `status`, `fattr` (atomic write via `.msa_write_atomic.file`) |
| 7 | `PROC_CREATE` | `dir_handle`, `filename`, `sattr` | `status`, `handle`, `fattr` |
| 8 | `PROC_REMOVE` | `dir_handle`, `filename` | `status` |
| 9 | `PROC_RENAME` | `from_dir`, `from_name`, `to_dir`, `to_name` | `status` |
| 10 | `PROC_MKDIR` | `dir_handle`, `filename`, `sattr` | `status`, `handle`, `fattr` |
| 11 | `PROC_RMDIR` | `dir_handle`, `filename` | `status` |
| 12 | `PROC_READDIR` | `dir_handle`, `u32 cookie`, `u32 count` (`>=24`) | `status`, `[u32 1, filename, u32 next_cookie]...`, `u32 0` (`COOKIE_LAST = 0xFFFFFFFF`) |
| 13 | `PROC_POWERCTRL` | `u32 restart` | *(empty)* |

---

## 2. `u8500-copsd` — COPS + Trim Area + ISSW TEE Daemon (`/dev/sec`, `/dev/tee0`, `/dev/mmcblk0p2`)

`u8500-copsd` bridges modem security IPC requests on `/dev/sec`
(`L2_HEADER_SECURITY`) to the signed `cops_ta.ssw` TrustZone TA via the mainline
Linux TEE subsystem driver (`drivers/tee/ux500`, `/dev/tee0`), injecting Sony
Trim Area radio band masks directly from `/dev/mmcblk0p2` without `tad`.

### Sony Trim Area Parser (Read-Only)

- Scans 128 KiB (`0x20000`) blocks on `/dev/mmcblk0p2` beginning with LE magic
  `0x3BF8E9C1`.
- Walks 16-byte unit headers `[u32 id, u32 size, u32 magic (0x3BF8E9C1), u32 flags]`
  starting at offset `0x0C` (advancing by `16 + ((size + 3) & ~3)`).
- Reads active (`flags == 0xFFFFFFFF`) unit **`0x09F7` (2551, 16 bytes)**
  containing `uint32_t gsm_bands` and `uint32_t wcdma_bands` (on Sony Xperia U
  ST25i: `GSM_BANDS = 0x0000000F`, `WCDMA_BANDS = 0x00000081`) and copies them
  into bytes `[8..23]` of `COPS_PARAMETER_ID_MODEM_DATA (0x1000)` in RAM.

### `COPS_DATA` TLV v2 Container & `cops_ta.ssw` TEE ABI

- Container header: `uint16_t version = 2`, `uint16_t reserved = 0`, followed by
  TLVs `[uint16_t param_id, uint16_t total_len, uint8_t value[total_len - 4]]`.
- `u8500-copsd` builds a clean 285-byte default `COPS_DATA` container in RAM
  (or optionally loads an existing `.csd` file via `-c`).
- `/dev/tee0` (`drivers/tee/ux500`, `TEE_IMPL_ID_UX500 = 5`):
  - Shared memory: allocated directly with `TEE_IOC_SHM_ALLOC` and `mmap()`
    (physically contiguous lowmem pages via `tee_dyn_shm_alloc_helper()`,
    zero-copy on invoke).
  - Open session: `TEE_IOC_OPEN_SESSION` with signed `cops_ta.ssw` in
    `params[0]` (`TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT`) and
    `TEE_UX500_SESS_FLAG_PACKED_LEN` in `params[1]`
    (`TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT`).
  - Invoke TA: `TEE_IOC_INVOKE` (`func = taf_id`) with 3 `MEMREF` parameters:
    - `params[0]` (`MEMREF_INPUT`): input TLV container holding `0xF002` = raw
      incoming SIPC request (`>= 40` bytes, LE `u16` length at bytes `[2..3]`).
    - `params[1]` (`MEMREF_INOUT`): `COPS_DATA` container (`b = cdata_len`,
      updated length returned in `params[1].b`).
    - `params[2]` (`MEMREF_INOUT`): output TLV container (`b = 4`, returned
      length in `params[2].b`); TLV `0xF002` payload is written directly back
      to `/dev/sec`.

### SIPC Message Type Dispatch Table

| SIPC `buf[0]` | `taf_id` | Service |
|---:|---:|---|
| `0x10` | `0` | `COPS_SERVICE_INIT` |
| `0x14` | `4` | `COPS_SERVICE_READ_MODEM_DATA` (reply `0x15`, 80 B) |
| `0x1A` | `5` | `COPS_SERVICE_GET_SEED` (reply `0x1B`, 48 B) |
| `0x1C` | `22` | `COPS_SERVICE_HANDLE_SIMDATA` |
| `0x31` | `29` | `COPS_SERVICE_VERIFY_IMSI` |
| *(+ 19 additional COPS SIPC types)* | *(full table in `u8500-copsd.c`)* | |

---

## Build & Usage

### Cross-Compile Static ARMv7 Binaries

```sh
make -C device/sony/kumquat/modem_daemons CC=arm-linux-gnueabihf-gcc STATIC=1
```

### Boot Modem on Device (Zero `/system` Mount, Zero eMMC Writes)

Copy `u8500-msa`, `u8500-copsd`, `u8500-modem-boot.sh`, and `cops_ta.ssw` to the
device (e.g., `/tmp` or `/usr/local/bin` + `/lib/firmware/tee/cops_ta.ssw`):

```sh
# Normal cellular mode (MCE_NORMAL = 0x00)
/tmp/u8500-modem-boot.sh --normal

# RF test / SDR mode (MCE_LOCAL = 0x01)
/tmp/u8500-modem-boot.sh --local
```

---

## Live Hardware Verification (Sony Xperia U ST25i, Linux `6.18.67`)

Verified across two clean cold reboots with `/system` completely unmounted and
zero proprietary daemons running:

1. **`MCE_NORMAL` boot:**
   - `u8500-msa`: 482 FSA RPC transactions (`ROOT`, `LOOKUP`, `GETATTR`, `READ`,
     `SETATTR`, and a 4,644-byte atomic `WRITE` to `/run/u8500-modem/modemfs/PERM/PLAIN/00020000`
     in RAM) with zero errors.
   - `u8500-copsd`: built 285-byte default `COPS_DATA` in RAM, read Trim Area
     unit `0x09F7` (`GSM_BANDS=0x0000000f`, `WCDMA_BANDS=0x00000081`), loaded
     `cops_ta.ssw`, and answered all 5 modem SIPC requests (`0x14 -> 0x15` 80 B,
     `0x1A -> 0x1B` 48 B).
   - PhoNet ISI (`dev=0x60`):
     - `PN_MODEM_INFO (0xC5)`: `MB10A_12w22_2_240812_2 / 24-08-12 / ste8500 / (c) Renesas Mobile`
       and 652-byte product profile table.
     - `PN_MODEM_MCE (0xC2)`: `02 07 00 00` (`RF_OFF`, ready).
     - `PN_MODEM_NETWORK (0xC8)`: `NET_MODEM_REG_STATUS_GET_RESP` (`status=0x00`).
2. **`MCE_LOCAL` boot (with `/system` unmounted):**
   - `u8500-msa`: 475 FSA RPC transactions, zero errors.
   - `u8500-copsd`: all 4 SIPC replies (`0x15` 80 B, `0x1B` 48 B) returned
     `rc=0` (`COPS_RC_OK`).
   - `PN_MODEM_MCE (0xC2)`: `02 07 01 01` (`MCE_LOCAL`, ready).
   - `modem_sdr sweep` confirmed live RF reception across Band 1
     (`2112.4–2130.4 MHz`, `-96.62 dBm` noise floor to `-64.95 dBm` active carriers).
