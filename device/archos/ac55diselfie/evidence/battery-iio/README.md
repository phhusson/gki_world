# Battery/charger monitoring via QPNP VADC (IIO) — first voltage pass

PLAYBOOK §7 step 5: "voltage/current first; then charge control".  This is
the voltage + charger-input pass, with **no new driver code**: the mainline
`qcom-spmi-vadc` IIO driver (built in via the soc config fragment) binds the
VADC nodes the pm8937/pmi8950 dtsi already describe, and board.dts adds the
PM8937 battery-rail channels.

## Readings (iio-readings.txt, 2026-12-18 20:20, USB attached)

| channel | value | meaning |
|---|---|---|
| device0 `in_voltage7_input` (vph_pwr) | 4 373 628 uV | battery rail — matches the 2ndstage `battery-voltage` getvar (4268 mV earlier; rises toward CV while charging on USB) |
| device0 `in_voltage6_raw` (vbat_sns) | 24886 | raw code only — upstream's table is raw-only for VBAT_SNS (board-specific divider) |
| device1 `in_voltage0_input` (usbin) | 4 915 460 uV | USB input present (online) |
| device1 `in_voltage1_input` (dcin) | 153 920 uV | no DC input |
| device0 `in_temp8_input` | 36.2 °C | die temp |
| device1 `in_temp13_input` | 40.6 °C | charger temp |

## Notes

- VSYS (channel 0x07, "vph_pwr" on this board) is the battery rail through
  an internal /3 divider; the driver table default prescale is {1,3}, so the
  DT keeps `qcom,pre-scaling = <1 3>` explicit and the channel reports the
  rail voltage directly.  With `<1 1>` it reported 1.458 V (= rail/3), which
  is how the /3 path was confirmed.
- iio:device0 = PM8937 VADC, iio:device1 = PMI8950 VADC (probe order).
- The 2ndstage U-Boot already reports voltage/temp over fastboot
  (`gkiw-fastboot battery`); its drivers/power/pmi8950_battery.c reads the
  PMI8950 fuel-gauge SRAM — the reference for the current/SOC/charger-status
  pass (next step).
- Unplug behaviour (usbin -> 0, battery-only discharge) not yet tested: it
  needs a physical cable pull, which would also drop the control channel.