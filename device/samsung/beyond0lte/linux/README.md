# Samsung Galaxy S10e (beyond0lte) Linux bringup

Board layer for the SM-G970F (Exynos9820).  It takes the working S10+ port and
reduces it to a development image that reaches userspace over USB:

- mainline Linux `v7.2.0` at `1200d84f4c0a929a0780180d25063d93773be79c`;
- the 151-patch series from
  [`gangg111/S10Plus_Linux`](https://github.com/gangg111/S10Plus_Linux), branch
  `port-2026-09-28`;
- `board.dts` here, copied in as
  `arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dts` (also add
  `exynos9820-beyond0lte.dtb` to the exynos `Makefile`);
- the config in `config.fragment`, merged after the SoC fragment in
  [`soc/samsung/exynos9820/harness`](../../../../soc/samsung/exynos9820/harness/README.md).

The board tree describes only CPU/memory, the S-Boot framebuffer, the USB
DWC3/PHY pair, the serial console, pstore/ramoops and the reserved regions.
Panel and modem are still left to later work; touch, the PMICs, the sensor hub,
the vibrator, the embedded UFS storage, audio capture, the side keys
(volume/Bixby/power on `gpio-keys`) and Bluetooth are now up.

## Boot arguments

```text
console=tty0 earlycon keep_bootcon nokaslr clk_ignore_unused reserve-fimc= exynos_csis.otf=1
```

- `clk_ignore_unused`: without it, the late `clk_disable_unused` initcall
  wedges the board on this clock tree.
- `console=tty0` + `simpledrm`: S-Boot leaves the panel scanout running, so the
  boot console is the simple framebuffer at `0xca000000` (1080x2280, BGRX).

The boot image is header v2, base `0x80000000`, kernel `0x80200000`, ramdisk
`0x88000000`, DTB `0x89000000`, tags `0x80000100`.

## Memory and SMP

The S10e has 6 GiB, and all three DRAM windows must be in the board tree:
the two low windows and the two banks above 4 GiB (`0x8_80000000` and
`0x9_00000000`).  The top 30 MiB of the last bank is the EL2 firmware window
and must stay reserved with `no-map`.

Describing only the low 2 GiB still boots, but the page allocator then puts
its node and per-CPU data in a region that does not survive; the SMP kernel
crashes in the SLUB/page allocator (`__rmqueue_pcplist`) before userspace.
With the full map and the EL2 reservation, all eight cores come up:

```text
~ # nproc
8
~ # cat /sys/devices/system/cpu/online
0-7
~ # grep MemTotal /proc/meminfo
MemTotal:        5585732 kB
~ # dmesg | grep -E "smp:|SMP:"
smp: Brought up 1 node, 8 CPUs
SMP: Total of 8 processors activated.
```

The port's original SMP failure was different: the second stage loaded the
kernel image above 4 GiB, and the firmware wedged on `CPU_ON`.  This loader
loads the image at `0x80200000`, so that failure does not occur here.

## I2C

The four board I2C buses use the Exynos USI and HSI2C drivers already in the
port tree.  The board tree picks I2C mode on each USI parent and enables the
matching `hsi2c` child:

| Linux bus | Controller | Device |
|---|---|---|
| `i2c-0` | `104b0000.i2c` | S6SY761 touchscreen @ `0x48` |
| `i2c-1` | `109a0000.i2c` | CS35L40 amplifiers @ `0x40`, `0x41` |
| `i2c-2` | `15d50000.i2c` | S2DOS05 display PMIC @ `0x60` |
| `i2c-3` | `15d60000.i2c` | MAX77705 @ `0x66`, fuel gauge @ `0x36`, charger @ `0x69` |

`gkiw-i2c` from the initramfs can scan and probe them:

```sh
gkiw-i2c 3 scan 0x30 0x70
gkiw-i2c 3 0x36 0x00
```

The MAX77705 is up and gives live battery data:

```text
/sys/class/power_supply/max170xx_battery:
  VOLTAGE_NOW=4327500  CURRENT_NOW=-8125  CAPACITY=100
  CHARGE_FULL_DESIGN=3000000  CHARGE_FULL=2742000

/sys/class/power_supply/max77705-charger:
  STATUS=Full  ONLINE=1  VOLTAGE_MAX_DESIGN=4350000
  CONSTANT_CHARGE_CURRENT=2250000
```

The touchscreen is up.  The main PMIC is an S2MPS19 behind ACPM, not on an
I2C bus; the board tree describes only its two touch rails:

```text
tsp_io    = LDO19M  1.8 V   enabled
tsp_avdd  = LDO27M  3.0 V   enabled
```

With those rails on, `0x48` answers on `i2c-0` and the driver registers an
input device:

```text
input: s6sy761 as /devices/.../i2c-0/0-0048/input/input0
i2c-0 scan 0x40-0x50: 0x48
```

The two CS35L40 amplifiers bind at `0x40`/`0x41` as CS35L41 revision A0 once
the `hsi2c38` bus and their reset lines are described; they belong to the
audio card and are only used for playback.

The S2DOS05 display PMIC binds at `0x60` on `i2c-2` and registers its three
panel rails:

```text
panel_vddr   1.6 V   (buck)
panel_vdd3   1.8 V   (ldo1)
panel_vci    3.0 V   (ldo4)
```

They currently report `disabled`: `regulator-boot-on` only records the boot
state, and the panel/DSI driver will enable them when it takes over the
regulators.

## Sensor hub (BCM47752)

Every motion and environment sensor of the S10e sits behind the Cortex-M4
sensor hub of the BCM47752 GNSS receiver, the vendor's `BCM4773`, on USI16 in
PERIC1.  The board tree enables USI16 in SPI mode and the SPI master at
`0x10970000` (vendor `spi_17`), with a GPIO chip select and the vendor
handshake lines: `host-req` (GPA1-7, the hub's interrupt), `mcu-req`
(GPG4-1), `mcu-resp` (GPG4-2), `batch-wake` (GPA0-5), `shub-int` (GPA4-0) and
`gps-pwr-en`/nStdby (GPG0-2).  The hub core is LDO21M of the main PMIC,
`vdd_mcu_1p8`, kept `regulator-always-on`; after boot it reads
`vdd_mcu_1p8=enabled 1800000`.  Without that rail the hub never answers.

The board data is the **S10e** vendor tree's, not the S10+ one: `brcm,acc-position = <7>`,
`brcm,ap-type = <0>`, the S10e magnetometer matrix and thermistor tables.
The port's `tools/phone/hub-modul` out-of-tree module (`brcm_sensorhub.ko`)
matches `brcm,bcm47752`; the mainline `samsung,sensorhub-rinato/thermostat`
driver in `drivers/iio/common/ssp_sensors` is an older, different protocol and
does not bind here.  The userspace side is the port's `tools/phone/hubd`
daemon (Python 3).

Build the module against the same tree (the module needs `scripts/module.lds`,
so run `make modules_prepare` once), then put `brcm_sensorhub.ko`, `hubd.py`
and a Python 3 runtime in the initramfs:

```sh
cp vmlinux.symvers Module.symvers
make -C $LINUX ARCH=arm64 M=$HUBMOD W=1 KBUILD_EXTRA_SYMBOLS= modules
aarch64-none-linux-gnu-strip --strip-debug brcm_sensorhub.ko
insmod /lib/modules/brcm_sensorhub.ko
python3 /usr/local/lib/hubd/hubd.py --statystyki 5 &
sh /usr/local/lib/hubd/czujniki-wlacz.sh
```

Verified on the S10e (8 CPUs, heartbeat running):

```text
[SSPBBD]: Probe OK. ssp-host-req=665, irq=116
[SSP] acc-posi[7] mag-posi[7]  ap-type = 0  ap-rev = 26
hubd: patch bcm_sensorhub_a1: 486 rekordow, asic 0x004775b0, Crc 236 zgodne
hubd: patch wgrany: 486 RPC, 445094 B bloba w 0.9 s
hubd: ROM: asic 0x004775b0 rom 0x0004527c
hubd: APP: asic 0x004775b0 rom 0x00085166
hubd: hub gotowy po 1.2 s od startu
[SSP]: debug_work_func - Sensor state: 0x50f773f07f6bf
accel_3d: in_accel_x_raw=228 in_accel_y_raw=65 in_accel_z_raw=4027
          in_accel_scale=0.002394
```

`/sys/class/sensors/ssp_sensor/enable` accepts mask `513` (accelerometer +
light); the friendly `accel_3d` IIO device then reports live samples at
4096 counts per g.  The raw `accelerometer_sensor` device uses the vendor's
timestamp channel and has no direct `in_accel_*` attributes.

The initramfs with Python 3 is about 23 MiB, so the hub test image moves the
DTB to `0x90000000` (`--dtb_offset 0x10000000`) instead of `0x89000000`.

### Mainline-API driver

`global/drivers/iio/imu/bcm47752/` is a self-contained driver with no vendor
interfaces: SPI driver model, `request_firmware()` for the patch, and standard
IIO.  It uploads the same 486-record patch, starts the hub, and exposes one
standard IIO device with accelerometer, gyroscope, magnetometer, barometer,
temperature, ambient light and proximity channels.  The SSP command sequence
was captured from the working vendor driver with `SSP:DEBUG=1`; the commands
are paced one at a time because the hub ignores a burst.  Board data (AP
type/revision, positions, glass, magnetometer matrix) comes from DT.  It is
built out of tree by the repository `Kbuild`; the firmware is generated with
`mkfirmware.py`.

## Vibrator (MAX77705 haptic)

The linear resonant actuator is driven by the MAX77705 haptic block from PERIC0
PWM channel 1 on `gpp3-1`, with the `MOTOR_BOOST_EN` rail on `gpg1-7`.  The
mainline `max77693-haptic` driver already handles the MAX77705 type, and the
`maxim,max77705-haptic` MFD cell is enumerated from the PMIC node, so the board
tree only adds the `haptic` child (`haptic-supply`, `pwms`), the `vdd_motor`
fixed regulator, the PWM node and the two pin groups.

Validation with `gkiw-vibtest` while the BCM47752 accelerometer streams: idle
RMS 4.24 versus 11.50 while vibrating (2.7x) on the same three axes, and
`vdd_motor` reports a use count of 1 at 3300 mV for the length of the effect.

## Embedded storage (UFS)

The SoC tree already describes the UFS host (`13d60000.ufs`), its PHY
(`13d64000`), the two clocks and the reset/reference pins; the board only
enables `&ufs_0`.  The boot loader leaves the storage rail enabled (Android
boots from the same device), so no regulator is switched, and the driver's
optional `vdd-hba`/`vcc`/`vccq` supplies are left unnamed (the core assumes
them on).

Verified on the S10e: the link trains at `FAST series_B G_3 L_2` (HS-G3, two
lanes).  The device is a Samsung `KLUDG4U1EA-B0C1` of about 128 GB on
`13d60000.ufs/host0`, exposed as `/dev/sda` (249,888,768 sectors).  The stock
GPT is intact with 31 partitions, including the boot chain
(`bota0/1/2/3`, `dtb`, `dtbo`, `boot`, `recovery`, `vbmeta`), the identity and
misc partitions (`efs`, `steady`, `uhcfg`, `persistent`, `misc`, `keyrefuge`,
`keydata`) and `system`, `vendor`, `product`, `userdata`.  Block reads through
the layer work (the protective MBR reads as `0xee`).

## Audio and microphone

The ABOX (`18c50000.audio-controller`) is enabled and the `beyond-audio` card
binds two ports:

- UAIF1 to the two CS35L41 amplifiers (`0x40` bottom/right, `0x41`
  earpiece/left) on `i2c-1` (`hsi2c38`), 48 kHz I2S;
- UAIF0 to the CS47L93 codec on SPI2 (`usi1`/`spi_2`, chip select on
  `gpp0-7`), with the internal DMICs on IN3/IN4 and the headset jack on IN1.

The codec runs from LDO17M (1.8 V, always on) and LDO18M (1.2 V, switched
through ACPM), resets on `gpg1-0`, and takes its system clock from FLL1 locked
to the UAIF0 bit clock (there is no CMU_AUD/MCLK driver).  The codec's `aif1`
pin group is required, or it leaves its I2S pins idle and captures zeros.

Capture is verified on PCM `00-01` (`cs47l92-aif1`), 48 kHz stereo through the
ABOX WDMA2 path.  The codec leaves the AIF1TX mixers on `None`, so userspace
must select a source; `gkiw-mic-on` sets `AIF1TX1 Input 1 = IN3L` and
`AIF1TX2 Input 1 = IN4L` (the internal mics, the routing the vendor UCM uses).
A 30 s room capture:

```text
ch0: rms 60.5 peak 662
ch1: rms 52.2 peak 579
ch0: mean -41.0  min -662 max 169  zeros 0.07%  clipped 0.00%
tone 100Hz: 0.5  tone 1kHz: 0.0
```

i.e. broadband ambient/fan noise, no tone or hum, almost no silent samples and
different per channel.  For scale, the project's MT6739 board reports RMS 34.5
for ambient internal-mic capture.

The 3.5 mm jack is sensed by the codec's MICD: both JD pins feed the clamp
(clamp mode `JD1L_JD2L`, vendor `accdet` constants), insertion is classified by
the impedance measured on the mic contact through MICBIAS2A (below 1257 ohm is
headphones, otherwise a headset, whose remote button then reads in MICD level
mode).  The clamp override must stay off: setting it at the end of a measure
drives the clamp pin regardless of the plug and made the driver report a seated
plug as removed a fraction of a millisecond after reporting the insert.

Headphone playback is on HPOUT2 (HPOUT1 is not the jack on this board).  The
codec resets its mixer inputs to the noise generator and its DACs muted, so
nothing reaches the jack until `HPOUT2L/R Input 1` select AIF1RX1/2 and the
HPOUT2 digital switch unmutes; `beyond-audio` now sets those defaults at probe
through the kcontrols.  Verified with `gkiw-aplay 6 1000 segment` (left, right,
then both): correct stereo in the earbuds with no manual mixer setup.
`GKIW_APLAY_PCM=/dev/snd/pcmC0D1p` selects the codec playback PCM there.

Headset microphone capture is not proven: the one headset tried here reads a
3 ohm short on the mic contact and delivers no signal to IN1L or IN2L, which
fits an OMTP-wired plug (mic on the tip/L contact, sleeve grounded) in the
CTIA jack.  A CTIA headset still needs testing; internal DMIC capture above is
unaffected either way.

The speaker path was deliberately not exercised: the amplifiers are bound but
no playback stream is opened, and the per-board speaker-protection tuning is
not shipped, so they would run at their conservative gain.

## Bluetooth (BCM4375)

The Bluetooth half of the BCM4375 combo chip answers on the PERIC1 USI serial
port (`0x10840000`, `serial1`) and needs no PCIe.  The board describes the
three control lines: BT_EN (`gpm8-0`), BT_WAKE (`gpg2-0`) and HOST_WAKE
(`gpa2-3`, the `host-wakeup` interrupt).

The chip comes out of ROM (`BCM4362A2 000.017.017 build 0000`) and the host
loads the vendor patch, here `/vendor/firmware/bcm4375B1_murata.hcd`, installed
as `/lib/firmware/brcm/BCM.hcd` — the driver's fallback name, because `btbcm`
does not know BCM4375.  After the patch the controller reports
`BCM4375B1 Beyond 1RH Ant0 [Baseline: 0157]`.

Verified over the exclusive HCI user channel: HCI 5.0 (`hci_version 0x09`,
manufacturer Broadcom `0x000f`, `lmp_subver 0x1111`), BD address
`43:75:b1:00:1f:ac`, and an LE scan returns advertising reports.  The legacy
raw HCI channel does not deliver command events on this kernel, so `gkiw-bt`
takes the device down and uses `HCI_CHANNEL_USER` (`gkiw-bt down`, then
`gkiw-bt uscan 8`).  The firmware is a vendor blob on the `vendor` partition;
the initramfs carries a copy of it under `/lib/firmware/brcm/`.

## Wi-Fi (BCM4375 over PCIe0)

The Wi-Fi half of the **BCM4375** combo chip (`14e4:4475`, `BCM4375/5`) sits on
`pcie0` (`13ed0000.pcie`, 1 lane Gen1, driven by `CONFIG_PCIE_EXYNOS9820=y` and
`CONFIG_BRCMFMAC_PCIE=y`).  `board.dts` enables `&pcie0` with `WL_REG_ON`
(`gpg0-5`, `wlan_reg_on` fixed regulator with 100 ms startup delay).

The stock Murata 1RH B1 blobs from the `vendor` partition (`/dev/sda26`,
`/vendor/firmware/`) are installed in `/lib/firmware/brcm/`:

- `bcmdhd_sta.bin_b1` -> `/lib/firmware/brcm/brcmfmac4375-pcie.bin`
- `nvram.txt_1rh_es43_b1` -> `/lib/firmware/brcm/brcmfmac4375-pcie.txt`
- `bcmdhd_clm.blob` -> `/lib/firmware/brcm/brcmfmac4375-pcie.clm_blob`

Verified live on SM-G970F alongside `hci0` Bluetooth: PCIe Gen1 x1 link trains
cleanly, `brcmfmac` loads firmware `18.41.75 (B1 Network/rsdb)` with OTP MAC
`6c:c7:ec:b2:20:63` on `wlan0`, scans 2.4/5 GHz, associates over 5 GHz Wi-Fi 6
(WPA2-PSK CCMP, 864.7 Mbit/s PHY rate), obtains DHCP, pings gateway/1.1.1.1/DNS
with 0% loss, and sustains **354 Mbit/s (44.3 MB/s)** HTTP download.

## Front camera probe (S5K3J1)

The front camera is the Samsung **S5K3J1** at I2C `0x10` on the PERIC1 camera
bus `hsi2c@10880000` (hsi2c2, the vendor's `fimc-is-3j1@10` parent).  It is
*not* on `hsi2c@10890000`; that is a rear-camera bus.  Its MCLK1 is `gpc1-5`
(the CIS clock tree runs at 26 MHz) and its reset is `gpg2-5`.

The board brings up the pieces needed to probe the sensor without any camera
driver:

- the front bus `hsi2c2` (USI camera-2, mode register `0x1010`, pins
  `gpc0-4/5`) as `/dev/i2c-5`, with the MCLK1 pinmux;
- the reset line as the sensor's `reset-gpios` (`gpg2-5`, high = release);
- the camera-PMIC bus `hsi2c24` (USI10, mode `0x1038`, pins `gpp6-0/1`) as
  `/dev/i2c-4`.

USI10 is a **full** USI block, not an I2C-only one.  Its I2C mode is selected
through the primary `usi_10` register at `0x1038`, the same way the working
touchscreen bus (`usi3`) selects I2C through `0x101c`.  The I2C-only camera
blocks instead use their `_i2c` registers (`0x1010`/`0x1014`); USI10's
companion register is `0x103c`.  USI10 is also clocked from the USI core gates
(`CLK_GOUT_PERIC1_USI10_USI_*`), matching the vendor.

The sensor rails are on a separate **S2MPB02** camera PMIC at `0x59`, not the
main PMIC.  There is no mainline S2MPB02 driver, so the rails are written
directly; the vendor order is:

```text
VDDAF_2.8V_VT  LDO16  reg 0x2d = 0xd8  (2.80 V)
VDDA_2.95V_VT  LDO13  reg 0x2a = 0xde  (2.95 V)
VDDIO_1.8V_VT  LDO6   reg 0x23 = 0xb0  (1.80 V)
VDDD_1.05V_VT  LDO5   reg 0x22 = 0xa4  (1.05 V)
then reset high and MCLK 26 MHz
```

The vendor additionally enables a 26 MHz CIS clock (`CIS_CLK1`, an
ACPM-managed virtual clock on this SoC).  Mainline only muxes the MCLK pad;
the ID probe succeeds without a mainline CIS clock driver.

`gkiw-cam.sh` performs this sequence (rails, reset, ID read) on the running
phone; the rails are already up when the `s2mpb02` module has loaded.

The `s2mpb02` out-of-tree module (`global/drivers/mfd/s2mpb02/`) registers
the same five rails with the regulator framework from the DT node under
`hsi2c24`.  The board boot hook
(`harness/overlay/etc/gkiw/boot.sh`) insmods it, so a normal boot leaves the
rails enabled and `gkiw-cam.sh` only has to toggle reset and read the ID.

The `s5k3j1` subdev (`global/drivers/media/i2c/s5k3j1/`) powers the sensor,
checks the ID, loads the vendor Global + 3648x2736@30 setfiles, and streams
the RAW10 mode on command (`echo 1 > .../stream`).  Its MCLK is
`&cmu_top CLK_DOUT_CMU_CIS_CLK1` (26 MHz); the driver enables it with the
rails.  The camera bus runs at 1 MHz with the external pull-ups.  The same
boot hook loads it; `gkiw-cam.sh` power-cycles the sensor and reads `chip_id`.

The vendor's 200-word firmware burst at `0x6F12` is a single 400-byte TX.
The mainline hsi2c driver never primed its TX FIFO, so that transfer
stalled.  The patch `i2c-exynos5-long-tx.patch` (in this directory) makes
long writes poll the FIFO like the vendor driver; the sensor then receives
the patch as one contiguous transfer and streams.

### Capture stack: CSIS2

The front sensor is on **CSIS2**, not CSIS0: the vendor front module
(`id = 1`) uses `csi_ch = 2`.  The receiver is `csi@17050000` (v5.2.0,
`0x05020000`), its D-PHY is the `m0s4s4s4-mod` block at `0x19162300`
(PMU isolation `0x730` bit 0, ISPPRE reset bit 1), and its VCDMA is at
`0x170c0000` / `0x170c0400`.  The board DT links the S5K3J1 endpoint to
`csis2`.

The out-of-tree `exynos-csis` module
(`global/drivers/media/platform/exynos-csis/`) powers `PD_ISPPRE`, brings
the D-PHY out of isolation/reset, programs the CSIS for 4-lane RAW10 and
drives the VCDMA into a contiguous buffer.  It registers a sink/source V4L2
subdev and exposes `stream`, `frames`, `regs`, `buf` and `fill` under
`/sys/devices/platform/soc@0/17050000.csi/`.

The receiver works: `phy_status = 0` (all lanes in HS), the CSIS frame
counter advances, and the VCDMA reports frame start/end.  Raw capture is
blocked one step later: the CSIS DMA is behind the camera SMMU at
`0x17210000`, which is TZPC-protected (register reads return an external
abort) and whose ISPPRE QCH block hangs on access.  The vendor configures
it through ACPM/secure firmware, which is not running here; the DMA writes
are dropped, and the capture buffer keeps its `fill` pattern.  A vendor
IOMMU/ACPM port is the next project.

The vendor CAL-IF's EL3 TZPC restore (`need_smc = 0x17010204`,
`SMC_CMD_PREAPRE_PD_ONOFF`) also **hangs** without that firmware; the
bootloader leaves the CSIS TZPC open, so the plain PMU power bit is enough
for the receiver.  Do not power-cycle `PD_ISPPRE`: the QCH gates are lost
and the CSIS register block wedges.

The LDO value is `0x80 | selector`, with `selector = (mV - 600) /
(12.5 or 25 mV)`.  The S2MPB02 uses the `USI10_USI` clocks and is probed at
100 kHz; the camera buses carry internal pull-ups while the rails are down.

Verified on the phone, after writing the four rails and toggling reset:

```text
i2c-4 0x59 0x00  -> 00          (S2MPB02 ACKs)
i2c-5 0x10 0x00  -> 30          (S5K3J1 page/ID byte)
i2c-5 0x10 r16 0x0002 2 -> a1 01  (ID 0xA101, the vendor rev_reg)
```

The receiver path is now verified end to end up to the VCDMA; storing RAW10
frames additionally needs the camera SMMU/ACPM port described above.  The
`gkiw-gpio` helper can sample a pad (for example `gkiw-gpio 10 0 1` for
`gpp6-0/1`) without changing its pinmux.

### Full hardware ISP pipeline (FIMC-IS2: CSIS2 -> PDP0 -> 3AA0 -> ISP0, 2026-12-17)

The full Exynos9820 FIMC-IS2 hardware ISP pipeline is now live on mainline
Linux 7.2 for the S5K3J1 front camera, capturing **full-color 10 MP
(`3648x2736`) YUYV frames at 30 FPS** (`~13 ms/frame` in `ISP0`) as well as
12-bit packed Bayer RAW frames from `30P`.

The required patches live in this directory:

- `fimc-is-mainline-build.patch`: wires `VIDEO_EXYNOS_CSIS` (`exynos-csis.o`)
  and `fimc-is2` into `drivers/media/platform/exynos/`, and adds PMU RMW + EL3
  D-TZPC unlock (`SMC_CMD_PREPARE_PD_ONOFF = 0x82000410`) in
  `exynos-pm-domains.c`.  (`dma_heap_alloc_buf_by_name()` was removed once
  `global/drivers/media/platform/fimc-is2/fimc-is-mem.c` switched to standard
  `dma_alloc_coherent()` + `of_reserved_mem_device_init()`.)
- `global/drivers/media/platform/fimc-is2/`: vendor Exynos9820 4.14 `fimc-is2`
  driver ported to Linux 7.2 (formerly `fimc-is-mainline-port.patch`,
  `fimc-is-isp-bringup.patch`, `fimc-is-ak737x-af.patch`, and
  `fimc-is-ois-mcu.patch`), with the following runtime bring-up fixes:
  - **CMU clocks:** after `fimc_is_pd_tz_restore()` unlocks `ISPPRE`/`ISPLP`/`ISPHQ`,
    clear `CMU_CMU` dividers (`0x1a240000 + 0x1884/0x187c/0x1878`) to `0x0`
    (400 MHz) and switch the `ISPPRE`/`ISPLP`/`ISPHQ` user muxes (`+0x100 |= BIT(4)`).
  - **CSIS2 OTF & VSYNC:** `global/drivers/media/platform/exynos-csis/exynos-csis.c`
    programs multi-VC (`CSI_MODE_VC_ONLY`: VC0 RAW10 image + VC1 PDAF), clears
    `CSIS_ISP_CFG_POTF_ONLY` (`BIT(11)`) in OTF mode (matching vendor
    `csi_hw_s_config()` for RAW10; `POTF_ONLY=1` blocks OTF delivery to PDP/3AA),
    unmasks `CSIS_INT_FS_CH0` (`BIT(24)`), and calls into
    `fimc_is_mainline_csi_vsync_cb()` to advance `device->fcount` and wake
    `group_sensor->smp_trigger`.
  - **Reentrant kernel FPSIMD:** `fimc_is_fpsimd_get()`/`fimc_is_fpsimd_put()`
    maintain per-task `user_fpsimd_state` + nesting depth so threaded HW IRQ
    handlers (`irq/108-fimc3aa`) can invoke DDK callbacks (`fimc_is_lib_isp_shot`)
    without tripping `BUG_ON` in `arch/arm64/kernel/fpsimd.c`.
  - **Native M2M 3AA -> ISP topology:** Exynos9820 stock HAL
    (`ExynosCameraParameters::m_get3aaIspOtf() == 0`) and `fimc_is_lib.bin`
    (`ConfigureISPInput`) require `3AA0 -> 30P (DMA) -> I0S (M2M) -> ISP0 -> I0C`
    rather than 3AA-ISP OTF (in OTF mode `ConfigureISPInput` leaves `statRoi`
    zero, tripping `ASSERT(cellResolution_.height > 0)` in
    `ISP_ThumbnailStatisticsProcessor::SetGeometry` once `3AA0` sets its 64x64 grid).
  - **Contiguous CMA DMA:** `CONFIG_DMABUF_HEAPS_CMA=y` with `linux,cma` sized
    to 384 MiB (`0x98200000`, `0x18000000`), and `ion_alloc_dmabuf()` using
    `"linux,cma"` so internal 3AA/ISP/TNR/ME and userspace capture buffers are
    physically contiguous without an attached SYSMMU.
  - **Clean teardown and relaunch without rebooting:** `setup-fimc-is-module.c`
    caches `struct regulator *` handles per `(dev, name)` so `regulator_disable()`
    on teardown (`VDDAF_2.8V_VT`) matches the handle that enabled it instead of
    returning `-5` and leaving `FIMC_IS_MODULE_GPIO_ON` stuck;
    `fimc_is_load_bin()` / `fimc_is_load_ddk_bin()` / `fimc_is_load_rta_bin()`
    zero the full DDK/RTA `.bss` and `HEAP_START`/`HEAP_RTA_START` before
    reloading so subsequent opens start from the exact same clean state as boot;
    and removing leftover `msleep(300)`/`msleep(500)` debug delays in
    `fimc-is-interface-library.c` brings first-frame startup down to `~45 ms`.

Userspace capture demo: `device/samsung/beyond0lte/linux/cam-demo/cam_demo.c`
(build with `./build.sh`).  Boot with `reserve-fimc= exynos_csis.otf=1
firmware_class.path=/vendor/firmware`, mount `/dev/sda26` on `/vendor` so
`fimc_is_lib.bin`, `fimc_is_rta.bin`, and `setfile_3j1.bin` load, then run:

```sh
/tmp/cam_demo 4 yuyv
```

This streams `SS1 -> 30P -> I0S -> I0C` at 30 FPS with manual CCM + WB gains
(`COLORCORRECTION_MODE_TRANSFORM_MATRIX`, `AA_AWBMODE_OFF`) and writes
`/tmp/frame.raw12` (`14,971,392` B) and `/tmp/frame.yuyv` (`19,961,856` B).
Clean stop and repeated relaunches without rebooting are verified.  Remaining
ISP-side item: hardware `ISP0` auto-AWB/RTA calibration convergence (currently
`AA_AWBMODE_WB_AUTO` yields `awb_gains=0` / neutral chroma `U=V=128`; software
AWB + GPU debayer via PanVK works around this).

## GPU (Mali-G76 MC12, Panfrost / PanVK) and live camera preview

`exynos9820.dtsi` already describes `gpu@18500000` (`samsung,exynos9820-mali`,
`GPU_QUIRK_FORCE_AARCH64_PGTABLE` in `panfrost_drv.c`, ACPM IPC DVFS
`156–702 MHz`).  Enabling `CONFIG_DRM_PANFROST=y` (with `CONFIG_DRM_SCHED=y`
and `CONFIG_DMABUF_HEAPS_CMA=y`) probes `Mali-G76 id 0x7211`
(`shader_present=0x770077`) on `/dev/dri/card1` + `/dev/dri/renderD128`
alongside DECON on `/dev/dri/card0`.

Verified live with Alpine v3.25 aarch64 Mesa 26.3.1 (`mesa-dri-gallium`,
`mesa-egl`, `mesa-gles`, `mesa-gbm`, `mesa-vulkan-panfrost`):

- **GLES 3.1 + GBM + DECON:** `eglgears_kms` renders live on the `1080x2280`
  DECON display at `145.5 FPS` (`709.5 FPS` offscreen GBM).
- **PanVK Vulkan 1.3.363 (`PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1`) + live
  camera preview:** `anyisp-vk-preview` (`~/Git/debayer`) captures live packed
  RAW12 from `30P` (`/dev/video112`) while recycling `I0S -> ISP0 -> I0C` with
  matched sensor `frameCount` (preventing `GP2` `gframemgr` exhaustion), runs
  CPU `fast_awb` + PanVK compute debayer/LUT into GBM `XRGB8888` scanout
  buffers, and scans out directly on DECON (`/dev/dri/card0`) via
  `drmModeSetCrtc()` at `~25–30 FPS`.

### All three cameras verified live (front + dual rear)

Multi-channel `exynos-csis` (`samsung,csi-ch` 0/1/2, per-channel resolution/VC1/speed
configuration, no unused VCDMA CMA allocation in OTF mode, preserving shared PMU
D-PHY isolation on `0x70c`/`0x730`) plus the `S2MPB03` rear camera sub-PMIC
regulator driver (`global/drivers/regulator/s2mpb03/s2mpb03.c`, `@56` on CMGP `hsi2c42` `0x15d30000`)
and `CONFIG_CAMERA_CIS_2L4_OBJ=y` / `CONFIG_CAMERA_CIS_3P9_OBJ=y` bring up all
three cameras on SM-G970F with clean back-to-back switching without rebooting:

| Camera | Sensor | Nodes | CSIS / PHY | I2C / PMIC | Native RAW12 |
|---|---|---|---|---|---|
| Rear main wide | `S5K2L4` (rev `0xA102`) | `SS0` `/dev/video101`, `VC0` `/dev/video210` | `CSIS0` (`0x17030000`, `m4s4-top` `0x19160b00`) | `hsi2c_cam0` (`0x10860000`, `@10`), `S2MPB03` + `S2MPB02` | `4032x3024` (12 MP, ~26–30 FPS) |
| Rear ultrawide | `S5K3P9` (rev `0xA101`) | `SS4` `/dev/video105`, `VC0` `/dev/video226` | `CSIS1` (`0x17040000`, `m0s4s4s4-mod` `0x19162b00`) | `hsi2c_cam1` (`0x10870000`, `@2d`), `S2MPB02` | `4608x3456` (16 MP) / `2304x1728` (~30–60 FPS) |
| Front | `S5K3J1` (rev `0xA101`) | `SS1` `/dev/video102`, `VC0` `/dev/video214` | `CSIS2` (`0x17050000`, `m0s4s4s4-mod` `0x19162300`) | `hsi2c_cam2` (`0x10880000`, `@10`), `S2MPB02` | `3648x2736` (10 MP, ~27–30 FPS) |

### Back flash / torch LED (S2MPB02 FLED)

`global/drivers/mfd/s2mpb02/s2mpb02.c` (out-of-tree module,
`CONFIG_LEDS_CLASS_FLASH=y`) drives the S2MPB02 FLED1
channel (`0x12..0x15`) and exposes `/sys/class/leds/white:flash` via the
standard Linux LED flash class, while `fimc-is-flash-s2mpb02`
(`CONFIG_CAMERA_FLASH_S2MPB02_OBJ=y`, `torch-gpio = gpg2-4`,
`flash-gpio = gpg3-6`) binds the flash to both rear cameras (`id = <0 4>`):

- **Torch:** `echo 1..15 > /sys/class/leds/white:flash/brightness` (`20–300 mA`
  in `20 mA` steps; `0` = off). Verified on hardware via `max17042` fuel gauge:
  level `12` (`240 mA`) shifts battery current from `+46.9 mA` to `-155.0 mA`.
- **Flash strobe:** `flash_brightness` (`150000..1550000` uA, step `100000` uA),
  `flash_timeout` (`62500..1000000` us, step `62500` us), and `echo 1 >
  /sys/class/leds/white:flash/flash_strobe`. Verified on hardware: `1250 mA` /
  `500 ms` strobe draws `-1,178.4 mA` from battery and auto-extinguishes after
  the hardware timeout (`+59.1 mA`).

### Rear ambient light / RGB color temperature / flicker sensor (AMS TCS3407)

Next to the rear flash sits an **AMS TCS3407** (`als_rear@29` on `usi8_i2c` /
`hsi2c20` `0x108e0000`, pins `gpp5-0`/`gpp5-1`, powered by `S2MPB02_LDO9` and
`S2MPS19 LDO22M` `VDD_NFC_1P8`).  `global/drivers/iio/light/tcs3407/tcs3407.c`
adds a mainline IIO driver (`/sys/bus/iio/devices/iio:device0`, `name=tcs3407`)
exposing:

- `in_intensity_{clear,red,green,blue,ir}_raw` (16-bit CRGBW ADC channels)
- `in_illuminance_input` (lux) and `in_cct_input` (correlated color temperature
  in Kelvin)
- `flicker_hz` (hardware 100/120 Hz mains flicker detector)
- `hardwaregain` (`0.5`–`256`x) and `integration_time` (`2.78 ms` steps)

Verified live on SM-G970F (`id=0x18 rev=0x51`): ambient indoor light reads
`C=335 R=169 G=130 B=62 IR=233`, `4225 K`, `flicker_hz=100` (50 Hz mains);
under the adjacent `white:flash` torch (`level 5`, `hardwaregain=0.5`) it reads
`C=1697 R=527 G=887 B=582 IR=1738`, `6565 K`, `flicker_hz=0`.

### CPUidle (C2 core power-down) & CPU hotplug

`exynos9820-cpuidle-cpuhp.patch` enables PSCI C2 core power-down across all 8
CPUs (4x Ananke Cortex-A55, 2x Prometheus Cortex-A75, 2x Cheetah Mongoose M4)
and fixes full CPU hotplug off/on on SM-G970F:

- `arch/arm64/kernel/sleep.S`: shift `MPIDR_EL1` right by `MPIDR_LEVEL_BITS`
  when `MPIDR_MT_BITMASK` is set before hashing into `sleep_save_stash[]`.
  Exynos9820 combines `MT=1` DynamIQ cores (`0x81000000`–`0x81000500`) with
  `MT=0` Mongoose M4 cores (`0x80000100`–`0x80000101`), while PSCI/DT `reg`
  uses `0x0`–`0x5`, `0x100`, `0x101`; without the `MT` shift, CPUs 0/2/4 and
  CPUs 1/3/5/6 collide in `sleep_save_stash[]` and corrupt stacks on resume.
- `drivers/soc/samsung/exynos-pmu.c` + `include/linux/cpuhotplug.h`: index
  `GS101_CPU_INFORM(cpu)` by the target CPU (fixing hotplug-on from CPU0),
  toggle Exynos9820 `CLUSTERx_CPUy_INT_EN` (`0x1044`..`0x15c4`) `BIT(3)` via
  direct MMIO under `cpupm_lock`, handle `CPU_PM_ENTER_FAILED`, and defer
  hotplug PMU offline arming to `CPUHP_AP_EXYNOS_PMU_DYING` (IRQs off, right
  before `psci_cpu_off`) so a stray `WFI` during early hotplug teardown cannot
  power-gate a core mid-`takedown_cpu`.
- `arch/arm64/boot/dts/exynos/exynos9820.dtsi`: add `ananke_cpu_sleep`,
  `prometheus_cpu_sleep`, and `cheetah_cpu_sleep` (`arm,psci-suspend-param =
  <0x00010000>`, `local-timer-stop`) wired to `cpu0`–`cpu7`; per-CPU always-on
  `mct_tick0`–`mct_tick7` SPIs wake each core cleanly out of C2.

Verified live on SM-G970F: all 8 cores physically power down in C2
(`CLUSTERx_CPUy_STATUS == 0`, >92% C2 residency, 10,700+ transitions across all
8 cores under concurrent wakeup stress), ~6 mA idle battery current savings on
`max170xx_battery`, and full offline/online hotplug cycling across all 7
secondary cores (`cpu7`–`cpu1`) with zero lockups or dmesg errors.

### Bus & memory devfreq (`MIF` / `INT`) & CORE PPC bandwidth monitor

`exynos9820-bus-devfreq.patch` + `exynos9820-acpm-dvfs-clk.patch`
(`CONFIG_EXYNOS_ACPM_CLK=y`, `CONFIG_ARM_EXYNOS_BUS_DEVFREQ=y`,
`CONFIG_DEVFREQ_GOV_PASSIVE=y`, `CONFIG_DEVFREQ_EVENT_EXYNOS9820_PPC=y`) wire
up ACPM DVFS clocks (`exynos-acpm-dvfs.c` + `clk-acpm.c` on Linux 6.18),
LPDDR4X memory interface (`bus-mif`, `EXYNOS9820_CLK_ACPM_DVFS_MIF`),
internal bus fabric (`bus-int`, `EXYNOS9820_CLK_ACPM_DVFS_INT`), and the 10
CORE PPC hardware memory-port monitors:

- `drivers/devfreq/event/exynos9820-ppc.c`: drives the 10 CORE PPC blocks
  (`0x1a100000`–`0x1a1d0000`, `ver 0x10000`) covering `cpucl2_0/1` (Big M4),
  `cpucl0_0/1` (Little+Mid DSU), `g3d_0`–`3` (Mali-G76), and `irps_0/1`
  (SCI/IRPS DMA fabric: display, camera ISP, MFC, UFS, USB, PCIe).  Exposes a
  live per-component sysfs monitor under
  `/sys/devices/platform/soc@0/1a100000.ppc/`:
  - `summary` (formatted table with window ms, CORE bus clock MHz, and per-group
    utilization %, `pmcnt`, `ccnt`, and per-port percentages)
  - `ports` (machine-readable `<name> <pmcnt> <ccnt> <permille>` for all 10 ports)
  - `cpucl0`, `cpucl2`, `g3d`, `irps`, `max` (tenths of a percent, `0`–`1000`)
  - `sample_ms` (rw, 10–1000 ms for on-demand reads when devfreq is not polling)
- `drivers/devfreq/exynos-bus.c`: makes `vdd-supply` optional for ACPM-managed
  buses and adds `CPUFREQ_PARENT_DEV` passive support for buses without
  `devfreq-events`.
- `arch/arm64/boot/dts/exynos/exynos9820.dtsi`: adds `ppc_mif` (`ppc@1a100000`),
  `bus_mif_opp_table` (`421`–`2093 MHz`), `bus_int_opp_table` (`100`–`534 MHz`),
  `bus-mif` (`simple_ondemand` driven by `ppc_mif`, `exynos,saturation-ratio =
  <195>`), and `bus-int` (`passive` tracking cpufreq).

Verified live on SM-G970F:

- `bus-mif` sweeps all 9 OPPs (`421`–`2093 MHz`) with live S2MPS19 `BUCK1M`
  (`VDD_MIF`) scaling `537.5`–`756.25 mV` and measured LPDDR4X sequential copy
  bandwidth scaling **5.74x** (`1,293 MB/s` at 421 MHz -> `3,990 MB/s` at
  1014 MHz -> `7,423 MB/s` at 2093 MHz).
- `bus-int` sweeps all 5 OPPs (`100`–`534 MHz`) with live S2MPS19 `BUCK5M`
  (`VDD_INT`) scaling `581.25`–`743.75 mV`.
- `ppc_mif` + `simple_ondemand` keeps `bus-mif` at `421`–`546 MHz` (`537.5`–
  `543.75 mV`) at idle and during L1-only CPU compute (`cpucl2 = 1.9%`),
  immediately ramps to `2093 MHz` (`756.25 mV`) under real DRAM load (`cpucl0`
  / `cpucl2` > 78%), and cuts idle system draw by **~81 mA (~325 mW)** on
  `max170xx_battery`.

### NPU (Exynos9820 Neural Processing Unit)

`exynos9820-npu.patch` (`CONFIG_DRM_ACCEL=y`, `CONFIG_DRM_ACCEL_EXYNOS_NPU=y`)
brings up the Exynos9820 (Makalu) NPU (`NPU0` + `NPU1` + Cortex-M7 TCU) as a
mainline `drivers/accel` DRM compute accelerator on Linux 7.2:

- `arch/arm64/boot/dts/exynos/exynos9820.dtsi`: adds `pd_npu0` (`0x15861d00`,
  D-TZPC `samsung,need-smc = <0x17920204>`), child subdomain `pd_npu1`
  (`0x15861d80`, `samsung,need-smc = <0x17a20204>`), `npu_opp_table` (8 OPPs,
  `167`–`933 MHz`), and `npu0` (`samsung,exynos9820-npu`, TCU SRAM `0x19200000`,
  IDP SRAM `0x19300000`, `SFR_NPU0`/`1` `0x17900000`/`0x17a00000`,
  `PMU_NPU_CPU` `0x15862f00`, `MBOX_SFR` `0x178b0000`, IRQs `GIC_SPI 432/433`,
  clock `EXYNOS9820_CLK_ACPM_DVFS_NPU`).
- `global/drivers/accel/exynos-npu/` + `exynos9820-npu.patch` (DTSI only):
  exposes `/dev/accel/accel0` (`exynos_npu` v1.0) with:
  - **GEM DMA + PRIME dma-buf** (`drm_gem_dma_helper`, 32-bit DMA mask check on
    import, `BO_CREATE` / `BO_INFO` / `BO_WAIT` + `mmap` + standard DRM
    `PRIME_HANDLE_TO_FD` / `PRIME_FD_TO_HANDLE`).
  - **dma_fence + drm_syncobj + drm_sched** (`DRIVER_SYNCOBJ |
    DRIVER_SYNCOBJ_TIMELINE`): per-fd `drm_sched_entity`, 8 in-flight credits
    over the 32-slot Mailbox v4 / Command v6 MID table, implicit `dma_resv`
    read/write fencing on all referenced BOs, explicit `in_syncs`/`out_sync`
    chaining (including `sync_file` export/poll), and timeout-driven firmware
    reset & recovery.
  - **Hardware / PM / DVFS**: `pd_npu0`/`pd_npu1` runtime PM, ACPM devfreq
    (`167`–`933 MHz`), `/vendor/firmware/NPU.bin` loading into 512 KiB TCU SRAM,
    Cortex-M7 reset & SysTick calibration (`NPU0_CM7_CFG1 = 0x3f79f`),
    interrupt-driven response (`IRQ 432`) and firmware log capture (`IRQ 433`),
    and sysfs (`power_state`, `status`, `fw_log`).

Verified live on SM-G970F (`/vendor/firmware/NPU.bin` v009.094):

- Cold power-on (`pd_npu0` -> `pd_npu1` + EL3 D-TZPC unlock -> TCU SRAM load ->
  Cortex-M7 boot + mailbox handshake) completes in ~85 ms (`sig1=0xc0ffee0`,
  `ver=0x60004`, `sysmmu_ctrl=0x4` bypass, 1.000 s SysTick heartbeat); warm
  `MODEL_LOAD` at 933 MHz takes `444 us`.
- NPU DVFS sweeps all 8 OPPs (`167`–`933 MHz`) with live S2MPS19 `BUCK6M`
  scaling (`681.25` -> `775.0` -> `831.25 mV`).
- End-to-end `/dev/accel/accel0` test: separate GEM DMA BOs (NCP, input,
  output, frame address vectors), PRIME dma-buf export/import roundtrip,
  `MODEL_LOAD` (NCP v9 `hdr_version=9`, `intrinsic_version=8`), 5 async
  pipelined `SUBMIT`s chained via `drm_syncobj` + implicit `dma_resv` fences
  (`106 us` to enqueue all 5, `1279 us` total to `sync_file` `poll()` completion
  at 933 MHz), `SYNCOBJ_WAIT` + `BO_WAIT`, `MODEL_UNLOAD`, and clean
  `POWERDOWN`.

## Panel/DSI (S6E3FA7, bring-up in progress)

The S10e panel is the **S6E3FA7**.  A dedicated driver,
`panel-samsung-s6e3fa7-beyond0.c`, carries the vendor's command sequence
(1080x2280, four lanes, command mode, no DSC), and `&decon0`/`&dsim0` are
wired to it.  The link, the D-PHY and the DDIC all work: the DDIC answers a
DCS read with its ID (`0x04 -> 1c 03 00`), and the init packets were diffed
against the vendor tables byte for byte.  What is still missing is the
tearing-effect line: the panel does not drive it in this state, so the DECON
never starts a frame.

What the bring-up needed, in order:

- `samsung,pll-clock-frequency` in `&dsim0`, or `samsung_dsim_parse_dt()`
  fails on the missing `sclk_mipi` clock.
- The DPU power domain has a vendor `need_smc = <0x191b0204>`; the EL3
  D-TZPC restore is now called from `exynos-pm-domains.c` (same SMC the ISP
  path uses).
- The DECON input channel is a DPP/IDMA pair: the DPP GF0 block at
  `0x19021000` has to be mapped and reset together with the IDMA, and the
  reset is a read-modify-write, otherwise `IDMA_SRESET` never clears.
- The DECON's internal clock gates (`CLOCK_CONTROL_0`) must be opened before
  the IDMA reset, and the bootloader's scanout must be stopped first.
- The display SMMUs are not usable on this silicon: `iommus` is removed from
  `&decon0`, and `exynos_drm_register_dma()` now tolerates a missing IOMMU
  domain, so the DECON runs from physical addresses.  Loading the exynos
  IOMMU module instead faults the bus.
- **The display D-PHY is isolated by the PMU.**  The vendor's generic MIPI
  PHY driver clears bit 0 of PMU offsets `0x70c` (M4S4 top) and `0x710`
  (M4S0 link).  Without that the PLL locks and the lanes report ready while
  nothing reaches the pads: the DDIC ignored every command and the DECON saw
  no TE.  `phy-exynos9820-dsim.c` now releases both on power-on through
  `samsung,pmu-syscon`.
- The 9820 DSIM needs `CLKCTRL` bit 26 (`CLOCK_SEL`) set, the header-FIFO-empty
  interrupt (`BIT(28)`) treated as the transfer completion source, and the
  D-PHY lanes enabled (`PHY_ENABLE`, wait `PHY_READY`) after the PLL locks and
  before the block reset is released.
- The DSIM's interrupt mask is programmed directly after the reset.  The
  mainline flow only writes it from the SW-reset-release interrupt; on this
  block that status is easy to miss, which leaves RX-done masked and makes
  every DCS read time out.
- A read needs a bus turnaround: the packet header's bit 24
  (`DSIM_PKTHDR_BTA_TYPE`) has to be set for a read.  The mainline DCS read
  path never sets `MIPI_DSI_MSG_REQ_ACK`, so `FORCE_BTA` was never issued.
  The vendor also sends `DSIM_SET_MAXIMUM_RETURN_PACKET_SIZE` (`0x37`) before
  each read; the host does that now too.
- The fbdev buffer is taken from the reserved `0xca000000` region
  (`exynosdrm.fb_phys=0xca000000`) instead of a CMA allocation, which
  deadlocks on this kernel.
- A single SW-triggered frame used to abort in the DSIM (`MIPI_STATUS`
  `FRM_PROCESSING`, `CMD_STATUS` abnormal cause 4, underrun) because the
  D-PHY was still isolated.  With the isolation released the DSIM really
  transmits; the remaining issue is pacing by TE.

Current test invocation (modules live in `/lib/drm` on the initramfs):

```text
insmod samsung-dsim.ko
insmod phy-exynos9820-dsim.ko
insmod panel-samsung-s6e3fa7-beyond0.ko
insmod exynosdrm.ko fb_phys=0xca000000
```

Until the fbcon lockup below is fixed, boot with
`drm_kms_helper.fbdev_emulation=0` so `exynosdrm` registers without the
fbdev client taking over the console.

Useful bring-up knobs: `panel...keep_panel=1` leaves the DDIC exactly as
S-Boot left it (the working configuration, below);
`sw_trig=1` makes the DECON use its software trigger instead of TE;
`/sys/kernel/debug/decon_regs` dumps the DECON, IDMA, DSIM connection and a
live TE count, `/sys/kernel/debug/dsim_regs` dumps the DSIM, and
`/sys/kernel/debug/decon_timer`, `decon_kick` and `dsim_underrun` are
scratch knobs.

The panel now displays Linux.  If the mainline display modules are not
loaded, S-Boot's DECON/DSIM/panel state is still live: the DECON scans
`0xca000000` (the same buffer simpledrm uses), TE runs at ~60 Hz, and the
kernel console scrolls on the AMOLED.  This is the state to preserve while
taking the display over.

The TE question is settled: `HW_TE_CNT` moves (`0x759d -> 0x7655`, about 60
counts per second) whenever the DECON is RUN.  Earlier readings that looked
static were taken with the DECON idle, and the gpd0 EINT pending register is
not a reliable TE indicator here.  The stock base DT (`dtb` partition)
confirms the pin: `decon_f_te_on` is `gpd0-0` function 0xf with the EINT
register at `0x10830a14`.

Loading `samsung-dsim.ko` (which fully reinitializes the DSI host and
D-PHY; that part is proven good), the D-PHY and the panel driver with
`keep_panel=1` leaves the live scanout and the TE counter untouched: only
the DDIC's internal state is kept from S-Boot.

The registration wedge that used to follow was not in the probes or in
fbdev setup at all: it was `pd_dpu` being powered off underneath the
running scanout.  Once the DECON/DSIM/D-PHY had probed, genpd
`sync_state` completed for the domain and, with every consumer still
runtime-suspended, powered it off via SMC while S-Boot scanout was
still running (hard lockup in the SMC call, pstore
`console-ramoops-0`).  Holding runtime-PM references from the DECON
and DSIM probes (`pm_runtime_resume_and_get`) keeps the domain on and
the load now completes reliably, with fbdev emulation on or off
(card1 + DSI connector appear and stay alive; `fb.lockless_register_fb=1`
still lockups and should not be used).

Two probe-time side effects also killed TE and had to be fixed before
any takeover could work: the panel reset GPIO was requested
`GPIOD_OUT_HIGH`, which for this active-low reset held the DDIC in
reset from probe time (`GPIOD_OUT_LOW` now), and the DECON probe
requested the TE pin as a GPIO, re-muxing `gpd0-0` away from its
EINT/TE function (the request is gone; TE is counted via
`HW_TE_CNT`).  `decon_setup_output()` also left
`DECON_CLOCK_CONTROL_0` cleared, gating the TE counter/DPP clocks;
it now restores S-Boot's measured `0x11011101` after configuring.
For fixed `fb_phys` GEM buffers, `dma_mmap_attrs()` with a NULL
cookie does not reliably map the reserved pages userspace renders
into, so the fixed-buffer mmap path now `remap_pfn_range()`s the
physical pages explicitly.  The DSIM config written by
`samsung_dsim_init_link()` now also matches S-Boot's measured
`0x04807cff` (bits 26/23/7) on the 9820.

With those in place, the takeover works with the DSIM and D-PHY fully
reinitialized by our drivers and only the DDIC left in S-Boot state:
load with `keep_panel=1` (and `keep_decon=1` if the takeover should wait),
flip `keep_decon` to 0 via sysfs, and modeset from userspace (the test
helper used a raw `SETCRTC` on card1).  The HW trigger EN bit self-clears
when a frame starts, so `decon_irq()` now re-arms it on frame-done;
without that exactly one (partial) frame was sent.  With the re-arm, TE
keeps moving after the takeover and the test pattern displays
full-screen.  Booting with fbdev emulation on and loading the same way
(no `keep_decon`) also works end to end: the fbdev initial modeset
performs the DECON takeover and the kernel console comes up on the
exynos fb.  Two DSIM-side fixes were needed for that: display-on is sent
at the end of panel `prepare()` rather than in `enable()` (once DECON
scans, SFR writes starve on the busy header FIFO and were silently
dropped), and the sender now waits for the header FIFO *before* pushing
payload and retries until the header is accepted, instead of orphaning
payload bytes in the FIFO on timeout.

A fully reinitialized DDIC (reset pulse + vendor init sequence) still
does not display: TE resumes and frames scan, but the picture is noise,
and with the set-bl gamma block applied it saturates white.  Bisected
extensively: reset timing, rail cycling, SWRESET, FFC (dynamic/static/
none/early), DSU window with and without partial mode, and every set-bl
sub-block (gamma/AOR/ELVSS/ACL/IRC/POC) individually.  The vendor partial
(`0xc4`) + DSU writes tile full frames 5x (a 456-line window the vendor
DECON fills with partial transfers; ours sends full frames), the static
gamma packet is a placeholder the vendor overwrites at runtime from its
dimming tables (applying it whites out; a nominal computed row behaves
the same), and after a bare reset even minimal writes leave garbled
frames where the same writes over S-Boot state are harmless.  DCS reads
still time out everywhere, which blocks comparing DDIC register state
directly.  Note the `gkiw_log` marker window is overwritten by the
bootloader log on reset; use pstore for post-mortem logs.

The stock partitions were pulled from the phone to settle the wiring question:
the stock base DT (`dtb` partition) has `decon_f_te_on` on `gpd0-0`
function 0xf and `te_eint` at `0x10830a14`, exactly as the board DT here, and
the board overlay (`dtbo`, EUR OPEN 25) matches the vendor source.  S-Boot
itself (the `sdb` partition) has the panel table with `0x35 0x00`, so the
DDIC can be told to output TE.  Copies are kept in `.bootloader/`
(`stock-exynos9820-base.dts`, `stock-beyond0-25.dts`,
`sboot-s10e.bin.gz`).

The working display is S-Boot's `simple-framebuffer` via simpledrm, now with
the S6E3FA7 panel and the S2DOS05 rails described and registered.  The
takeover above displays Linux-rendered frames full-screen (test pattern,
and the fbdev console with emulation on) with the DSIM/D-PHY fully
reinitialized by our drivers and only the DDIC left in S-Boot state;
making the DDIC survive its own reset+init (frames landing cleanly
afterwards) is the remaining display item.

### 2026-12-20 panel reset / full takeover follow-ups

Four follow-up patches land on top of the takeover work above so the kernel
boots with `keep_panel=0`, `keep_dsim=0`, `keep_decon=0` and live TE/frame
counters (~61 Hz) on `card2`:

- `exynos9820-decon-full-takeover.patch`: clean `decon_stop()` idle wait +
  `SRESET` on takeover, leave overlay `chmap=0` until plane enable.
- `exynos9820-dsim-phy-golden.patch`: match S-Boot golden D-PHY config, fix
  `samsung_dsim_transfer_finish()` race, defer `TEON`.
- `exynos9820-dsim-funcrst.patch`: `FUNCRST`-only DSIM reset (`SWRST` breaks
  command-mode TE after takeover), golden `INTMSK=0x8e7b4447`, send `TEON` in
  `s6e3fa7_enable()`.
- `exynos9820-panel-wrctrld.patch`: enable DCS brightness control (`WRCTRLD
  0x53 0x20`) and drop the max-brightness gamma/AOR (`0x000c`) override.

## USB ACM shell and watchdog leash

`global/harness/linux/init.c` builds the initramfs init.  It creates a
two-port CDC-ACM gadget (`1b8e:fada`):

| host | gadget | purpose |
|------|--------|---------|
| `/dev/ttyACM0` | `/dev/ttyGS0` | unauthenticated root shell |
| `/dev/ttyACM1` | `/dev/ttyGS1` | watchdog heartbeat |

The same gadget also carries `ffs.adb` (Google `18d1:4ee7`) served by
`gkiw-adbd` when the current `init.c`/`adbd.c` are built in; when adbd
starts, the ACM functions are dropped from the composite and the
shell/heartbeat go over adb instead (`adb shell`/`exec-out`, heartbeat
via `adb exec-out pet-wdt` every few seconds, which stamps
`/gkiw-heartbeat`).  The APCS watchdog disarm in `init.c` is QCOM-only
(runtime-detected from the DT compatible): poking `0xb017000` through
`/dev/mem` on this SoC panics PID 1 with an SError during early init.

Build `init.c` for this board with the Exynos9820 MMIO watchdog backend:

```sh
aarch64-none-linux-gnu-gcc -static -O2 \
    -DGKIW_WDT_MMIO_BASE=0x10050000UL \
    -o initramfs/init global/harness/linux/init.c
```

Pack it with a static aarch64 busybox at `/bin/busybox` and an otherwise empty
root, then wrap `Image`, initramfs and DTB with `mkbootimg`.

On the host:

```sh
# root shell
socat - /dev/ttyACM0,raw,echo=0

# heartbeat: any byte keeps the phone alive; losing it resets the phone
global/harness/2ndstage/host/gkiw-heartbeat
```

The second stage arms the Exynos9 watchdog for 60 s immediately before
`bootm`.  There is no Linux driver for it on the Exynos9820, so `init.c` falls
back to `/dev/mem` and reloads `WTCNT` from `WTDAT` on the watchdog page.  The
second stage has already unmasked the PMU reset gate.

Do **not** touch the PMU page through `/dev/mem`: the kernel maps it Device,
while a `/dev/mem` mapping is Normal-NC, and the first access of the mismatched
alias faults with `SIGBUS`.  Only the watchdog page is mapped.

## Verified

With the heartbeat running, the phone stayed up at the shell and answered
commands:

```text
~ # uname -a
Linux (none) 7.2.0-gabddec696bc3-dirty #1 SMP PREEMPT aarch64 Linux
~ # nproc
8
~ # ls /sys/class/udc
10c00000.usb
~ # dmesg | grep gkiw
[    2.123574] gkiw-wdt: host heartbeat started
[   11.159355] gkiw-wdt: 17 heartbeats, beating
```

Eight busy loops for 15 s kept `online = 0-7`, with no Oops or panic.

Killing `gkiw-heartbeat` resets the board after the 60 s watchdog plus the
S-Boot/U-Boot reload; measured 75 s from the last heartbeat to fastboot
enumeration at `04e8:6602`.  S-Boot then reloads the flashed second stage, so
the board comes back to fastboot without a key press.

## Notes and limitations

- ModemManager probes new CDC-ACM ports and can hold `/dev/ttyACM1` for a few
  seconds after enumeration.  `gkiw-heartbeat` retries, but a first heartbeat
  can be delayed by ~20 s; the 60 s watchdog leaves enough room.
- `reboot -f` from Linux does not reset this board; stop the heartbeat (or let
  a crash stop the petting) to return to the loader.
- `clk_disable_unused` and the late clock cleanup still need a real fix; the
  command line only bypasses them.
- The marker instrumentation used to debug early boot is not part of this
  board layer: it patched `head.S`, `setup.c` and `main.c` to store progress in
  a buffer inside the kernel image and read it back from fastboot.

## Fingerprint / TEEgris status

> **Resolved 2026-12-16:** the remaining secure-SPI timeout was caused by
> `CMU_PERIC0+0x2058` (`SYSREG_PERIC0` PCLK gate) being left disabled by
> mainline's clock setup (`0x00100000`; stock keeps `0x00200000`). Marking
> `CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` `CLK_IS_CRITICAL` in
> `drivers/clk/samsung/clk-exynos9820.c` fixes it; see the
> `clk-exynos9820-sysreg-pclk.patch` patch and the verification section at
> the end of this chapter. The history below is kept as background.

The sensor is an EgisTec ET523 on SPI1/USI00 (CS `gpp0-3`, DRDY `gpa1-3`,
sleep `gpg0-6`, LDO `gph1-0`). The USI00 block is TZPC-firewalled: every
normal-world MMIO read aborts even with clocks enabled through the clk
core, while USI01 (codec) reads fine. That is by design (stock node has
`secure-mode`); the secure world owns the SPI block and the fingerprint
trustlet drives it. The USI00 IP/PCLK gates must be running, and so must
the SYSREG_PERIC0 PCLK gate that clocks the mode register the secure SPI
driver writes.

The FINGER trustlet (`/vendor/tee/00000000-0000-0000-0000-46494e474552`,
1.1 MB, `SEC_TA_VERSION:5.1.0.0`) is deployed through the tzdev IW
protocol. Opening a session currently fails at PREPARE with
`TEEC_ERROR_BUSY` ("Trusted storage is not ready" from root_task):
ACSD cannot load its database because the SK RPMB platform driver
cannot connect to its "RPMB service" (`Failed to connect to RPMB
service:error=-111`), and ACSD's death panics the secure kernel.
Progress (all in `drivers/misc/tzdev/`):

- Config now matches stock beyond0lte defconfig for tzdev:
  `TZDEV_DEPLOY_TZAR=y`, `TZLOG=y` (PG_CNT=8), `TZ_BOOT_LOG=y`,
  `TZDEV_SK_MULTICORE=y`, `TZDEV_KTHREADS_SMPBOOT=y`, `TZIRS=y`.
  Single-core mode left TZLD/root_task silently stuck;
  `socket://root_task_iwd_sock` only gets a listener in multicore
  mode. `CONFIG_TZ_NWFS` is off in stock too — NWFS is not needed.
  `TZDEV_BOOST` stays off (uses removed legacy PM-QoS APIs).
- Per-CPU aux channels (multicore): SHMEM_LIST_REG/RLS and CONNECT
  must run on the CPU whose aux page was filled. The earlier
  migrate-to-CPU0 wrappers were reverted; stock get/put (preempt-off
  per-CPU) is correct in multicore mode. Aux buffer is zeroed and
  cache-cleaned before the SMCs.
- Tzar blobs moved from `.init.data` to `.data` (the async deploy
  thread faulted copying them after module init sections were
  freed), the upload command is zeroed with `buf_desc.offset = 0`,
  and the exact (unrounded) container size is passed in
  `buf_desc.size`. Bundled `startup_old.tzar` matches this SecureOS
  (3.1.0.0, b20aa90b); the other variant fails its `bin/libtzld.so`
  hash check. Provenance verified 2026-12-13: a fresh pull of the
  live device's recovery partition (sda15) contains
  `startup_old.tzar` byte-for-byte in its (uncompressed) kernel
  image at file offset 0x1b659d8 (md5 38a0de99...), and does not
  contain the mirror variant at all — i.e. the old blob is this
  firmware's actual stock tzdev payload, and the runtime choice
  in tz_deploy_tzar.c matches stock behavior. SMPBOOT kthread pool: dropped `early_initcall` for an
  explicit call from `init_tzdev`.
- Restored the `/dev/tzdev` `TZIO_MEM_REGISTER` (120) /
  `TZIO_MEM_RELEASE` (121) ioctls that libteecl uses (the harness
  port had dropped them, breaking `TEEC_AllocateSharedMemory` with
  BAD_STATE): new `tzdev_mem_register_user_pages()` pins the user
  buffer with `pin_user_pages_fast` and registers it; registrations
  are tracked per-fd (`tzdev_shmem` list in `tzdev_fd_data`) and
  released on close.
- `tzdev_core.ko` is permanent (no unload); reboot via the watchdog
  heartbeat cycle to reload it.

Userspace: `/tmp/opencode/fpclient.c` speaks the IW protocol over
`/dev/tziwsock` mirroring `teec/{context,session,shared_memory}.c`
(ctx socket: INIT_CONTEXT serial 0, SET_SHMEM_RIGHTS; session socket:
PREPARE serial 0, OPEN, INVOKE) — INIT/SET_RIGHTS pass, PREPARE gets
BUSY as above. Stock `tzdaemon` and `tzts_daemon` both run on this
kernel via the bootstrap linker, bind mounts at `/vendor`+`/system`
(so the credential UUID from the exe pathname matches stock), and a
file-backed `LD_PRELOAD` property shim (`/tmp/opencode/propshim2.c`,
shared store at `/tmp/props.store`). tzdaemon then probes root_task
successfully, establishes its ts session, and notifies ACSD ready.
Remaining blocker was the SK RPMB service, now implemented:
`drivers/scsi/scsi_srpmb-teegris.c` (port of Samsung's vendor
driver) registers a world-shared buffer + IRQ with the secure
world via `SMC_SRPMB_WSM (0x82003811)`, listens on the
`rpmb_socket` iwd socket, and proxies SECURITY PROTOCOL IN/OUT
against the UFS RPMB well-known LUN (the SK platform driver
connects to it by that name). DT: `ufs-srpmb` node (SPI 454) in
both DTS copies; the RPMB wlun sdev is found by polling
`scsi_device_lookup` (no sd.c hook needed). With that in place
ACSD loads its DB from RPMB, trusted storage becomes ready, and
the full client flow works: PREPARE (deploy) and OPEN succeed,
and invokes with the trustlet's required parameter shape
(param0 = MEMREF_TEMP_INOUT of exactly 0x20000c bytes, payload at
+4, output at +0x100008) execute — cmd18 (no-op) and cmd10 return
0. Commands 16/17 touch the sensor over SPI. Clocks were the
first blocker: cmd16 wedges the secure world instantly without
USI00 pclk/ipclk; the srpmb probe now enables and holds them
(with them cmd16 arg0/1 return success, arg2 returns -1
in-band). Pinmux turned out to be a red herring from NWd: the
gpp0-0..3 fields are TZPC write-locked by the time Linux (or
even U-Boot) runs — a U-Boot board_init write (harness patch
0022, flashed) is ignored too (readback in the 2ndstage log) —
but the TA itself sets pinmux via a phys:// mmap of the PERIC0
pinctrl (fp_set_poweron_active in the trustlet), which works
from the secure world. Sensor power GPIOs (LDO gph1-0, RST
gpg0-7, SLEEP gpg0-6) are likewise not driven in our boot path;
a test module (gkiw-fppwr) drives them from NWd before
invoking. With clocks + power on, cmd16 arg2 (SPI register
read) still returns -1 in ~2ms and arg3 (register write
sequence) retries 40x1s waiting for sensor ACK (resp[3]==0x38)
that never comes; secure logs show each transfer failing in
the SK SPI driver (`TEES_SPIWriteRead error, errno: 62`
ETIMEDOUT, then EBUSY on retry) before any sensor data.
Ruled out from NWd: all USI00 gates (pclk/ipclk/usi_clk) are
on, PERIC0 has no genpd domain (always on), and SPI 382 was
already Group0 (secure) in the GIC — U-Boot's gic_init_secure
readback shows IGROUPR11=0, so the board_init fixup in harness
patch 0023 is a no-op in practice. The remaining failure is
inside the secure SPI path (dev://spi / FP_CSMC in BL) with
no NWd visibility. Next step if resumed: instrument via TA
FPLOG (raise log level); FP_CSMC itself is decompiled
(below) and its TZPC setup already ran at boot.

Trustlet REE command surface (from TA dispatch in fp-ta.elf
cross-checked with libbauthtzcommon.so callers; every invoke
needs param0 = MEMREF_TEMP_INOUT of exactly 0x20000c bytes,
payload at +4 (header words at +4/+8/+12), output at
+0x100008): 1=Prepare (40KB template/calibration download),
2=Enroll_Init, 3=Enroll_Do, 4=Enroll_Final, 5=Identify_Init,
6=Identify_Do, 7=Identify_Final, 8=Set_Password,
9=Verify_Password, 10=Cancel (arg = operation id to
abort; caller BAuth_Cancel; TA switch handles ids
0x0f/0x10/0x12/0x13/0x15/0x18/0x1a/0x40 — earlier
"property get/set" label was wrong), 11=invalid,
12=Control_OP (sub-ops 0x43/0x51/0x52/0x0c/0x25 in header),
13=Hat_OP, 14=Template_Migration, 15=invalid,
16=Type_Check (arg selects sensor query subcase 2..19
via jump table at 0xa64ac: arg2->0x9590 (cmd1-framing
read, checks resp[2]==1/resp[5]==0x28 then FE pattern),
arg3->0x9370 (register-write sequence), args
4/5/8/9/13->0x9198 (full ET5xx type-check: ready
0x00==0xAA, then FD/FE/FF + 0x20/0x21/0x23/0x24 reads
with per-chip pattern branches — ET516B FE=0x10,
ET510C reg21=0x66, ET510D/ET520 FD=3, ET523 FD=0/
FE=0x17 at 0x961c-0x962c -> success 0x97a4; arg value
discarded after dispatch, all five run identical code),
args 7/11/12/17/18->0x8f70 (other-family ID check),
arg6->0x9070, arg10->0x8f00, args 14/15/16->0x94a8,
arg19->0x9490. Stock NWd arg is a bauthserver-supplied
sensor-type enum (BAuth_Type_Check caller struct word0,
service field set at init; exact ET523 enum value not
pinned statically). Our test arg=2 is a valid in-range
probe sharing the ET523 FE=0x17 tail check. Tested
live anyway: arg=4 runs the full type-check sequence
(repeated ~1s ETIMEDOUTs ending in "Sensor is not
ready!!" at the ready-reg check) — identical SK-level
failure, as expected.
17=status/icheck byte query, 18=no-op. No command carries HW
configuration (pinmux/clocks/GPIO numbers): the TA's SPI cfg
is static (spi0, 12.5MHz, mode 1), it sets pinmux itself via
phys:// mmap of PERIC0 pinctrl (fp_set_poweron_active), and
sensor power goes through EXYNOS_GPIO_CONTROL SMCs to the
FP_CSMC package in BL (extracted from /dev/sdb, SPKG at
0x1c3e00, ~800 instructions, now decompiled). FP_CSMC entry
takes a struct {u64 cmd, u64 arg0, u64 arg1}: cmd10 =
set_fp_tzpc setup (arg0 bitfield: bits31:30 select TZPC
table A, bits29:28 select GPIO table B, bits27:24 pinmux
mode nibble with arg fields replicated into CON/PUD/DRV
masks, bits1:0 action flags; refcounted, returns 16 if
already set up), cmd11/12 = apply table-B "on"/"off"
values (+optional status read), cmd20 = PERIC1 pinctrl
0x10832000 bits11:8 clear-and-test, cmd100 = subtype
dispatch (1/2 = PERIC0 pinmux writers mirroring the TA's
own fp_set_poweron_inactive/poweroff register values,
6 = USI00 TZPC probe via 0x10410200/208 returning bit22,
3 = FP_TEST_FASTCALL stub). Its baked cmd10/11/12 tables
point at PERIC1 (0x1083xxxx pinctrl, 0x10810200) and it
imports ese_tzpc_configs/ese_gpio_configs symbols, so BL
presumably patches the tables per board at load. The TA
never calls it (EL0 cannot SMC) and replicates the pinmux
logic itself via phys:// mmap (fp_set_poweron_active at
TA 0xece8: CON=0x2222/PUD=0x3111/DRV=0x2222, called from
the SPIInit wrapper at TA 0x89e0 right before
TEES_SPIInit). Runtime check: the SW log shows
`set_fp_tzpc result : 0x7` at boot (~9s), i.e. all three
sub-results (spi/usi/gpio) passed — so TZPC secure setup
did run on our boot path and is not the remaining blocker.
SK SPI transfers still time out in ~1ms, so the fault is
further in: SK blowfish USI programming (sysreg mode,
reset, or clock mux in secure view), which FP_CSMC does
not touch. (SK = Samsung Secure Kernel, the BL32 TEE OS
kernel of SecureOS/TEEgris running at S-EL1 with trustlets
at S-EL0; "blowfish" is its SPI driver, tlSecSPI*.)
DMA question settled on the config side: the TA cfg at
0x1152a8 has byte7=1 (correction to an earlier note that
said 0), TEES_SPISetConfig passes it to SK in the
SPI_CONFIG ioctl, and TEES_SPISetDMAMode writes that same
byte — but libteesl's TEES_SPIDMAInit/ClockEnable are
stubs, and TEES_SPIWriteRead is a single ioctl (nr 3) with
no DMA/PIO branch, so any DMA use is SK-internal. PERIC0
DMA gates are not modeled by mainline's CMU_PERIC0 driver;
on device, regs 0x200c..0x2104 all read 0x300000 (S-Boot
ungated the whole block) and reads past 0x2104 fault from
NWd, so a missing DMA clock is neither observable nor
fixable from NWd — and the failing transfers are 4-6 byte
register reads that a PIO path would normally serve.
U-Boot audit (2026-12-13): the harness U-Boot is innocent
on every NWd-observable axis — its CMU_PERIC0 clock driver
models only the UART_DBG clocks (no USI00/DMA mux/div/gate
writes at all), its DTS has no USI00 node (so exynos-usi
never probes it and SW_CONF is never written; console is
the dedicated UART_DBG serial0), no PERIC0 reset driver,
and board code writes only DECON trigger, HSI2C (PMIC) and
DWC3 registers. Forcing SW_CONF=SPI (V2 value 2) at
sysreg_peric0+0x1008 from an NWd test module changed
nothing (write blocked by TZPC or already correct; reads
masked either way). Log-level hunt: tzdev's SMC table has
no log command (BOOT_LOG_READ=16 is the readback we
already use; TELEMETRY_CONTROL=2 and PROFILER_CONTROL=17
exist but no caller/property name found in tzdaemon,
tzts_daemon, the TA or SK strings), so SK/blowfish and
TA FPLOG levels appear compile-time. Remaining suspects
are all SK-internal (USI reset release, sysreg mode set
by SK itself, clock mux select in secure view).
DRDY pin (`pins_poweron_tz` = gpa1-3 FUNC_0 input in
stock): nobody actively configures it in our path — the
TA helpers mmap only PERIC0 pinctrl, and NWd's fp_drdy
group hangs off the fingerprint stub under the disabled
usi0 parent, so spi_1 never probes. Measured at the
correct ALIVE base (0x15850000; an early reading used a
wrong base): gpa1 CON=0x0f00000f pin3=FUNC_0 input,
PUD pin3=0 (no pull), DAT pin3=0 — electrically
identical to pins_poweron_tz (drv=3 is meaningless on
an input). DRDY is the sensor IRQ line,
not in the master-clocked transfer path, so this cannot
explain the ETIMEDOUT either. The "default" pinctrl pins
(gph1-0 LDO, gpg0-7 RST, FUNC_1 outputs in stock) fare the
same: S-Boot leaves them as inputs (measured before any
NWd touch: gph1 CON pin0=0/DAT=0, gpg0 CON=0), the kernel
fp_ldo/fp_sleep groups are on the same dead stub, and only
the gkiw-fppwr test module sets them (raw CON=FUNC_1 + DAT
sequence, which lands fine — gpg0/gph1 banks are not
TZPC-locked like gpp0). Measured end state matches stock
electrically (LDO=1, RST=1 post-pulse, SLEEP=1).
Subagent hypothesis sweep (2026-12-13, all tested live
from NWd, all negative): (1) fp-spi-sclk rate — stock HAL
sets DOUT to speed*4=50MHz via FP_SET_SPI_CLOCK (vendor
et5xx-spi.c), ours was 200MHz (div field 0); forcing
div=3 changed nothing. (2) SW_CONF register is at
sysreg+0x1004 in vendor DT (0x1008 is the usi_0_i2c
companion; our DTS offset is wrong and should be 0x1004)
— writing SPI(2) to 0x1004 changed nothing (vendor
usi_v2.c skips the FP secure channel anyway, so SK/S-Boot
own it). (3) PDMA0 PL330 at 0x1A2E0000: ID regs read sane
(CIDR0=0x0d), IP alive/clocked; ar/aw/inst wrapper regs
(0x1A2E4400/4420/4500) read 0 (default, SK-programmed).
(4) GICD ITARGETSR[382]=0x01 (CPU0) — targeted fine.
(5) Busy loops on all cores during invoke: no change.
(6) Pin polling during arg3: gpp0 DAT reads latch (0xe0
static, FUNC2 pads not observable), DRDY never toggles.
CMU baseline: mux0180=0x10, div1804=0, all gates 0x300000.
Invoke-time power re-sequencing (rmmod+insmod fppwr
immediately before arg2, stock HAL sequences right
before invoke) also changed nothing. Remainder is
SK-internal USI reset/mode state, not NWd-fixable with
anything found so far. Stock trustlet inventory
(/vendor/tee, UUID-suffixed): FINGER (ours), GATEKE
(Gatekeeper), KEYMST, PRVTEE, SSUPCA, STIMER, VLTKPR
(VaultKeeper), WVDRM, SKM, PROCA, FIVE, Dnload, dulDAR,
engmod, eseDrv, esecom, mst_TA, SSSTT{0c,ab}, plus
numeric 46/dead/0081/2081 and ffffffff-...-30. Driver
TAs in /vendor/tee/driver: SSSTT\x0b (TIMA blowfish
phys/crypto driver), MStmst (TA_MSTDRV, GPIO-MST
phys), Sboxdv (CryptoManager DRV), VLTKDV (VaultKeeper
driver) — all four register in our flow too (SW log
~17s: TIMA/CM/VaultKeeper/MST drivers registered), so
no missing driver TA explains FP SPI. phys:// users
surveyed across all 27 trustlets: FINGER (gpp0 pinmux),
eseDrv (eSE P61 pins, PERIC1), PROCA (kernel-integrity
cert checks, no MMIO relevance), the two TUI TAs
(dev://tzpc/tzasc for display/touch zones, loaded
on-demand only), and the four driver TAs (own HW).
None touches PERIC0/USI00/sysreg/CMU clocks; the
phys:// service itself works in our flow (SK builtin). MST is Samsung
Pay mag-stripe (TRACK1/2 ioctls via root mst_TA ->
driver TA_MSTDRV GPIO bit-banging); vendor
TEEC_OpenSession has no MST handling and is identical
to our port. Separately, BAuth_SessionOpen selects
between two FINGER UUIDs by session-type bitmask:
...46494e474502 ("FINGE\x02", types 1/5/6/7/9) and
...46494e474552 ("FINGER", types 3/8). The \x02
variant is registered in SK (ACSD hash differs) but
its image is in neither /vendor/tee nor the startup
container; deploying our FINGER image under it fails
hash check, and a size-0 PREPARE fails with "Unable
to upload ta image". Plain FINGER deploys/opens fine. Differential SPI test
via esecom TA (32-bit, SPI port 2, APDU/SCP03): deploys
and opens in our flow; invoke protocol cracked from its
handler (param_types must be exactly 0x67, two 4120-byte
memrefs) and commands dispatch normally (0x80000000|
cmd echo + status), but every SPI-reaching path sits
behind check_device_status/ICCC_read_data, which fails
here with "warranty_bit invalid" — no transceive ever
attempted, so the differential test is inconclusive.
SK-from-flash inventory: the 4MB boot LUN contains
S-Boot plaintext (vectors at 0xb6800), both CSMC
packages, startup_loader ELF, an SK-rodata-bearing
span at 0x1c6378-0x2a0078 (kernel exception strings,
kallsyms-style symbols, "dev://spi" at 0x29febd; no
vector table, no ADRP/ADR xrefs to its strings from
plaintext code, binary table data at its head), and a
fully-random ~256KB span at 0x210000-0x24ffff (the
encrypted Secure Payload S-Boot loads). No tlSecSPI*
strings anywhere; blowfish driver code is almost
certainly in the encrypted span, not disassemblable
from the flash dump. Other UFS LUNs: sdc/sdd empty,
sde is PIT. startup.tzar vs
startup_old.tzar entry sets are identical (87 files);
only libtzld.so hash/version differs (SK rejects the
newer container, accepts old). Remaining stock-vs-ours
differences: vendor NWd kernel drivers probing at boot
(vendor tzdev/usi/etspi SMC+clock actions), Android
property forwarding tzts→SK (our propshim is minimal;
no FP-related property names found in plaintext
strings), and startup container version path.
Idle-IP status checked at the correct PMU base
(0x15860000, IDLE_IP at +0x3e0): "10450000.spi" is
idle-ip index 50 (PMU_IDLE_IP1 bit18) and already
reads 0 (active) in our boot. Vendor spi-s3c64xx
marks it active at probe/runtime-resume even in
secure-mode (and enables both clocks there: gate =
GATE_USI00_USI, src = DOUT_CLK_PERIC0_USI00_USI — the
0x1e7/0x1fa pair), but the bit is already clear from
S-Boot defaults, so exynos_update_ip_idle_status()
is not the missing piece. MASK regs read all-ones
(reset state; only written at sleep entry). Vendor
spi-s3c64xx.c fetched to /tmp/opencode/spi-s3c64xx-vendor.c.
Full-stock-state combo test also negative: divider=50MHz
+ SW_CONF@0x1004=SPI + fresh power sequence + cmd1
Prepare invoked before cmd16 (fpclient5) — cmd16 arg2
still -1. Unfiltered SW log around a fresh arg2 shows
no extra lines; the WriteRead error returns ~200us
after commandId, i.e. synchronously-fast rather than a
long poll. Divider restored to stock 0 afterwards. EL3 SMC_CMD_REG
(SFR_R/SFR_W, the mechanism abox_gic.c uses for ABOX's
private GIC) tested from NWd: EL3 returns -1 for SW_CONF,
GICD IGROUPR11, USI00 regs and gpp0 — allowlist excludes
them, so no secure-view reads or mediated writes there.
Vendor etspi MC_FC_FP_PM_RESUME/CS_SET/SUSPEND SMCs are
suspend-cycle only and compiled out under CONFIG_TZDEV.
Clock-gating differential: raw-clearing USI00 gate bits
(0x202c/0x206c/0x2070 bit21) before cmd16 arg2 wedges
the whole system (SK SMC path stalls, watchdog resets
to fastboot; reproduced twice) versus baseline fast
-1 return with clocks on — proving SK blowfish does
reach USI00 MMIO/clock domain during transfers and
fails fast on a status check with clock running.
PL330 gating not similarly testable: its clock is
ACPM/QCH-mediated (vendor cal-if), no MMIO gate bit.
PIO vs DMA settled: vendor s3c64xx logic uses polling
PIO for len <= fifo_lvl (64B), DMA only above; SK
blowfish inherits it. Empirically, polling PL330
channel regs (DS/CPC/SA/DA/CC/INTSTATUS) from NWd
during cmd16 arg2 shows zero activity and all sticky
programming regs still 0 afterwards — SK never submits
DMA for these small transfers (cfg DMA byte is
capability for large image transfers only).
Samsung Pay TA (system partition, 53454d655345,
32-bit, SPI port 2, same gtoSPI APDU stack as
esecom): deploys/opens; invoke expects
param_types==0x65 and valid tciMessage APDU headers
— zero-payload invokes SIGSEGV the TA (SK isolates
it), so no SPI differential data from this avenue.
`fpclient2`
(`/tmp/opencode/`) does the full flow including the 2MB
invoke buffer; `fpclient4` adds an arg-word variant for
cmd16 probing.

## PL330 / SPI DMA (mainline fix)

A PL330 `pdma0` node at `0x1a2e0000` (GIC_SPI 64) and
`dmas = <&pdma0 3>, <&pdma0 2>` on `&spi_2` (madera) are
present in the board DTS so SPI DMA can be used.  The
mainline `spi-s3c64xx` driver was missing the controller's
4-byte DMA burst mode, and PL330 DMA request generation
stalled after one beat: RX with `maxburst=1` drained 1 word
then waited forever in WFP.  Enabling `S3C64XX_SPI_MODE_4BURST`
(MODE_CFG bit 0) + `maxburst=4` fixes DMA completions
(verified via PL330 RX probe: `MODE_CFG=0x787 burst=4`
drains 64B with 0xFF MISO).  The 4-beat burst requires the
transfer length to be a multiple of `(bpw/8)*4` and the
tx/rx buffers aligned to that size: an unaligned destination
(e.g. madera's probe buffer at `...666`) makes the PL330
AXI master fault (`FTC=0x20000` data_write_err) and corrupt
data.  `spi-s3c64xx-exynos9820-dma.patch` adds the 4BURST
programming and gates DMA (`can_dma`/`use_dma`) on that
alignment/divisibility, falling back to the existing IRQ
path otherwise.  Verified: clean madera probe, spidev
64B/128B aligned transfers complete via PL330 DMA (IRQ
count increases), 63B/65B fall back to IRQ without error,
and the fingerprint/TEEgris baseline is unchanged.


## Fingerprint SPI fixed (2026-12-16)

Root cause: `drivers/clk/samsung/clk-exynos9820.c` registered
`CLK_GOUT_PERIC0_SYSREG_PERIC0_PCLK` (`CMU_PERIC0+0x2058`) with
`CLK_IGNORE_UNUSED`; mainline's `exynos_arm64_init_clocks()` puts all
gate registers into manual mode and the bootloader left this gate's
CG_VAL clear, so the register stayed at `0x00100000` (manual off).
Stock keeps all gates in auto mode (`0x00200000`) and this gate on.
Because the secure FINGER SPI driver writes USI00's mode/SW_CONF
register in SYSREG_PERIC0 (`0x10421004`), gating SYSREG_PERIC0 PCLK
silently loses that write; USI00 stays unconfigured and every
Blowfish transfer times out (errno 62 / SPIWrite errno 16).

`clk-exynos9820-sysreg-pclk.patch` switches this gate to
`CLK_IS_CRITICAL`, so the clock core prepares/enables it during
registration. Verified on a clean boot: `0x10400000+0x2058` reads
`0x00300000`; `fpclient_timed /tmp/fp-trustlet.bin 0` completes
prep62=62, prep41=41 (3 ms), prep42=42 (3 ms), prep0 and logs the
sensor firmware `ET523_1.7.4_R3.6` (SW log `050115 : ET523_1.7.4_R3.6,
1.4.4.1.8`). The earlier failure evidence dossier has been removed now
that the root cause is fixed; the register isolation is summarized here.

## Fingerprint demo

`fp-demo/fp_demo.c` is a standalone FLOSS userspace demo for the deployed
stock EGIS ET523 FINGER trustlet.  It talks directly to TEEgris over the
standard Linux TEE device (`/dev/tee0`) as a static aarch64 Linux binary
with no proprietary userspace libraries (no `libbauthtzcommon.so`, no
`libteecl.so`, no Android bionic linker, no `propshim2.so`, no stock
`tzdaemon`/`tzts_daemon`).

Prerequisites on the phone:

- kernel with the SYSREG_PERIC0 PCLK fix and `teegris.ko` +
  `scsi_srpmb-teegris.ko` loaded, with `startup.tzar` extracted to
  `/lib/firmware/teegris/startup.tzar` and the vendor TAs
  (`/vendor/tee/*`, `/vendor/tee/driver/*`) symlinked into
  `/lib/firmware/teegris/`;
- `teegris-supplicant` running on `/dev/teepriv0`, and the FLOSS
  `global/drivers/tee/teegris/teegris-tzdaemon.c` binary bind-mounted over
  both `/vendor/bin/tzdaemon` (opens `CMD_OPEN_TZDAEMON_CONNECTION` and
  the built-in Trusted Storage TA `00000005-0005-0005-0505-050505050505`)
  and `/vendor/bin/tzts_daemon` (connects to `socket://acsd` and loads the
  4 driver TAs in `/vendor/tee/driver/`);
- `gkiw-fpctrl.ko` (or separate `fpclkhold`/`fppwr`/`fpdevctrl` helpers)
  holding `usi@104500c0` `ipclk` (`dout_peric0_usi00_usi`) at **50 MHz**
  (`12.5 MHz * 4`, matching `etspi_sec_spi_prepare`), driving sensor power
  GPIOs (`gph1-0` LDO, `gpg0-6` SLEEP, `gpg0-7` RST), and exposing
  `/proc/fpdevctrl`;
- calibration blob: **optional** — if `/tmp/calib.dat` is unavailable,
  pass `--calib /dev/null` to `fp_demo selftest` and `TA_CMD_PREPARE`
  generates a valid 22084-byte calibration blob (saved by `fp_demo` to
  `/tmp/calib_gen.dat`, read from `g_iobuf + 0x100014` where
  `be32(out + 4) + 0x74 == outlen`).

Build on the host (`build.sh` passes `-march=armv8-a` for Exynos9820):

```sh
device/samsung/beyond0lte/linux/fp-demo/build.sh
```

Run on the phone (no `LD_LIBRARY_PATH` needed):

```sh
/bin/fp_demo selftest --calib /dev/null
```

`selftest` is non-touch: it opens the FINGER session over `/dev/tee0`,
runs `TA_CMD_TYPE_CHECK(4)` (sensor type `3`), runs the `TA_CMD_PREPARE`
loop (`62` -> `Control_OP 83` + `/proc/fpdevctrl` power cycle +
`Control_OP 84`, then `41`, `42`, `0`, saving the 22084-byte blob to
`/tmp/calib_gen.dat`), and verifies initial enroll state (`op=4`, DRDY
wait).

Enroll (touch required):

```sh
/bin/fp_demo enroll --calib /tmp/calib_gen.dat --timeout 90 --template /tmp/fp.tpl --meta /tmp/fp.meta
```

This mirrors `FPBAuthService::enroll` (`*op = 1` on every call,
`gpa1-3` DRDY low wait at `0x15850024` bit 3 on `op=4`, `Enroll_Final`
finger-lift loop between touches until `out3[0] == 100`), then saves
the enrolled template and `Control_OP(45)` metadata.  Identify uses
those two files:

```sh
/bin/fp_demo identify --calib /tmp/calib_gen.dat -t /tmp/fp.tpl -m /tmp/fp.meta --timeout 60
```

Verified live on SM-G970F (`RF8M40550Q`) over the pure FLOSS stack
(`teegris.ko` + `teegris-supplicant` + `teegris-tzdaemon` + runtime
`/tmp/calib_gen.dat`): `selftest` passes (`RC_FP=0`) and hardware
`enroll` completes to `100%` (template saved: `112180` bytes; note
`Control_OP(45)` metadata fetch currently returns `ret=51`).  Earlier
runs with stock `calib.dat` also verified `identify` (match `ret=0`,
`out1=0,1` with `userinfo[0]=0xff`; mismatch `ret=32`).


## SoC & board thermal (TMU + CMGP ADC thermistors)

All 9 thermal zones are live under `/sys/class/thermal/thermal_zone*`:

- **SoC TMU (`exynos9820-tmu` via ACPM channel 9):** 5 zones (`big-thermal`,
  `mid-thermal`, `little-thermal`, `gpu-thermal`, `isp-thermal`), reading
  ~42–45 °C idle.
- **Board thermistors (`exynos9820-adc-thermal.patch` + `CONFIG_GENERIC_ADC_THERMAL=y`):**
  Exynos9820 CMGP ADC (`0x15c40000`, GIC SPI 84, `CLK_GOUT_CMGP_ADC_CMGP_PCLK_S0`)
  requires releasing soft-reset via `ADC_V2_CON1_SOFT_NON_RESET` (`BIT(1)`)
  after asserting `ADC_V2_CON1_SOFT_RESET` (`BIT(2)`), added as
  `samsung,exynos9820-adc` in `drivers/iio/adc/exynos_adc.c`.  Three board NTC
  thermistors are bound via `generic-adc-thermal` using the stock 23-point
  lookup tables converted to `(mC, mV)` in descending-mV order:
  - `ap-thermal` (ch 0): ~41.6 °C
  - `wf-thermal` (ch 2): ~34.5 °C
  - `pa-thermal` (ch 7, high-side NTC): ~34.3 °C
- **Battery (`max170xx_battery`):** ~27.0 °C.

## Camera autofocus (AK7374 VCM actuators)

Both rear wide (`S5K2L4`, `id=0`) and front (`S5K3J1`, `id=1`) cameras use
**AK7374** VCM actuators at I2C `0x0c` (product ID `0x0e` at reg `0xf3`):

- Rear wide: `usi_i2c_cam3` (`0x108900c0`, `sysreg_peric1 0x1014`) /
  `hsi2c_cam3` (`0x10890000`, GIC SPI 413, `gpc0-6/7` `FUNC_2`).
- Front: `usi8_sub_i2c` (`0x108f00c0`, `sysreg_peric1 0x102c`) /
  `hsi2c21` (`0x108f0000`, GIC SPI 419, `gpp5-2/3` `FUNC_3`).

`global/drivers/media/platform/fimc-is2/` (formerly `fimc-is-ak737x-af.patch`)
ports `fimc-is-actuator-ak737x.c` to Linux 7.2
(`CONFIG_CAMERA_ACT_AK737X_OBJ=y`), restores `s_ctrl`/`g_ctrl` dispatch through
`fimc_is_actuator_ops`, and wires standard `V4L2_CID_FOCUS_ABSOLUTE` (`0..511`)
on `/dev/video101` (rear wide) and `/dev/video102` (front).  Both actuators
verified live on SM-G970F (`product_id=0xE`, 8-step `0..511..0` sweep with zero
I2C errors).


## Camera OIS & dual-aperture (STM32 OIS MCU)

The rear wide camera (`S5K2L4`, `id=0`) uses an **STM32 OIS/aperture MCU** at
I2C `0x51` on `usi17_usi_i2c` (`0x109900c0`, `sysreg_peric1 0x104c`) /
`hsi2c37` (`0x10990000`, GIC SPI 427, `gph0-4/5` `FUNC_2`), powered by
`s2mpb02_ldo10` (`VDDD_1.8V_OIS`) and `s2mpb03_ldo7` (`VDD_VM_2.8V_OIS`), with
`gpio_mcu_reset = <&gpg0 6>` and `gpio_mcu_boot0 = <&gpm29 0>`.

`global/drivers/media/platform/fimc-is2/` (formerly `fimc-is-ois-mcu.patch`)
ports `fimc-is-device-ois_mcu.c` to Linux 7.2
(`CONFIG_OIS_USE=y`, `CONFIG_CAMERA_USE_MCU=y`, `use_ois;` + `use_ois_hsi2c;`
in `fimc_is/vender`).  Verified live on SM-G970F with zero I2C errors:
- Factory flash firmware version read from MCU: `CSA1MA1M` (`/sys/class/camera/ois/oisfw`)
- `fimc_is_ois_init_mcu` initializes OIS & gyro data on `/dev/video101` open and
  runs `ois_shift_compensation` on every AF focus step
- Mechanical dual-aperture (f/1.5–f/2.4): `rear_aperture_halltest` passes
  (`1,0x03c9`), and `fimc_is_mcu_deinit_aperture` parks cleanly to f/1.5 (`mcu status = 0`)

## Cellular modem (Exynos9820 Shannon 5000 / `s5000ap`)

The Exynos9820 integrates a Shannon 5000 (`s5000ap`) LTE baseband processor
communicating with the AP over shared DRAM (`modem_if@f0000000`, 185 MiB
`no-map`, IPC region at `+0x0b200000` 5 MiB, ZMB zerocopy region at
`+0x0b700000` 2 MiB) and the CP-AP mailbox (`0x15920000`, GIC SPI 41), with
PMU power control at `0x15860000` and `ap2cp_cfg` at `0x15020000`.

`global/drivers/net/wwan/exynos-s5000ap/exynos_s5000ap.c` adds a clean mainline Linux 7.2 WWAN driver
(`drivers/net/wwan/exynos_s5000ap.c`, `CONFIG_GNSS=y`, `CONFIG_WWAN=y`,
`CONFIG_EXYNOS_S5000AP=y`) exposing:
- `/dev/umts_boot0` (firmware/NV loading, EL3 SMC `0x82000700` signature
  verification, PMUCAL CP power-up via `SMC 0x82000501`, `STD_UDL` boot
  finalize handshake, and SBD `CMD_INIT_START -> CMD_INIT_END` bring-up)
- `/dev/umts_ipc0` (SIPC5 FMT control channel, ch 235) and `/dev/umts_rfs0`
  (RFS channel, ch 245)
- `rmnet0` (`ARPHRD_RAWIP` netdev): UL over SBD `QOS_NORMAL` (ch 11, tagged
  with `SIPC5_CH_RMNET0 = 10` in `size_v[31:16]`), DL over Shannon 5000 ZMB
  zerocopy ring (ch 11, 64 × 2 KiB cells in `ipc_base + 0x500000` with swapped
  `rp`/`wp`).

`modem-ctl/modem_ctl.c` is a standalone userspace loader and SIPC5/IPC41
control tool (`modem_ctl boot`, `probe`, `connect <apn>`, `auto <apn>`).
Verified live on SM-G970F with a Plus Poland data-only roaming SIM (IMSI
`260010197278522`) attached to Orange France LTE (`20801#`):
- Stock baseband `/dev/sda16` (`G970FXXU9ETLJ` / `MP 0.700`) + `/dev/sda3`
  (`efs/nv_data.bin`, 1 MiB) authenticated by EL3 SMC (`0x0`) and brought online
- LTE initial attach profile (`0x0D/0x14`, APN `internet`) + PDP CID 1
  (`0x0D/0x01`, `0x0D/0x04`) activated with carrier IPv4 (`10.x.x.x/32`, DNS
  `8.8.8.8`/`8.8.4.4`)
- Live IPv4 traffic over `rmnet0`: `ping 1.1.1.1` 4/4 (0% loss, 42–64 ms RTT),
  `ping 8.8.8.8` (56 B & 1028 B) 0% loss (35–61 ms RTT), and UDP TTL=2 packets
  reaching carrier core router `10.168.241.34` (`ICMP Time Exceeded`)

## USB-C / Host / PD (MAX77705 USBC)

`global/drivers/usb/typec/max77705-usbc/max77705-usbc.c`
(`CONFIG_TYPEC_MAX77705=y`) drives the MAX77705 USBC/PD/MUIC controller on
`i2c-3` (`3-0025`, `hw=0x1a fw=0x1a.0`), wired to the DWC3 role switch
(`10c00000.usb-role-switch`, `CONFIG_USB_DWC3_DUAL_ROLE=y`,
`CONFIG_PHY_EXYNOS5_USBDRD=y`) and the `max77705-otg-vbus` 5 V boost
regulator.

Verified live on SM-G970F (`RF8M40550Q`):

- `max77705-usbc 3-0025: MAX77705 USBC ready (hw=0x1a fw=0x1a.0 vbus=yes)`
- `max77705-usbc 3-0025: attached as SINK/DEVICE (CC1, bc=0x81)`
- `/sys/class/typec/port0/`: `data_role: host [device]`,
  `power_role: source [sink]`, `usb_power_delivery_revision: 3.0`,
  `usb_typec_revision: 1.2`, `orientation: normal`
- `/sys/class/usb_role/10c00000.usb-role-switch/role`: `device`

USB-PD capability/PDO reading has been added to `max77705-usbc.c` using the
`CURRENT_SRCCAP` (`0x30`) MCU opcode: on `PDMSG_SNK_PSRDY` / `PDMSG_SRC_PSRDY`,
the driver parses `num_pdo` (`buf[1] & 0x7`), `sel_pdo` (`(buf[1] >> 3) & 0x7`),
and up to 7 little-endian 32-bit PDOs (`buf[2..]`), logs fixed/PPS PDOs to
dmesg, and registers them with the Linux `usb_power_delivery` class on the
partner (`typec_partner_usb_power_delivery_register()` +
`usb_power_delivery_register_capabilities()`).

Verified live on SM-G970F (`RF8M40550Q`, kernel `#266`) over Wi-Fi ADB
(`gkiw-adbd --tcp 5555`, `wlan0` at `192.168.1.147`) with USB-C unplugged:

- **USB-C Host mode (`CC1`/`normal` & `CC2`/`reverse`):**
  - Automatically enables `OTG 5V VBUS` boost, switches `10c00000.usb-role-switch`
    to `host`, and brings up `xhci-hcd` (`usb1` 480 Mbps, `usb2` 10 Gbps).
  - Enumerated a **VIA Labs `2109:2813` USB2.0 Hub** (4 ports) and downstream
    **Generic `05e3:0749` USB3.0 Card Reader** (`/dev/sdf`).
  - Enumerated a **Kingston DataTraveler Duo** (`0951:173c`, `248 GB / 231 GiB`,
    `/dev/sdf1`, `/dev/sdf2`) on both `CC1` (`normal`) and `CC2` (`reverse`)
    at **`20.0–21.3 MB/s`** read speed (`16.0 MB` in `0.751–0.798 s`, 0 errors).
  - Both orientations currently enumerate on USB 2.0 (`usb1`, 480 Mbps); the
    USB 3.x SuperSpeed combo PHY lane mux is not brought up yet.
- **USB-PD 3.0 negotiation & PDO reading:**
  - Charger attached as `SINK/DEVICE` (`power_operation_mode: usb_power_delivery`,
    `supports_usb_power_delivery: yes`, `usb_power_delivery_revision: 3.0`,
    `Charging`, `online=1`).
  - All 7 PDOs populated under `/sys/class/usb_power_delivery/pd0/source-capabilities/`:
    4 fixed (`5V/3A [selected]`, `9V/3A`, `15V/3A`, `20V/5A`) and 3 PPS
    (`5-11V/5A`, `5-16V/5A`, `4.5-20V/5A`).
  - Dock passthrough initially selected `PDO1: 5V/500mA` (dock subtracts its
    own budget) and surfaced a pre-existing `guard(mutex)` bug inside unbraced
    `case:` labels in `max77705_usbc_handle_pd()` (double `mutex_unlock` Oops
    on `PDMSG_GET_VBUS_OFF`/`PRSWAP_SWAPTOSNK`), fixed by switching to explicit
    `mutex_lock()`/`mutex_unlock()`.
  - With `OPCODE_SRCCAP_REQUEST` (`0x32`, `max_pd_mv=9000` module param) and
    the Oops fix live-verified on kernel `#267`, the phone requests and
    negotiates **`PDO2: 9000 mV / 1780 mA [selected]`** simultaneously with
    **USB Host mode** (`data_role: [host] device`, `power_role: source [sink]`,
    `power_operation_mode: usb_power_delivery`, `usb_role: host`,
    `2109:2813` hub + `05e3:0749` card reader enumerated, `0` Oops).
  - Inverted/truncated dock PPS APDOs (`PDO5..7`: `raw=0xc00c30f5`,
    `0xc000312c`, `0xc0002d2c`) are flagged cleanly in dmesg.
  - Note on USB 3.x SuperSpeed: reusing GS101's `gs101_pipe3_init()` on
    Exynos9820 aborts reading `reg_pma + 0x700` even with all `CMU_FSYS0A`
    clocks enabled (`ctrl_aclk`, `ctrl_pclk`, `scl_pclk`, `ref_pll`); needs
    the vendor Exynos9820 USBDP Gen2 v4 PMA init sequence.

### USB 3.1 SuperSpeed, PPS, DisplayPort Alt Mode & DECON2 (Linux 6.18.67)

Verified live on SM-G970F (`RF8M40550Q`, `beyond0lte-6.18`):

- **USB 3.1 SuperSpeed (`5000M`) on both orientations:**
  - Wired `CMU_FSYS0A` USBDP gates in `exynos9820_core_clk_names`, cleared
    `LINKCTRL_FORCE_RXELECIDLE`, and added vendor Exynos9820 `GUSB3PIPECTL` /
    `DWC3_LLUCTL` / `DWC3_LSKIPFREQ` setup after `dwc3_core_soft_reset()`.
  - **Host mode:** Kingston DataTraveler Duo (`0951:173c`) enumerated at
    `5000M` on both `CC1` (**78.1 MB/s**) and `CC2` (**77.0 MB/s**), 0 errors.
  - **Gadget mode (`5000M` USB 3.0 ADB):** Hardware SuperSpeed peripheral
    mode works on both orientations once `global/harness/linux/adbd.c` provides
    `FUNCTIONFS_HAS_SS_DESC` (`1024 B` bulk endpoints + `USB_DT_SS_ENDPOINT_COMP`
    descriptors; without SS descriptors `composite.c` reported
    `bNumConfigurations = 0` at `USB_SPEED_SUPER`). Verified live on SM-G970F
    with bit-exact 16 MiB random roundtrips over `5000M` USB 3.0 ADB (`bcdUSB 3.20`,
    `state=configured`): **`CC1` (`port=0`) 57.0 MB/s pull** and **`CC2` (`port=1`)
    58.6 MB/s pull**.
  - **Cold-boot-from-2ndstage SuperSpeed fix (`exynos9820-dp-drm.patch`):**
    Without unplugging after `fastboot boot`, early `dwc3` probe previously
    powered up USB3 PMA RX termination while `DCTL.RUN_STOP=0`, causing the
    host xHCI port to time out `Polling.LFPS` into `SS.Inactive` / device
    `Compliance` (`DSTS USBLNKST=0xa`). Fixed by keeping `usbdp-g2` PMA in
    `LOW_PWR` while `orientation == NONE` (and on `PIPE3` `phy_exit()`),
    clearing `CLKRST_LINK_PCLK_SEL` + holding `SECPMACTL_PMA_LOW_PWR` for
    60 ms (`>12 ms` `tRxDetectQuiet`) before PMA re-init, and invoking
    `phy_set_mode(usb3_phy, PHY_MODE_USB_DEVICE)` inside
    `dwc3_gadget_soft_connect()` right before `dwc3_core_soft_reset()` +
    `RUN_STOP=1`. Verified live: cold-boot straight from 2ndstage without
    unplugging enumerates directly at `5000M` (`state=configured`, USB 3.0
    ADB shell verified) on both **`CC1`** and **`CC2`**, plus clean hot-flip.
- **Boot watchdog fix:**
  - Disabled `&watchdog_cl0` in `board.dts` so `s3c2410_wdt` does not stop
    2ndstage's 60s boot watchdog on probe.
- **USB PD PPS (`max77705-usbc`):**
  - Added `pps_request` (WO) and `pps_status` (RO) sysfs attrs using
    `OPCODE_SET_PPS (0x3c)`, `OPCODE_APDO_SRCCAP_REQUEST (0x3a)`, and
    `OPCODE_GET_PPS_STATUS (0x3b)`. Live-verified `5 8400 3000` and
    `5 9600 3000` on a PPS charger.
- **DisplayPort Alt Mode (`max77705-usbc`) + `displayport@130b0000` + `DECON2` (`0x19050000`):**
  - Unmasked all 8 VDM IRQs (`MAX77705_VDM_INT_M_INIT = 0x00`), added
    `OPCODE_SET_ALTMODE (0x55=0x03)` and VDM `DISCOVER_IDENTITY` → `SVIDS` →
    `MODES` → `ENTER_MODE` → `DP_CONFIGURE` negotiation, plus `PD msg`
    `0x42/0x66/0x67/0x68` `DP_STATUS`/`DP_CONFIGURE`/`ATTENTION` response
    decoding.
  - Added `exynos9820_dp_aux.c` (AUX/DPCD/EDID, 4-lane HBR link training,
    internal `SA_CRC`, 1080p60 BIST, and `DECON2` `0x19050000` → `OUTFIFO0` →
    `DP_IF` → `DP0` bring-up).
  - **Root cause found for black screen after link training**: `PCS_LANE_CONTROL`
    (`0x3004`) and `phy_tune` lane map must use `dp_sw_sel = !sbu_sel`
    (`sbu_sel=0` → `0x1023`/`map_rev`, `sbu_sel=1` → `0x2310`/`map_norm`),
    matching vendor `displayport_drv.c:2655-2656`. Fixed `CMN_REG0009` (`0x0024`)
    `ANA_AUX_TX_LVL_CTRL` shift to bits `[6:3]` (`0x0d << 3`).
  - **Live-verified on Xreal/Nreal Air glasses (`VID 0x3318`, `3318:0424`):**
    - `OTG 5V VBUS` enabled, USB2 `3318:0424 Air` enumerated (4 HID interfaces).
    - Full `DPCD` (`12 0a 84 00...`, DP 1.2 HBR 4-lane) and 128-byte EDID
      (`MRG`, `Air`, `1920x1080@60Hz`).
    - 4-lane HBR (10.8 Gbps) link training locked (`77 77 01 00`), `pwr=0x01`
      (D0), 1080p60 AVI InfoFrame sent.
    - **1080p60 BIST color bars** displayed live in the glasses.
    - **Real `DECON2` (`0x19050000`) → `DP0` (`0x130b0000`)** video mode
      running at **60 Hz** (`fcnt 15 -> 75 in 1s`, `lh=0`, `dpconn=0x32`,
      `int=0x3000`, `eint=0`, `STRM_VALID_MON=1`, `DPCD 0x205 = 0x01 IN_SYNC`)
      displayed live **solid green**, **solid blue** (and half-height pure
      red, likely 5V OTG / micro-OLED peak-red current limit), plus clean
      stop-wait (`RUN_STATUS=0` poll + drop `LH_PWR_ON`).
    - **Pin D 2-lane PHY mux** (`CMN_REG00A2` `0x0288` = `0xcc` / `0x33`)
      verified for `lanes == 2`.
    - **Real `DECON2` `WIN0` DMA (`GF1`)** live-verified (`decon2_fps=60`,
      `crc=cfa8/7b5c/412d/7727`, `idma_irq=0x00010001`, `dpp_irq=0x00010001`,
      `err=0`) displaying a full 1920×1080 test pattern alongside `DECON0`'s
      phone screen (`WIN5` / `GF0` at `0xca000000`). Three root causes fixed:
      1. Shared blender window regs (`0x1000..0x1018`) live in **`DECON0`
         (`0x19031000`)**, not `DECON2` (`0x19051000`), per vendor
         `decon_reg.c:1912-1916`.
      2. Preserved `IDMA_IN_CON` `BIT(25)` (`0x02000000`) when selecting
         `XRGB8888` (`4 << 11`).
      3. Used real contiguous physical DRAM (not `decon0`'s translated IOVA
         `0xff800000`, since `SysMMU` is bypassed while `simpledrm` runs).
    - **Proper DRM/KMS/DP/fbdev driver (`exynos9820-dp 1.0.0`,
      `CONFIG_DRM_EXYNOS9820_DP=y`):**
      - `late_initcall()` probe registers `/dev/dri/card1` + `card1-DP-1`
        (`DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC`) alongside `card0`
        (`simpledrm`).
      - Standard `drm_dp_aux` + `drm_edid_read_ddc()` reads the real Xreal Air
        EDID over `drm_dp_aux.ddc` (**3× `1920x1080` modes**).
      - `drm_gem_dma_helper` allocates contiguous `linux_cma` DRAM
        (`0x98e00000`, 32-bit DMA mask, no SysMMU) and `drm_client_setup()`
        creates **`/dev/fb1`** (`1920,1080`, 32 bpp, stride `7680`).
      - `atomic_enable()` trains the link (4-lane HBR, `LOCKED` → `PASSED`),
        computes dynamic timings / MVID / NVID / AVI InfoFrame / `TU`
        (`13.200000000` for 4-lane HBR, `26.4` for 2-lane HBR), and runs at
        **`decon2_fps=61`** (`err=0`, `int=0x3000`, `eint=0`, `mapi=0`).
      - Live-verified visually by writing `/dev/urandom` to `/dev/fb1`
        (static on top half of the glasses, black below).
      - **Auto-HPD (`max77705-usbc` → `exynos9820_dp_hpd_notify`)**: wired
        `DP_CONFIGURE` (150ms settle, passing CC orientation and Pin C/D lane
        count) and detach to `drm_kms_helper_hotplug_event()`. Verified live
        on initial plug-in (`card1-DP-1` → `connected`, `/dev/fb1` created
        246 ms after `DP CONFIGURE`) and unplug/replug (`dp_drm_stop_hw()` on
        detach and before `dp_train_link()`, re-locking in 34 µs and returning
        at `decon2_fps=62`, `mapi=0`, `err=0`).
      - **CC2 / combo-PHY / link-training hardening (`dpdrm12`–`dpdrm17`)**:
        - `phy-exynos5-usbdrd.c`: added `exynos9820_usbdrd_dp_notify()` to skip
          `phy_power_off`, `SECPMACTL_PMA_LOW_PWR`, and unnecessary PMA resets
          while DP Alt Mode is active (checking `SECPMACTL` before skipping
          `pipe3_init()`).
        - `exynos9820_dp_aux.c`: cleared `DP_AUX_PN_INV` to `0` on both
          orientations (external SBU switch already swaps P/N; vendor never
          calls `displayport_reg_set_aux_pn_inv()`), added `aux_lock` + 3×
          retry in `dp_aux_xfer()`, called `dp_drm_stop_hw()` under `dp->lock`
          in `train_link_store()`, added vendor `udelay(60)` reset-hold and
          init ordering (`0x028c`, `TXCLK_INV`, `0x0288`, lane count,
          `ENHANCED_MODE` before releasing `0x038c`), respected `DPCD[0x0e]`
          in CR (`cr_us = rd_int * 4000`, clamped `rd_int <= 4`), wrote
          `DPCD[0x107..0x108]` (`SSC off`, `ANSI 8B/10B`), tried
          lowest-sufficient rate `{0x06, 0x0a, 0x14}` first, and logged
          `DPCD[0x200..0x201]` / `0x600` / `0x400..0x40b`.
        - `max77705-usbc.c`: prefers Pin D (`0x08`) on C+D docks, 8-slot
          `pd_msg` FIFO, removed spurious `0x42 → DP_STATUS` read, added
          `hpd`/`hpd_irq` edge handling in `parse_dp_status()`, and 80 ms
          `CC1_CONNSTAT_WATER` debounce with DP state teardown.
        - Re-verified **Xreal Air on `CC2` (`sbu_sel=1`, Pin C, 4-lane)**:
          auto-detected, read `DPCD` cleanly (`pwr=0x01 cnt=0x01`), locked CR
          at `sw=2, pe=0` and passed EQ on try 0 (`st=77 77 01 00`,
          `bw=0x06`, `tu=22.0`).
  - **VIA `2109` USB-C HDMI dock (`DP caps=0x00000c05`, C+D; Parade `PS176` / `176GB0`, FW `7.55`):**
    - `PDO2: 9000 mV / 1780 mA [selected]` with external PD power (and works
      bus-powered as `SOURCE/HOST`); **USB 3.0 Card Reader** + USB 2.0 hub
      enumerate alongside DP Alt Mode.
    - Full **23-mode HDMI monitor EDID** read over `drm_dp_aux.ddc` onto
      `card1-DP-1`; `DECON2` runs at `61–62 FPS` (`mapi=0`, `err=0`).
    - `DPCD = 12 14 c2 01 01 15 01 81 00 01 04 01 0f 00 01 00` (`rev=1.2`,
      `HBR2`, `max_ln=2`, `TPS3=1`, `rd_int=0x01` → `4000 us`),
      `DP sink: pwr=0x01 cnt=0x01 irq=0x00`, `ds=0b 78 02 11`.
    - **100% HBR2 (`0x14`) CR lock** (36/36 consecutive runs), then saturated
      symbol errors (`DP sym_err_cnt: ln0=0xffff ln1=0xffff`) across full
      5-register TX analog sweep (`amp/post/pre/idrv/accdrv`), all 16
      `PCS_LANE_CONTROL` P/N inversions, all 15 `PCS_CONTROL` bit/byte/lane
      swaps, SSC, burst-EQ, USB3-unbind, and bus-powered modes.
    - **Confirmed hardware fault on the dock itself**: the same dock fails to
      output HDMI on other hosts, HDMI cables, and monitors too (meaning our
      Exynos9820 DP + Pin D + combo PHY stack is clean; all 7 bugs fixed
      during this investigation remain verified on Xreal Air `CC1` & `CC2`).
  - **DisplayPort SST1 Audio (`Exynos9820 DP Audio`, ALSA card 1 `/dev/snd/pcmC1D0p`):**
    - Implemented DP SST1 audio directly in `exynos9820_dp_aux.c`:
      - Hardware sine-wave generator (`audio_bist` sysfs, `SST1_AUDIO_BIST_CONTROL` `0x5830`) + Audio InfoFrame (`0x5c50..0x5c58`) + IEC958 channel status (`0x5834`/`0x5860`).
      - Standard ALSA PCM playback card (`ExynosDP`, pinned to card 1 so `beyond-audio` remains card 0): `S16_LE` (`PACKED_MODE2`) and `S24_LE` (`NORMAL_MODE`), `32–192 kHz`, `2–8 ch`, feeding `SST1_AUDIO_DATA_WRITE_FIFO` (`0x130b5818`) via a paced `hrtimer` targeting `MASTER_AUDIO_BUFFER_LEVEL` (`0x583c[11:5]`).
    - Verified live on **Xreal Air glasses** switched to **DP Audio mode** (hold Brightness `+` ~6 s past the 1st 3D-SBS beep until the 2nd beep):
      - USB audio (`cls=01`) drops out and EDID switches from 128 B (`ext_cnt=0`) to 256 B with a CEA-861 Audio Data Block (`basic_audio=True`, `SAD: 09 04 01` → LPCM 2ch 48 kHz 16-bit).
      - Both the hardware `audio_bist` sine wave and ALSA PCM stereo playback (`Left 440 Hz → Right 660 Hz → Both` at 48 kHz S16_LE) were heard audibly on the glasses with L→R→Both stereo separation alongside `/dev/fb1` video output.
      - Note: on RBR (`bw=0x06`), FIFO telemetry drained at `~1.63×` nominal (`~78.3k words/s` at 48 kHz with vendor `n_aud_master[0]=81000000`), worth tuning `SST1_NAUD_MASTER_MODE` if exact pitch/pacing is needed later.
  - **Anker USB-C Hub (`Gsclnk` DP 1.4-to-HDMI bridge + VIA `2109:0822`/`0817` USB3.1/3.0 hubs + Realtek `0bda:8153` GbE + `058f:8468` card reader; `DP caps=0x00000c05`, C+D):**
    - **First-try full pass in 2-lane Pin D (`pin=0x08`) on BOTH `CC2` (`sbu_sel=1`, `dp_sw_sel=0`) and `CC1` (`sbu_sel=0`, `dp_sw_sel=1`) orientations**:
      - Auto-HPD registered `/dev/fb1` and read the full 23-mode HDMI EDID (`1920x1080@60` preferred).
      - Link training (`rev=0x12`, `max_bw=0x14`, `max_ln=2`, `TPS3=1`, `rd_int=0x04` → `16 ms` CR/EQ): CR locked on try 1 (`sw=2,2 pe=0,0`), **EQ (TPS3) passed on try 0** (`st=77 00 81 00`, 2 lanes @ HBR `bw=0x0a`), **0 symbol errors on both lanes** (`DP sym_err_cnt: ln0=0x8000 ln1=0x8000`).
      - `DECON2` drove clean **1920×1080@60** (`decon2_fps=61`, `tu=26.4`, `mapi=0`, `err=0`) with full-screen color bars visually verified on HDMI capture on both `CC1` and `CC2`.
      - **Full 5 Gbps USB 3.0/3.1 coexistence** simultaneously alongside active HDMI output on both orientations (`2109:0822`, `2109:0817`, `0bda:8153`, `058f:8468` all enumerated at `5000M`).
      - **Live USB-PD passthrough charging**: plugging PD into the hub executed PR_SWAP cleanly, negotiated `PDO2: fixed 9000 mV / 2220 mA [selected]` (`max77705-charger` `status=Charging, online=1`, positive battery charge current), re-enumerated all 4 USB3 (`5000M`) devices, and resumed clean 1080p60 HDMI output after a brief PR_SWAP blink. Also updated `max77705-usbc.c` to clear `dp_configured` on `DISCOVER_MODES` so stricter docks that reset their Pin D mux during PR_SWAP always receive a fresh `DP CONFIGURE`.
  - **S6E3FA7 Display Overclocking (`84.6 Hz` instant / `97.80 Hz` with fast FFC trim, full `1080x2280`; D-PHY pushed to `2.40–2.91 Gbps/lane`):**
    - Patch: `exynos9820-display-overclock.patch` (adds `< 1500 Mbps` and `>= 1500 Mbps` HS-mode D-PHY timing rows up to `2912 Mbps/lane` + `MC_DESKEW_CON0` `SKEWCAL_EN` in `phy-exynos9820-dsim.c`, `burst_clk_override` / `underrun_lp_ref_override` module params in `samsung-dsim.c`, `/sys/kernel/debug/decon_pause` in `exynos9820_drm_decon.c`, and `/sys/kernel/debug/s6e3fa7_dcs` in `panel-samsung-s6e3fa7-beyond0.c`).
    - **MIPI DSI link bandwidth (`< 1500 Mbps` mode, `S=2`, `HSTX_CLK_SEL=1`, `SKEWCAL_EN=0`)**: stock `1143 Mbps/lane` (`4.57 Gbps`) hits its uncompressed `1080x2280x24b` ceiling at `74.13 Hz` (`FR/TE=1.000`, drops TE pulses at `76.5 Hz`). Raising the link to **`1488.5 Mbps/lane`** (`5.954 Gbps`, `P=2, M=229, S=2, K=0`, `cmd_underrun_lp_ref=0x1230`) locks cleanly with zero DSI errors (`reg 0x05 = 0x00`) and sustains `FR/TE=1.000` up to **`96.52 Hz`**.
    - **Pushing D-PHY past `1500 Mbps/lane` (`>= 1500 Mbps` HS mode, `S=1`, `HSTX_CLK_SEL=0`, `SKEWCAL_EN=1`)**:
      - Using `P=2, S=1, K=0` sets `F_hs = F_vco = 13 * M` Mbps (keeping the PLL VCO inside its proven `1.5–3.0 GHz` envelope), clearing `HSTX_CLK_SEL` switches timing counters to HS byte-clock units, and setting `MC_DESKEW_CON0` bit 0 enables skewcal.
      - **Timing cliff at `1920 Mbps/lane`**: vendor `dphy_timing[]` works cleanly up to `1911 Mbps/lane`, then stalls the DSIM SFR TX FIFO (`DSIM_FIFOCTRL=0x25007`, 2 headers stuck) at `>= 1924 Mbps/lane` where the vendor table steps `hs_prepare/hs_zero/hs_trail` from `(8, 15, 7)` to `(9, 14, 8)`. Keeping **`hs_prepare=8, hs_zero=15, hs_trail=7`** completely removes the cliff and unlocks the link past the MIPI D-PHY v1.2 `2.5 Gbps/lane` spec!
      - **Measured D-PHY sweep (`S6E3FA7` `reg 0x05` DSI error counter + uncompressed `1080x2280x24b` `FR/TE=1.000` wire ceiling)**:
        - `1560` / `1703` / `1898` / `1911` / `2002` / `2106 Mbps/lane`: `0x05 = 0x00` (`1703` → `102.7 FPS`, `1898` → `123.7 FPS`, `2106` → `134.2 FPS`).
        - **`2496 Mbps/lane`** (`9.984 Gbps`, D-PHY v1.2 max): `0x05 = 0x00`, wire ceiling `~162 Hz`.
        - **`2600 Mbps/lane`** (`10.40 Gbps`, `+127%` over stock): `0x05 = 0x00` across >9,000 frames (>500B bits, multi-minute soak), sustains **`169.58 FPS` (`5.90 ms/frame`, `FR/TE=1.000`)** uncompressed `1080x2280x24b`.
        - **`2704 Mbps/lane`** (`10.82 Gbps`): `0x05 = 0x00`, `169.6 FPS`.
        - `2808` / **`2912 Mbps/lane`** (`11.23` / `11.65 Gbps`, `+155%` over stock): passed 1,534-frame `169.6 FPS` sweep with `0x05 = 0x00`, but marginal across cold reboots (`INIT_05` timeout / ADB drop on repeat boot).
        - `2990 Mbps/lane` (`11.96 Gbps`): `INIT_05 = 0x00`, scans out `169.6 FPS`, **`FINAL_05 = 0x80`** (physical silicon eye-closure / DSI bit-error threshold). Keeping `EDGE_CON_EN=1` (`0x7133`) outperforms vendor `0x7033` (which fails `2990 Mbps` outright).
      - **Visual GRAM write-bandwidth constraint (`burst_clk / f_OSC <= ~28.5 Mbps/Hz`)**:
        - Even with `reg 0x05 = 0x00`, exceeding `burst_clk / f_OSC ≈ 28.5 Mbps/Hz` (`T_write < ~52% × T_frame`) produces periodic ~16-band vertical tearing-like corruption on moving content while static images look clean: at stock `59.74 Hz` (`16.74 ms`), `1560` and **`1703 Mbps/lane`** (`28.51 Mbps/Hz`, `9.0 ms` write) are visually clean, whereas `1807` (`30.25 Mbps/Hz`, `8.5 ms`) and `2002 Mbps/lane` show the 16-block artifact.
        - Raising `f_OSC` by `+42%` (`0xFD[0]=0x3f`, `84.66 Hz`, `11.81 ms/frame`) immediately cleans up both **`1807 Mbps/lane`** (`21.34`) and **`2405 Mbps/lane`** (`28.41`, `6.4 ms` write — visually verified 100% clean!), while `2600 Mbps` at `86.5 Hz` (`30.06`) glitches again.
        - **Root-cause proof (not scanout tearing or host buffer race)**: `0x45` (`GET_SCANLINE`) confirms `S6E3FA7` scans `0 → 2280` once per TE (`138.9 lines/ms`, TE right before line 0), so at `delay = 0` (`1807 Mbps @ 59.74 Hz`) DECON finishes line 2280 when the panel is only at scanline `1143` (write stays strictly ahead of read). Shifting DECON's write phase via a TE-delayed `hrtimer` (`0`, `7500`, and `7950 µs` finishing at scanline `2271/2280`), panel `0x44`/`0xB9` (`0xB9[0]` bit 4 = hardware `TE ÷ 2`), and quad-buffering (`drm_oc_bench4`) all leave the 16-block glitch completely unchanged — proving it is an internal `S6E3FA7` DSI-to-GRAM write-FIFO overflow whose clock scales with `f_OSC`, not scanout tearing.
    - **Seamless hardware D-PHY shadow PLL hopping (`780 – 1755 Mbps/lane` live on stock `S=2` boot)**:
      - Exynos9820 EVT1 (`DSIM ver=0x2030000`) implements hardware shadow PLL updates for command mode: set `DSIM_PHY_PLL_CON2` bit 15 (`USE_SDW`), `PLL_CON8[15:0]` (`PLL_STB_CNT = 450 * P = 900`), write new `M` (`PLL_CON2[9:0]`) and `K` (`PLL_CON1[15:0]`), pulse `DSIM_OPTION_SUITE` (`0x010C`) bit 0 (`UPDT_EN = 1`), wait one frame, then clear `UPDT_EN` and `USE_SDW` (exposed via `/sys/kernel/debug/dphy_pll_sdw` and `/sys/kernel/debug/dsim_sdw_upd`).
      - Starting from a **100% stock `1143 Mbps/lane` (`S=2, P=2, M=176, K=0xd89e`) boot** with **zero lane-timing changes, zero modeset, and zero blink**, live shadow PLL hopping cleanly spans **`M = 120` (`780 Mbps/lane`, `VCO = 1.560 GHz`) up to `M = 270` (`1755 Mbps/lane`, `VCO = 3.510 GHz`)** — a `2.25×` live span with `PLL_STAT0 = 1` and `reg 0x05 = 0x00` throughout!
      - Verified live end-to-end on a single stock `1143 Mbps` boot: bi-directional hopping **`47.94 Hz @ M=176 (1143 Mbps)` ↔ `84.85 Hz @ M=229–245 (1488.5–1592.5 Mbps)` ↔ `97.89 Hz @ M=245–270 (1592.5–1755 Mbps)`** (with `0x45 = 0x084a → 0x0784`, visually verified clean at `97.89 FPS`, `0x05 = 0x00`), keeping `burst_clk / f_OSC` safely below `28.5 Mbps/Hz` across the entire **`44.5–97.9 Hz`** range.
    - **Wired seamless multi-Hz DRM modes (`45 / 48 / 50 / 60 / 68 / 78 / 85 Hz`, fastset + DDR-self-refresh-optimal D-PHY clocks)**:
      - `panel-samsung-s6e3fa7-beyond0.c` exposes 7 full-width `1080×2280` DRM modes (`60` preferred, `85`, `78`, `68`, `50`, `48`, `45` Hz), each paired with a high D-PHY clock targeting `~27 Mbps/Hz` (`1625 / 1755 / 1755 / 1755 / 1352 / 1300 / 1209 Mbps/lane`, maximizing DDR self-refresh idle time to ~43–44% at `45–60 Hz` while staying safely under the `28.5 Mbps/Hz` GRAM write-FIFO limit).
      - `samsung_dsim_atomic_check()` clears `crtc_state->mode_changed` on refresh-rate-only switches with identical geometry (true DRM fastset — skips panel disable/reset/enable), `decon_atomic_flush()` updates `drm_calc_timestamping_constants()` and triggers `samsung_dsim_update_vrefresh()`, and `panel-samsung-s6e3fa7-beyond0.c` orders D-PHY shadow PLL hop (`phy_configure()` while powered + `DSIM_OPTION_SUITE` bit 0) vs `0xFD[0]`/`0xFE[0]` latch by direction (going down: lower PLL first; going up: raise `f_OSC` first).
      - Visually verified live via standard `DRM_IOCTL_MODE_SETCRTC` across all 7 modes (`60 → 85 → 78 → 68 → 50 → 48 → 45 → 85 Hz`): `59.74 / 84.67 / 77.66 / 68.64 / 49.95 / 47.87 / 44.44 FPS` measured, `11–13 ms` switch without PLL hop, `40–54 ms` with PLL hop, zero blinks, zero `decon_stop`, `reg 0x05 = 0x00`.
      - **DRM client exit / fbdev restore stall fix (`exynos9820_drm_decon.c`)**: `decon_atomic_check()` rejects an active CRTC with zero enabled planes (`-EINVAL`, preventing `atomic_remove_fb()` from triggering DECON with `DECON_DATA_PATH_CONTROL_0 == 0`, which wedged DECON in `IDLE=1, RUN=0`), and `decon_disable_vblank()` leaves `DECON_FRAME_DONE_INT_EN` unmasked while enabled so `decon_irq()` keeps re-arming `DECON_HW_TRIG_EN`. Verified across back-to-back `drm_modes_test` exit → `fbdev` restore → reopen cycles with continuous 60 Hz IRQs in between, zero DRM warnings, and `reg 0x05 = 0x00`.
      - **`s6e3fa7_set_brightness(0)` HBM safety fix (`panel-samsung-s6e3fa7-beyond0.c`)**: writing `0x51 0x00` to `S6E3FA7` disables AOR dimming and drives the OLED into blinding full-white HBM (`~5.8 W` / `1.4 A`). Clamped `0x51` to `[1, 255]` (`brightness = 0` now stays dim and cool).
      - **Unblanked auto-self-refresh, PSR, and blanked idle power (`BL=10`, black `/dev/fb0`, `125 mA` USB clamp on `max77705-charger`, `max170xx_battery`, `bus-mif` + `bus-int` active, `reg 0x05 = 0x00`)**:
        - `60 Hz @ 1143 Mbps` (stock, `simple_ondemand` → `mif=845 MHz`, `int=400 MHz`, `irps=60.9%`): **`1519 mW`** (`-355.9 mA`)
        - `60 Hz @ 1625 Mbps` (`M=250`, `simple_ondemand` → `mif=546 MHz`, `int=200 MHz`, `irps=70.0%`): **`1198 mW`** (`-280.4 mA`, **`-321 mW`** vs stock; fixed `mif=546 MHz`: `1001 mW`, fixed `mif=421 MHz`: `1040 mW` vs `1056 mW` at `1143 Mbps`)
        - `60 Hz @ 1755 Mbps` (`M=270`, `simple_ondemand` → `mif=546 MHz`, `int=200 MHz`, `irps=71.6%`): **`1061 mW`** (`-248.9 mA`, **`-458 mW`** vs stock)
        - **Unblanked PSR** (`decon_pause=1`, 0 Hz DMA, `irps=0.6%`): **`895 mW`** (`-209.7 mA`, **`-624 mW`** vs stock; fixed `mif=421 MHz`: `933 mW`, fixed `mif=546 MHz`: `969 mW`)
        - **Automatic on-demand command-mode PSR** (`exynos9820_drm_decon.c`, `exynos_drm_fb.c`, `exynos_drm_fbdev.c`): `decon_atomic_flush()` and `decon_enable_vblank()` arm `HW_TRIG_EN` under `trig_lock`, `decon_disable_vblank()` clears `vblank_enabled` (after `drm.vblankoffdelay`, default 5 s or e.g. `200–500 ms`) while leaving `DECON_FRAME_DONE_INT_EN` unmasked, and `decon_irq()` disarms `HW_TRIG_EN` on `FRAME_DONE` once `vblank_enabled == false && SHADOW_REG_UPDATE_REQ == 0`. `exynos_drm_fb.c` wires `.dirty = drm_atomic_helper_dirtyfb` and `exynos_drm_fbdev.c` uses `FB_GEN_DEFAULT_DEFERRED_DMAMEM_OPS` + `.fb_dirty` so `/dev/fb1` (`exynosdrmfb`) writes, `fbcon`, `dirtyfb`, and DRM atomic commits/page-flips wake DECON immediately and drop back to `0 IRQs/sec` when idle. Verified live on `bus-mif=421 MHz` / `bus-int=100 MHz` (`simple_ondemand`): **`869 mW`** (`-202.2 mA`, **`-650 mW`** vs stock), clean `/dev/fb1` wakeups, full 7-mode `drm_modes_test 1` sweep (`45–85 Hz`), and DPMS-off `/tmp/drm_blank` → unblank directly at `1625 Mbps` (`M=250`) → automatic return to `0 IRQs/sec` PSR (`reg 0x05 = 0x00`, zero warnings).
        - **Real DRM DPMS-off blanked** (`DRM_IOCTL_MODE_SETCRTC` off → `decon_stop` + panel/PHY/DSIM power-off): **`702 mW`** (`-163.7 mA`, `simple_ondemand` `mif=421 MHz`, `int=100 MHz`), **`598 mW`** (`-139.2 mA`, fixed `mif=421 MHz`), with clean unblank back to `60 Hz @ 1625 Mbps`.
  - **Blanked & unblanked idle power optimization (`1,575 mW → 159 mW` blanked quiet floor `-89.9%` / `226 mW` `P_avg` `-85.7%`; `~1,400 mW → 366 mW` unblanked Auto-PSR + DPU hibernation quiet floor at true `0 mA` USB with `wlan0` connected):**
    - Patch: `exynos9820-idle-power.patch` + `board.dts` + `global/drivers/media/platform/exynos-csis/exynos-csis.c` + `config.fragment` (`CONFIG_PCIEASPM_POWER_SUPERSAVE=y`, `CONFIG_DRM_ACCEL_EXYNOS_NPU=y`, `CONFIG_CPU_IDLE_GOV_TEO=y`, `CONFIG_RCU_LAZY=y`, `CONFIG_HZ_100=y`, `vt.global_cursor_default=0`).
    - Measured true total system battery draw with `max77705` `CHG_CNFG_00` (`i2c-3 0x69[0xb7] = 0x00`, `0 mA` USB input), `wlan0: up`, USB 2.0 ADB active, and 58.2 GiB SDXC card inserted: **`1,575 mW`** baseline → **`384 mW`** quiet (Wave 1) → **`325 mW`** quiet / `346 mW` settled `I_avg` (Wave 2, all 14 PDs off) → **`294 mW`** quiet floor (Cluster 2 CPD) → **`276–307 mW`** quiet floor (AP+MIF SICD) → **`241 mW`** quiet / `374 mW` `P_avg` (SICD + `PWREN_MIF`) → **`210 mW`** quiet / `332 mW` `P_avg` (idle wakeup trim) → **`159 mW`** blanked quiet floor (`226 mW` `P_avg`, **`-1,416 mW`** / **`-89.9%`** quiet floor, **`-85.7%`** avg) and **`366 mW`** unblanked Auto-PSR + DPU hibernation quiet floor (`BL=10`, black `/dev/fb1`, `pd_dpu=0`) after adding PCIe0 L1.2, MicroSD autosuspend, touchscreen regulator gating, and DPU hibernation:
      1. **PCIe0 ASPM `powersupersave`** (`config.fragment`): enables L1 ASPM + CLKPM on BCM4375 (`0000:01:00.0/link/clkpm=1, l1_aspm=1`) with `wlan0: up` stable.
      2. **Real `pd_dpu` power-off (`DPU off-0`, `PMU 0x15861e04=0`) + `cmu_dpu` suspend + `S2DOS05` (`0x00`) on DPMS blank, with clean multi-cycle unblank**:
         - Fixed `cmu_dpu` (`clock-controller@19000000`) `"bus"` clock in `exynos9820.dtsi` from `CLK_DOUT_CMU_DPU_BUS` (400 MHz) to `CLK_DOUT_CMU_DPU` (`gout_cmu_dpu`, 533 MHz, the actual APB/bus parent) and held `devm_clk_get_enabled(&pdev->dev, "bus")` in `exynos9820_cmu_probe()` so `samsung_clk_save()` and PMU Q-Channel handshakes never stall.
         - Changed `CLK_GOUT_DPU_SYSMMU_DPUD0/1/2_CLK` from `CLK_IS_CRITICAL` to `CLK_IGNORE_UNUSED` with boot-time clock + `pm_runtime_forbid` holds released by `exynos9820_cmu_dpu_allow_suspend()` + `exynos_pd_clear_always_on()` once `decon_stop()` stops S-Boot's scanout.
         - Saved/restored `CMU_DPU` controller option (`0x0800`/`0x0810`/`0x0814`) and 20 `QCH_CON_*` registers (`0x3010..0x305c`) in `dpu_clk_regs[]`, and added `dpu_suspend_regs[]` to re-enable manually gated DPU/SYSMMU/DSIM/PHY clocks right before `pd_dpu` power-off so every sub-block answers the PMU Q-Channel `QREQn=0 -> QACCEPTn=0` handshake (eliminating `DPU_STATES=0x15` timeouts).
         - Removed bring-up `pm_runtime_resume_and_get()` holds from `decon_probe()` and `samsung_dsim_probe()`, powered on the external D-PHY before `DSIM_SWRST_REG` on unblank (preventing APB stall), added `exynos_drm_atomic_commit_tail()` / `decon_pre_disable()` to stop DECON before bridge/panel/DSIM disable, reprogrammed bound planes and latched `SHADOW_REG_UPDATE_REQ` before arming trigger on unblank (preventing SysMMU IOVA `0x0` faults), and held `drm_crtc_vblank_get()` across `samsung_dsim_update_vrefresh()` so Auto-PSR never disarms `HW_TRIG_EN` mid-shadow-PLL-hop.
         - Removed `regulator-always-on;` (kept `regulator-boot-on;`) from `S2DOS05` (`panel_vddr`, `panel_vdd3`, `panel_vci`) in `board.dts` (`i2c-2 0x60[0x03] = 0x00` when blanked).
      3. **UFS Hibern8 + clock gating + runtime autosuspend (`rpm_lvl=5`)** (`ufs-exynos.c`): enabled `UFSHCD_CAP_CLK_GATING | UFSHCD_CAP_HIBERN8_WITH_CLK_GATING | UFSHCD_CAP_RPM_AUTOSUSPEND` with `hba->rpm_lvl = UFS_PM_LVL_5` (verified live `status=suspended`, clean block reads & re-suspend).
      4. **USB 3.1/DP SuperSpeed PMA low-power on USB 2.0** (`phy-exynos5-usbdrd.c`, `drivers/usb/dwc3/gadget.c`): calls `exynos9820_usbdrd_pma_idle(true)` (`SECPMACTL = 0x11e`) when DWC3 enumerates at HS/FS and DP Alt Mode is inactive.
      5. **`S2MPB02` 7× camera rails on-demand** (`board.dts`): removed `regulator-always-on;` from `s2mpb02_buck1/buck2/bb/ldo5/ldo6/ldo13/ldo16` (`i2c-6 0x59[0x04..0x07] = 0x00` automatically after boot).
      6. **`pd_g3d` (`EMBEDDED_G3D` + `PLL_G3D`) PMUCAL runtime power-gating (`exynos-pm-domains.c`, `exynos9820.dtsi`)**:
         - Implemented `"samsung,exynos9820-pd-g3d"` following Exynos9820 PMUCAL `embedded_g3d_save[]`/`embedded_g3d_off[]`/`embedded_g3d_on[]` (14 registers across `CMU_G3D` `0x18400000`, `SYSREG_G3D` `0x18420000`, `HPM_G3D` `0x18430000`), EL3 D-TZPC save/restore (`0x18410204`), PMU atomic set (`0x15860000 + (0x2120 | 0xc000)`), and `PLL_CON0/2_PLL_G3D` management.
         - Leaves the external `G3D_EXT` wrapper (`0x15862380`) on during `embedded_g3d_off[]` (matching Samsung PMUCAL at ~0 mW cost), because FlexPMU's `SOC_SICD_DOWN` handshakes with `G3D` (block id `0x17`) and stalls if Linux powers `0x2380` off beforehand.
         - Attached `gpu@18500000` (`panfrost`) to `&pd_g3d`. Verified **5/5 cold wake-sleep cycles**: `EMB_G3D=0` → `1 (GPU_ID=0x72110000)` → `0`.
      7. **Audio `pd_aud` + `cmu_aud` + ABOX runtime power-gating (`exynos-pm-domains.c`, `clk-exynos9820.c`, `exynos9820-abox.c`, `exynos9820.dtsi`)**:
         - Added `pd_aud` (`0x15861900`, `samsung,need-smc = <0x18c62000>`, `samsung,tzpc-save`), attached `cmu_aud` and `abox`, saved/restored `CMU_AUD` controller option (`0x0800`), `HCHGEN_CLKMUX` (`0x0850`), and 25 `DMYQCH_CON_*`/`QCH_CON_*` registers (`0x3000..0x3074`), held `CMU_TOP`'s `cpu` gate clock in HW-auto-gate mode (`devm_clk_get_enabled`), and added `aud_suspend_regs[]` (`0x2010`/`0x2020`/`0x2024` = `0x00300000`).
         - Added runtime PM to `exynos9820-abox.c` (`abox_pm_get()`/`abox_pm_put()` using `pm_runtime_resume_and_get()` + `clk_prepare()`/`clk_unprepare()` so `CMU_AUD` gate `0x18c02010` stays in HW-auto-gate while `pd_aud` + `cmu_aud` suspend cleanly). Verified **5/5 cold wake-sleep cycles**: `AUD=0` → `AUD=1 magic=0x41424f58 ("ABOX") ver=0x02000100` → `AUD=0`.
      8. **Camera `pd_isppre` + `exynos-csis` runtime PM & idle ISP/DSP/IVA/VRA2/NPU power-gating (`exynos-pm-domains.c`, `exynos-csis.c`, `exynos9820.dtsi`, `board.dts`)**:
         - Implemented `"samsung,exynos9820-pd-isppre"` saving/restoring the 45-register vendor `isppre_save[]` set (`CMU_ISPPRE` `0x0100`/`0x0800`/`0x1804`/`0x3020..0x30bc` + `SYSREG_ISPPRE` `0x0104`/`0x0108`) with `samsung,need-smc = <0x17010204>`, `samsung,tzpc-save`, and `samsung,no-stay-on` (`GENPD_FLAG_NO_STAY_ON`).
         - Updated `exynos-csis.c` to keep `CMU_TOP`'s `bus` clock in HW-auto-gate mode (`devm_clk_get_optional_enabled`), gate only `cis_clk` in runtime PM, release probe's `pm_runtime` hold with 100 ms autosuspend, and wrap `start`/`stop`/`regs_show` with `pm_runtime`. Verified **5/5 cold wake-sleep cycles**: `ISPPRE=0` → `version=0x05020000 cmn=0x00004000` → `ISPPRE=0`.
         - Added `pd_dspm`, `pd_dsps`, `pd_iva`, `pd_vra2` (`samsung,no-stay-on` on unbound ISP/IVA domains) and `pd_isphq` `need-smc`/`tzpc-save`/`no-stay-on`.
      9. **CPU Cluster 2 Power Down (`CPD`, Mongoose-M4 Cheetah CPUs 6–7, `CLUSTER2_NONCPU @ 0x15861604`) (`exynos-pmu.c`, `drivers/firmware/psci/psci.c`)**:
         - Coordinates per-cluster C2 entry under `pmu_context->cpupm_lock` using `hrtimer_next_event_without(NULL)` against the vendor `10 ms` residency threshold (`cpd_residency_us = 10000`), matching Samsung's `cpd_cl1` DT node (`siblings = "6-7"`).
         - When the last online core of Cluster 2 enters C2, writes `CPU_INFORM_CPD (2)` and overrides `psci_cpu_suspend_enter()` with `0x01010000` (`affinity_level=1 | PSCI_POWER_STATE_TYPE_POWER_DOWN`; `0x01000000` without bit 16 is rejected by EL3). On wake (or hotplug-online), restores `SYSREG_CPUCL2_BUS_COMPONENT_DRCG_EN` (`0x1d100104 = 0xffffffff`, reads back `0x0000000f`).
         - Hardware-verified that Cluster 0+1 (CPUs 0–5, `CLUSTER0_NONCPU @ 0x15861204`) does not support standalone CPD (hangs on entry, matching why Samsung left `cpd_cl0` without `entry-allowed` in vendor DT and only powers down `CLUSTER0_NONCPU` under system-wide `SICD` / `SYS_SLEEP`).
      10. **System Idle Clock Down (`SICD`: full AP + MIF clock-down, `CLUSTER0_NONCPU` + all 7 SOC blocks + LPDDR4X self-refresh with unmodified APM firmware) (`exynos-pmu.c`, `exynos-pm-domains.c`, `pinctrl-exynos.c`)**:
          - When the last online CPU in Cluster 0+1 (`cpu <= 5`) enters C2 with all 8 CPUs' `hrtimer_next_event_without(NULL) >= sicd_residency_us` (`10 ms`), `exynos9820_can_sicd()` verifies hardware `PMU_CPU_STATUS` (`0x1004..0x1584`) == 0 on all 7 other CPUs, `CLUSTER2_NONCPU (0x1604) == 0`, zero pending SGIs or enabled SPIs across all 512 GIC interrupts (`GICD_ISPENDR[0..15] & GICD_ISENABLER[0..15] == 0`), and all local PDs (`AUD`, `NPU0`, `DPU`, `EMBEDDED_G3D`, `G2D`, `ISPPRE`, `MFC`) off (`sicd_require_pds_off=Y`).
          - `exynos9820_sicd_enter()` programs `PMU_EINT_WAKE_MASK`/`MASK2` from `exynos_get_eint_wake_mask()`, sets `PMU_WAKEUP_INT_EN = 0x7ff81f60` (Samsung's `0x7ff81fff` minus `RTC`/`TRTC` bits 0–3 to avoid stale battery-backed `rtc@15950000` `INTP` early wakeups), masks `IDLE_IP_MASK[0..3] = 0xffffffff`, sets `CPU_INFORM[cpu] = CPU_INFORM_SICD (3)` + `PMU_CP_INT_EN` bits 1–2, switches CMU gates across `TOP`/`PERIS`/`PERIC0`/`PERIC1`/`FSYS1`/`APM`/`CMGP`/`FSYS0A`/`DPU`/`AUD` into hardware-auto mode (`GATE_MANUAL=0` bit 20, `CG_VAL=1` bit 21; never clearing `CG_VAL` back to 0 on exit so HWACG stays active and Q-channel handshakes never stall), and overrides PSCI `power_state` to `0x00010000` (`PSCI_POWER_STATE_TYPE_POWER_DOWN`, `id=0`, the only state accepted across CPUs 0–5 with all 8 CPUs online).
          - `exynos9820_sicd_exit()` runs on the first waking CPU (resetting `CPU_INFORM[exynos_sicd_cpu]` to `CPU_INFORM_C2` if a different core wakes first), captures `sicd_last_wstat`/`sicd_last_wstat2`, clears `CP_INT_EN`, `WAKEUP_INT_EN`, `PMU_INTR_GEN` pending bits, `SYSTEM_CTRL` bit 14, and `IDLE_IP_MASK[0..3]`.
          - Tunables/telemetry under `/sys/module/exynos_pmu/parameters/`: `sicd_enable` (`Y`), `sicd_residency_us` (`10000`), `sicd_wmask` (`0x7ff81f60`), `sicd_wmask2` (`0`), `sicd_require_pds_off` (`Y`), `sicd_auto_gates` (`Y`), RO `sicd_enter_count`, `sicd_last_wstat`, `sicd_last_wstat2`.
          - **Hardware-verified on SM-G970F (`RF8M40550Q`, 100% unmodified APM firmware, all 8 CPUs `0-7` online, `wlan0: up`, USB ADB connected)**:
            - **80 s continuous stress soak**: **601 AP SICD (`DID[24]` `0x0204bd8c`) / 586 MIF SICD (`DID[25]` `0x0204bd9c`) sleeps**, including **328/329 (99.7%) steady-state MIF SICD hit rate with 0 early wakeups**, surviving `bus-mif` devfreq polling changes, `wlan0` down/up, and `cpu6`/`cpu7` hotplug cycles with zero hangs/warnings/SErrors.
            - **Blanked `0 mA` USB A/B benchmark (before `PWREN_MIF`)**: `248/248` (**100.0%**) MIF SICD hit rate with `0` early wakeups (`wstat=0x00400000 TIMER`), dropping quiet floor from `342 mW` → `307 mW` (`276 mW` lowest quiet floor).
      11. **PSR-aware unblanked SICD + `S2MPS19`/`S2MPS20` `PWREN`/`PWREN_MIF` hardware rail gating (`exynos-pmu.c`, `drivers/regulator/s2mps11.c`, `board.dts`)**:
          - **PSR-aware unblanked SICD (`sicd_allow_dpu_psr=Y`)**: `exynos9820_can_sicd()` allows SICD while `pd_dpu` is powered on whenever DECON0 (`0x19030000`) is idle in Auto-PSR (`IDLE_STATUS=1` or `RUN_STATUS=0`, `HW_TRIG_EN=0`, `SW_TRIG_EN=0`, `SHADOW_REG_UPDATE_REQ=0`), while still blocking SICD during S-Boot `simpledrm` continuous scanout and active DRM animations/page-flips.
          - **`S2MPS19`/`S2MPS20` `PWREN`/`PWREN_MIF` buck & LDO opmode (`s2mps11.c`, `board.dts`)**: added `.of_map_mode`/`s2mps19_regulator_set_mode()`/`get_mode()` (`1=STANDBY/PWREN 0x40`, `2=IDLE/PWREN_MIF 0x80`, `3=NORMAL/always-on 0xc0`), passed `rdata[i].desc = &regulators[i]` to `of_regulator_match()`, wrote vendor `S2MPS19_PMIC_PWREN_SEL1 = 0xbe` / `PWREN_SEL2 = 0x07`, and added vendor `BUCK1M..11M`/`LDO3M..9M`/`BUCK1S`/`LDO1S` `regulator-initial-mode` entries in `board.dts` (`BUCK1M/2M/5M/6M/7M/8M/1S = <2>` `PWREN_MIF`, `BUCK3M/4M/LDO3M..9M/LDO1S = <1>` `PWREN`, `BUCK9M..12M/BUCK2S/LDO2S = <3>` always-on).
          - **Hardware-verified on SM-G970F (`RF8M40550Q`, `0 mA` USB, `wlan0: up`, 8 CPUs online)**:
            - **Unblanked Auto-PSR (`BL=10`, black `/dev/fb1`)**: **223/223 (100.0%) MIF SICD hits** in 30 s with `0` early wakeups; quiet floor dropped from **`574 mW` → `483 mW`** (`-112.2 mA` @ `4.306 V`, `-91 mW`; down from `~1,400 mW` total before idle-power waves), with display 100% intact across all 223 `PWREN_MIF` cycles (`S6E3FA7 0x05 = 0x00` before & after `/dev/fb1` wakeup write, `0` underruns/faults).
            - **Blanked (`drm_blank`) + SICD + `PWREN_MIF`**: **273/274 (99.6%) MIF SICD hits** in 35 s; blanked quiet floor dropped to **`241 mW`** (`-55.9 mA` @ `4.313 V`, second-lowest `254 mW`, **`-84.7%`** vs `1,575 mW` initial baseline), with clean unblank (`S6E3FA7 0x05 = 0x00`) and zero kernel errors.
      12. **Idle wakeup trimming (`config.fragment`: `TEO`, `RCU_LAZY`, `HZ_100`, no lockup detector, `vt.global_cursor_default=0`)**:
          - `ftrace` (`timer_expire_entry`, `hrtimer_expire_entry`, `workqueue_execute_start`, `sched_wakeup`) identified the main idle wakeup cascades: the 5 Hz `fb_flashcursor` blinking cursor waking DECON out of Auto-PSR (`62 drm_fb_helper_damage_work` / 10 s), `menu` cpuidle leaving 4 ms ticks running (`808 tick_nohz_handler` / 10 s), non-lazy `rcu_preempt` 12 ms GP polling (`115–133` wakeups + `320 IPI1` / 10 s), and `CONFIG_HARDLOCKUP_DETECTOR`/`SOFTLOCKUP_DETECTOR` firing `24 watchdog_timer_fn` hrtimers / 10 s across all 8 CPUs.
          - Enabled `CONFIG_CPU_IDLE_GOV_TEO=y` (`# CONFIG_CPU_IDLE_GOV_MENU is not set`), `CONFIG_RCU_EXPERT=y` + `CONFIG_RCU_NOCB_CPU=y` + `CONFIG_RCU_NOCB_CPU_DEFAULT_ALL=y` + `CONFIG_RCU_LAZY=y`, `CONFIG_HZ_100=y`, disabled `HARDLOCKUP_DETECTOR`/`SOFTLOCKUP_DETECTOR`/`LOCKUP_DETECTOR`, and added `vt.global_cursor_default=0` to `CONFIG_CMDLINE` (optional userspace `vm.stat_interval=30` also silences the 1 Hz `vmstat_shepherd`).
          - **Hardware-verified on SM-G970F (`RF8M40550Q`, `pm43`, `0 mA` USB, `wlan0: up`, 8 CPUs online)**:
            - **10 s idle wakeup reduction**: `tick_nohz_handler` **`808 → 173` (`-79%`)**, `arch_timer` **`156 → 8` (`-95%`)**, `mct_tick0..7` **`679 → 221` (`-68%`)**, `IPI1` **`320 → 124` (`-61%`)**, `rcu_preempt` **`115 → 13` (`-89%`)**, `sugov` **`92 → 21` (`-77%`)**, `fb_flashcursor` **`49 → 0`**, `drm_fb_helper_damage_work` **`62 → 0`**, `watchdog_timer_fn` **`24 → 0`**.
            - **Unblanked Auto-PSR (`BL=10`, black `/dev/fb1`)**: quiet floor **`469 mW`** (`-109.1 mA` @ `4.306 V`), rolling `P_avg` dropped **`607 mW → 524–532 mW`** (`-75` to `-83 mW`).
            - **Blanked (`drm_blank`)**: quiet floor **`210 mW`** (`-48.8 mA` @ `4.313 V`, **`-86.7%`** vs `1,575 mW` baseline), rolling `P_avg` dropped **`374 mW → 332 mW`** (`-42 mW`).
      13. **PCIe0 L1.2, MicroSD runtime autosuspend, `s6sy761` touchscreen rail gating, and DPU hibernation (`pcie-exynos9820.c`, `dw_mmc-exynos.c`, `s6sy761.c`, `samsung-dsim.c`, `samsung-dsim.h`, `phy-exynos9820-dsim.c`, `exynos9820_drm_decon.c`, `board.dts`)**:
          - **PCIe0 ASPM L1.2 (`pcie-exynos9820.c`)**: enabled `ep->pci.l1ss_support = true` (preventing `dw_pcie_hide_unsupported_l1ss()` from clearing RC `PCI_L1SS_CAP[4:0]`), configured `PCIE_APP_REQ_EXIT_L1_MODE |= L1_REQ_NAK_CONTROL_MASTER`, `PCIE_AUX_CLK_FREQ = 0x1a` (26 MHz), `PCIE_L1_SUBSTATES = 0xea`, advertised RC `PCI_EXP_DEVCAP2_LTR` and vendor `PCI_L1SS_CAP` timing (`T_COMMON_MODE = 32 µs`, `T_POWER_ON = 130 µs`). Verified live on `0000:01:00.0` (`BCM4375`): all 6 link states `= 1` (`clkpm`, `l1_aspm`, `l1_1_aspm`, `l1_2_aspm`, `l1_1_pcipm`, `l1_2_pcipm`), `ELBI 0x13ed0020 = 0x018e4007` (`L1_2_IDLE_STATE=1`), `0x13ed0074 = 0x00bf6d14` (`L1_IDLE`), `wlan0` ping 0% packet loss.
          - **MicroSD (`13d00000.mmc`) runtime autosuspend (`dw_mmc-exynos.c`)**: enabled 50 ms runtime autosuspend, dropped the leaked probe runtime-PM reference (`pm_runtime_put_autosuspend()`), and saved/restored `CLKSEL64`/`CLKSEL` + HS400 config across runtime suspend/resume. Verified live: `13d00000.mmc` suspends within 50 ms, gating off the full 800 MHz `sdclkin` + `aclk` clock tree, and cleanly wakes/re-suspends on `/dev/mmcblk0` direct reads.
          - **Touchscreen (`s6sy761`, `0-0048`) panel-follower rail gating (`s6sy761.c`, `board.dts`)**: linked `touchscreen@48` to `panel = <&panel>` via `devm_drm_panel_add_follower()`, implemented vendor `sec_ts_power()` rail sequencing (`vdd` 1.8 V → 1 ms → `avdd` 3.0 V on; `avdd` → 4 ms → `vdd` off) + 20 ms `READ_ONE_EVENT` boot-complete polling, and managed rails directly from `panel_follower` + `input_open`/`close` + `lowpower` without holding an active i2c `pm_runtime` ref (preventing `fw_devlink` `platform:19080000.dsi--i2c:0-0048` from pinning `pd_dpu` awake). Verified live: `tsp_io` (`LDO19M`) and `tsp_avdd` (`LDO27M`) drop to `use=0` automatically on panel blank and re-power cleanly on unblank with zero I2C errors.
          - **DPU Hibernation for unblanked Auto-PSR (`exynos9820_drm_decon.c`, `samsung-dsim.c`, `samsung-dsim.h`, `phy-exynos9820-dsim.c`)**: enabled `drm_dev->vblank_disable_immediate = true` and a 200 ms `dpu_hiber` delayed workqueue after Auto-PSR disarms `HW_TRIG_EN` (`decon_stop` → DSIM SMDDI ULPS enter → D-PHY power-off → DECON + DSIM + PHY + `cmu_dpu` runtime suspend → **`PMU 0x15861e04 (pd_dpu) == 0x00000000`** while `S2DOS05` panel rails and `s6sy761` stay active). Cleanly wakes on atomic flush/plane updates, `enable_vblank` (async `hiber_wake_work` from atomic context), blank/unblank, and standalone DCS transfers (`samsung_dsim_host_transfer()` with 200 ms `hiber_reenter_work` debounce), with cold-start D-PHY rows (`1209`/`1352`/`1625 Mbps`) preserving active multi-Hz rates. Verified live: **10/10** rapid brightness + DCS `0x05` + `/dev/fb1` wake/re-hibernate cycles and **2/2** blank/unblank cycles all returned `S6E3FA7 0x05 = 0x00` with `pd_dpu = 0x00000000` and zero `dmesg` errors/warnings.
          - **Measured `0 mA` USB power (`pm46`, `wlan0: up`, 8 CPUs online)**:
            - **Blanked (`drm_blank`)**: **`159 mW`** quiet floor (`-51 mW` vs `pm43`'s `210 mW`, **`-89.9%`** vs `1,575 mW` baseline), **`226 mW`** `P_avg` (`-106 mW` vs `pm43`'s `332 mW`, **`-85.7%`** vs baseline).
            - **Unblanked Auto-PSR + DPU Hibernation (`BL=10`, black `/dev/fb1`, `pd_dpu=0`)**: **`366 mW`** quiet floor (down from `396 mW` with `dpu_hiber=N` and `469 mW` on `pm43`).
      14. **Bluetooth power gating, ADC runtime autosuspend, and `LDO22M` `PWREN_MIF` gating (`hci_bcm.c`, `exynos_adc.c`, `board.dts`)**:
          - **Bluetooth (`drivers/bluetooth/hci_bcm.c`)**: previously `bcm_open()` asserted `BT_REG_ON` (`shutdown`) and `BT_DEV_WAKE` (`device-wakeup`) at probe and held the `10840000.serial` UART open permanently even while `hci0` was down (keeping the 66.7 MHz `pclk` and 200 MHz `ipclk` enabled). Added `HCI_QUIRK_NON_PERSISTENT_SETUP` + `bcm_serdev_shutdown_hdev()` (frees `host_wake` IRQ, disables runtime PM, deasserts `BT_REG_ON`/`BT_DEV_WAKE` -> closes serdev UART and gates all 4 UART clocks) and powers `bcm_gpio_set_power(true)` back up in `bcm_setup()`. Verified live on `RF8M40550Q` (`pm48`): `out lo` + all 4 UART clocks gated at boot; `HCIDEVUP` -> `out hi` + clocks on; `HCIDEVDOWN` -> `out lo` + clocks gated.
          - **ADC (`drivers/iio/adc/exynos_adc.c`)**: added 50 ms runtime autosuspend (`pm_runtime_resume_and_get()`/`pm_runtime_put_autosuspend()` around `exynos_read_raw()`) and split system vs runtime PM ops (`pm_ptr(&exynos_adc_pm_ops)`), gating the 400 MHz `gout_cmgp_adc_cmgp_pclk_s0` clock when idle. Verified live: `runtime_status=suspended` at idle, raw read (`in_voltage0_raw=1585`) and all 3 ADC thermal zones wake/read/re-suspend cleanly.
          - **`LDO22M` (`VDD_NFC_1P8`) (`board.dts`)**: added `regulator-initial-mode = <2>` (`PWREN_MIF`, reported as `idle` in `regulator_summary`) to match vendor SICD rail gating.
          - **Note on `exynos-trng` (`13ca1400.rng`)**: left intentionally untouched — `rng@13ca1400` uses `compatible = "samsung,exynos850-trng"` (`EXYNOS_SMC`), and gating `gout_fsys1_sss_i_aclk`/`pclk` hung boot even with the `_smc` paths wrapped (likely Secure World / Teegris accessing `SSS`).
          - **Measured `0 mA` USB power (`pm48`, blanked `drm_blank`, 8 CPUs online)**:
            - **Blanked (`wlan0: down`, BT off, ADC suspended, `LDO22M` idle)**: **`123 mW`** quiet floor (`-36 mW` vs `pm46`'s `159 mW`, **`-92.2%`** vs `1,575 mW` baseline; `P_min=123 mW`, `vals: ... 123 ... 158 154`).
            - **Blanked (`wlan0: up`, BT off, ADC suspended, `LDO22M` idle)**: **`163 mW`** quiet floor (`-89.7%` vs `1,575 mW` baseline; `0%` ping loss, `7.1 ms` avg RTT).
    - Verified end-to-end on `RF8M40550Q`: **all 14 managed hardware PDs + `CLUSTER2_CPU0/1` + `CLUSTER2_NONCPU` simultaneously `0x00000000`** (`G3D_EXT=1` managed by FlexPMU during SICD) when blanked with all 8 CPUs (`0-7`) online (and `pd_dpu = 0x00000000` even while unblanked in Auto-PSR DPU hibernation), **5/5 GPU**, **5/5 AUD**, **5/5 CSIS/ISPPRE**, **Cluster 2 CPD + AP/MIF SICD + `PWREN_MIF` rail gating (both blanked and unblanked Auto-PSR)**, **PCIe0 L1.2 (`L1_2_IDLE_STATE=1`)**, **`13d00000.mmc` suspended**, **`s6sy761` `tsp_io`/`tsp_avdd` off when blanked**, **10/10 DPU hibernation wake/DCS cycles + 2/2 blank/unblank cycles** (`S6E3FA7 0x05 = 0x00`), `wlan0: up`, `UFS: suspended`, `/dev/accel/accel0` active, and zero PD/tick-sched/SError/BUG errors in `dmesg`.
    - Remaining idle power future work: trimming the 1 Hz harness poll loops (`gkiw-wdt` / `gkiw-adbd --tcp`), and full suspend-to-RAM (`SYS_SLEEP`).
    - **True full-width oscillator overclock (`0xFD[0]` + `0xFE[0]` bit-7 latch)**:
      - Under L1+L2+L3 test keys (`9f a5 a5; f0 5a 5a; fc 5a 5a`), **`0xFD[0]`** (bits `[5:0]`, stock `0x1c`) controls the DDIC's internal RC oscillator coarse bank and latches when pulsing **`0xFE[0]` bit 7 (`0xB0 → 0x30`)**.
      - Because `0xF2` stays 100% untouched stock (`23 10 08 25 ...`), all horizontal/vertical/LTPS timings scale uniformly with zero X-shift (visually verified full `1080x2280` with 4-edge border pattern).
      - Measured `0xFD[0]` sweep (bits `[5:4]` = 2-bit range, bits `[2:0]` = 3-bit code, bit 3 unused; FFC off `0xC5[0]=0x08`, 100% stock `0xF2`, `FR/TE=1.000` throughout):
        - **Underclock (`1143 Mbps/lane`)**: `0x00 → 44.51 Hz`, `0x01 → 46.27 Hz`, **`0x02 → 47.94 Hz`** (`20.86 ms`, `±0.01 ms`, matches `2×23.976` cinema!), **`0x03 → 50.11 Hz`** (`19.96 ms`, or `0x18` + `VFP=0x45` → **`50.01 Hz`**, `20.00 ms` exact), `0x04 → 52.20 Hz`, `0x05 → 54.93 Hz`, `0x06 → 57.27 Hz`, `0x1c` (stock) → `59.74 Hz`, `0x07 → 60.17 Hz`. Increasing `VFP` (`0xF2[1]`, stock `0x10` → `0xff`) smoothly fine-tunes downward by up to `-10%` in `~0.02 Hz` steps.
        - **Overclock (`1488.5–2405 Mbps/lane`)**: `0x1e → 65.17 Hz`, `0x1f → 68.16 Hz`, `0x35 → 78.00 Hz`, `0x36 → 80.50 Hz`, `0x37 → 84.08 Hz`, **`0x3f → 84.66 Hz`** (`11.81 ms/frame`).
    - **Stacking fast FFC fine-trim boost (`97.80 FPS` full-width `1080x2280`, 100% stock `0xF2`)**:
      - From vendor `beyond0_a3_s0_dynamic_ffc`, the `0xC5` FFC setpoint follows the exact inverse formula **`0xC5[3..4] = round(8,550,500 / hs_clk_Mbps)`** (`0x1D39` @ 1143 Mbps → `0x0DE3` @ 2405 Mbps), and **`0xC5[5]`** (stock `0x0F` = 15 frames/step) controls the FFC slew cadence: setting **`0xC5[5] = 0x01`** accelerates FFC slewing ~15× (`~0.5 Hz/s`).
      - At `2405 Mbps/lane`, setting `0xC5[0]=0x09`, `0xC5[3..4]=0x1200` (`+29%` above `0x0DE3`, squarely inside the FFC capture window), and `0xC5[5]=0x01` slews the internal fine-trim DAC to its **`73.24 Hz`** hardware rail (`+22.6%`) in ~25 s.
      - Freezing FFC (`0xC5[0]=0x08`) and latching `0xFD[0]=0x3f` (`0xFE[0]` `0xB0 → 0x30`) with 100% untouched stock `0xF2` (`23 10 08 25 c0`) yields **`97.80 FPS`** (`10.23 ms/frame`, `±25 µs` jitter, `+63.7%` over stock `59.74 Hz`, `reg 0x05 = 0x00`, `T_write = 63%` of frame) — visually verified clean and full-width with razor-sharp 6px borders.
      - Exhaustive register check: `0xFD[3..8]`, `0xFE[0..2]`, `0xC5[10..16]`, and `0x60` do not extend past `97.80 Hz` (`0xFD[2]` below `0x0a` shuts down the panel; shrinking `0xF2[2]` VBP below `0x08` thickens/stretches the top ~10% of the screen, so keep stock `VBP=0x08`, `VFP=0x10`).
    - **Note on `0xF2[3]`**: decrementing `0xF2[3]` (stock `0x25` = 37, horizontal line-period divider; `0xF2[1]=0x10` VFP, `0xF2[2]=0x08` VBP) also raises `TE` past `170 Hz` (useful for wire-bandwidth testing), but shrinks `HTotal` at fixed `f_OSC`, shifting the image left proportionally (`~16–20%` left shift at `0x1e`/`0x19`). Use `0xFD[0]` + `0xFE` latch instead for full-width overclocking.
  - **Suspend / RTC wake-up notes (WIP):**
    - Fixed S2MPS19 PMIC/RTC alarm IRQ routing in `drivers/mfd/sec-irq.c` (`S2MPS19X`/`S2MPS20X` now register `s2mps19_irq_chip_pmic`/`s2mps20_irq_chip_pmic` instead of the 1-reg `COMMON_INT` chip) and `drivers/rtc/rtc-s5m.c` (`alarm_irq = S2MPS19_IRQ_RTCA0`): `rtc-alarm0` moved from `s2mps19` hwirq 0 to `s2mps19-pmic` hwirq 10 (`RTCA0`) and fired live on a 2 s `wakealarm` (`gpa0 1` + `s2mps19-pmic 10`).
    - `pm_test=devices` passes cleanly across all devices including `brcmfmac` Wi-Fi (`pstore` confirms `PM: suspend exit`); fixed `samsung-pinctrl 18c60000.pinctrl` (`pinctrl_aud`, inside powered-off `pd_aud`) triggering a Synchronous External Abort (`do_sea`) in `samsung_pinctrl_suspend()` during `suspend_noirq` by adding `samsung,skip-pm-save;` in `exynos9820.dtsi` and checking it in `pinctrl-samsung.c`. With that fix, `pm_test=devices`/`platform`/`processors`/`core` and real `SYS_SICD` (`sleep_mode=2`, `SYS_SICD_WAKEUP_MASK=0x1f60`) all pass end-to-end out of the box with `exynos_pmu.enable_deep=1` (verified on `s2r5`, including with `exynos-drm` loaded and blanked: `DPU off-0`, `cpu_suspend(0x01000001) ret=0; post ap=1 mif=1 ew=0`, waking cleanly via `rtc-alarm0` `WAKEUP_STAT=0x00001000`, `EINT_PEND=02 01 00 00 00`, `BL=10`). Full `SYS_SLEEP` (`sleep_mode=0`, `CPU_INFORM=4`) is isolated strictly to `CPU_INFORM=4` in FlexPMU / `el3mon` / S-Boot BL2 warm-resume: even with the exact same `exynos9820_enter_sicd` sequence, `wmask=0x1f60`, and `0x01000001`, `CPU_INFORM=4` never reaches `cpu_resume` (`boot crumb=dead0001 ... u40=0003000b`); `0x03000000`/`0x03010000` return `-95` (PSCI v0.1 only, no `SYSTEM_SUSPEND`). Static inspection of `/dev/sdb` (`sboot.bin`/`BL2`) shows `BL2` only checks `INFORM1 == 0xbad` (ramdump magic) at `0x3080`, not a sleep-resume vector.
