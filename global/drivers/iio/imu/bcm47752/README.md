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

in_accel_x/y/z   = 223 / -47 / 4026      scale 0.002394
in_anglvel_x/y/z = -293 / -762 / -238    scale 0.000000604
in_magn_x/y/z    = -750 / 723 / -2899    scale 0.000714
in_pressure_raw  = 4185711               scale 0.000024414 kPa
in_temp_raw      = 3386                  scale 0.010000
in_illuminance   = 95                    scale 1
in_proximity     = 255 (hub change flag)
```

All six sensors are added to the hub from one IIO device.  Board data comes
from DT: `brcm,ap-type`, `brcm,ap-rev`, `brcm,acc-position`,
`brcm,mag-position`, `brcm,glass-type` and `brcm,mag-array`.

## Limits

- Proximity is the hub's change flag (`0/1`, `255` until the first change);
  mapping the raw ADC against the near threshold is still to be added.
- No suspend/resume handling yet.
