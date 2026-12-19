# mCube MC3413 / MC3433 3-axis accelerometer

Out-of-tree Linux IIO accelerometer driver for the I2C mCube MC34x3
family (`compatible = "mcube,mc34x3"`).

## Build

```sh
make -C /path/to/linux-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD modules
```
