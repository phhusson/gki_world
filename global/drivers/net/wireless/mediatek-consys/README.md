# mediatek-consys Wi-Fi (`mt6739-wifi`)

Out-of-tree `cfg80211` driver for MediaTek Gen2 AHB CONSYS Wi-Fi
(`0x180f0000`, GIC SPI 234), split into:

- `mt6739-wifi.h` — register definitions, command/event IDs, `struct mt6739_wifi`
- `mt6739-wifi-hif.c` — HIF PIO transport, TX credit tracking, firmware/NVRAM loading, TX/RX, IRQ
- `mt6739-wifi-cfg80211.c` — 802.11a/b/g/n 2.4/5 GHz bands, `cfg80211_ops`, WoWLAN
- `mt6739-wifi-main.c` — `net_device_ops`, `force_5ghz` module param, sysfs, platform driver

Depends on `mt6739_consys_wifi_power()` exported by `mt6739-consys`.

## Build

```sh
make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD/global/drivers/net/wireless/mediatek-consys modules
```
