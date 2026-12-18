# Goodix GT5668 touchscreen bring-up

The Archos 55 Diamond Selfie's motion sensors (accel/gyro/prox/ALS) hang off
the SSC/SLPI sensor island — closed QC firmware on the island's own I2C,
reporting to the AP over glink/SMD + QMI SNS, which mainline has no driver
for (see the AW2013 commit, 616eea1).  What the AP-side I2C buses actually
carry is this touchscreen (Goodix GT5668 @ 0x5d on blsp1_i2c3) and the AW2013
notification LED (@ 0x45 on blsp2_i2c1).

## Bring-up

- **Identified** by the initramfs `i2cscan` (0x5d ACKs on 78b7000 / i2c-1) and
  named by the stock QRD t401 DTB (`goodix,product-id = "5668"`,
  `goodix,name = "GT5668"`).
- **Driver**: mainline `goodix.c` listed gt5663/gt5688 but not this chip's
  "5668" product ID, so device patch `0003` adds `{ .id = "5668" } ->
  gt1x_chip_data` and the `goodix,gt5668` compatible.  GT5668 is a GT1x-family
  part (same config/checksum hooks as 5663/5688).
- **DT node** (board.dts, under `&blsp1_i2c3`): `compatible = "goodix,gt5668"`,
  `reg = <0x5d>`, INT on TLMM GPIO65, `AVDD28-supply = <&pm8937_l10>` (2.8 V
  analog), `VDDIO-supply = <&pm8937_l5>` (1.8 V I/O) — the stock t401
  vdd/vcc-i2c rails.  `reset-gpios`/`irq-gpios` are deliberately omitted: the
  driver reads the panel config from the chip and only pulls a config blob from
  disk when *both* gpios are present (which would need a goodix_5668_cfg.bin
  the initramfs does not carry).
- **Config**: `CONFIG_TOUCHSCREEN_GOODIX=y` — built-in, because this kernel
  image carries no modules (it was `=m` from defconfig).

## Verification (probe.log)

- dmesg: `Goodix-TS 1-005d: ID 5668, version: 0100` + `input: Goodix
  Capacitive TouchScreen as .../input0`.
- `/proc/bus/input/devices`: "Goodix Capacitive TouchScreen", multitouch
  (`EV=b`, ABS multitouch mask, `PROP=2` direct), handlers `kbd event0`.
- `/proc/interrupts`: `gt5668` on `msmgpio 65 Edge`; idle count 32, a manual
  touch raised it to **136** — touch detection confirmed at the IRQ level.

Both AP-side I2C devices are now bound: `1-005d` (goodix) and `2-0045`
(aw2013).