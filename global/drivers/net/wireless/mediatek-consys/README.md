# mediatek-consys Wi-Fi (`mt6739-wifi`, `mt6765-wifi`)

Out-of-tree `cfg80211` drivers for integrated MediaTek CONSYS Wi-Fi blocks.
The two hardware generations use separate transport backends (no unnecessary
abstraction over `cfg80211`):

## `mt6739-wifi` (Gen2 AHB HIF, `0x180f0000`, GIC SPI 234)
- `mt6739-wifi.h` — register definitions, command/event IDs, `struct mt6739_wifi`
- `mt6739-wifi-hif.c` — HIF `AP_DMA_HIF_0` (`0x11000080`) GDMA + PIO transport, TX credit tracking, firmware/NVRAM loading, TX/RX, IRQ
- `mt6739-wifi-cfg80211.c` — 802.11a/b/g/n 2.4/5 GHz bands, `cfg80211_ops`, WoWLAN
- `mt6739-wifi-main.c` — `net_device_ops`, `force_5ghz` module param, sysfs, platform driver

Depends on `mt6739_consys_wifi_power()` exported by `mt6739-consys`.

## `mt6765-wifi` (CONNAC1 WPDMA, `0x18000000`)
- `mt6765-wifi-main.c` — CONNAC1 power/reset/EMI/DCXO bring-up, WPDMA TX/RX rings, firmware patch/RAM load, `cfg80211_ops`, `net_device_ops`, WoWLAN

Self-contained; only requires `MT6765_POWER_DOMAIN_CONN` in the SoC `scpsys` driver.

## Build

```sh
make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD/global/drivers/net/wireless/mediatek-consys WIFI_MOD=mt6739-wifi modules

make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=$PWD/global/drivers/net/wireless/mediatek-consys WIFI_MOD=mt6765-wifi modules
```
