# gki_world device-expansion playbook

How to add a new phone to gki_world. This is the operational companion to
[`docs/bringup.md`](docs/bringup.md) (design guide) and
[`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) (normative rules). It is written
from the bringups that produced the current tree: Galaxy S10e (Exynos 9820),
Archos AC50FHE (MSM8909), F(x)tec Pro1 (MSM8998) and Redmi 9A (MT6762G).

The short version:

> First capture as much evidence as possible from the running stock system,
> then identify the device, decode its boot chain, get a second-stage
> bootloader running, use it to boot a minimal Linux, and bring hardware up one
> block at a time — all without writing flash until the loop is proven.

---

## 0. Working principles

These are the rules that made the existing ports converge. They are not
style preferences; each one came from a lost afternoon.

> **Prime directive: never break the agent development loop.** Every change
> must leave a way back that does not need a human with a key combo. The loop
> may be slow, missing features, or sitting in a charging state — but it must
> stay recoverable. The only acceptable temporary interruption is
> suspend-to-RAM, because it deliberately stops host communication. Its
> watchdog/wake handling is still underspecified: do not rely on suspend until
> we have real experience with it, and only test it from a known-good loop with
> a wake source.

1. **Two loops, in this order.** First make a *loader* loop (`fastboot boot`
   works, logs are retrievable). Then make a *Linux* loop (kernel boots, USB
   adb shell answers). Only then touch individual drivers.
2. **Do not flash the development loader until `fastboot boot` is proven.** If
   the first stage does not support `fastboot boot` (Samsung download mode,
   some ABL builds), the first flash is unavoidable — but keep a byte-exact
   stock image and the hardware key combination for recovery.
3. **The first stage is the contract, not the SoC datasheet.** Load addresses,
   compression, page size, DTB location and AVB are properties of the stock
   bootloader. Decode the stock boot image; never guess.
4. **A reset must be automatic.** The loop is only sustainable when a hung
   image resets itself: watchdog armed by the loader, and later a host-petted
   watchdog in Linux. If every failure needs a human with a key combo, stop
   and add the reset path first.
5. **Never weaken the recovery path to add a feature.** Keep the watchdog
   enabled and host-petted, keep the USB gadget working, and add risky
   initialization *after* fastboot is reachable, behind a command — not in
   early board init. A new driver that can hang must never be able to take away
   the channel used to recover from it.
6. **The phone is identified by its USB port, not its serial.** Use
   `global/tools/gkiw-device`; serials change between LK, U-Boot, Android and
   the Linux gadget. See [`docs/device-identity.md`](docs/device-identity.md).
7. **Mainline shapes, out-of-tree code.** Drivers are modules (`=m`), use
   mainline APIs and `compatible` strings, and carry `PROVENANCE`. Do not add
   vendor `/sys/class/sec`-style interfaces or private uapi.
8. **Generalize upward when the second user appears.** Device-specific policy
   stays in the device layer; code shared by two devices of the same SoC moves
   to `soc/<vendor>/<soc>/`; truly device-independent helpers go to `global/`.
   For example, the AC50FHE audio mixer commands belong to the AC50FHE device,
   while a generic IIO light driver belongs in `global/drivers/`.
9. **Commit in logical slices and rebase often.** Keep shared harness changes
   separate from the device layer. When upstream has moved, rebase and adapt to
   the new mechanism instead of carrying a device-local fork.

---

## 1. Is the device a viable target?

Check these before spending time:

- **Bootloader is unlockable**, and the device can run an unsigned or
  self-signed boot image. Flashing a Magisk-patched `boot.img` is the usual
  proof that AVB/vbmeta will allow it.
- **A first stage exists that will load the chainload payload**: stock LK,
  ABL, S-Boot, a vendor U-Boot, or lk2nd. Determine whether it supports
  `fastboot boot`, or only `fastboot flash boot` / Odin / SP Flash Tool.
- **A recovery path exists**: hardware key combo into the vendor's fastboot or
  download mode, plus a stock ROM or a full partition dump.
- **The SoC is supported by U-Boot**, or the port can add the small missing
  pieces (UART, USB peripheral, watchdog, DRAM description). A completely new
  SoC may need an upstream U-Boot target plus SoC-scoped patches.
- **Stock firmware and source are available**: a dump (`dumps.tadiphone.dev`,
  vendor package, or a local pull) and ideally the vendor kernel source and a
  LineageOS/TWRP/postmarketOS port to cross-check.
- **You can observe the device**: UART test points, a bootloader framebuffer,
  USB, or at minimum a way to read back a RAM log.

If the boot chain is signed and cannot be replaced, and no `fastboot boot`
exists, this approach does not apply.

---

## 2. Collect the facts (before writing any code)

Start with the running stock system, before unlocking, flashing, or otherwise
changing it where possible: those steps can erase data or change the state
you need to study. Capture as much as is accessible, keep the raw output, and
record unavailable items and permission errors rather than assuming they do
not exist.

### 2.1 Live device inventory

```sh
adb devices -l
adb shell getprop | grep -E \
  'ro.product.(device|name|model)|ro.build.fingerprint|ro.board.platform|ro.soc|ro.hardware'
adb shell 'cat /proc/cpuinfo; cat /proc/meminfo; cat /proc/cmdline'
adb shell 'cat /proc/device-tree/model; cat /proc/device-tree/compatible'
adb shell 'ls -l /dev/block/by-name/'
adb shell 'cat /proc/partitions'
adb exec-out cat /sys/firmware/fdt > live-fdt.dtb
adb shell 'find /sys -print' > sys-paths.txt
adb shell dmesg > dmesg.txt
```

`live-fdt.dtb` is the flattened device tree supplied to the running kernel,
potentially modified by the bootloader; preserve it **in addition to** the
on-disk DTB and DTBO images. Check command errors and output before treating
any capture as valid. Some files require root or may not be exposed.

Also pull the things the kernel already discovered, because they describe the
hardware better than any datasheet:

- `dmesg`, `/proc/config.gz`, `/proc/iomem`, `/proc/interrupts`
- `/sys/kernel/debug/clk/clk_summary`
- `/sys/kernel/debug/regulator/regulator_summary`
- available clock and register snapshots exposed by the device under
  `/sys/kernel/debug` (including relevant regmap/debugfs entries)
- `/sys/bus/i2c/devices/*/name`, `/sys/bus/spi/devices/*/name`
- `/sys/class/input/*/device/name`, `power_supply`, `thermal`, `drm`
- framebuffer/panel info from `/sys/class/graphics` and the vendor DT

Debugfs availability varies and access may require root. Only read entries
known to be safe: some debugfs files or register reads can have side effects
or hang hardware. Do not write to debugfs merely to collect evidence.

### 2.2 Offline artifacts

Pull as many relevant stock images as possible from the live device while it
is still available, or obtain them from a stock firmware package. Record the
source, device/build, slot, partition name and hash of each. Partition names,
slots and dynamic partitions vary; use the device's inventory rather than
assuming every image is present.

```text
boot.img          stock boot image (the boot-image contract)
vendor_boot.img   GKI devices: ramdisk and DTB often live here
dtb               on-disk DTB or its containing image/partition
dtbo.img          board overlays; may target a downstream tree
vbmeta.img        AVB state
lk.img / lk2.img  first-stage / chainloader (for decompilation)
vendor.img        vendor userspace and firmware
vendor_dlkm.img   vendor kernel modules, where separate
tee               trusted execution environment firmware
modem             modem firmware
proinfo/boot_para misc small partitions that carry board identity
```

Include other relevant firmware and boot-chain partitions exposed by the
device. Preserve byte-exact originals separately from extracted files, and
account for mounted or changing partitions when assessing dump consistency.
Avoid collecting user data or device-unique secrets.

Useful decode commands:

```sh
# Android boot header fields, directly
python3 - <<'EOF'
import struct
b = open('boot.img','rb').read()
print(struct.unpack_from('<8s10I', b, 0))
EOF

# DTB / DTBO
dtc -I dtb -O dts -o stock.dts boot-dtb.dtb
dtc -I dtb -O dts -o dtbo.dts dtbo-0.dtb

# decompile binaries you must reverse (S-Boot, LK, vendor kernel)
# use your favourite disassembler; record the exact image/hash
```

### 2.3 Vendor source and ports

Look for, in this order:

1. the vendor kernel source (board DTS, clock/pinctrl/PHY drivers, defconfig);
2. an existing mainline/Linux port for the same SoC or phone (postmarketOS,
   LineageOS device tree, lk2nd, TWRP);
3. U-Boot support for the SoC and board;
4. the stock ROM's firmware blobs (modem, WiFi/BT, DSP, video, sensors).

Record the repository, branch and commit in the SoC `README.md` and in
`PROVENANCE`. Vendor source is reference material; it is not copied wholesale.

### 2.4 Evidence directory

Create `device/<oem>/<codename>/evidence/` early. Keep repository evidence small
and deterministic: properties, DTS, clocks, regulators, partitions, input,
i2c/spi inventories, sysfs paths and dmesg, after checking for sensitive
information. Add a short `evidence/README.md` explaining where each file came
from and identifying externally stored artifacts by source and hash. Keep
large or proprietary images and sensitive raw captures outside the repository.
This is what lets a later contributor (or agent) reproduce your conclusions.

Keep a stock `boot.img` (and `vbmeta`/`dtbo` where relevant) somewhere outside
the repository as well. **Verify the backup by hash before the first write.**

---

## 3. Decode the boot chain

Fill in this table before building anything:

| Question | Where the answer comes from |
|---|---|
| What image format does the first stage accept? | stock `boot.img` header, vendor docs, experimentation |
| Header version, page size, base, offsets, tags | boot image header |
| Kernel compression (raw `Image`, `Image.gz`) | kernel magic, stock image |
| Where does the DTB travel? | appended to kernel, `second`, `dtbo`, QCDT, vendor_boot |
| Is the ramdisk in `boot` or `vendor_boot`? | header / partition contents |
| A/B or single slot? | `ro.boot.slot_suffix`, `boot_a`/`boot_b` |
| Does `fastboot boot` work? | try it; some LK/ABL builds say `unknown command` |
| Does the first stage enforce AVB? | unsigned flash result, vbmeta state |
| What is the reboot-bootloader behaviour? | plain reset vs IMEM/BCB restart reason |
| UART baud and pin ownership | stock DT / vendor source; is pinmux already done? |
| Is there a bootloader framebuffer? | `/chosen` props (`atag,videolfb-*`), stock DT |
| True RAM map and carveouts | `/proc/iomem`, stock DT reserved-memory, SMEM |
| Watchdog type, base, timeout limit | vendor DT, vendor source, U-Boot driver |
| USB controller / PHY in device mode | stock DT, vendor USB glue driver |

### Boot-image pitfalls seen in practice

- **`fastboot boot` unsupported** on some ABL/LK builds. If flashing is the
  only path, prove the image on a *spare* device or be certain of recovery.
- **Stale `dtbo` overlay** built for the downstream kernel can break a mainline
  DTB. Erasing the active slot's `dtbo` is a valid experiment (keep a backup).
- **Stale AVB footer** in the stock `boot` partition can be interpreted as part
  of a shorter flashed image. Pad the new image to the partition size, or
  disable verification (`vbmeta`) deliberately.
- **Wrong DTB channel**: LK may read a QCDT table from the old `dt_size` field,
  not the separate `dt` partition. The QCDT IDs must match what LK reads from
  SMEM; `fastboot oem log` prints the mismatch.
- **MTK**: LK may force addresses and use `bootopt=` in the cmdline. A raw
  `u-boot-dtb.bin` must not carry an ARM64 Image header on a 32-bit SoC.
- **Samsung**: S-Boot may ignore the cmdline and most offsets, and require a
  specific filename/trailer for Odin. A ustar tar with an appended MD5 is the
  Odin container.
- **MTK/Samsung first stages often leave the USB PHY/clock running for
  `fastboot boot` but turn it off for a flashed normal boot.** The second stage
  must restore its own USB clocks/PHY in that path; do not assume `fastboot
  boot` success implies flashed-boot success.

---

## 4. Create the layers

A build is exactly `global` + one vendor + one SoC + one device. Add only the
layers that do not exist yet.

```text
vendor/<vendor>/layer.yaml
soc/<vendor>/<soc>/layer.yaml
device/<oem>/<codename>/layer.yaml
```

Minimal device layer:

```yaml
schema: 1
kind: device
id: device/xiaomi/dandelion
description: Xiaomi Redmi 9A (M2006C3LG, MT6762G / MT6765 family)
requires:
  - soc/mediatek/mt6765
maintainers:
  - "@you"
status: wip
```

Rules that keep the tree healthy:

- put **SoC-generic** code in the SoC layer (`msm8909`, `mt6765`, ...), not in
  the device layer. The AC50FHE port started with generic MSM8909 support in
  the device directory and had to move it later.
- put **device policy** in the device layer: board DTS, boot image contract,
  firmware selection, mixer defaults, display/backlight policy, harness
  addresses.
- put **reusable drivers** in `global/drivers/...`; a driver that two devices
  can use does not belong to one of them.
- never patch a shared SoC dtsi in place: fork it into the device/SoC layer
  with a new name and a `PROVENANCE` entry.
- every driver directory gets `PROVENANCE` (source URL/commit, whether it was
  forked from another layer, and required blobs).
- every device gets `bootimg.yaml`, `config.fragment`, a board DTS (or an
  explicit note that there is no Linux board layer yet), and `harness/`.
- add firmware by name/hash in `firmware.yaml`, not as binary blobs in git.

If the SoC has no mainline dtsi yet, create a minimal one: CPUs, GIC, timer,
UART, watchdog, USB, and fixed-clock placeholders for everything else. The
MT6765 layer is the model for a "skeleton SoC" that is honest about what it
does not know.

---

## 5. Build the development second stage

The mechanism is shared. Read
[`global/harness/2ndstage/README.md`](global/harness/2ndstage/README.md); a new
target mostly adds data.

### 5.1 Target files

```text
soc/<vendor>/<soc>/harness/2ndstage.conf      # addresses, defconfig, fragments
soc/<vendor>/<soc>/harness/gkiw-<soc>.config  # UART, USB gadget, watchdog, gkiw
soc/<vendor>/<soc>/harness/patches/           # U-Boot SoC support, if missing
device/<oem>/<codename>/harness/2ndstage.conf # phone addresses and patch dirs
device/<oem>/<codename>/harness/patches/      # board DTS, defconfig, hooks
```

Build:

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/<oem>/<codename>/harness/2ndstage.conf
```

The build sorts `global/` + SoC + device patches by basename and reapplies them
to the pinned U-Boot commit on every run. A port that is not in upstream U-Boot
is a SoC-scoped patch directory, not a bootloader fork.

### 5.2 Write the minimal U-Boot device tree

Only what the loop needs. Bring the U-Boot features up in this priority order;
each one must stand on its own before the next is added:

1. **Watchdog armed** — before anything that can hang. U-Boot arms it during
   blind bringup and services it once fastboot is reliable. This is what turns
   a hang into a reset instead of a dead device.
2. **Framebuffer console** — reuse the vendor bootloader's live framebuffer
   for the very first debug output. This is a pure RAM write: the vendor
   bootloader already set up the clocks, panel, DSI/DPU and scanout. U-Boot
   must not initialize the panel, touch the display clocks or re-apply any
   mode. If there is a known way to dynamically read the vendor
   bootloader-provided framebuffer/console geometry (address, size, stride,
   dimensions, or format — e.g. live scanout/SSPP registers such as
   `qcom,mdp-base` in `simplefb.c`, `/chosen` properties, or `atag,videolfb-*`),
   use that instead of hardcoding it, and keep static DT values only as a
   fallback. If the first stage left no framebuffer, fall back to UART or the
   watchdog beacons/RAM markers.
3. **USB gadget / fastboot** — the control and recovery channel. Never let a
   later feature delay or destabilize this.
4. **Internal storage** — eMMC/UFS in the loader, so the loader can flash
   itself and the vendor fastboot is only a recovery path.
5. **Battery monitoring** — a coarse voltage/charge gate, so the loop can park
   and charge instead of draining the pack flat. No full fuel-gauge or
   coulomb-counter bringup is needed for this.

A UART console is desirable but not a dependency: determine whether the first
stage already configured its pinmux and inherit that setup. If it did not,
configure it once, with the watchdog armed. At least one of UART or framebuffer
should work before USB, otherwise early bringup is blind.

The minimal device tree contains the watchdog, a framebuffer node with
`vidconsole` on stdout, the USB peripheral controller + PHY in device mode, the
RAM description / first-stage memory limits, and reserved LMB regions for the
fastboot buffer, pstore and the 2ndstage log.

Do **not** enable MMC, a display driver or panel reinit, audio, PCIe, networking
or USB host at first. The `simple-framebuffer` console is the exception, not a
display bringup. Storage is added only after `fastboot devices` and a boot test
are reliable, and it must not be required to reach fastboot. Battery monitoring
follows the same rule: its real probing belongs behind a recoverable command
(see below), not in early board init.

### 5.3 Memory map

Chose fixed addresses inside RAM that the first stage does not use. A working
map has four regions:

| Region | Purpose | Requirement |
|---|---|---|
| first stage / secure world | never touched | learn its extent from SMEM/stock DT |
| fastboot buffer | download target | 128 MiB is a good default |
| Linux pstore/ramoops | logs from the previous Linux boot | must match the Linux DT and the host `--addr/--size` |
| 2ndstage console log | bootloader log ring | outside U-Boot BSS/stack and pstore |

Keep U-Boot below the pstore/log windows so its own relocation cannot erase the
evidence it is supposed to leave. On Qualcomm, the LMB ceiling matters; on
Exynos, loading above 4 GiB can wedge the firmware on secondary-core start.
Document the map in the device harness `README.md` and pass the addresses to
`gkiw-fastboot` explicitly — its defaults are Amlogic's.

### 5.4 Watchdog: the most important bringup tool

Use the watchdog in three stages:

1. **Blind bringup** — U-Boot arms the watchdog but does *not* service it
   (`CONFIG_WATCHDOG` off, autostart on). A hang resets the board. If the
   timeout can be changed at milestones, the reset delay becomes a progress
   beacon: "4 s" means it died before `board_late_init`, "8 s" means it reached
   USB init, and so on.
2. **Working loader loop (host/USB-activity-petted)** — do *not* leave
   `CONFIG_WATCHDOG=y` auto-petting in U-Boot's schedule loop once the 2ndstage
   is reliable; a wedged USB gadget would then sit hung forever with the
   watchdog dutifully fed. Instead, keep `CONFIG_WATCHDOG` off (with
   `CONFIG_WATCHDOG_AUTOSTART=y`) and use the host/USB-activity-petted pattern
   (see `soc/mediatek/mt6765/harness/patches/0115-mt6765-wdt-usb-activity.patch`
   and `soc/mediatek/mt8163/harness/patches/0100-mt8163-soc-support.patch`):
   - Increment an `unsigned long gkiw_usb_activity` counter in the UDC
     interrupt handler on real USB activity (USB/TX/RX interrupts).
   - In `gkiw_fastboot_poll()`, pet the hardware watchdog **only** when
     `gkiw_usb_activity != gkiw_activity_seen` (and update `gkiw_activity_seen`).
     Active transfers keep the board alive indefinitely; a vanished host or a
     wedged gadget lets the watchdog expire and reset back into the loader.
   - In `gkiw_board_pet()` (invoked by `fastboot getvar gkiw-pet`), pet the
     hardware watchdog explicitly and sync `gkiw_activity_seen = gkiw_usb_activity`.
   - Re-arm the watchdog at the end of `board_late_init()` (giving a fresh
     enumeration window after gadget init) and in `gkiw_board_preboot()` before
     jumping to Linux.
   - Keep any charger keepalive (e.g. BQ25896 `WD_RST`) on its own timer in
     `gkiw_fastboot_poll()` so it continues independently of USB activity.
   - While developing against a 2ndstage flashed to `boot`, a watchdog reset
     recovers cleanly back into our own fastboot without touching LK.
   *(If the 2ndstage is only RAM-loaded for blind bringup and cannot recover
   itself automatically on reset, `CONFIG_WATCHDOG=y` is acceptable as a
   temporary bringup step.)*
3. **Linux loop** — only after the USB adb shell is reliable may Linux own the
   watchdog. The host repeatedly runs `adb exec-out /bin/pet-wdt`, updating
   `/gkiw-heartbeat`; the watchdog owner feeds the hardware only while the
   stamp advances. Losing the host or cable resets the phone back into the
   loader. Do not enable the Linux watchdog driver earlier — a wedged boot then
   stops coming back.

Watchdog timeout is capped by hardware (Meson ~65 s, MT6739 ~16 s, etc.). Pick
a value below the cap and keep the loader's value consistent with the Linux
driver/userspace owner.

Once the loop works, **never disable the watchdog**. If a new feature can hang
the board, the correct answer is to defer that feature behind a command (see
below), not to remove the reset. The UART `gkiw watchdog off` command is a
supervised-human escape hatch only; the agent loop must never use it. The Linux
watchdog must remain host-petted; never replace the heartbeat with an
unconditional local pet loop.

### 5.5 Extend U-Boot without breaking the loop

Once `fastboot devices` works, the loop is the most valuable thing in the
project. Treat it as a hard invariant:

- **Never disable the watchdog** — not to make debugging easier, not to work
  around a hang, not "temporarily".
- **Keep watchdog petting on the host.** Even in U-Boot's fastboot loop,
  prefer host/USB-activity petting (`CONFIG_WATCHDOG` off, pet in
  `gkiw_fastboot_poll()` only on new `gkiw_usb_activity` or explicit
  `fastboot getvar gkiw-pet`) so a wedged gadget resets automatically. In
  Linux, the host updates the heartbeat over adb, and the device only stays
  alive while the updates continue. A local daemon or auto-pet loop that feeds
  the watchdog unconditionally defeats the purpose: if the host or harness
  dies, the device must reset back into the loader.
- **Add new U-Boot features only after fastboot is up.** The order is
  watchdog → framebuffer → USB gadget/fastboot → internal storage → battery
  monitoring → everything else. Each step must leave the previous ones
  working.
- **Put risky initialization behind a command, not in board init.** A new
  driver whose probe can hang the bus or the SoC must not run in `board_init()`
  or `board_late_init()`. Register it as a `fastboot oem uboot-cmd:<name>`
  handler (or a U-Boot console command) so the agent can trigger it *after*
  fastboot enumerated. If it hangs, the watchdog resets the device and
  fastboot comes back on its own; the agent retries, fixes, or skips it.
- **`uboot-cmd` is intentionally arbitrary code execution.** That is the whole
  point of the development loop: the agent gets a full U-Boot shell over
  fastboot, including `mw`, `mmc`, `reset` and any board-specific init
  function. Do not narrow it to an allowlist. It is a development-only hook:
  never ship it, never expose it on a device you do not control, and assume it
  can destroy the running state. The watchdog is what bounds it.
- **Write each deferred init defensively anyway.** Log before and after, make
  it safe to re-run where practical, and leave the loader usable rather than
  half configured on failure. A status query should answer "not initialized
  yet" cleanly.
- **The existing worked example is `gkiw_mmc_init` on MSM8909.** eMMC is not
  probed at boot; the agent runs `fastboot oem uboot-cmd:gkiw_mmc_init` when it
  wants the storage backend, so a failed SDHCI/clock probe cannot prevent
  fastboot from enumerating. Apply the same pattern to a battery probe.
- **Verify the loop after every feature.** Re-run `fastboot devices`,
  `gkiw-fastboot log`, `gkiw-fastboot battery`, and the Linux adb shell. If a
  change requires a flash that could remove fastboot before it has been proven,
  it is not ready.
- **If a feature hangs early, revert it** and re-add it behind a deferred
  command. Never leave the loader in a state where only a hardware key combo
  can recover it.

Suspend-to-RAM is the one planned interruption, because it stops host
communication by design. Its watchdog and wake-source handling is still
underspecified; gain experience on the working loop before relying on it, and
do not make it part of the normal agent path yet.

### 5.6 Console and log recovery

Assume the UART may be unavailable or already owned by the first stage:

- **UART**: some ports must not touch the UART at all after handoff (MSM8909
  hangs on the first register access; Samsung/MediaTek pinmux is inherited and
  must not be re-applied). Treat UART as "inherit or leave alone" until proven.
- **Framebuffer (very early debug, vendor setup only)**: the vendor bootloader
  may have already initialized the panel, clocks, DSI/DPU and scanout, and left
  a live framebuffer in RAM. Describe that buffer in the U-Boot device tree
  (address, width, height, stride and pixel format from the stock DT / `/chosen`
  `atag,videolfb-*` properties) and make `vidconsole` part of stdout. U-Boot's
  only job is to **write pixels into that RAM buffer**; do not initialize the
  panel, program display clocks or re-apply a mode from U-Boot. This gives an
  early console and panic display without any display driver. If the first
  stage turned the panel off or left no usable buffer, fall back to UART,
  watchdog beacons and RAM markers.
- **Persistent RAM log**: mirror the console to a reserved ring and expose it
  over fastboot (`gkiw log`, `gkiw-fastboot log`). This is often the only way
  to see an early panic on a phone with no UART.
- **Pstore**: Linux writes ramoops into the reserved window; after a reset,
  the loader streams it back (`fastboot oem pstore`, `gkiw-fastboot pstore`).
- **Panic policy**: make panics visible and recoverable. `CONFIG_PANIC_HANG`
  plus a framebuffer flush keeps the message on screen; otherwise a panic
  immediately resets and you see a bootloop, not the reason.

### 5.7 Battery indicator in the loader

A development loop runs for hours with the screen and radios on, often on a
bench supply or a weak USB port. If the pack goes flat, USB re-enumeration
stopping is indistinguishable from a crashed loader, and the agent loses the
device. The loader must therefore expose enough battery state to let the
harness protect the pack **without a human**.

Minimum state, available once the battery code has been initialized — preferably
lazily through a recoverable command, not in early board init — and refreshed
before/while waiting in fastboot:

- **pack voltage** — one ADC or fuel-gauge register, whatever simple reading
  the stock loader/PMIC already exposes;
- **approximate charge percentage** — derived from a simple voltage-to-
  percentage table. This is a coarse gate, not a measurement; no coulomb
  counter and no full PMIC/battery driver bringup are needed;
- **battery current sign** — charging, discharging or near zero, if a charger
  status or current register is already available; otherwise charger-online
  plus the voltage trend is enough;
- **charger online / VBUS present**.

A PC USB port supplies at most about 5 W, so the approximation is good enough
for this use case. The goal is only to answer "is it safe to keep developing,
or should we pause and let it charge?", not to report battery health.

Expose it both to the agent and to the console:

```sh
# from the host
global/harness/2ndstage/host/gkiw-fastboot battery
global/harness/2ndstage/host/gkiw-fastboot battery --json

# raw getvars from any fastboot client
fastboot getvar battery-voltage
fastboot getvar battery-current
fastboot getvar battery-current-sign
fastboot getvar charger-online
fastboot getvar battery-status

# on the U-Boot console
gkiw battery
```

Log the first reading at boot and include it in the loader log, so a device
that reset unexpectedly can be diagnosed as "battery" rather than "kernel".

Do **not** put the probe in `board_init()` or `board_late_init()` until it is
proven. Register it as a `fastboot oem uboot-cmd:battery-init` handler instead:
USB fastboot is already running, the agent triggers the init when it wants
battery data, and if the I2C/PMIC access hangs, the watchdog resets and
fastboot returns. The battery getvars should answer cleanly that the data is
unavailable until then, and the command must be safe to re-run. The existing
`gkiw_mmc_init` on MSM8909 is the same pattern.

Policy for a sustainable agent loop:

- use **hysteresis**, not a single threshold: for example stop booting Linux
  below ~25 % and resume only above ~50–60 %. The exact values are per device;
  hysteresis is what prevents the loop from oscillating around the threshold;
- below the low threshold, stay in fastboot, keep the display blank or
  uninitialized, idle the CPU and let the pack charge. Do not boot Linux just
  because USB is present;
- expose "charging" versus "discharging" so the agent can wait for recovery
  instead of retrying a boot that will immediately brown out;
- if the loader services its watchdog, it can sit in this charging state
  indefinitely; if not, make the policy work with the blind-bringup watchdog
  behaviour rather than requiring a key press;
- the charger is often autonomous when VBUS is present; U-Boot may only need
  to *report* the state, not program a charging profile. If it must enable the
  charger, keep that behind the deferred init as well;
- voltage rises while charging and sags under load, so expect the estimate to
  be rough. Use voltage, current sign and hysteresis; do not chase precision.

The same state should later be available from Linux (`power_supply`), with a
userspace protection daemon that dims the backlight and pins the CPU low below
the threshold and restores it above the recovery threshold. The loader version
is what keeps the *first* loop alive; the Linux version protects long test
runs. Neither needs a full fuel-gauge/coulomb-counter driver to be useful.

### 5.8 Prove the loader loop

```sh
global/tools/gkiw-device list
global/tools/gkiw-device claim <name> --port <port>

# first choice: no write
global/harness/2ndstage/host/gkiw-fastboot boot <2ndstage-image>
# or the stock client if the first stage supports it
fastboot boot <2ndstage-image>

# if the first stage only accepts flash: back up first, then write
fastboot flash boot <2ndstage-image>
```

Success means: the image is accepted, U-Boot runs, USB enumerates with the SoC
chip ID as serial, `fastboot devices` shows it, and a reset comes back to the
same loader. Add storage to the loader (`fastboot flash` over its own eMMC/UFS
backend) only after this works; then the loader can reflash itself and Odin/LK
fastboot is only the recovery path.

Test the recovery semantics explicitly:

- `fastboot reboot` — should return to the loader if the loader is flashed.
- `fastboot reboot-bootloader` — may be a plain reset, or may need an IMEM
  restart reason / BCB write to reach the vendor fastboot. Decide which one is
  useful and document it. Do not promise a behaviour the code does not have.

From this point on, the loop is the invariant. Before merging any U-Boot
change, prove that the device still enumerates, the watchdog still resets a
hung image back into the loader, and the Linux adb shell still comes back. If
that is not true, the change is not ready — no matter how useful the feature is.

---

## 6. Boot a minimal Linux

### 6.1 Boot image contract

Copy the stock values exactly; a payload with the right U-Boot and the wrong
header fields shows a bootlogo and then nothing. Fill `bootimg.yaml` with:

```yaml
format: android-boot-v1
pagesize: 4096
cmdline: ...
compression: gzip
append_dtb: true
qcdt: false
avb: unknown
qcom:
  base: 0x0
  kernel_offset: 0x8000
  ramdisk_offset: 0x1000000
  second_offset: 0xf00000
  tags_offset: 0x100
```

The shared `mkbootimg.sh` exposes every field as `GKIW_BOOTIMG_*`; use it rather
than a device-local packaging script. Keep the stock image as the packing
template when the tool needs a section the generic path does not model.

### 6.2 Board DTS: the minimum for a shell

Start with only:

- CPUs and the **full** RAM map (all banks; reserve firmware/TZ/EL2 windows);
- GIC/timer;
- UART or the bootloader framebuffer as console;
- USB device controller + PHY;
- pstore/ramoops and the 2ndstage log as `no-map` reserved-memory;
- watchdog node only when you are ready to hand it over.

Full RAM matters: describing only the low 2 GiB can boot but makes the page
allocator place per-CPU/SLUB data in a region that does not survive, producing
crashes before userspace. On the S10e, all six GiB and the EL2 window had to be
described before 8 CPUs came up reliably.

Keep CMA away from pstore and the loader log. If the display path uses an
IOMMU, do not add `iommus` to a controller whose IOMMU driver is disabled — it
defers forever.

### 6.3 Config fragment

- Core kernel, may be `=y`: `PSTORE`, `PSTORE_RAM`, `PSTORE_CONSOLE`,
  `PSTORE_PMSG`, `PSTORE_FTRACE`, `MAGIC_SYSRQ`, `DEBUG_FS`, `USB_GADGET`,
  `USB_CONFIGFS`, `USB_CONFIGFS_F_FS`, `USB_F_FS`, `USB_LIBCOMPOSITE`, the
  SoC UDC driver. The shared init currently also uses `USB_CONFIGFS_ACM` for
  its legacy fallback.
- gki_world drivers: always `=m`.
- Useful during bringup: `DYNAMIC_DEBUG`, `IKCONFIG_PROC`, `PANIC_ON_OOPS`,
  `PANIC_TIMEOUT`, `EARLY_PRINTK`, `SERIAL_EARLYCON`.
- Do not enable `MODULE_SIG_FORCE` unless the bootloader demands it.
- Add `clk_ignore_unused`/`nokaslr`-style workarounds to the **cmdline** while
  debugging, but track them as blockers, not as fixes.

### 6.4 Initramfs

Use the shared `global/harness/linux/build-initramfs.sh`: static init mounts
proc/sys/dev/configfs, loads `modules.load`, starts `gkiw-adbd` on a FunctionFS
gadget and captures pstore/evidence. It binds the UDC after adbd has supplied
its descriptors. The daemon provides an **unauthenticated root shell** and is
for development devices only; never ship or expose it to untrusted hosts.
The current shared init retains an ACM fallback if adbd fails to start, but the
normal bringup loop should use adb directly. `DEBUG=1` with busybox is for
fighting the gadget; evidence images should be non-debug. Once the shell is
stable, a small distro (Alpine) is a reasonable next step.

Claim the physical port as in section 5.8. Start the heartbeat in a separate
host terminal **before booting Linux**, replacing `my-phone` with the claim
name. It retries across enumeration and resets; keep it running throughout the
session:

```sh
while :; do
    timeout 3 global/tools/gkiw-device -d my-phone adb exec-out /bin/pet-wdt \
        >/dev/null || echo "adb heartbeat failed; retrying" >&2
    sleep 1
done
```

In the working terminal, use the same claim:

```sh
global/tools/gkiw-device -d my-phone wait --stage adb
global/tools/gkiw-device -d my-phone adb shell
# Or capture a command without an interactive shell:
global/tools/gkiw-device -d my-phone adb exec-out uname -a
```

`wait` detects the USB interface, not adbd readiness; the heartbeat loop
retries until the host adb transport is usable. Check that `/gkiw-heartbeat`
actually changes and that stopping the host loop causes a reset: `pet-wdt`
can report success even if its `touch` fails. Set the retry interval and
timeout below the board's watchdog heartbeat window. The claim can expire
during a prolonged disconnect; reclaim the port if the tool reports it stale.
If adb never appears, inspect the gadget, FunctionFS and adbd logs via the
available recovery path instead of assuming the Linux loop is working.

### 6.5 Bring-up debugging ladder

Add to the cmdline:

```text
earlycon keep_bootcon ignore_loglevel loglevel=8 initcall_debug
```

Then work down this list:

| Symptom | First suspects |
|---|---|
| No output at all | boot header, compression, DTB placement, AVB, wrong partition/slot |
| Vendor logo then nothing | header addresses, DTB channel, wrong `boot`/`vendor_boot` combination |
| Output stops early | console/earlycon, UART clock/pinmux, `stdout-path`, regulator for UART |
| Bootloop | panic, watchdog (working as intended), read pstore / previous 2ndstage log |
| Hangs later | deferred probe loop, missing firmware, clock/regulator order, `initcall_debug` |
| Boots but no adb gadget | UDC driver missing, configfs or FunctionFS unavailable, adbd failed before binding, wrong UDC name |
| Everything hangs at late init | `clk_disable_unused`, clock tree gaps, power-domain ordering |
| SMP crashes before userspace | incomplete RAM map, firmware window not reserved |
| Display garbage / kernel memory | missing plane setup, wrong stride/format, buffer not contiguous, IOMMU |

If early boot has no console at all, write progress markers into a reserved RAM
buffer at points in `head.S`/`setup.c`/`main.c`, then read the buffer back over
fastboot or from the next boot. This was how the S10e early-boot dead end was
localized. Remove the instrumentation from the board layer once the real fix
lands.

### 6.6 Definition of "Linux loop works"

- kernel reaches userspace with the full RAM map and all CPUs online;
- USB adb root shell answers;
- host heartbeat controls the watchdog; losing it resets the board back to the
  loader automatically;
- pstore and the loader log survive a reset;
- `uname -a`, `nproc`, `/sys/class/udc` and a dmesg excerpt are captured as
  evidence.

Commit here. Everything after this point is incremental hardware work.

These properties form the regression suite for the rest of the port: after
every driver or power-management change, the board must still come back to the
loader on its own and the shell must still answer. Losing that is a regression,
even if the new driver "works". The only planned exception is suspend-to-RAM;
it must have an RTC/button wake source and be tested from a known-good loop.

---

## 7. Bring hardware up incrementally

Suggested order (adjust for what the harness needs):

1. **Storage / flashing** — eMMC/UFS in Linux and, if useful, in the loader.
   Without it, every test needs the vendor fastboot.
2. **USB** — gadget/UDC, then host mode if the port supports it. This is the
   evidence and control channel.
3. **Display** — start with the first-stage `simple-framebuffer` via simpledrm;
   then panel + DSI/DSIM + backlight. A second plane/cursor is a separate step.
4. **Buttons, PMIC, regulators** — power key, volume keys, PMIC interrupts.
5. **Battery gauge and charger** — voltage/current first; then charge control.
   Add a protection daemon: below ~30 % on a weak port, turn the backlight off,
   pin the CPU low, and do not resume until ~60 %. The 2ndstage should also
   report rough voltage/charge state, so a dead battery cannot strand the loop.
6. **Sensors** — accelerometer, ALS/proximity; on sensor-hub designs the hub
   firmware/daemon is the real bringup.
7. **Touch** — needs its rails first, then I2C/HID; test with `evtest` or the
   harness's input helpers.
8. **Audio** — speaker/mic/headset; use a known-good capture to validate a
   playback path and vice versa.
9. **Vibrator, LEDs, haptics** — useful as a blind-bringup validator.
10. **Camera** — I2C sensor/focus first, then CSI/ISP; a focus motor is an easy
    early win.
11. **Video decode / GPU** — firmware, clocks, IOMMU/SMMU, secure world.
12. **Modem, WiFi, Bluetooth** — firmware extraction, QRTR/QMI, WCNSS/connectivity
    subsystems.
13. **CPU frequency, idle, thermal, runtime PM** — last, because they expose
    every clock/power-domain gap.

### Per-block recipe

1. Inventory the block from the stock DT, dmesg, `i2c`/`spi` scans and debugfs.
2. Find the mainline driver. If it exists, add the DT node and config.
3. If it does not, find vendor source or the closest mainline driver; port it
   as an out-of-tree module, generalize the names, and add `PROVENANCE`.
4. Probe and log before claiming success. A driver that binds and reports
   `-EPROBE_DEFER` is progress.
5. If a rail, clock, reset or GPIO is missing, fix the **dependency**, not the
   driver's probe ordering. Check `deferred_probe` in debugfs.
6. Validate with something independent: g-sensor for vibrator, speaker for mic,
   host-side register dumps for touch/display, a known file for video decode.
7. When the same code is needed by another device of the SoC, move it up to the
   SoC layer and leave only policy in the device.

### Blind bringup

You will often work without the screen or the user touching the device:

- Use the RAM log, pstore, framebuffer console and host heartbeat as your eyes.
- Prefer read-only probes and register dumps before writes.
- Compare against the stock kernel's behavior (decompile/read its drivers and
  DTS) and against the vendor bootloader's initialization sequence.
- For firmware-dependent blocks, extract the stock firmware from the ROM and
  test the vendor blob before trying a mainline/linux-firmware replacement.
- For secure-world blocks (video DSP, modem, TZ), first determine which SID /
  memory carveout / qseecom call is needed. Do not destabilize the development
  loader to work around TZ; if the mapping must be programmed after TZ starts,
  the path is a qseecom call from Linux, not a 2ndstage hack.
- If a block stalls, document the exact register/IRQ/clock state and stop
  changing several variables at once. Timing-sensitive failures (especially
  around `devtmpfsd`, kthreads and component bind) get worse with extra
  instrumentation; keep a stable baseline.

---

## 8. Make the device mergeable

For each device and SoC layer:

- `layer.yaml` validates against `docs/schemas/layer.schema.json`;
- `bootimg.yaml` records the stock template and hash;
- `firmware.yaml` lists every blob by name/hash and where it comes from;
- `config.fragment` is core options + `=m` drivers only;
- board DTS is mainline-shaped and includes the right SoC dtsi;
- every driver directory has `PROVENANCE`;
- the harness `README.md` documents the memory map, UART/framebuffer path,
  watchdog behaviour, recovery key combo and verified state;
- the Linux `README.md` documents the kernel base, patch series, board DTS,
  cmdline, and what is still broken;
- evidence bundle (`release`, `version`, `compatible`, `modules`, `dmesg`,
  `pstore/`, `identity.json`) comes from the exact build being proposed;
- `status` is `wip` until it boots, then `boots` with the matching `boots_sha`.

Commit discipline that kept the ports manageable:

```sh
git pull --rebase
# keep shared harness changes in one commit, SoC support in another,
# the device layer in a third
git add ...
git commit -m "soc/<soc>: ..."      # or "device/<oem>/<codename>: ..."
git push
```

When upstream changes the harness (new boot-image fields, patch ordering,
watchdog options), **rebase and adopt the new mechanism**. Do not keep a
device-local build script fork; fold the device's needs into the shared
variables. This is exactly how the Pro1 port survived the MTK/harness rework.

---

## 9. Per-device checklist

- [ ] device identified: codename, model, SoC, RAM, slots, boot format
- [ ] stock `boot`/`vendor_boot`/`dtbo`/`vbmeta` backed up and hashed
- [ ] recovery key combo and vendor fastboot/download mode tested
- [ ] `vendor/`, `soc/` and `device/` layers created with `layer.yaml`
- [ ] minimal SoC dtsi / board dtsi exists (or is explicitly out of scope)
- [ ] `bootimg.yaml` filled from the stock image, not guessed
- [ ] 2ndstage config + minimal U-Boot DTS (watchdog, framebuffer, USB, RAM)
- [ ] memory map documented; pstore/log/fastboot regions reserved
- [ ] loader enumerates; `fastboot devices` shows chip-ID serial
- [ ] vendor framebuffer used as an early U-Boot console and panic display;
      U-Boot only writes the RAM buffer (no clock/panel init)
- [ ] watchdog armed before framebuffer; never disabled; Linux keeps
      host-petted, not locally petted
- [ ] every risky U-Boot init is deferred behind `fastboot oem uboot-cmd:<name>`;
      the arbitrary-command hook works and is documented as development-only
- [ ] loader survives a reset and comes back on its own
- [ ] loader reports a coarse battery voltage/percent and current sign, with
      hysteresis; it pauses development on a low pack and charges instead
- [ ] `fastboot reboot-bootloader` semantics verified and documented
- [ ] Linux image boots with full RAM map and all CPUs online
- [ ] USB adb shell + host heartbeat; watchdog resets on lost heartbeat
- [ ] pstore/2ndstage log readable after a crash
- [ ] storage/flashing works (or the vendor fastboot path is documented)
- [ ] at least one driver per boot-critical block has `PROVENANCE`
- [ ] evidence captured from the proposed build; `boots_sha` set
- [ ] `make required` passes; linter passes

---

## 10. Common failure signatures

| Signature | Meaning / next step |
|---|---|
| `Booting FAILED (remote: 'unknown command')` | first stage has no `fastboot boot`; flash, or find another entry path |
| flash succeeds, reboots straight to fastboot | AVB/vbmeta, wrong slot, stale `dtbo`, or image shorter than partition |
| bootlogo then nothing | boot-image contract mismatch (addresses, compression, DTB channel) |
| USB never enumerates in U-Boot | USB clock/PHY/pullup; check `g_dnl_board_usb_cable_connected`, clock rates and gates |
| U-Boot hangs before `board_late_init` | UART access, clock read polling, missing DRAM/secure-world setup |
| resets every N seconds while sitting in fastboot | watchdog is armed but not serviced; expected during blind bringup |
| Linux no output, loader fine | kernel load address/DTB collision, wrong console, missing earlycon |
| Linux boots then no adb gadget | UDC driver, configfs/FunctionFS support, adbd startup and descriptors, USB permissions or serial ambiguity |
| gadget binds but the host never enumerates it (Qualcomm chipidea) | check OTGSC BSV — on some 28nm PHY boards it never asserts even with VBUS present; mainline gates session-valid control behind extcon/role-switch, so force `SESS_VLD_CTRL` (USBCMD BIT25) + `SESS_VLD_CTRL_EN` (GENCONFIG_2 BIT7) unconditionally the way LK/U-Boot do, before suspecting PHY init sequences or analog rails |
| adb works but the board reboots ~12 s after boot | the watchdog daemon sees no heartbeat stamps: busybox ash resolves external commands through PATH only, so the initramfs needs the `busybox --install` symlinks — otherwise `pet-wdt`'s `touch` fails silently and its `|| true` makes adb report rc=0 |
| reboot loop after userspace starts | incomplete RAM map, watchdog not petted, clock cleanup hang |
| display garbage resembling memory | missing plane/format/stride, non-contiguous buffer, IOMMU not mapped |
| `-EPROBE_DEFER` forever | missing regulator/clock/pinctrl/genpd provider; check deferred_probe |
| touch/sensor NAKs | rails/reset lines/GPIOs not up; check PMIC regulators first |
| modem/WiFi/BT fails | firmware missing, wrong blob, secure-world authentication, QRTR setup |
| second identical phone breaks scripts | use `gkiw-device claim` by physical port; never hardcode an adb serial |
| device disappears mid-run, then re-enumerates or stays dead | battery ran flat or USB port cannot supply the load; add the loader battery indicator and a low-battery charging state |
| no console at all, but the panel shows the vendor logo | use the vendor bootloader framebuffer as the U-Boot console before bringing up UART/display |
| a new U-Boot feature hangs before enumeration or kills fastboot | the loop is broken; revert it and re-add it behind `fastboot oem uboot-cmd:<name>` after fastboot is up |
| only a hardware key combo can recover the device | the watchdog was disabled, the gadget was delayed, or risky init ran in board init; restore the loop invariant first |

---

## Appendix: field notes behind this playbook

These ports established the patterns above:

- **Galaxy S10e / beyond0lte (Exynos 9820)** — S-Boot, Odin, UFS, framebuffer
  console, panic display, watchdog recovery, full 6 GiB map and SMP, MAX77705
  charger, S6SY761 touch, BCM47752 sensor hub, Samsung display blockers.
- **Archos AC50FHE (MSM8909)** — LK, QCDT in `dt_size`, ARMv7 U-Boot, ULPI PHY,
  watchdog beacons, eMMC in the loader, MDP3/DSI display, audio, camera focus,
  battery gauge/charger/protection, modem/Bluetooth, Venus video decode and the
  TZ/SID lesson.
- **Archos 55 Diamond Selfie (MSM8937)** — first mainline Linux boot,
  chainloaded from stock LK through the 2ndstage U-Boot with `fastboot boot`;
  dead BSV detector on the 28nm femtophy fixed with unconditional
  session-valid control in `ci_hdrc_msm` (device kernel patch 0001) plus the
  `ci_hdrc_npcm` peripheral-VBUS pattern; the `busybox --install` symlinks the
  heartbeat stamp path depends on.
- **F(x)tec Pro1 (MSM8998)** — ABL, header-v1 gzipped `u-boot-nodtb.bin` with
  appended DTB, 64 MiB AVB padding, QUSB2 PHY, framebuffer console, battery
  getvars, IMEM restart reason.
- **Redmi 9A / dandelion (MT6762G / MT6765)** — live-device evidence capture,
  vendor kernel source, boot/DTBO/DTB extraction, scaffolded MT6765 SoC layer
  and second-stage harness.

Also read [`docs/bringup.md`](docs/bringup.md) for the evidence/merge contract
and [`global/harness/2ndstage/README.md`](global/harness/2ndstage/README.md)
for every boot-image and watchdog switch. When this playbook and the
architecture document disagree, the architecture wins.
