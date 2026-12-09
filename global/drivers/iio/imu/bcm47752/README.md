# BCM47752 GNSS/sensor hub driver

A mainline-style driver for the Broadcom BCM47752 sensor hub behind the
Exynos9820 SPI17 controller. It owns the whole stack in the kernel and exposes
only mainline interfaces:

- `spi_driver` with `brcm,bcm47752`, GPIO descriptors, regulator, IRQ;
- `request_firmware("brcm/bcm47752_beyond.bin")` and the ROM→APP upload;
- standard IIO channels (`in_accel_{x,y,z}_{raw,scale}`).

There is no `/dev/ttyBCM`, no `/dev/bbd_*` and no vendor `sec` class.

## Files

| File | Purpose |
|---|---|
| `bcm47752-spi.c` | probe, SSI framing, TX/RX work, IRQ |
| `bcm47752-tl.c` | TL CRC/escape, sequence, reliable channel, sync, RPC |
| `bcm47752-fw.c` | firmware header parse and ROM→APP upload |
| `bcm47752-ssp.c` | paced SSP command sequencer and sample parser |
| `bcm47752-iio.c` | IIO channels and scales |

## Firmware

`mkfirmware.py` converts the vendor `<Key=Value>` patch header (the blob in
`bbdpl/r_os/bbd_patch_file_beyond.h`) into the driver's binary format:

```sh
python3 mkfirmware.py path/to/bbd_patch_file_beyond.h bcm47752_beyond.bin
install -D -m 0644 bcm47752_beyond.bin /lib/firmware/brcm/bcm47752_beyond.bin
```

## Verified

On the SM-G970F (S10e), with the hub powered from LDO21M:

```text
ROM: asic 0x004775b0 rom 0x0004527c patch 0
APP: asic 0x004775b0 rom 0x00085166 patch 0
hub ready, firmware bcm_sensorhub_a1
in_accel_x_raw=213  in_accel_y_raw=-53  in_accel_z_raw=4035
in_accel_x_scale=0.002394
```

## Limits

- The board constants (AP type/revision, sensor positions, glass type,
  magnetometer matrix) are the S10e vendor values; they should move to DT
  properties (`brcm,acc-position`, `brcm,mag-array`, …) next.
- Only the accelerometer is added to the hub; gyro, magnetometer, pressure,
  light and proximity still need their add commands and parsers.
- No suspend/resume handling yet.
