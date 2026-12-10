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

## Probe milestone (2026-12-10)

The full platform probe now succeeds on the S10e (kernel `#46`,
`7.2.0-gabddec696bc3-dirty`):

```text
fimc_is_probe:start
... parse / clk / mem / resourcemgr / interface / debug / vender ...
FIMCISDBG: resourcemgr=0
FIMCISDBG: interface=0
FIMCISDBG: debug=0
FIMCISDBG: ischain 0..8=0
FIMCISDBG: v4l2_register
fimc_is_probe:end
```

and the V4L2 nodes register (minor 20 onward):

```text
/dev/video110 exynos-fimc-is-30s
/dev/video113 exynos-fimc-is-30f
/dev/video120 exynos-fimc-is-31s
/dev/video130 exynos-fimc-is-i0s
/dev/video160 exynos-fimc-is-m0s
...
```

The fixes that got there, all in the vendor tree unless noted:

- **DT node**: `fimc-is@170e0000`, compatible
  `samsung,exynos5-fimc-is`, with the stock eight register windows
  (CSIS_DMA, 3AA0/1, ISPLP, ISPHQ, MCSC, VRA, STAT_DMA) and the stock
  eleven interrupts.  Resource/IRQ order matches the v7.0.0 ischain.
- **`reserve-fimc=` boot arg**: the vendor library region is allocated
  by the `__setup("reserve-fimc=")` handler.  The stock cmdline has the
  empty `reserve-fimc=`; without it `fimc_is_lib_mem_map()` returns
  `-ENOMEM`.
- **`memblock_alloc()` semantics**: this tree returns a **linear-map
  virtual** address, not a physical one; store `__pa()` in
  `fimc_is_lib_vm.phys_addr`, or `phys_to_page()` produces an invalid
  PFN.
- **dma-buf system heap**: `ion_alloc_dmabuf()` is backed by
  `dma_heap_alloc_buf_by_name("system", ...)`.  The core export is in
  `drivers/dma-buf/dma-heap.c` + `include/linux/dma-heap.h`; the config
  now has `CONFIG_DMABUF_HEAPS_SYSTEM=y`.
- **heap mapping**: map `heap_size` pages (not `vm->size`, which
  includes a guard page), zero the page array, and do not `vunmap()` a
  fixed area that was never mapped.
- **pinctrl**: the ISP platform device has no pins, so tolerate
  `-ENODEV` from `devm_pinctrl_get()` and guard the later
  `pinctrl_lookup_state()` call.
- **V4L2 `device_caps`**: mainline `video_register_device()` refuses a
  node without `device_caps`; set capture/output mplane caps in
  `fimc_is_video_probe()`.
- **OF lookups**: `of_find_node_by_name(np, "vender"/"fimc_is_dvfs")`
  hung the probe (dead-tree lock / traversal); use `NULL` on this
  board, which has no such children.
- **memory region**: don't `request_mem_region()` the CSIS DMAOUT block
  (it is shared with the mainline CSIS receiver); use `devm_ioremap()`.

A safety snapshot of the current vendor tree and core changes is in
`.bootloader/fimc-is2-wip-20261210g.tar.gz` (not committed, latest).

### Video-node open (same day)

- 7.2's `vb2_core_queue_init()` requires `q->lock`; set
  `vbq->lock = &video->lock` in the vendor queue init.
- 7.2 also requires `V4L2_FL_USES_V4L2_FH`.  Embed a `struct v4l2_fh`
  in `fimc_is_video_ctx`, `v4l2_fh_init/add()` it in `open_vctx()`, and
  `del/exit()` it in `close_vctx()`.
- With those, the ISP capture node (`i0c`) opens.  The 3AA leader node
  (`30s`) also opens, but closing a leader without a started sensor
  chain blocks in the close path; keep the leader fd open while
  starting the chain.
- The stock firmware is on the `vendor` partition (`/dev/sda26`,
  ext4): `fimc_is_lib.bin` (4.4 MB), `fimc_is_rta.bin` (4.0 MB),
  `fimc_is_fw_mcu.bin` (33 KB), `setfile_3j1.bin` (3.9 MB).  Mount it
  read-only and symlink `/system/vendor/firmware` to
  `/mnt/v/firmware` (plus the setfile path) before opening a node; the
  driver loads them lazily.

### 3J1 sensor module/CIS (same day)

The vendor 3J1 module and CIS now probe:

```text
sensor_module_3j1_probe pdta->id(1), module_enum id = 0
sensor_module_3j1_probe done
cis_3j1_probe sensor_id 1
cis_3j1_probe setfile_A
cis_3j1_probe done
```

Fixes that got there:

- `vendor-include/linux/of_gpio.h` was a deliberate `-ENODEV` stub.
  Export `of_get_named_gpio_number()` from `gpiolib-of.c` (over the
  private `of_get_named_gpiod_flags()`) and call it from the shim.
- The module's `af`/`flash`/`ois`/`mcu`/`aperture` lookups used
  `of_find_node_by_name()` (the same full-tree traversal that hung the
  FIMC-IS parse); use `of_get_child_by_name()`.
- Convert the 3J1 module driver from `platform_driver_probe()` (no
  deferred probe) to a normal `platform_driver_register()` and
  propagate `fimc_is_module_parse_dt()` errors.
- Move `sensor_mclk1_fn` ownership from the I2C node to the module
  node (the pinctrl pin was already claimed by `10880000.i2c`).
- Set `gpio_mclk`/`gpio_reset` from the mainline GPIOs and mark the
  S2MPB02 rails `regulator-always-on` (already in board.dts).
- The CIS needs `device->resourcemgr`; initialise the
  `core->sensor[]` shared pointers in the FIMC-IS core probe (the
  vendor sensor platform normally does this).

### Mainline-CSIS bridge (same day)

- `exynos-csis` is now built in-tree (`CONFIG_VIDEO_EXYNOS_CSIS`,
  `drivers/media/platform/exynos/exynos-csis.c`) and exports
  `exynos_csis_get_subdev()`.  The mainline CSIS probes early
  (`CSIS version 0x05020000 (v5.2.0)`).
- The vendor sensor platform (`fimc-is-device-sensor_v2.c`) now uses
  `pdata->id` (not `pdev->id`), takes the mainline CSIS subdev, skips
  the vendor CSI probe/open/close and the vendor CAMIF open, and is a
  normal platform driver so `-EPROBE_DEFER` works.
- DT: the sensor platform node (`fimc-is-sensor1`, id 1, csi_ch 2)
  creates `/dev/video102 exynos-fimc-is-ss1` plus the SSVC nodes.
  `iommus` was removed from the CSIS node (the OTF path does not use
  the VCDMA/SMMU) and the unused S2MPB02 `vdd*-supply` links were
  removed from the CIS node (they deferred the CIS until the s2mpb02
  module loaded).
- The sensor node opens (`fimc_is_sensor_open():0`).  Runtime resume
  logs `v4l2_csi_call(s_power) is fail(-515)` because the mainline
  CSIS has no `s_power`; this is expected and non-fatal.

### First stream attempt (same day)

- A static `/bin/v4l2stream` is in the initramfs; it issues
  `VIDIOC_S_INPUT`, `S_FMT`, `REQBUFS`, `QBUF` and `STREAMON` on
  `/dev/video102`.
- The video state machine overwrote `S_INPUT`/`S_BUFS`; use `|=` and
  accept `S_INPUT`/`S_FORMAT` for `S_FMT`.
- `VIDIOC_S_INPUT` needs the packed front position (`1 << 16`) and the
  vender node's `front_sensor_id = 38` (`S5K3J1`).  A minimal `vender`
  child is now in the fimc-is node and the lookup uses
  `of_get_child_by_name()`.
- The sensor power sequence starts (S2MPB02 rails, reset, MCLK), but:
  - `v4l2_csi_call(init)` returns -515; the mainline CSIS has no
    vendor `core.init`/`s_power` ops.  Add no-op stubs.
  - `fimc_is_enable("CIS_CLK1")` fails because the FIMC-IS clock
    getter stops at the first missing clock.  Add the CIS clocks to the
    fimc-is node and make the getter continue past missing entries.
  - `_regulator_put` warns because the module leaves a rail enabled;
    cosmetic for now.
- After the CSIS core stubs and the CIS clocks, `S_INPUT` powers the
  sensor and reads the revision (`0xA101`).  The 3J1 mode is
  3648x2736, not the sensor's 3968x2736 active size.
- `sensor_module_s_format` needs `subdev_format.which =
  V4L2_SUBDEV_FORMAT_ACTIVE` (7.2 wrapper), and the vendor CSI
  internal s_format must be skipped for the mainline CSIS.  With those,
  `S_FMT` succeeds and the 3J1 global + mode setfiles write
  (`set_registers ret=0`).
- `REQBUFS` is now the blocker: the sensor-node 12 MB CSIS/VCDMA
  buffer gets `-ENOMEM` from swiotlb with the default 32-bit mask and
  `-EINVAL` with 36/64-bit masks.  These buffers are not used by the
  OTF path; the next test should either skip them (`REQBUFS 0` /
  streamon) or map them through `sysmmu_cam`.
- Cosmetic: `_regulator_put`/`_regulator_disable` warnings because the
  module leaves always-on rails; the vendor `on_i2c`/`off_i2c`
  pinctrl states are missing on the mainline I2C bus.

## Next blockers (in order)

1. **Sensor-node buffers**: the 12 MB VCDMA buffers are unnecessary
   for OTF.  Try `REQBUFS` count 0 + `STREAMON`, or add
   `iommus = <&sysmmu_cam>` to the sensor platform node so the vb2
   dma-sg mapping uses the IOMMU.
2. **Vendor I2C pinctrl states**: add `on_i2c`/`off_i2c` states to the
   camera I2C node or make the module tolerate their absence; the
   warning is not fatal but should be cleaned up.
3. **3AA/ISP clocks**: the mainline `exynos9820` clock driver only
   models the CMU-level camera gates, not the IP gates
   (`GATE_IS_ISPHQ_ISPHQ`, `GATE_IS_ISPPRE_3AA0`, …).  Verify the
   bootloader leaves them on or add the IP gates.
4. **RTA/MCU firmware stack**: after streamon, watch
   `fimc_is_vender_request_binary` load `fimc_is_lib.bin`/RTA and the
   3AA/ISP object create.
5. **DMA capture** through the non-secure SMMU (0x17210000).

The probe, the video nodes, the video open, the 3J1 module/CIS, the
mainline-CSIS bridge and the first sensor-node stream attempt are in
place; 1-5 are the remaining capture work.
