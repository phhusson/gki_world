# Archos 50f Helium Linux bringup

Board layer for the Archos 50f Helium (AC50FHE, MSM8909). The shared MSM8909
support - kernel patches, display, audio, modem, USB console and watchdog - is
in [`soc/qcom/msm8909`](../../../../soc/qcom/msm8909/README.md); this layer only
adds the board DTS, the board config fragment, the initramfs overlay, the
board-specific kernel patch and the bring-up evidence.

Base: `msm8916-mainline/linux`, branch `wip/msm8916/6.18-rc6`. `board.dts` is
copied into the patched kernel tree as
`arch/arm/boot/dts/qcom/qcom-msm8909-archos-ac50fhe.dts` (`patches/0003` adds
the DTB to the qcom Makefile). It describes CPU/memory from the SoC dtsi,
peripheral-mode USB (ci_hdrc + ULPI PHY), eMMC, keys, touch, sensors, display,
WiFi and PM8909 PWM, plus ramoops and a reserved marker page. The camera I2C
bus and DW9714 focus motor are enabled; capture is not yet.

## Board DTS and RPM

The board tree uses the PM8909 rails from `qcom-msm8909-pm8909.dtsi`, so the
USB PHY runs on the real `v1p8 = L7` / `v3p3 = L13`.

The APCS node keeps its `clocks`/`clock-names`: they feed the CPU mux/divider
used by cpufreq. The CPU scales over the full 200 MHz..1.094 GHz range:
GPLL0 serves 200/400/533/800 MHz and the A7PLL the higher OPPs. See the SoC
README's "CPU frequency scaling" section. `CONFIG_POWER_RESET_QCOM_PON` is
enabled by the SoC fragment.

## WiFi (WCN3620)

The WCNSS remoteproc, `WCNSS_CTRL` and `wcn36xx` are built in. The board
enables `&wcnss`, sets `&wcnss_iris` to `qcom,wcn3620`, and the initramfs ships
the stock WCNSS firmware (`wcnss.mdt`/`wcnss.b*` extracted from the dump's
`NON-HLOS.bin`) and `WCNSS_qcom_wlan_nv.bin` from `persist.img`. The firmware
blobs are not in git: build the initramfs with `AC50FHE_FW=/path/to/fw`, which
expects `non-hlos/image/wcnss.*` and `WCNSS_qcom_wlan_nv.bin` there.

The PM8909 RPM only accepts voltage corners 0..4; corner 5 (super turbo) makes
it stop answering and wedges every other RPM user. The SoC layer's
`soc/qcom/msm8909/linux/patches/0003` adds a dedicated `qcom,msm8909-rpmpd`
descriptor capped at corner 4 so the WCNSS power domain votes complete.

Verified:

```text
remoteproc remoteproc0: remote processor a204000.remoteproc is now up
qcom_wcnss_ctrl ...: WCNSS Version 1.5 1.2
wcn36xx: firmware WLAN version 'WCN v2.0 RadioPhy vUnknown with 19.2MHz XO'
wcn36xx: firmware API 1.5.1.2, 12 stations, 2 bssids
wlan0: <NO-CARRIER,BROADCAST,MULTICAST,UP> ... link/ether f0:9a:51:0b:fd:67
```

`wcn36xx` requires `local-mac-address`; the DT now carries the factory WLAN
MAC `f0:9a:51:0b:fd:67`, read from the modem via
`qmicli -d qrtr://0 --dms-get-mac-address=wlan` (modem NV#4678).  The QMI
`bt` response and `/persist/bluetooth/.bt_nv.bin` contain the raw
little-endian BD_ADDR bytes `68 fd 0b 51 9a f0`, i.e. factory address
`f0:9a:51:0b:fd:68` (confirmed by the stock `bt_config.conf`). The DT
`local-bd-address` property is LSB-first, so it stores those same bytes.
`wlan0` starts
rfkill-soft-blocked: in the rfkill sysfs ABI `state=0` means *blocked*, so use
`echo 0 > /sys/class/rfkill/rfkill0/soft` (or `state=1`) before bringing the
interface up.

A statically linked `iw` can be added to the initramfs with `IW=/path/to/iw`
(built against static libnl-3/libnl-genl-3); the Debian `iw` package in
`ARMV7_ROOT` (fetched by `fetch-armv7-root.sh`) also works. Verified scan:

```text
# echo 0 > /sys/class/rfkill/rfkill0/soft
# ip link set wlan0 up
# iw dev wlan0 scan
BSS ...
        freq: 2412.0
        signal: -38.00 dBm
        SSID: <access point>
```

For WPA2-PSK association, `fetch-armv7-root.sh` also installs
`wpa_supplicant`, `wpa_cli` and their libraries into `ARMV7_ROOT`. Put the
credentials outside the repository in `~/.config/gkiw/wifi.env`:

```sh
WIFI_SSID='...'
WIFI_PSK='...'
```

`build-initramfs.sh` reads that file and writes a mode-0600
`/etc/wpa_supplicant/wpa_supplicant.conf` with a hex SSID and a PBKDF2-hashed
PSK. At boot `init` runs `gkiw-wifi-up`, which unblocks the rfkill switch,
starts `wpa_supplicant` on `wlan0`, waits for association and runs DHCP. The
same mechanism works for any board with a `wlan0` driver once its initramfs
contains the WiFi runtime and the generated config. Verified on this unit:
WPA2-PSK association, DHCP lease and HTTP/HTTPS access through the AP.

Bluetooth runs on the same WCNSS; see below.

The WCNSS must **not** auto-boot at probe time on this kernel: doing so hangs
the boot inside `wait_for_device_probe` (the modem/WCNSS deferred probes never
settle). `&wcnss` carries `qcom,no-auto-boot` (patch `0013` adds the property
handling), and `initramfs/etc/gkiw/boot.sh` starts the remoteproc once
userspace is up. With that the WCNSS is up ~1.5 s later and reports
`WCNSS Version 1.5 1.2`. The iris supplies come from the stock mapping
(`vddxo=L7`, `vddrfa=L10`, `vddpa=L9`, `vdddig=L5`), otherwise the probe
defers forever.

## Bluetooth (WCN3620)

`btqcomsmd` bridges HCI over the WCNSS `APPS_RIVA_BT_ACL`/`CMD` rpmsg
channels. It is built in (`CONFIG_BT=y`, `CONFIG_BT_QCOMSMD=y`), and
`&wcnss_bt` carries the factory address `f0:9a:51:0b:fd:68` as LSB-first
bytes `[68 fd 0b 51 9a f0]` (the driver uses
`HCI_QUIRK_USE_BDADDR_PROPERTY`).

Once the WCNSS is up, `hci0` appears under `/sys/class/bluetooth`. The
initramfs ships `gkiw-bt` (raw HCI socket, no bluez needed):

```sh
gkiw-bt info        # controller version + BD address
gkiw-bt scan 8      # LE scan, prints advertising reports
```

Verified on this unit: `READ_LOCAL_VERSION` returns, `bd_addr` is the DT
placeholder, and an 8 s LE scan reports nearby advertisers (e.g.
`rssi=-58`). Classic (BR/EDR) inquiry is available too (`CONFIG_BT_BREDR=y`)
but bluez tools are not in the initramfs yet.

## Audio

Playback and capture use the direct mainline LPASS/codec path described in
[`soc/qcom/msm8909/README.md`](../../../../soc/qcom/msm8909/README.md). The
boot hook routes output to the loudspeaker or stereo headphones and capture
to the handset mic (AMIC1 -> ADC1 -> DEC1) or headset mic (AMIC2 -> ADC2 ->
DEC1) based on the MBHC jack input (`Archos 50f Helium Headset Jack`). Jack
detection needs the stock MBHC DT properties in the codec node
(`qcom,hphl-jack-type-normally-open`, `qcom,mbhc-vthreshold-low/high`), and
headset mic capture needs the board audio-routing entry `"AMIC2", "MIC BIAS
Internal2"`. The jack switch reports `headphone=1 microphone=0` for the test
headset, but its mic captures through AMIC2.

Q6 auto-starts normally (`gkiw-modem-up`). Its boot zeroes the LPASS sound
IOMUX registers, resets the LPASS digital codec registers (the codec regmap
now has no cache) and clears the LPASS PCNOC mport gate (re-asserted by
`lpass-cpu`); the machine driver also re-applies the IOMUX on each PCM
startup. The boot hook waits for Q6 to finish before setting mixer controls.
Playback and headset microphone capture both work with Q6 running.

## Modem (Q6)

The modem Q6 is a separate remoteproc (`4080000.remoteproc`) with the stock
`mba.mbn` + `modem.mdt`/`modem.b*` firmware. `gkiw-modem-up` (run by the boot
hook) serves its EFS through `rmtfs` on the `modemst1`/`modemst2`/`fsc`/`fsg`
partitions and starts the remoteproc. QMI is then available over QRTR: the
control service and all the QMI services are published on **QRTR node 0**
(`qmicli -d qrtr://0`, not node 1).

A freshly booted modem reports `shutting-down`; `gkiw-modem-scan` brings it
online and runs a NAS network scan. With no SIM the UIM reports
`no-atr-received` and the serving system is `not-registered-searching`, but
the modem still performs a full PLMN scan. Verified on this unit (France):

```text
Network [0]: MCC 208 MNC 1  RAT lte   (Orange)
Network [1]: MCC 208 MNC 15 RAT lte
Network [2]: MCC 208 MNC 10 RAT lte   (SFR)
Network [3]: MCC 208 MNC 20 RAT umts  (BYTEL)
...
Network scan result: success
```

The dynamic userspace (`qmicli`, `rmtfs`, `qrtr-lookup`) is an armhf Debian
runtime; build it with `global/harness/linux/fetch-armv7-root.sh` and pass
`ARMV7_ROOT=~/armhf-root` to the initramfs builder. The scan can take up to a
minute, so keep the host heartbeat running.

### Cellular data

Mobile data works through the QMI **DPM Open Port** trigger followed by QMI
over the `DATA5_CNTL` rpmsg channel (`/dev/rpmsg0`), with the bearer on the
BAM-DMUX raw-IP interface `wwan0`. Putting the APN in the per-user initramfs
overlay at `/etc/gkiw/modem-apn` (for example
`~/.config/gkiw/overlay/etc/gkiw/modem-apn`) makes the boot hook run
`gkiw-modem-data-up` in the background after audio setup. The script waits for
modem registration and PS attach, sends the DPM Open Port request, starts the
IPv4 call with `--wds-start-network`, reads `--wds-get-current-settings`, and
configures the `wwan0` address, gateway route and DNS. Keep `qmicli` 1.39.1 in
`ARMV7_ROOT` (build it with `global/harness/linux/build-qmicli.sh`) and, for
the device's stock baseband, enable `/etc/gkiw/use-device-fw` in the same
overlay. See [`soc/qcom/msm8909`](../../../../soc/qcom/msm8909/README.md) for
the details and the earlier failed SMD/SMSM attempts.

Verified on this unit with a roaming data-only LTE SIM (PLUS home network,
registered on Orange F): packet attach, IPv4 bearer, ICMP and HTTP/HTTPS over
`wwan0` all work, with the WDS modem packet counters incrementing.

## GNSS

The modem Q6 exposes the QMI Location service (`Location service (~ PDS v2)`,
QRTR port 50). `qmicli -d qrtr://0 --loc-get-nmea-types` returns
`gga, rmc, gsv, gsa, vtg, pqxfi`. The `gkiw-gnss` helper
(`global/harness/linux/gkiw-gnss.c`) opens `qrtr://0`, allocates a LOC client,
registers the NMEA event, connects the `nmea` signal, then starts the engine
(`LOC_START`, session 0, periodic fixes at 1 s):

```text
# gkiw-gnss
NMEA registered
LOC started
$GPVTG,,T,,M,,N,,K,N*2C
$GPGSA,A,1,,,,,,,,,,,,,,,*1E
$GPGGA,,,,,,0,,,,,,,,*66
$GPRMC,,V,,,,,,,,,,N*53
...
```

The sentences stream at 1 Hz. Indoors the GGA fix quality is 0 and RMC is
void, which is expected; the engine itself is running. Outdoors the engine
acquires satellites and produces a valid 3D fix (verified on this unit; see
*Outdoor fix* below). The helper needs the armhf `libqmi-glib`,
`libqrtr-glib` and `glib` development headers at build time.

`gkiw-gnss-screen` is the standalone on-screen GNSS monitor: it opens the same
LOC session, parses GGA/RMC/GSA/GSV, and renders fix status, latitude,
longitude, altitude, speed, course, satellite C/N0 bars and recent NMEA lines
on the MDP3 display. Build the initramfs with `QMI_SYSROOT` set to include it.
Adding `/etc/gkiw/gnss-auto` to the local overlay starts it automatically from
`boot.sh`. On images built with the local overlay marker
`/etc/gkiw/field-heartbeat`, the app also stamps `/gkiw-field-heartbeat`;
`init` then keeps the PMIC watchdog alive only while the app is running, so
the phone can be unplugged for an outdoor test. If the app exits or hangs, the
normal host-loss watchdog reset takes over.

### Time and AGPS assistance

The initramfs has no battery-backed wall clock (it starts at 1970) and the
stock modem NV advertises an expired factory XTRA database (validity
`2017-06-01`), so the engine cannot start with useful time/orbits. At boot
`gkiw-gnss-agps` (started from `boot.sh`) does:

1. `gkiw-ntp` — a small SNTP client that steps `CLOCK_REALTIME` from
   `time.cloudflare.com` / `time.google.com` / `pool.ntp.org`;
2. `qmicli --loc-inject-time` — injects the NTP-synced UTC time into QMI LOC;
3. downloads `http://xtrapath{1,2,3}.izatcloud.net/xtra3grc.bin` and injects
   the XTRA3 predicted orbits via `gkiw-gnss-xtra` (`Inject Predicted Orbits
   Data` 0x35, format XTRA, 1024-byte parts, waiting for the per-part QMI
   indication). Note that `xtrapath1`/`xtrapath3` were serving a legacy file
   that the modem rejects with indication status 3 (`Invalid Parameter`),
   while `xtrapath2` supplied the accepted file; the hook tries each server in
   turn.

On a fresh boot the hook logs `NTP` sync, the accepted XTRA server, and a
validity result around the current date (verified `2026-12-15T21:00:00Z,
valid for 168 hours`). It writes `/run/gkiw-agps-ready`; `boot.sh` waits up
to 30 s for that marker before starting `gkiw-gnss-screen`, and the hook
refreshes every 6 hours. Logs are in `/tmp/agps.log`. The injection helper
uses SNTP/libqmi from the armhf rootfs (`qmicli`, `libqmi-glib`).

`gkiw-gnss-screen` also registers LOC position-report, GNSS-satellite-info
and engine-state events and sets the NMEA trace mask to include GSV, so its
log shows `POSREP:`/`ENGSTATE:`/`SVINFO:` lines and the screen has an
`SV info: det/heard/track/best` panel.

### Outdoor fix (verified)

With valid NTP time and XTRA assistance, an indoor window test reported the
session `in-progress` but emitted no `GNSS_SV_INFO`/`GSV` indications and no
satellites in GSA/GGA. Taking the unit outdoors under a clear sky acquires
satellites and yields a valid 3D fix:

```text
$GPGGA,220818.00,4845.669331,N,00218.451212,E,1,07,1.2,59.2,M,48.0,M,,*54
$GPRMC,220818.00,A,4845.669331,N,00218.451212,E,0.0,76.7,161226,2.1,W,A*1C
$GPGSA,A,2,01,02,03,14,17,22,32,,,,,,1.5,1.2,0.9*3F
SVINFO: det=26 heard=14 track=12 best=32.7 G01:32 G02:15 G03:19 G14:20 \
        G17:17 G22:18 G32:14 R18:17 R16:22 R15:18 R01:13 ...
```

GGA quality `1` (autonomous 3D fix), seven GPS satellites in the solution
(G01/G02/G03/G14/G17/G22/G32), HDOP 1.2 / PDOP 1.5 / VDOP 0.9, altitude
59 m. The `SVINFO` panel tracks 14 satellites — seven GPS, four GLONASS
(R18/R16/R15/R01) and three more PRNs (213/223/228) — with best C/N0 around
33 dB-Hz.

This confirms the whole GNSS RF path works end to end: the WTR4905 GPS
front-end, the RFC card configuration (HWID 210), the external LNA enable
line and the antenna. The earlier "no signal" was purely the indoor
environment, not a hardware fault or a missing calibration/provisioning —
no EFS, RFC or `gnss_external_lna_state` change was needed to reach a fix.

## Wireless adb

`gkiw-adbd` supports a TCP listener (`gkiw-adbd --tcp`) in a separate process
from the USB FunctionFS adbd, so unplugging USB does not disturb a wireless
session. `boot.sh` supervises the TCP process. It stays idle unless:

* `adb -s <usb-serial> tcpip 5555` is run over USB (writes the requested port
  to `/run/adbd-tcp.port`, then `adb connect <phone-ip>:5555` works), or
* the local overlay marker `/etc/gkiw/adb-tcp` exists; its contents select the
  boot port (empty defaults to 5555).

`adb usb` disables the TCP listener. This is an unauthenticated root shell;
only run it on a trusted network.

## Storage and input

* **eMMC**: `&sdhc_1` (8-bit, HS200) on the PM8909 L5/L8 rails. The stock
  Android GPT is readable as `mmcblk0` with 29 partitions.
* **microSD**: `&sdhc_2` (4-bit) on the same PM8909 L8 (vmmc) / L5 (vqmmc)
  rails, card-detect on TLMM GPIO 38 (active high, pull-down). Linux
  registers the host and acquires the CD GPIO:

  ```text
  sdhci_msm 7864900.sdhci: Got CD GPIO
  mmc1: SDHCI controller on 7864900.sdhci [7864900.sdhci] using ADMA
  ```

  No card was available to verify enumeration; inserting one should create
  `mmcblk1`. If it is not detected, flip the `cd-gpios` polarity (the stock
  pinctrl pulls the pin down, so active-high is the current guess).
* **Keys**: PMIC `pwrkey` (power) and `resin` (volume down, `KEY_VOLUMEDOWN`),
  plus TLMM GPIO 90 as `gpio-keys` volume up (active low).
* **Touchscreen**: FocalTech FT6436 at I2C address `0x38` on **BLSP1 QUP5**
  (`0x78b9000`, GPIO 18/19), reset GPIO 12, IRQ GPIO 13, L17/L6 rails. The
  stock QRD DTS puts a second touch node on QUP3; this board is on QUP5.
  The mainline `edt-ft5x06` driver needs the `focaltech,ft6436` compatible
  (`patches/0001-touch-and-accel-ids.patch`) and probes it as `EP0110M09`.
  Raw touch coordinates are 720x1280, matching the panel (not the stock DT's
  480x854 logical range).  Touches below the display (`y >= 1280`) are the
  capacitive `MENU`/`HOME`/`BACK` key strip.  `gkiw-touch` finds the
  touchscreen evdev node, prints down/move/up events with coordinates and
  pressure, reports button contacts as keys, and draws a grid with live
  markers/trails plus a bottom key strip on the MDP3 display (`-n` for
  console-only, `-t N` to stop after N seconds, `-r WxH` to override the raw
  range; stop `gkiw-eglgears` first if it owns the display).
* **Accelerometer**: Bosch BMA222E (chip ID `0xf8`) at `0x18` on **BLSP1
  QUP1** (`0x78b5000`, GPIO 6/7), interrupt GPIO 96, L17/L6 rails. The
  `bma180` driver gets a BMA222E entry using the BMA250 register set
  (`patches/0001-touch-and-accel-ids.patch`).
* **Vibrator**: PM8909 QPNP vibrator on SPMI USID 1 at `0xc000`. Its registers
  match `qcom,pm8916-vib` (enable `0x46` bit 7, drive `0x41` bits 4:0,
  1200-3100 mV in 100 mV steps), so the existing `pm8xxx-vibrator` driver
  works after enabling `&pm8909_vib`. It exposes an input device named
  `pm8xxx_vib_ffmemless` with `FF_RUMBLE`; `gkiw-vib [seconds]` plays a
  rumble for hardware testing. `gkiw-vibtest` validates it without touching the
  phone: it sets the accelerometer bandwidth to 1 kHz, samples raw X/Y/Z while
  idle and while vibrating, and compares the AC RMS. Measured on this unit:
  idle total RMS 2.55 vs 122.15 while vibrating (47.9x), X/Y peak-to-peak
  248/256 LSB.

## ALS/proximity

The Epticore EM3071x at `0x24` on QUP1 is driven by an out-of-tree IIO module
in `global/drivers/iio/light/`, built like the other gki_world modules and
loaded by `initramfs/etc/gkiw/boot.sh`. It reports a 12-bit ALS count with a
nominal `raw * 10` lux, and the proximity value from register `0x08`. The
vendor enables proximity by setting `0xb0` in config register `0x01`; the
driver does that (PS-only mode) and re-enables ALS (`0x01 = 0xae`) after each
proximity read, which gives much stronger PS readings than the old combined
sequence. The proximity channel exposes `in_proximity_raw` and
`in_proximity_input` (0 = far, 1 = near). Measured on this unit: far raw 0, a
hand over the sensor rises to 40-160 in an alternating pattern, and ambient
light goes from raw 24 (~240 lux) to raw 851 with a lamp. The thresholds are
set to `epticore,prox_th_min = 30` / `prox_th_max = 60` to match this unit's
response; the stock 80/250 values never triggered here.

## Battery

The board provides a `simple-battery` profile derived from the stock
`qrd_skuc_4v2_2000mah` data (2000 mAh, 4.2 V max, 3.4 V cutoff, 100 mA
termination, 157 mOhm internal resistance) and its 25 C OCV table. Both power
blocks are enabled:

* `pm8909_bms` with `monitored-battery = <&battery>` and
  `power-supplies = <&pm8909_charger>` (the charger link makes the status
  switch to "Charging");
* `pm8909_charger` (`qcom,pm8916-lbc`) with `monitored-battery`, 4.2 V safe
  voltage and a 500 mA safe current — conservative because the mainline
  driver does not set the USB input limit and the phone is normally powered
  from a standard USB port (the stock value is 1440 mA);
* the USB controller and PHY take their extcon from the charger, not from the
  PMIC misc extcon (they share the VBUS IRQ).

The gauge and charger report through `/sys/class/power_supply/`:

```text
pm8916-bms-vm:      status Charging, health Good, capacity 59,
                    voltage_now 3850500
pm8916-lbc-chgr:    online 1, constant_charge_voltage_max 4200000,
                    constant_charge_current 450000
```

With the screen off the battery rose 3.767 V -> 3.845 V in 60 s while
charging; with the backlight at full brightness the system load exceeds the
500 mA port budget and the pack slowly discharges.

The device overlay runs a protection daemon (`initramfs/etc/gkiw/power.sh`,
started by the boot hook): after a 30 s startup delay (so the first blank
does not race the modem/WCNSS boot), when the gauge reports 30 % or less it
turns the backlight off, blanks `fb0` (which stops the MDP3/DSI video
pipeline) and pins the CPU to its lowest OPP
(`scaling_max_freq = scaling_min_freq`), keeping all three until the pack
recovers to 60 %. It then unblanks the fb, restores the saved brightness and
maximum frequency, logging both transitions to `/dev/kmsg` (visible in dmesg
and ramoops). The thresholds and startup delay are overridable with
`GKIW_POWER_LOW`/`GKIW_POWER_HIGH`/`GKIW_POWER_STARTUP`.

The daemon also cross-checks `voltage_now` against the board OCV table
(3.767 V low, 3.856 V high, overridable with `GKIW_POWER_LOW_MV`/
`GKIW_POWER_HIGH_MV`): the VM-BMS capacity estimate can get stuck at 100 %
while charging if the OCV register held a stale full-battery value. SoC
patch `0014` also clamps the charging OCV to the measured pack voltage so
the capacity itself tracks the real level.

CPU frequency scaling is described in the SoC README (200-800 MHz on GPLL0;
the A7PLL OPPs are disabled for now). `/proc/cpuinfo`'s BogoMIPS is calibrated
once at boot and does not follow the frequency; use
`/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq`.

## Display

The panel is an ILI9881C "haifei" 720p video-mode panel. LK selects the panel
by ID, so the live timing does not match the DTB's default `rm68191` entry:
720x1280, htotal 950, vtotal 1318, 67.796 MHz pixel clock (~54 Hz),
hspw/hbp/hfp 60/90/80 and vspw/vbp/vfp 4/18/16. The PM8909 LPG PWM backlight
is enabled, the MDP3 driver (SoC layer) shows the fbcon, and the panel's R/B
swap is handled by the driver's DSI `rgb_swap` write.

The MDP3 driver also takes over the DSI host, the 28 nm LP PLL and the
D-PHY on every pipe enable: it locks the 406.776 MHz VCO, reprograms the
lane timing and re-enables the burst RGB888 video link with Linux writes
instead of inheriting that state from LK. After the takeover the PLL status
reads `0x1`, the lanes are in HS and the fbcon keeps scanning on the panel.

The panel itself is also brought up from Linux. The board DTS describes the
reset line (TLMM GPIO 25), the 2.85 V VDD (PM8909 L17) and 1.8 V VDDIO
(PM8909 L6) rails, the reset timing and the stock 188-command ILI9881C
`dsi_lp_mode` init sequence. The driver enables the rails, idles the link in
command mode, pulses reset and replays the sequence over the DSI command
DMA, so a panel reset no longer needs LK's display init. The full register
evidence is in `../evidence/peripherals` and `../evidence/dsi-abl-state`.

## Camera

The camera control bus is BLSP1 QUP3 (`i2c@78b7000`, `i2c-1` in Linux,
GPIO29/30). The back module's VANA switch is GPIO92; there is no mainline
sensor driver to own the rail yet, so a gpio-hog drives it high at boot. The
VCM is a DW9714 at 7-bit address `0x0c`, powered from the PM8909 L8 rail
(shared with the SD card's vmmc). `gkiw-vcm <position> [hold_ms]` moves the
lens (0 = rest, 1023 = closest); `gkiw-vcm --sweep` cycles it. The tool uses
raw I2C because the dw9714 driver's V4L2 subdev is not exposed without a
bridge.

The stock ROM ships `libmmcamera_hi843_8909.so`,
`libactuator_dw9714_hi843_8909.so` and the `hi843_8909_zhengqiao` OTP
description, so the back sensor is expected to be an SK Hynix HI-843 at
7-bit `0x20`. It does not ACK at `0x20` on this unit, so the actual sensor
variant is still to be identified. Full capture additionally needs CAMSS
VFE 3.2 support.

## Suspend

The RTC alarm wake works from `s2idle`: set
`echo +20 > /sys/class/rtc/rtc0/wakealarm` and `echo mem > /sys/power/state`,
and `rtc-pm8xxx` wakes the SoC (`PM: suspend exit`, `suspend_stats/success`
increments) with the console and heartbeat coming back afterwards.

The ~20 s post-resume hard reset that used to follow was the APCS watchdog at
`0xb017000`, armed by U-Boot and never taken over by Linux; `/init` now
disarms it at boot.  The full analysis, the other eliminated causes and the
PMIC-watchdog safety-net test are in `soc/qcom/msm8909/README.md` under
"Suspend (s2idle)".

There is no `deep` state on this firmware: it reports no PSCI `SYSTEM_SUSPEND`
(`PSCIv65535.65518`), and the RPM `vlow`/`vmin` counters stay 0 across
`s2idle`, so the RPM/XO low-power path is not entered.  See the SoC README
for the RPM/SPM work that a real `deep` state would need.

## Build (ARMv7)

Merge the SoC and board fragments into the msm8916-mainline defconfig:

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- qcom_defconfig
./scripts/kconfig/merge_config.sh -m .config \
    $REPO/soc/qcom/msm8909/config.fragment \
    device/archos/ac50fhe/linux/config.fragment
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- olddefconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j16 zImage dtbs

# once, to get Module.symvers for the out-of-tree modules:
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules

BUSYBOX=/path/to/armhf-static-busybox CC=arm-linux-gnueabihf-gcc \
    KERNEL_DIR=$PWD/.bootloader/linux-msm8909 KARCH=arm \
    CROSS_COMPILE=arm-linux-gnueabihf- \
    AC50FHE_FW=$HOME/tmp/ac50fhe-fw GPU_FW=/usr/lib/firmware/qcom \
    INITRAMFS_OVERLAY=device/archos/ac50fhe/linux/initramfs \
    global/harness/linux/build-initramfs.sh /tmp/gkiw-acm-initramfs.cpio.gz
```

Wrap `zImage`, the DTB and the initramfs with the SoC image helper; it sets
the MSM8909 load addresses the second stage expects:

```sh
soc/qcom/msm8909/linux/mklinuximg.sh \
    zImage \
    arch/arm/boot/dts/qcom/qcom-msm8909-archos-ac50fhe.dtb \
    /tmp/gkiw-acm-initramfs.cpio.gz \
    /tmp/linux-boot.img
```

Then, from U-Boot fastboot (not stock LK; LK has no `oem pstore`):

```sh
fastboot boot /tmp/linux-boot.img
global/harness/2ndstage/host/gkiw-heartbeat /dev/ttyACM1 &
```

The initramfs exposes a root shell on `/dev/ttyACM0`. Keep the heartbeat
running or the phone resets; see the SoC layer's watchdog section.

## Evidence

`../evidence/peripherals` records the peripheral bring-up (display registers,
audio, sensors, modem, watchdog) and `../evidence/` the boot/2ndstage data.
