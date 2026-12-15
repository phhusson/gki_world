# Linux USB ACM shell

The first-boot evidence path is a USB ACM serial gadget, not ssh:

- no sshd, host keys or auth;
- no NetworkManager; optional WiFi is driven by wpa_supplicant/udhcpc;
- no root needed on the host beyond opening the USB device;
- the host can run commands as soon as `/dev/ttyACM0` appears.

It is a root shell in a development initramfs. Never ship it.

## Kernel side

The G12A Linux fragment enables:

```text
CONFIG_USB_GADGET=y
CONFIG_USB_CONFIGFS=y
CONFIG_USB_LIBCOMPOSITE=y
CONFIG_USB_CONFIGFS_ACM=y
CONFIG_USB_DWC2=y
CONFIG_USB_DWC2_DUAL_ROLE=y
```

`init.c` mounts configfs, creates a two-port ACM gadget, binds the first UDC,
starts the watchdog owner on `/dev/ttyGS1` and execs a busybox shell on
`/dev/ttyGS0`.  Host `/dev/ttyACM0` is the shell, `/dev/ttyACM1` the heartbeat.

## Watchdog backend

The owner prefers `/dev/watchdog`.  Boards whose loader arms a watchdog but
which have no Linux driver (the Exynos9820) can build `init.c` with the MMIO
fallback; it reloads the counter through `/dev/mem` instead:

```sh
CC=aarch64-none-linux-gnu-gcc \
CFLAGS=-DGKIW_WDT_MMIO_BASE=0x10050000UL \
    global/harness/linux/build-initramfs.sh
```

Only the watchdog page is mapped.  The second stage has already unmasked the
PMU reset gate, and the PMU page must not be mapped here: it is Device memory
in the kernel, and the Normal-NC `/dev/mem` alias faults with `SIGBUS`.

## Build

```sh
BUSYBOX=/path/to/aarch64-static-busybox \
    global/harness/linux/build-initramfs.sh
```

Some boards need a dynamic armv7 userspace for tools that are impractical to
build statically against glib (the MSM8909 modem uses `qmicli`/`rmtfs` over
QRTR). `fetch-armv7-root.sh` downloads a minimal Debian armhf runtime and
`ARMV7_ROOT` installs it (loader, libraries, `qmicli`, `rmtfs`,
`qrtr-lookup`):

```sh
global/harness/linux/fetch-armv7-root.sh          # -> ~/armhf-root
ARMV7_ROOT=~/armhf-root BUSYBOX=/path/to/busybox \
    global/harness/linux/build-initramfs.sh
```

That initramfs also ships `gkiw-modem-up` and `gkiw-modem-scan` (see the
MSM8909 board README for the QMI/QRTR details). It also includes
`wpa_supplicant` and `iw` for WiFi.

Local/secret files can be layered in without touching git:

- `~/.config/gkiw/overlay` (or `LOCAL_OVERLAY=/path`) is copied last over the
  rootfs.
- `~/.config/gkiw/wifi.env` (or `WIFI_ENV=/path`) defines `WIFI_SSID` and
  `WIFI_PSK`. When present, the builder generates
  `/etc/wpa_supplicant/wpa_supplicant.conf` directly (hex SSID, PBKDF2-hashed
  PSK, mode 0600) and `gkiw-wifi-up` runs `wpa_supplicant` plus DHCP on
  `wlan0` at boot.
- Put `/etc/gkiw/modem-apn` (and board-local flags such as
  `/etc/gkiw/use-device-fw`) in the local overlay to enable cellular data:
  the MSM8909 boot hook runs `gkiw-modem-data-up`, which sends the QMI DPM
  Open Port request, starts an IPv4 WDS call over `/dev/rpmsg0` and configures
  the BAM-DMUX `wwan0` bearer.
- With `QMI_SYSROOT` set, the initramfs also includes `gkiw-gnss`,
  `gkiw-gnss-screen`, `gkiw-gnss-xtra` and `gkiw-gnss-agps` (LIBQMI/LOC NMEA
  -> DRM display, SNTP time sync and XTRA predicted-orbits injection).
  Adding `/etc/gkiw/gnss-auto` to the local overlay starts the screen app from
  `boot.sh`; the boot hook first waits briefly for `/run/gkiw-agps-ready`.
  `gkiw-ntp` is built as a static helper and sets the wall clock from SNTP.
  Adding `/etc/gkiw/field-heartbeat` lets `init` honour the
  `/gkiw-field-heartbeat` stamp written while `gkiw-gnss-screen` is running,
  allowing an unplugged outdoor GNSS test; if the app stops, the normal
  watchdog reset still applies.
- Wireless adb: `gkiw-adbd --tcp [port]` runs the same shell/exec/sync engine
  over a TCP listener.  The board `boot.sh` keeps one running in the
  background; it stays idle until `adb -s <usb-serial> tcpip PORT` writes the
  port to `/run/adbd-tcp.port`, or `/etc/gkiw/adb-tcp` in the local overlay
  selects a boot port (empty file = 5555).  Then `adb connect <ip>:5555` works
  alongside or instead of USB; the TCP process is separate from the FunctionFS
  one, so unplugging USB does not tear down the wireless session.  `adb usb`
  disables the TCP listener.  Like USB adbd it is an unauthenticated root
  shell, so only enable it on a trusted network.

Pack it with a Linux `Image` and the dev DT as usual (see
`docs/bringup.md`). The resulting boot image is a development image; the
watchdog policy still applies.

## Use

```sh
global/harness/linux/gkiw-console
```

or:

```sh
socat - /dev/ttyACM0,raw,echo=0
```

Evidence that the kernel booted enough to be connectable:

```sh
uname -a
cat /proc/version
cat /proc/device-tree/compatible
dmesg
lsmod
```

The initramfs also carries `gkiw-touch`, a touchscreen test that auto-detects
the evdev touchscreen, logs multitouch contacts and draws a live grid/markers
on the display (`-n` console only, `-t N` timeout, `-r WxH` raw range
override).  Contacts below the configured raw screen range are reported as
capacitive MENU/HOME/BACK keys.

The initramfs also carries `gkiw-i2c`.  It can scan a bus or read/write one
device:

```sh
gkiw-i2c 3 scan 0x30 0x70
gkiw-i2c 3 0x36 0x00          # register read
gkiw-i2c 3 0x36 0x00 4        # four-byte register read
```

The shell answering is the gate. Until it does, the 60 s hardware watchdog armed
by the 2ndstage is the recovery path and Linux must not take over the watchdog.
Once the ACM shell is reliable, you can enable `MESON_WATCHDOG` and a petting
daemon if you want long interactive sessions; otherwise leave it off and let a
hung kernel reset.

## Limitations

- Development only: unauthenticated root shell.
- Requires a UDC and a peripheral-capable port; the G12A DWC2 port is used.
- The UART still carries early boot output; the ACM shell starts after the
  initramfs has mounted configfs.
