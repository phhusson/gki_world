# ELAN EPL259x ambient light & proximity sensor

Out-of-tree Linux IIO ALS + proximity sensor driver for the I2C ELAN
EPL259x family (`compatible = "elan,epl259x"`).

## Build

```sh
make -C /path/to/linux-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD modules
```
