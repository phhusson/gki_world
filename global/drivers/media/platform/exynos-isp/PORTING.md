# FIMC-IS mainline port

Status of the vendor `fimc-is2` port to Linux 7.2.  The port scaffold is
in `device/samsung/beyond0lte/linux/fimc-is-mainline-port.patch`; apply
it on top of the vendor `drivers/media/platform/exynos/fimc-is2`
copied into the kernel tree.

## What is in place

- Vendor FIMC-IS source copied to
  `drivers/media/platform/exynos/fimc-is2` (469 C files, ~736k lines).
- A standalone `Kbuild` that builds `fimc-is-core.o` outside the media
  Kconfig, with the vendor include paths.
- A `vendor-include/` overlay (after the mainline include path) with the
  vendor-only headers: `video/videonode.h`, `linux/exynos_iovmm.h`,
  `linux/ion_exynos.h`, `linux/dma-buf-container.h`, `linux/ems.h`,
  `linux/debug-snapshot.h`, `linux/isp_cooling.h`, the Exynos V4L2 uapi
  headers, and a camera `dt-bindings`.
- `linux/of_gpio.h` shim (removed in 7.2; sensor pin lookup currently
  returns `-ENODEV`, to be replaced with `gpiod`).

## First API fixes

- `ioremap_nocache()` -> `ioremap()`.
- `struct timeval` + `do_gettimeofday()` -> `struct timespec64` +
  `ktime_get_real_ts64()`; the actuator `cal_dur_time()` macro uses
  `tv_nsec / 1000`.
- `#include <linux/pinctrl/consumer.h>` for `pinctrl_lookup_state()`.

Checkpoint: `fimc-is-core.o` compiles cleanly against 7.2.

## Full build checkpoint

The driver is now wired into the mainline media tree
(`fimc-is-mainline-build.patch`):

- `drivers/media/platform/exynos/Kconfig` + `Makefile`
- `VIDEO_EXYNOS` (depends on `ARCH_EXYNOS`), `MEDIA_EXYNOS`,
  `SOC_EXYNOS9820`, and the vendor `fimc-is2/Kconfig`;
- parent `drivers/media/platform/Kconfig`/`Makefile` hooks;
- vendor Kconfig ported for 7.2 (`---help---` -> `help`, `source`
  removed from the `choice` around the FIMC-IS versions);
- enabled `VIDEO_EXYNOS_FIMC_IS2`, `EXYNOS_FIMC_IS`, `USE_DIRECT_IS_CONTROL`,
  `FIMC_IS_V7_0_0`, `VENDER_MCD`, `USE_SENSOR_GROUP`,
  `EXYNOS_DEVICE_MIPI_CSIS_VER4`.

`make drivers/media/platform/exynos/fimc-is2/` now compiles the whole
vendor tree and reports **143 errors**, all expected drift:

```text
46  removed/renamed v4l2_ioctl_ops (enum_fmt_vid_out_mplane,
    s_ctrl/g_ctrl, cropcap, ...)          -> V4L2 ioctl migration
44  incompatible V4L2 callback types      -> same migration
16  implicit declarations (vfree/vmalloc/vzalloc/vfree_atomic,
    strncpy, ktime_to_timeval, dma_buf_kmap/kunmap, ion_iovmm_*,
    __dma_map_area, pm_qos_request_active, fpsimd_set_task_using,
    vb2_dma_sg_plane_dma_addr)
13  struct member changes (semaphore.wait_list, V4L2 structs)
 2  missing vendor SoC headers (soc/samsung/tmu.h,
    soc/samsung/exynos-bcm_dbg.h)
```

After a first V4L2/API batch (mplane enum renames, dropped
`s_ctrl`/`g_ctrl`/`cropcap` initialisers, common vmalloc/string/pinctrl
includes) the count is **99**: 26 callback-type mismatches, 33 struct
member changes, 16+ removed-API calls (ION/iovmm, `dma_buf_kmap`,
`__dma_map_area`, `ktime_to_timeval`, ...), and the two vendor SoC
headers.

The first waves are now fixed: the video/3aa/isp nodes, `fimc-is-mem`,
`fimc-is-groupmgr`, `fimc-is-video`, the vendor CSIS glue and the
vendor-include SoC headers compile.  With the fatal headers gone the
build reaches the **rest** of the tree and reports a second wave of 153
errors in the previously-unreached files:

```text
fimc-is-time.c        timeval/do_gettimeofday/ktime_get_ts
fimc-is-binary.c      vmalloc include, KSTAT_QUERY_FLAGS
fimc-is-work.c        in_irq -> in_hardirq
sec_debug.h           vendor header conflicts with 7.2 (alloc_tag,
                      auto_comment) -> should be stubbed
resourcemgr.c         map_vm_area, phys_addr_t from void*
dt.c                  pinctrl include
setup-fimc-is-module  __gpio_set_value
interface-wrap.c      fpsimd_get/put
```

Next: the same mechanical API pass over the remaining files, then the
ION/iovmm replacement, the RTA/MCU firmware stack and DMA capture.

## Next blockers (in order)

1. Build the full composite (core + `interface/`, `hardware/`,
   `ischain/fimc-is-v7_0_0`, `sensor/`, `vendor/mcd`).  The vendor tree
   uses `obj-y` subdirs, so the final form is either built-in or a
   single composite module; the per-subdir Makefiles need the same
   treatment as `tzdev`.
2. Framework ports/stubs: ION (`ion_exynos.h`), `exynos_iovmm`,
   EHMP/EMS/busmon/debug-snapshot/isp_cooling.  The camera path needs
   buffers (ION -> dma-buf heaps), SMMU (iovmm -> iommu/DMA API), and
   the rest can be no-op stubs if unused.
3. V4L2/mediabus API drift (7.2 vs 4.14).
4. RTA/interface: the 32 MB FIMC-IS FW region, `RTA_LIB_ADDR`, the
   MCU/DDK/VRA/RTA firmware load, `is_region`/`is_shot`, 3AA/ISP
   object create, and the userspace loader.
5. DMA capture through the non-secure SMMU and a sysfs trigger.

Steps 1-3 are mechanical but large; step 4 is the firmware stack; step 5
is then small.
