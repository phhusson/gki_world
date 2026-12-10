# Exynos9820 CSIS2 capture bring-up

The front S5K3J1 is wired to **CSIS2**, not CSIS0: the vendor tree's front
sensor module (`id = 1`) uses `csi_ch = 2`, the `m0s4s4s4-mod` D-PHY at
`0x19162300`, and the VCDMA at `0x170c0000`.  This driver powers the ISPPRE
domain, brings that D-PHY out of isolation/reset, programs the v5.2 receiver
for 4-lane RAW10, drives the VCDMA into a contiguous buffer, and registers a
V4L2 subdev with a sink and a source pad.

## Hardware map

| Block | Address |
|---|---|
| CSIS2 core | `0x17050000` |
| D-PHY (m0s4s4s4-mod) | `0x19162300` |
| VCDMA VC0 / common | `0x170c0000` / `0x170c0400` |
| shared CSIS DMA | `0x170e0000` |
| IRQ | GIC SPI 311 |
| PMU isolation | `0x730` bit 0 |
| ISPPRE reset | `0x17020500` bit 1 |
| ISPPRE power | `0x15862500` bit 0 |

`PD_ISPPRE` is the domain the vendor calls `pd-isppre`; the vendor's CAL-IF
does an extra EL3 TZPC restore (`SMC_CMD_PREAPRE_PD_ONOFF`,
`need_smc = 0x17010204`).  That SMC **hangs** without the ACPM/secure
firmware, so the board DT uses the plain PMU power bit and keeps the domain
on.  Do not power-cycle it: the vendor power-off also needs the QCH
save/restore sequence, and losing it wedges the CSIS register block.

## What works

The receiver locks and counts frames.  With the sensor streaming:

```text
version=0x05020000 cmn=0x00004301 phy=0x0000001f
phy_status=0x00000000 config=0x000010ac resol=0x0ab00e40
vcdma_fmt=0x00000000 ctrl=0x00000001 stat=0x00000101
dma_ctrl=0x00000006 split=0x04800480
irq=0 hw=<frames> dma=0x00000101
```

`phy_status = 0` means every lane, including the clock lane, is in HS:
the D-PHY is receiving the S5K3J1's 4-lane RAW10 stream.  The CSIS frame
counter and the VCDMA frame-start/frame-end source (`DMA_INT_SRC = 0x110`)
both advance.  The interrupt sources are masked and the frame counter is
polled: with only VC0 configured, the unconfigured VCs raise resolution
errors continuously and would otherwise storm the IRQ line.

## Blocker: the camera SMMU is on the secure path

The VCDMA is enabled and accepts the buffer address, but the buffer stays
untouched.  The CSIS DMA is behind the camera SMMU (`sysmmu@17210000`,
port name `3AA0, 3AA1, CSIS, PDP_STAT`, secure base `0x17200000`).

The first obstacle was EL3: the vendor's TZPC restore
(`SMC_CMD_PREAPRE_PD_ONOFF`, `0x82000410`) hangs unless the smart
exception handler address is installed first
(`SMC_CMD_SET_SEH_ADDRESS`, `-123`).  Mainline never does this.  With a
small probe that calls `SMC_CMD_SET_SEH_ADDRESS` first, the TZPC restore
returns 0, and it opens:

- the ISPPRE CMU/QCH block at `0x17003000` (`QCH_CON_SYSMMU = 0x003f0002`,
  the same value as the working CSIS2 gate);
- the non-secure SMMU at `0x17210000` (direct register access works).

The non-secure SMMU can then be programmed.  An identity map with a
16 KiB level-1 table of 1 MiB sections works:

```text
MMU_CTRL = 0x5 (enable), PT_BASE_PPN = table_phys >> 12, MMU_CFG = 0x20000
```

The CSIS DMA still does not write the buffer with that map in place, and
neither SMMU reports a fault (`INT_STATUS`, `FAULT_ADDR` and
`FAULT_TRANS_INFO` all read 0).  Giving the VCDMA two frame slots that
point at the same buffer (`FCNTSEQ = 0x3`, two `ADDR` registers) changes
nothing: it processes one frame and the buffer keeps its fill pattern.
The CSIS transactions are on the **secure** side: the secure SMMU at
`0x17200000` reads `MMU_CTRL = 0x7` (`CTRL_BLOCK`) with
`PT_BASE_PPN = 0`, and it is read-only through `SMC_DRM_SEC_SMMU_INFO`;
the generic secure SFR access (`SMC_CMD_REG`) is also rejected with `-1`
for both reads and writes, and a direct read of the secure SMMU faults
with an external abort.  The secure camera/TEE firmware normally builds
that page table and unblocks the SMMU; it is not running here.  ACPM is
not the blocker: it is already up (the S2MPS19 PMIC and CPU DVFS use the
mainline `exynos-acpm` stack) and the upstream ACPM protocol has no QCH
operation.

The next project is therefore the secure-camera path.  The TZPC DECPROT
writes (both `0x17010218` and `0x17020218`) are rejected with `-1` by the
monitor, so the non-secure kernel cannot make the CSIS DMA master
non-secure either.  The CSIS register slave is non-secure (this driver
programs it), but the DMA master is in the secure TZPC group.  That
applies to **every CSIS instance**, i.e. all cameras, not just the front:
the vendor's normal camera works because its TEE builds the secure SMMU
page table for the (non-secure) buffers; the `SECURE_CAMERA_FACE`/IRIS
scenario is an additional biometric feature, not the only secure path.

The TEEgris secure OS itself is **alive** under this boot.  Its
check_version call (`CREATE_SMC_CMD(SMC_TYPE_FAST, SMC_AARCH_32,
SMC_TOS0_SERVICE_MASK, 13)` = `0xB200000D`) returns `-EINVAL`
(version mismatch), not `-1` (not supported); the vendor driver treats
`-EINVAL` as non-fatal.  The missing pieces are the `tzdev` kernel
driver, the TEE client (`tzdaemon`, `libteecl` and the TA images on
`/vendor/tee`) and the camera RTA (`fimc_is_rta.bin`), which builds the
secure SMMU page table and drives the secure camera.

The TEE client is the standard GlobalPlatform `libteecl` on `/dev/tzdev`;
the camera TA/RTA is selected by the vendor HAL from `/vendor/tee`, and
the secure page table is built inside the TA.  The kernel side is the
`tzdev` driver (about 8.5k lines, with ION, crypto and Exynos IWI
dependencies).  There is no small extractable snippet: the secure camera
is the vendor TEE + camera TA/RTA + FIMC-IS pipeline, a separate
secure-world project rather than a kernel patch.

The `SMC_DRM_*` secure-buffer APIs (`MAKE_PGTABLE`, `SECMEM_INFO`,
`SECBUF_PROT`) are therefore TEE/RTA operations, not raw kernel SMCs; a
direct `SMC_DRM_SECMEM_INFO` probe hung because the TEE client/RTA was
not there.  Capture is a TEE / secure-buffer userspace stack, not a
kernel-only fix: the TEE that builds the secure SMMU page table for a
non-secure capture buffer is what unblocks all cameras.  The EL3 SEH
setup and the non-secure SMMU identity map are the groundwork for that
stack.

## Sysfs bring-up interface

The device is at `/sys/devices/platform/soc@0/17050000.csi/`:

```sh
echo 1 > stream          # program D-PHY/CSIS/VCDMA and enable RX
cat frames               # irq=... hw=<CSIS frame count> dma=<VCDMA stat>
cat regs                 # CSIS/PHY/VCDMA/DMA register dump
cat buf                  # nonzero/min/max and a hex dump of the buffer
echo 0xAA > fill         # pre-fill the capture buffer
```

`fill` + `buf` are how the SMMU blocker was isolated: the buffer keeps the
fill pattern across a full frame, so the DMA write never reaches memory.

## Kernel config and build

```text
CONFIG_MEDIA_SUPPORT=y
CONFIG_VIDEO_DEV=y
CONFIG_V4L2_FWNODE=y
CONFIG_V4L2_ASYNC=y
```

```sh
make -C .bootloader/linux-exynos9820 ARCH=arm64 \
     CROSS_COMPILE=aarch64-none-linux-gnu- KBUILD_MODPOST_WARN=1 \
     M=$PWD/global/drivers/media/platform/exynos-csis modules
```

The board boot hook (`harness/overlay/etc/gkiw/boot.sh`) loads the module.

## TEEgris secure-camera bring-up

The TEEgris normal-world driver (`drivers/misc/tzdev`, Trustonic) is now
ported to this 7.2 tree and works.  The port lives in
`device/samsung/beyond0lte/linux/tzdev-mainline-port.patch`; it applies
on top of the vendor `drivers/misc/tzdev` copied into the kernel tree.
The main fixes:

- 7.2 API drift: `crypto/sha1.h`, single-argument `class_create`,
  `timespec64`/`ktime_get_real_ts64`, `vm_flags_set/clear`,
  `get_user_pages_remote`, `vfs_getattr`, `sched_set_fifo`, the removed
  `CPU_*_FROZEN` states, and the `asm/segment.h` include.
- Build as one composite object (`tzdev_core.o`) so it works built-in or
  as a module; the per-file `module_init`/`early_initcall` are folded into
  `init_tzdev()`.
- `check_version` is a hard gate, not advisory.  The Secure OS accepts a
  Linux version in the 4.9..4.14.1 range and exactly driver code 3.0.0;
  reporting `LINUX_VERSION_CODE` (7.2) makes every later call fail.  The
  driver reports 4.14.0 (`TZDEV_COMPAT_LINUX_VERSION`) because the code
  implements that ABI.
- The Secure OS associates the aux channel (`CONNECT_AUX`) with the
  calling CPU and `CONNECT` reads the aux page of the *current* CPU.
  The init sequence and every `CONNECT` are pinned to CPU 0; without
  this the kthread that opens the TEE socket runs on another CPU and
  `CONNECT` returns -1.
- The aux and IW pages are allocated zeroed, and the aux page is cleaned
  before `CONNECT`.
- `TZIO_FD` errors (`ERR_PTR`) are handled instead of being stored as a
  valid `iw_channel`.
- The DT node is needed to map the inter-world interrupts:

  ```dts
  tee {
          compatible = "samsung,teegris";
          interrupts = <GIC_SPI 468 IRQ_TYPE_LEVEL_HIGH>,
                       <GIC_SPI 469 IRQ_TYPE_LEVEL_HIGH>;
  };
  ```

  The vendor's config uses Linux IRQs 500/501, i.e. SPI 468/469.

With this, `tzdev` completes its init sequence: `check_version`, the
service channel, `SYSCONF`, `SCHEDULE`, the socket-events and socket
channels, the IWI interrupt, and the umem device.  Userspace gets
`/dev/tzdev`, `/dev/tziwsock` and `/dev/tziwshmem`; `/proc/interrupts`
shows `tzdev_iwi_event` on GIC 500.

The next piece is no longer kernel-side: the camera TA/RTA.  The
GlobalPlatform client (`libteecl`) talks to `/dev/tziwsock`, the camera
TA/RTA (`/vendor/tee/*`, `fimc_is_rta.bin`) builds the secure SMMU page
table, and the vendor FIMC-IS pipeline drives it.  The plan is to
reimplement the minimal TEE socket + TEEC message layer (rather than run
the bionic vendor daemons) and then reverse the camera TA/RTA buffer
mapping command.

## Secure-camera SMC interface (SECCAM)

The vendor does not drive the secure camera through a TA for normal
capture.  It has a dedicated SMC API (`include/linux/smc.h`):

```text
SMC_SECCAM_SETENV       0x82002130   (channel mask, heap id)
SMC_SECCAM_INIT         0x82002131   (secure heap addr, size)
SMC_SECCAM_INIT_NSBUF   0x82002134   (non-secure heap addr, size)
SMC_SECCAM_PREPARE      0x82002135
SMC_SECCAM_UNPREPARE    0x82002136
SMC_SECCAM_GETSTATUS    0x82002137
```

All of these work from the mainline kernel with the S10e heaps already
reserved in `board.dts` (secure 34 MB at `0x96000000`, non-secure CMA at
`0x98200000`):

```text
SETENV(0x14, 11)                  -> 0
INIT(0x96000000, 0x2200000)       -> 0
INIT_NSBUF(0x98200000, 0xe00000)  -> 0
PREPARE / UNPREPARE               -> 0
GETSTATUS                         -> 0x9102
```

A second call returns `0x1001` (already initialised).  This is the whole
vendor secure-camera bring-up, with no `tzdaemon`, TA or RTA.

It does **not** unblock the CSIS VCDMA, though: the CSIS still counts
frames (90 in the test) while the 10-20 MB capture buffer keeps the
`0xAA` fill pattern.  `INIT_NSBUF` maps the heaps for the secure-camera
(ISP) path, not for the CSIS port.

The CSIS2 VCDMA is a master of the **non-secure** SMMU at
`0x17210000` (port name `3AA0, 3AA1, CSIS, PDP_STAT`); the vendor CSIS
node has `iommus = <0x35>` pointing at it.  `sysmmu,secure_base =
<0x17200000>` is only for the secure fault interrupt, not the data
path.  The DT now has this SMMU node and the CSIS `iommus` link.

Mainline's `exynos-iommu` driver cannot be used as-is here: with
`CONFIG_EXYNOS_IOMMU` enabled it hangs while probing the SMMU (a bus
stall on the SMMU registers, even with PD_ISPPRE powered by the CSIS
probe).  The vendor `drivers/iommu/exynos-iommu.c` fork is the one that
knows the Exynos9820 sequencing (`sysmmu,secure_base`,
`sysmmu,tlb_property`, explicit power/TZPC handling).  Porting that
fork, or replicating its context-bank setup in this driver, is the next
step; the earlier hand-programmed flat identity map missed the CSIS
context bank.

For completeness, the TA/RTA route is not the CSIS SMMU: `PROCA`
(`...0050524f4341`) is a Trustonic driver TA with `GetFunctionCallTableIsp`,
`...000000020081` is the TUI display TA (DECON/IDMA/SMMU/FB), and
`fimc_is_rta.bin` is the FIMC-IS algorithm firmware (AF/PDP), not the
camera page-table builder.

## Mainline SMMU on the 9820

The vendor IOMMU driver is the *same hardware* as mainline's
`exynos-iommu` (0x17210000, same registers); it makes no SMC calls.  It
differs only in using Samsung's old `exynos_iovmm` layer and in its probe
ordering.  The mainline driver needed three fixes to work here:

- Open the ISPPRE TZPC/QCH before touching the SMMU:
  `SMC_CMD_SET_SEH_ADDRESS(-123)` then
  `SMC_CMD_PREAPRE_PD_ONOFF(0x82000410, 1, 0x17010204, 2)`.  Without
  this the first SMMU register read stalls the bus.
- Read `REG_MMU_VERSION` with the `sysmmu` clock enabled (the driver
  reads it before `pm_runtime_enable`, while the gate is still off).
- `exynos_iommu_ops.owner = THIS_MODULE` for module builds.

With that the SMMU reports v7.3, registers, and the CSIS device joins
IOMMU group 0.  `dma_alloc` returns an IOVA (`0xfe000000`), the SMMU is
enabled (`CTRL=0x5`, `PT_BASE` set), and the VCDMA is programmed with the
IOVA.

The capture buffer still keeps the `0xAA` fill, though.  The CSIS DMA
master remains **secure** at the TZPC level, so its transactions go to
the secure SMMU bank (`0x17200000`, blocked) and bypass the non-secure
one.  `SMC_CMD_REG` TZPC writes are rejected, and
`SMC_SECCAM_SYSREG_PROT` returns 0 for every argument without changing
it.  On the stock device the boot chain leaves the CSIS master
non-secure; that DECPROT state is the remaining blocker, and it belongs
to the boot chain (U-Boot / S-Boot TZPC setup), not to an IOMMU or TA
driver.

Decompiling S-Boot (the UFS boot LUN, `/dev/sdb`, a 4 MB AArch64 image)
confirms it.  It contains a TZPC driver (`DtzpcER`, `tzpcSV+/-`,
`tzpcRS+/-`) and the secure-camera path
`set_tzpc_secureport`/`set_tzpc_secure_camera`, and it configures the
camera TZPC through **TEEgris fastcalls** rather than direct register
writes:

```text
0xB2000201(0x64, 1)   0xB2000201(0x64, 6)   0xB2000201(0x14, 0)
0xB2000202(addr, len)      "Secure camera - invalid fastcall id"
```

The same `0xB2000201` call issued from the normal-world kernel returns
`-1`: the fastcall is bootloader-only.  So the secure-camera DECPROT
state is set by S-Boot and cannot be changed from Linux.  The receiver itself is the committed deliverable for now
(**receiver-only**: CSIS2 locks, counts frames, and exposes D-PHY/CSIS
registers via sysfs; no DMA into memory).

The VCDMA looks like it is reserved for the secure-camera feature: the
normal camera path is CSIS -> 3AA (ISP) on-the-fly, with the ISP's own
DMA (3AA0/3AA1, on the same non-secure SMMU at 0x17210000) writing to a
normal buffer.  The next work is therefore the ISP path: bring up the
ISPPRE/ISPHQ domains and clocks, switch CSIS2 to OTF output, program
3AA0, and capture from the ISP DMA.  The SMMU/QCH groundwork above
(mainline exynos-iommu with the ISPPRE QCH SMC) is what the ISP DMA
needs too.

## Vendor references

- `fimc-is2/sensor/csi2/fimc-is-hw-csi-v5_2.{c,h}`: CSIS v5.2 registers,
  D-PHY and VCDMA/DMAOUT programming.
- `drivers/phy/samsung/phy-exynos-mipi.c`: the m4s4/m0s4s4s4 D-PHY tables
  (the driver reproduces the `0502_0002` function for the 1807 Mbps mode).
- `fimc-is-device-csi_v4.c`: power/PHY/V4L2 glue and the DMA frame-pointer
  update sequence.
- `flexpmu_cal_local_exynos9820.h`: `isppre_on/off/save` and the QCH list.
