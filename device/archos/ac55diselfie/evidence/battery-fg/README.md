# PMI8950 fuel gauge + charger status (power_supply) — second battery pass

PLAYBOOK §7.5 continued: after the VADC/IIO voltage pass
(`../battery-iio/`), the minimal out-of-tree driver `qcom-pmi8950-fg`
(device kernel patch 0002) exposes the PMI8950's hardware-ADC gauge
readings and charger status:

| property | reading | note |
|---|---|---|
| `battery/current_now` | -152 µA | ≈ 0 — battery near full, charge terminated |
| `battery/temp` | 30.4 °C | stable across boots; die temp (IIO) 36.4 °C |
| `battery/status` | Discharging | CHGR type bits = 0 (charge terminated) |
| `battery/technology` | Li-ion | |
| `usb/online` | 1 | USBIN source-det && !UV — matches `usbin` 4.90 V |

Battery **voltage** stays on the IIO side: `vph_pwr` reads 4.372 V here and
4.374 V in the earlier pass — matching the 2ndstage `battery` getvar
(4.268 V earlier, rising toward CV while charging on USB).

## Why voltage_now / capacity are NOT in the driver

The FG algorithm does not run without a programmed battery profile (the
stock kernel programs one through the same MEM_IF window — see the stock
DTB's `qcom,fg` / `qcom,battery-data` nodes), so the algorithm-derived
values are stale on this board.  Byte-level evidence (debug build):

- SRAM voltage word @0x5c0 = `2a a8 0f fe` — no byte pairing yields a
  plausible battery voltage (extracted 0.61 V against a 4.37 V rail).
- `MONOTONIC_SOC` register (0x40:0x09) = 247 — garbage.
- The hardware-ADC readings (current, temperature) ARE live and sane, and
  the IMA access sequences are correct.

The 2ndstage U-Boot hits the same wall: its FG voltage read fails the
2.5–5.2 V sanity check and silently falls back to the PM8937 VADC — which
is what `gkiw-fastboot battery` actually reports.  So the split (voltage
via VADC/IIO, current/temp/status via the FG driver) mirrors the proven
U-Boot behaviour.

## Future work (charge control)

- FG profile programming via MEM_IF (stock `fg-profile-data` blobs +
  parameters in the QRD DTB) would likely revive the SRAM voltage and SOC
  → `voltage_now`/`capacity` in the driver, and enable charge control
  (float voltage, termination, inhibit).
- `STATUS_FULL` detection (online && charge-terminated && high voltage).
- Battery thermal zone from `battery/temp`.