# Halo Micro HL7005 / HL7006 switch-mode battery charger

Out-of-tree Linux `power_supply` + OTG 5V VBUS `regulator` driver for the
I2C Halo Micro HL7005/HL7006 switch-mode single-cell battery charger
(`compatible = "halo,hl7005"`).

## Build

```sh
make -C /path/to/linux-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD modules
```
