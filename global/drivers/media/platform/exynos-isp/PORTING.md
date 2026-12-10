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
