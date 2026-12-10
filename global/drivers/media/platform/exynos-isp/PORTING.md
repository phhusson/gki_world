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

## Full build status: clean

`make drivers/media/platform/exynos/fimc-is2/` now **completes with 0
errors** (only warnings such as unused vendor sysfs helpers).  The
entire vendor stack builds: core, `interface/`, `hardware/`,
`ischain/fimc-is-v7_0_0`, `sensor/` and `vendor/mcd`.

The error count went down in waves:

| Stage | Errors | What was fixed |
|---|---|---|
| initial | 143 | — |
| V4L2 batch | 99 | mplane enum renames, dropped `s_ctrl`/`g_ctrl`/`cropcap` |
| nodes + CSIS glue | 19 | video/3aa/isp nodes, `fimc-is-mem`, `groupmgr`, vendor CSIS, SoC-header shims |
| rest of tree | 153 | *revealed* once the fatal headers compiled |
| mechanical pass | 14 | time/ktime, `in_irq`, `map_vm_area`, `vmalloc`, `sec_debug` |
| ischain/sock/dt | 44 | `set_fs` removal, `of_property_for_each_u32`, `kernel_bind`, sock timers |
| interface/mcd | 46 | legacy timers, `apply_to_page_range`, kernel file I/O |
| final | 0 | `class_create`, last `set_fs`, `vmalloc_noprof` |

## Compatibility approach

Most drift is handled in
`fimc-is2/vendor-include/linux/exynos-fimc-compat.h`, included from
every vendor `.c`:

- removed/renamed APIs: `pr_warning`, `vfree_atomic`, `del_timer*`,
  `setup_timer`, `in_irq`, `strlcpy`, `get_random_int`,
  `__flush_dcache_area`, `ioremap_nocache`, `__gpio_set_value`,
  `devm_ioremap_nocache`;
- `dma_buf_kmap`/`kunmap` over `dma_buf_vmap` + `iosys_map`, and
  `vb2_dma_sg_plane_dma_addr` over `vb2_dma_sg_plane_desc`;
- `fpsimd_get/put` -> `kernel_neon_begin/end(NULL)`;
- PM-QoS and vendor thermal notifications are no-ops until the
  mainline equivalents are wired.

Real code changes (not shims):

- `fimc-is-time.c`: `struct timeval`/`do_gettimeofday` ->
  `struct timespec64`/`ktime_get_real_ts64`;
- `ion_exynos.h`: `ion_iovmm_map*` now uses
  `dma_buf_map_attachment` (the unmap side still needs the sg-table
  tracked and detached);
- legacy `struct timer_list` users: the `data` field is gone, so the
  dtp/shot/flash/actuator/interface timers use `container_of` or a
  small `fimc_is_legacy_timer` wrapper around `timer_setup`;
- `fimc-is-sec-define.c` / `fimc-is-sysfs.c`: `sys_open`/`sys_read`/
  `sys_write` -> `filp_open`/`kernel_read`/`kernel_write`; `set_fs`
  removed; `sys_unlink`-based firmware cleanup is skipped (deletion has
  no simple in-kernel API);
- `fimc-is-binary.c`: `&vmalloc` -> `&vmalloc_noprof`;
- `fimc-is-vender.c`: the RIL-bridge clock variation (`dev_ril_bridge`)
  is compiled out;
- `soc/samsung/*` vendor headers are replaced by minimal stubs
  (`tmu.h`, `bts.h`, `exynos-bcm_dbg.h`, `exynos-pmu.h`,
  `exynos-pd.h`).

## Next blockers (in order)

1. **Link check + boot**: confirm the full `vmlinux` links and the
   composite probes on the phone.
2. **ION -> dma-buf heaps / iovmm -> iommu**: the driver still goes
   through `ion_exynos` and `exynos_iovmm`; the buffers must come from
   dma-buf heaps and be mapped on the non-secure SMMU (0x17210000).
3. **RTA/MCU firmware stack**: the 32 MB FIMC-IS FW region,
   `RTA_LIB_ADDR`, the MCU/DDK/VRA/RTA load, `is_region`/`is_shot`,
   3AA/ISP object create, and the userspace loader
   (`fimc_is_vender_request_binary`).
4. **DMA capture** through the non-secure SMMU plus a sysfs trigger.

Step 1 is small; steps 2-4 are the functional bring-up.
