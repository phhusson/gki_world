# Charge control (PMI8950 SMBCHG + FG profile programming) — third battery pass

PLAYBOOK §7.5 continued: after the FG gauge pass (`../battery-fg/`), the
`qcom-pmi8950-fg` driver gained the SMBCHG charge-control registers and
FG battery-profile programming.  Kernel patch 0002 (regenerated) now
covers:

| sysfs (on `battery`) | register | note |
|---|---|---|
| `charge_enabled` (rw) | BATIF 0x12:0x42 bit1 | active low; **not** write-protected |
| `float_voltage_mv` (rw) | CHGR 0x10:0xF4 bits 5:0 | SEC_ACCESS-protected; 3600–4360 mV |
| `fastchg_current_ma` (rw) | CHGR 0x10:0xF2 bits 4:0 | SEC_ACCESS-protected; 32-entry table |
| `term_current_ma` (rw) | CHGR 0x10:0xF9 bits 2:0 | SEC_ACCESS-protected; 8-entry table |

`status` gained FULL (CHGR RT_STS 0x10: TCC-reached / inhibit) and
NOT_CHARGING (hold-off) states; the current/termination tables and the
float-voltage encoding are ported from the stock `qpnp-smbcharger`
driver (PMI8950 uses the "8994" tables).

## Findings

1. **SEC_ACCESS write protection.** FCC/VFLOAT/TCC writes were silently
   reverted (readback showed the old values) until the peripheral's
   SEC_ACCESS register (0x10:0xD0 = 0xA5) is written immediately before
   them — exactly the stock `smbchg_sec_masked_write` pattern. CMD_CHG
   (charge enable) is unprotected and worked without the unlock.

2. **The float-voltage field is 6 bits.** The stock "very high range"
   base of 0x4C is dead code: it aliases through the stock
   `VFLOAT_MASK = SMB_MASK(5, 0)`. On hardware, writing bit 6 reads back
   cleared (observed: wrote 0x4C for 4370 mV → read 0x0C = 3740 mV). The
   driver therefore rejects encodings ≥ 0x40 instead of silently
   corrupting them; the writable ceiling is 4360 mV (battery max is
   4350 mV per the stock profile).

3. **Bootloader policy: charging disabled.** Every boot starts with
   `charge_enabled=0` (EN_BAT_CHG set), float 4350 mV, FCC 1000 mA,
   iterm 250 mA, and the charger registers do **not** persist across AP
   reboots. This also solves the earlier mystery of `status=Discharging,
   charge type=0, current≈0` on a USB-connected, near-full battery: the
   charger was simply disabled, not "charge-terminated".

4. **Live charge current is not observable on a full battery.** With
   charging enabled and float raised to 4360 mV (10 mV above the 4350 mV
   spec, warned in dmesg), current stayed at ≈0: the battery rail reads
   4.371 V, i.e. above any battery-safe float target, so the charger
   correctly delivers nothing. The discharge direction (unplug → battery
   powers the board) is untestable by design: losing the host trips the
   watchdog. Register-level verification (write → readback) is therefore
   the proof; `write-tests.txt` shows every knob exercised and restored.

5. Bring-up note: the first build oopsed (`fg_charge_status` wrote a NULL
   status pointer from the usb psy's ONLINE read — caught in the 2ndstage
   pstore console, fixed the same session). The charger-state log line at
   probe made the bootloader policy visible immediately.

## State left on the device

Bootloader defaults restored: `charge_enabled=0 float=4350
fcc=1000 iterm=250`; board stable under the host-pet watchdog loop.

## Part 2: FG profile programming (voltage_now / capacity revived)

The driver now programs the stock **itech-3000mah** battery profile
(`qcom,profile-data`, 128 bytes, from the QRD DTB in the Archos OTA
boot.img) into the FG SRAM at probe and restarts the gauge algorithm on
it — the stock `qpnp-fg` profile-load + `fg_do_restart` sequence: stop
any in-progress restart, disable charging, write the blob word-by-word
through IMA (BYTE_EN + WR_DATA0..3, WR_DATA3 starting the transaction),
set the integrity bit @0x53C, arm `RESTART_GO|REDO_FIRST_ESTIMATE` with
`NO_OTP_PROF_RELOAD`, wait for FIRST_EST_DONE (SOC 0x40:0x10 bit5, 5 s
timeout), disarm, restore charging.  The FG SRAM does not survive
reboots, so this re-runs every boot (~150 ms) — the same policy as the
stock driver.

Results (`profile-readings.txt`), stable across two boots:

- `voltage_now` = **4.261 V** (raw 27926-27928 @ 152.588 µV/LSB)
- `capacity` = **96 %** (SOC shadow pair 0xf6/0xf6, stock scaling)
- current/temp unchanged (live ADCs), no programming errors

### The voltage offset correction

The earlier "stale garbage voltage" finding was an **offset error**, not
a missing profile: the gauge's voltage word lives at SRAM **0x5cc bytes
1-2** (stock `fg_data` map — the same 4-byte word as the current, whose
byte 3 this driver already read correctly).  The 2ndstage U-Boot driver
read **0x5c0** instead — a different word — so its sanity check failed
and it silently fell back to the PM8937 VADC; that is what `battery`
getvar reported.  With the correct offset the voltage is a live hardware
reading (the pre-programming debug word at 0x5cc already held 0x6d29 →
4.264 V), like current and temperature.

`capacity` reads the SOC peripheral's monotonic-SOC **shadow pair**
(0x40:0x09/0x0a must agree), scaled like the stock `get_prop_capacity`
(0 → 0 %, 0xff → 100 %, else ((msoc-1)·98)/253 + 1).  The stock driver
only trusts this register with a profile loaded — hence the programming
at probe.  Residual uncertainty: a single data point cannot A/B the
register against an unprogrammed gauge (the pre-programming single-byte
read was 247, which maps to the same 96 %); the programming sequence
itself ran clean (no IMA exceptions, FIRST_EST_DONE, integrity set), and
the value is consistent with the 4.26 V cell.

### Profile choice

The stock DTB carries two profiles (itech-3000mah, batt-id 100 kΩ;
ascent-3450mah, batt-id 60 kΩ); the stock kernel picks by measured battery
ID.  The Archos 55 Diamond Selfie ships a 3000 mAh cell, so itech-3000mah
is programmed; a wrong pick would only skew SOC estimates, not charge
safety (float/termination come from the CHGR registers).