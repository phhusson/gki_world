# gki_world

Out-of-tree, mainline-shaped drivers for smartphones, layered so that code is
shared at the right level and device-specific code stays device-specific.

The name is a joke at GKI's expense: GKI wanted a stable kernel with
out-of-tree drivers. gki_world is the version where the out-of-tree drivers are
the ones you would actually send upstream.

**Status: early, but several targets boot end to end.** The LTS and
latest-release builds and the test module work. The first device (Archos 50b
Helium, MSM8916) is scaffolded but does not boot yet. The development second
stage runs on Amlogic G12A, HiSilicon Kirin 970, MediaTek MT6739/MT6765,
Qualcomm MSM7200A/MSM8909/MSM8998/SDM710 and Samsung Exynos 9820, with Exynos 2400
scaffolded. Mainline Linux reaches userspace on the Archos 50f Helium,
Archos 55 Diamond Selfie, F(x)tec Pro1, Galaxy S10e, HTC Touch Pro2 (rhodium),
K-Touch i9, Motorola Razr 2019 (olson) and Redmi 9A (dandelion). The feature
matrices in [Support](#support) are the authoritative summary. The normative
design is [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), and the hands-on
workflow is [docs/bringup.md](docs/bringup.md).

## Layers

| Layer       | Path                          | Scope                            |
|-------------|-------------------------------|----------------------------------|
| global      | `global/`                     | helpers, global APIs, tooling    |
| SoC vendor  | `vendor/<vendor>/`            | code shared by one vendor's SoCs |
| SoC         | `soc/<vendor>/<soc>/`         | code for one SoC family          |
| device      | `device/<oem>/<codename>/`    | one phone model                  |

A build is exactly `global` + one `vendor` + one `soc` + one `device`. Code may
be copied between layers (forks are allowed) but never shadows the layer below.
All gki_world code is built as modules (`=m`).

SoC-scoped userspace (Mesa/OpenGL/Vulkan, video decoders) is not vendored. Each
SoC layer references a maintainer-owned git tree at an immutable commit, and
device layers cannot fork it.

## Support

Legend: **Yes** works on hardware, **WIP** present but incomplete, **No** not
supported, **Untested** scaffolded but not run on hardware, **—** no support at
all.

### Second stage

The development second stage (`global/harness/2ndstage/`) has board data for
these SoCs. "Internal storage" means U-Boot can reach the phone's eMMC or UFS;
"Display" means a console on the panel.

| SoC | Reference board | USB fastboot | Watchdog | Internal storage | Display | Hardware |
|-----|-----------------|--------------|----------|------------------|---------|----------|
| Amlogic G12A (S905X2) | G12A dev board | Yes | Yes | No | No | Verified |
| HiSilicon Kirin 970 (hi3670) | Honor View 10 | Yes | Yes | Yes (UFS) | Yes (simplefb) | Verified |
| MediaTek MT6739 | K-Touch i9 | Yes | Yes | No | No | Verified |
| MediaTek MT6765 | Redmi 9A | Yes | Yes | Yes (eMMC) | No | Verified |
| Qualcomm MSM7200A | HTC Touch Pro2 | Yes | Yes | No (microSD) | No | Verified |
| Qualcomm MSM8909 | Archos 50f Helium | Yes | Yes | Yes (eMMC) | No | Verified |
| Qualcomm MSM8998 | F(x)tec Pro1 | Yes | Yes (PMIC/AP) | No | Yes (simplefb) | Verified |
| Qualcomm SDM710 | Motorola Razr 2019 | Yes | Yes | Yes (UFS) | Yes (simplefb) | Verified |
| Samsung Exynos 9820 | Galaxy S10e | Yes | Yes | Yes (UFS) | Yes (simplefb) | Verified |
| Samsung Exynos 2400 | Galaxy S24 | Untested | Untested | No | No | Scaffolded |
| ST-Ericsson U8500 | Sony Xperia U | Yes | Yes | No | No | Verified |

`Yes (eMMC)` on MSM8909 means U-Boot can read and write the eMMC with `mmc`
commands, and `Yes (UFS)` on SDM710 means U-Boot enables UFS (`CONFIG_UFS_QCOM`),
but neither has a fastboot flash backend enabled. The other storage entries
also support `fastboot flash` from the second stage.

### Linux

Mainline Linux support by SoC. "Kernel" is the tree the layer is tested
against and **State** is how far the bring-up goes. "Watchdog" means Linux
owns the timer; MT6765 keeps the second-stage watchdog as the
recovery path, and Exynos 9820 uses a userspace `/dev/mem` owner rather than a
mainline driver.

| SoC | Kernel | State | USB | Watchdog | Internal storage | Display | Notes |
|-----|--------|-------|-----|----------|------------------|---------|-------|
| Amlogic G12A (S905X2) | — | Config only | No | No | No | No | Second stage only; no Linux board tree |
| HiSilicon Kirin 970 (hi3670) | — | Config only | No | No | No | No | Berkeley board tree still to be written |
| MediaTek MT6739 | 6.18.y | Userspace | Yes | Yes | Yes (eMMC) | Yes | OVL0/DSI0 KMS (`mm` off-0), PowerVR GE8100 (48/49 Vulkan), deep suspend + RTC/pwrkey wake, audio, cameras, thermal/DVFS |
| MediaTek MT6765 | 6.18.y | Userspace | Yes | No | Yes (eMMC HS400) | Yes | DSI panel, PowerVR GE8320 (49/49 Vulkan, 57.8k+ dEQP-VK pass), charger/PMIC, audio, I2C, cameras, thermal/DVFS, M4U IOMMU, 2 GiB RAM |
| Qualcomm MSM7200A | 6.18.y | Userspace | Yes | Yes | Yes (NAND RO) | Yes | MDP3/MDDI KMS (48–81 Hz QMS), Imageon 3D GPU, ADM DMA, hw I2C/TLMM IRQ, DVFS/SVS, cpuidle PC-NO-XO + deep Power Collapse, QDSP5 audio/offload/VDEC/VENC, VFE cameras, SMD/modem/GNSS |
| Qualcomm MSM8909 | 6.18-rc6 | Userspace | Yes | Yes | Yes (eMMC) | Yes | MDP3/DSI, WiFi/BT, modem, GNSS, audio |
| Qualcomm MSM8916 | — | Config only | No | No | No | No | Device still scaffolded |
| Qualcomm MSM8937 | v7.3.6 | Userspace | Yes | Yes | Yes (eMMC) | Yes | MDP5/DSI 50–75 Hz, WiFi/BT/FM+RDS, modem, Venus 1080p, audio, Adreno 505 |
| Qualcomm MSM8998 | v7.3.6 | Userspace | Yes | Yes | Yes (UFS) | No | Touch, NFC, QMI; WiFi/audio/camera/DVFS blocked |
| Qualcomm SDM710 | 6.18.y | Userspace | Yes | Yes | Yes (UFS) | Yes | Dual BOE DPU/DSI, Adreno 616, WCN3990 WiFi/BT, NFC, USB-C/PD/OTG, Venus H.264/H.265 enc/dec + SVP, QSEECom via `/dev/tee0`+`/dev/teepriv0` (FPC1020/Keymaster/Widevine), audio/mic, dual cameras, ADSP SEE sensors, BWMON/DVFS/thermal |
| Samsung Exynos 9820 | v7.2.0 | Userspace | Yes | Yes* | Yes (UFS) | WIP | simpledrm only; panel/DSI blocked; touch, sensors, audio, BT |
| Samsung Exynos 2400 | — | Config only | No | No | No | No | No Linux bring-up yet |
| ST-Ericsson U8500 | 6.18.y | Userspace | Yes | Yes | Yes (eMMC) | Yes | MCDE/DSI0, Mali-400 (Lima) + devfreq/thermal, CPUFreq, CW1200 Wi-Fi, CG2900 BT, SHRM modem/Phonet/GPRS + ISSW TEE, audio/mic/vibra, dual cameras (MT9V115 + IMX072/DW9714) via blobless SIA CSI-2, B2R2 V4L2 M2M |

\* Exynos 9820 has no mainline watchdog driver; `init` reloads `WTCNT` through
`/dev/mem` while the host heartbeat is alive.

### Smartphones

| Device | SoC | Kernel | State | USB | Watchdog | Internal storage | Display | Notes |
|--------|-----|--------|-------|-----|----------|------------------|---------|-------|
| Archos 50b Helium (`ac50bhe`) | MSM8916 | — | None | — | — | — | — | Needs lk2nd first stage; no stock dump or board tree yet |
| Archos 50f Helium (`ac50fhe`) | MSM8909 | 6.18-rc6 | Userspace | Yes | Yes | Yes (eMMC) | Yes | WiFi/BT, modem, GNSS, audio, sensors |
| Archos 55 Diamond Selfie (`ac55diselfie`) | MSM8937 | v7.3.6 | Userspace | Yes | Yes | Yes (eMMC) | Yes | MDP5/DSI (50–75 Hz), WiFi/WoWLAN, BT, FM+RDS, modem, Venus 1080p, audio, thermal, charging, microSD SDR104, system-pc suspend, Adreno 505 (Turnip WIP) |
| F(x)tec Pro1 (`pro1`) | MSM8998 | v7.3.6 | Userspace | Yes | Yes | Yes (UFS) | No | Touch/NFC/QMI; WiFi/audio/camera/DVFS blocked |
| Honor View 10 (`berkeley`) | Kirin 970 | — | None | — | — | — | — | Second stage verified; no mainline BKL board tree yet |
| HTC Touch Pro2 (`rhodium`) | MSM7200A | 6.18.y | Userspace | Yes | Yes | Yes (NAND RO) | Yes | Debian 13 `armel`, MDP3/MDDI KMS (48–64/81 Hz), Imageon 3D, BCM4325 WiFi/BT/FM, QWERTY/slide/zoom/touch, MicroP backlight/ALS/prox/LEDs, 900 mA AC charge, cpuidle + deep PC + instant pwrkey/slide wake, QDSP5 audio/MP3+AAC/VDEC/VENC, dual cameras, 3G/PPP/GNSS |
| K-Touch i9 (`i9`) | MT6739 | 6.18.y | Userspace | Yes | Yes | Yes (eMMC) | Yes | OVL0/DSI0 KMS (48/50/60 Hz, `mm` off-0), GE8100 (48/49 Vulkan), deep suspend + RTC wake, audio (spk/hp/ep/mic), GC2385/GC5025, thermal/DVFS |
| Motorola Razr 2019 (`olson`) | SDM710 | 6.18.y | Userspace | Yes | Yes | Yes (UFS) | Yes | Dual BOE DPU/DSI + touch/lid, Adreno 616, WCN3990 WiFi/BT, NFC, USB-C/PD/OTG, Venus H.264/H.265 enc/dec + SVP (CopyBuffer/DecryptCENC), QSEECom via `/dev/tee0`+`/dev/teepriv0` (`fpc1020_tee`/Keymaster/Widevine), CS47L90/CS35L41 audio, S5K5E9 + IMX519/AK7371 + AW3643 flash, AW869x haptic, ADSP SEE sensors, SAR/ToF, BWMON/DVFS/thermal |
| Samsung Galaxy S10e (`beyond0lte`) | Exynos 9820 | v7.2.0 | Userspace | Yes | Yes* | Yes (UFS) | WIP | Touch/sensors/audio/BT; simpledrm only, panel and modem missing |
| Samsung Galaxy S24 (`e1s`) | Exynos 2400 | — | None | — | — | — | — | Scaffolded second stage only |
| Sony Xperia U (`kumquat`) | U8500 | 6.18.y | Userspace | Yes | Yes | Yes (eMMC) | Yes | MCDE/DSI0 (R61408 + AS3676), AB8500 BM/charger/fuel gauge, Mali-400 devfreq/thermal, CPUFreq, CW1200 Wi-Fi, CG2900 BT, SHRM modem/pep-gprs + ISSW TEE, cyttsp/keypad, audio/mic/vibra, LEDs/flash, dual cameras (MT9V115 + IMX072/DW9714) via blobless SIA CSI-2, B2R2 V4L2 M2M |
| Xiaomi Redmi 9A (`dandelion`) | MT6765 | 6.18.y | Userspace | Yes | No | Yes (eMMC HS400) | Yes | DSI panel, PowerVR GE8320 (49/49 Vulkan, 57.8k+ dEQP-VK pass), charger/PMIC, audio, I2C, cameras, thermal/DVFS, M4U IOMMU, 2 GiB RAM |

## Kernel targets

The floor is the N-1 LTS (6.12 at the time of writing). The matrix is the two
current LTS releases, current stable, and torvalds master. Version differences
are handled with `#if LINUX_VERSION_CODE` in the driver, not with a shim layer.

New contributions must build against the newest LTS and the newest release
(`required: true` in `targets.yaml`). The older LTS and master are tracked but
do not block a merge.

## Machine-readable metadata

- [`docs/schemas/layer.schema.json`](docs/schemas/layer.schema.json) — every
  layer root has a `layer.yaml` (id, targets, maintainers, dependencies, device
  status).
- [`docs/schemas/provenance.schema.json`](docs/schemas/provenance.schema.json) —
  every driver directory has a `PROVENANCE` recording where the code came from
  (mainline, another gki_world layer, vendor source) and which blobs it needs.
- [`docs/schemas/userspace.schema.json`](docs/schemas/userspace.schema.json) —
  each SoC layer may reference maintainer-owned userspace trees (Mesa and
  friends) by immutable commit.

Examples live in [`docs/examples/`](docs/examples/).

## Building

```sh
make            # latest linux-6.18.y, arm64 defconfig, kernel + all modules
make modules    # rebuild gki_world modules only
make update     # move to the current 6.18.y tip and rebuild
```

The kernel checkout lives in `.kernel/` and is ignored. The cross compiler
defaults to `aarch64-linux-gnu-`; override `CROSS_COMPILE`, `ARCH`,
`KERNEL_REF` or `KERNEL_DIR` as needed. `global/test_module/` is a build smoke
test, not a driver.

The default ref is the newest LTS (`linux-6.18.y`). When a new LTS lands, bump
`KERNEL_REF` here and the LTS entry in `targets.yaml`, then fix the build behind
version guards. The checkout directory follows the ref, so the old tree stays
usable while the new one is brought up:

```sh
make KERNEL_REF=linux-6.20.y
```

The rest of the matrix is buildable the same way; each ref gets its own
`.kernel/<ref>` checkout:

```sh
make KERNEL_REF=linux-6.12.y   # N-1 LTS
make latest                    # newest non-rc release tag (currently v7.3.6)
make KERNEL_REF=v7.3.6         # a specific release
make master                    # torvalds master
make required                  # the merge gate: newest LTS + newest release
```

## License

Not decided yet; see the open items in the architecture document. Code is
expected to be GPL-2.0-only, compatible with the kernel.
