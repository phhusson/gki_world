# Novatek NT36xxx SPI touchscreen driver

Out-of-tree Linux SPI touchscreen driver for Novatek NT36525 / NT36525B /
NT36672A controllers (`compatible = "novatek,nt36xxx-spi"`).

Uses `SPI_MODE_3`, optional active-low `reset-gpios`, deferred firmware
download (`request_firmware_direct()` with `hw_crc = 1` BLD/ILM/DLM CRC bank
support for NT36525B / NT36672A), and MT protocol B reporting.

Verified on Xiaomi Redmi 9A (`dandelion`, MT6765) with `spi3`
(`11013000.spi`, `PID=5941`, `novatek_ts_truly_fw.bin`, `mt-eint 0` Edge).

## Build

```sh
make -C /path/to/linux-build ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD modules
```
