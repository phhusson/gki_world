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

### First stream attempt and the 3AA/ISP chain

- `S_FMT`, `REQBUFS` and `QBUF` work on the sensor leader node (2 planes:
  12 MB image + 32 KB meta) after the sensor platform device uses a
  36-bit DMA mask and the tool passes the full planes array.
- The vendor HAL sequence was reconstructed from
  `android_hardware_samsung_slsi-linaro_camera` (N23): open the sensor,
  3AA and ISP nodes; send `V4L2_CID_IS_END_OF_STREAM` to the 3AA node
  (this is what finalizes `fimc_is_ischain_open`); send
  `V4L2_CID_IS_HAL_VERSION = IS_HAL_VER_3_2`; `S_INPUT` on all three;
  `S_FMT`, `REQBUFS`, `QBUF`; `STREAMON` the 3AA, ISP and sensor nodes;
  then `V4L2_CID_IS_S_STREAM` on the sensor node.
- In `CONFIG_USE_SENSOR_GROUP` mode the sensor node is the stream
  leader: `fimc_is_sensor_s_input()` calls
  `fimc_is_group_init(..., video_id, true)` and
  `fimc_is_sensor_back_start()` starts the whole chain through
  `fimc_is_devicemgr_start()`.
- Mainline-CSIS guards: the CAMIF config, the CAMIF fix-up/PDP and the
  vendor CSI VCDMA internal start/stop/free-buffer paths are skipped
  when `device->mainline_csi` is set.  The sensor back/front start then
  runs with the mainline CSIS.
- The initramfs boot hook mounts `/dev/sda26` at `/mnt/v` and sets
  `/sys/module/firmware_class/parameters/path` to `/mnt/v/firmware`, so
  `fimc_is_lib.bin` is found.

### ISP library and full 3AA/ISP init

- With the vendor DDK/RTA `start_up` calls **temporarily skipped** for
  bring-up, `V4L2_CID_IS_END_OF_STREAM` returns, the HAL version is
  accepted, and `S_INPUT` succeeds on SS1 and 3AA.
- The sensor `device->instance` is 1, because
  `fimc_is_sensor_probe()` seeds `v4l2_device_set_name()` with the DT
  `id` (`1`).  The ischain instance is 0.  The sensor group therefore
  lands in `groupmgr->leader[1]`, while the ischain looks at
  `leader[0]`.  The 3AA `S_INPUT` must set the stream-leader bit
  (`input = (1 << 16) | (0x72 << 8) | (1 << 4) | 1`) so the 3AA group
  becomes `leader[0]`.
- With `leader=0`, the second group `S_INPUT` fails with `-EINVAL`
  from `fimc_is_groupmgr_init()` ("stream leader is not selected") and
  the error path wedges the shell.  Distinct errnos were added to
  `fimc_is_ischain_init()` to identify later failures without `dmesg`.
- With `leader=1`, the 3AA `S_INPUT` gets past the group manager and
  the ioctl **does not return**: it hangs in the MCU/`fimc_is_itf_open`
  path because the RTA/MCU firmware is not booted.  The shell is
  blocked in the ioctl.
- Closing the ISP node after a failed init crashes in
  `fimc_is_itf_power_down()` because the library function table is
  uninitialized (the `start_up` was skipped).  The test tool keeps the
  video nodes open so the shell can still read `dmesg`.
- The library `start_up` itself hard-hangs the system.  The
  `fimc_is_lib.bin` binary contains no `smc` instructions, and the
  `os_system_funcs` table layout matches the S10e `fimc-is2-f62`
  source, so the hang is in a callback/hardware wait rather than an
  SMC/ABI mismatch.  The library console callback is a no-op and the
  `start_up` calls are stubbed to get past it.
- Marker prints are in `fimc_is_load_ddk_bin()` around the copy,
  `fimc_is_memory_attribute_nxrw/rox` and `start_up`.
- Restoring only the RTA `start_up` (DDK still skipped) makes the
  `END_OF_STREAM` ioctl hang in the RTA `start_up`.  The timer callback
  wrapper was changed to pass the timer handle (as the f62 source does)
  instead of `data`; the RTA `start_up` still hangs.  Neither
  `fimc_is_lib.bin` nor `fimc_is_rta.bin` contains an `smc`
  instruction.
- Firmware inventory: `/dev/sda26/firmware` has `fimc_is_lib.bin`,
  `fimc_is_rta.bin`, `fimc_is_fw_mcu.bin` and the setfiles.  The main
  ISP/MCU firmware (`fimc_is_fw2.bin`, the name the driver requests via
  `vender->request_fw_path`) is **not** on sda26/27/28/29 (searched to
  depth 4).  It is likely in the stock boot/vendor image or another
  partition.

## Secure clock/QCH blocker (ACPM/Calliope)

- The mainline CSIS works, but the 3AA/ISP CMU blocks
  (CMU_ISPPRE/ISPHQ/ISPLP at 0x17000000/0x17700000/0x17400000) are not
  accessible from the non-secure kernel: a `readl()` of the 3AA0 QCH
  (`CMU_ISPPRE + 0x3034`) hard-hangs immediately after
  `FIMCISQCH: maps ...`.  The CMU's own QCH registers
  (`0x3030`/`0x3024`/`0x3038`) are secure; the vendor `cal-if` opens
  them through the Exynos ACPM ("Calliope") M4 firmware.
- The mainline DT now maps `UMUX_CLKCMU_ISPHQ/ISPLP/ISPPRE_BUS` to the
  `cmu_top` muxes, but that only clocks the CMU bus; the secure
  CMU/QCH access still hangs.  The QCH helper is compiled in the
  `CONFIG_USE_DIRECT_IS_CONTROL` power path (the `ENABLE_IS_CORE`
  variant is not built).
- The stock vendor kernel has `CONFIG_EXYNOS_ACPM=y`, `CAL_IF`,
  `CMUCAL`, `ACPM_DVFS` and `CMUCAL_QCH_IGNORE_SUPPORT`.  The ACPM
  firmware is on the vendor partition: `calliope_sram.bin`,
  `calliope_dram.bin` and `calliope2.dt`.  The stock kernel has
  `CONFIG_KEXEC` **not set**, so booting Android and kexec'ing the
  mainline kernel to keep the ACPM alive is not possible.
- The QCH is **not** ACPM-only: the vendor power-domain driver unlocks
  the CMU's dynamic TZPC through the EL3 monitor before touching the QCH
  page.  The SMC is `SMC_CMD_PREAPRE_PD_ONOFF (0x82000410)` with
  `(EXYNOS_WAKEUP_PD_DOWN=1, dtzpc_addr, RUNTIME_PM_TZPC_GROUP=2)`;
  `dtzpc_addr` is `CMU_<block> + 0x10204` (ISPPRE 0x17010204, ISPHQ
  0x17710204, ISPLP 0x17410204).
- The PD CONFIGURATION register must be written with a read-modify-write
  of bit 0; writing the whole word clears the CMU/retention bits and the
  next QCH access stalls.  `exynos-pm-domains.c` now does the RMW.
- The QCH page is opened after the PDs and the D-TZPC SMC: the CMU's own
  gate first (`ISPPRE 0x3030`, `ISPHQ 0x3024`, `ISPLP 0x3038`), then the
  IP gates, with ENABLE=1, CLOCK_REQ=0, IGNORE_FORCE_PM=0.  The helper
  also powers the three domains explicitly from the PMU, because the
  fimc-is device is the only consumer.
- Verified on the phone: `PD ISPPRE=0x1/0x1 ISPHQ=0x1/0x1 ISPLP=0x1/0x1`,
  all three `tz_restore` SMCs return 0, and
  `3AA0=ISPHQ=ISPLP=0x3f0001`.

## DDK/RTA binaries (same session)

- The vendor DDK is prelinked against the vendor's **zero-based** 39-bit
  linear map (`__va(x) = PAGE_OFFSET + x`) and a fixed library region at
  physical 0xfa400000.  The kernel is now built with `VA_BITS=39` and
  `memstart_addr = 0`, and `fimc_is_lib_mem_alloc()` allocates the
  library at 0xfa400000.  The `modem_if`/`cp_ram_logging` reservations
  are dropped from the board DT to match the stock
  `androidboot.cp_reserved_mem=off`.
- The DDK's `.data` ends at the heap base; `HEAP_START` is
  `LIB_START + SZ_16M + CDH_SIZE`, and the library vmap is
  `SZ_16M + CDH_SIZE`, so the DDK's prelinked heap pointer lands inside
  the mapping.
- 7.2's `kernel_neon_begin()` needs a caller buffer; the compat shim
  passed NULL, which tripped the `fpsimd_thread_switch` BUG.  It now
  passes `fimc_is_fpsimd_state`.
- The DDK `start_up` now runs through `start_up_ddk:` and prints its
  `.text/.rodata/.bss/.data/heap` sizes.  It then NULL-derefs in its
  heap allocator, using a list at `LIB_START + 0xf878` (the CDH header).
  The VRA loader (`fimc_is_load_vra_bin()`) is what copies the library
  header, but the load order is DDK → VRA, so the CDH is still zero when
  the DDK start-up runs.  Next: initialise the CDH/VRA header before the
  DDK start-up (or confirm the vendor's boot-time load order).

## Live hardware capture verified (2026-12-17)

All three blockers above are resolved for the S5K3J1 front camera on
`beyond0lte` (Linux 7.2):

- **DDK/RTA relocation & CDH:** `fimc_is_relocate_binary()` relocates the
  DDK/RTA binaries to the mapped library region; threaded HW IP IRQs run with
  per-task reentrant `fimc_is_fpsimd_get()`/`fimc_is_fpsimd_put()`.
- **CMU clocks:** after `fimc_is_pd_tz_restore()`, `fimc-is-device-ischain.c`
  clears `CMU_CMU` dividers (`0x1a240000 + 0x1884/0x187c/0x1878` -> `0x0`,
  400 MHz) and switches `ISPPRE`/`ISPLP`/`ISPHQ` user muxes (`+0x100 |= BIT(4)`).
- **CSIS2 OTF & VSYNC:** `exynos-csis.c` clears `CSIS_ISP_CFG_POTF_ONLY`
  (`BIT(11)`) in OTF mode (RAW10), unmasks `CSIS_INT_FS_CH0` (`BIT(24)`), and
  delivers VSYNC callbacks to `fimc-is-device-sensor_v2.c` (`smp_trigger` +
  `fcount`) and `get_vsync_count()`.
- **3AA -> ISP M2M topology:** Exynos9820 uses `3AA0 (OTF from CSIS2/PDP0) ->
  30P (SBGGR12 DMA) -> I0S (M2M) -> ISP0 -> I0C (YUYV DMA)`.  Running `3AA ->
  ISP` OTF hits `ASSERT(cellResolution_.height > 0)` in
  `ISP_ThumbnailStatisticsProcessor::SetGeometry` because `ConfigureISPInput`
  only computes `statRoi` on the M2M path (matching stock HAL
  `m_get3aaIspOtf() == 0`).
- **Contiguous CMA DMA:** `CONFIG_DMABUF_HEAPS_CMA=y`, 384 MiB `linux,cma` at
  `0x98200000`, and `ion_alloc_dmabuf()` backed by `"linux,cma"` allow both
  internal 3AA/ISP/TNR/ME and userspace capture DMA without an attached SYSMMU.
- **Verified result:** `device/samsung/beyond0lte/linux/cam-demo/cam_demo.c`
  streams 3648x2736 at 30 FPS (`~13 ms/frame` in `ISP0`, TNR `NORMAL`, zero
  crashes) and captures both 12-bit packed Bayer RAW (`30P`) and full-color
  YUYV (`I0C`) frames.
- **Remaining:** auto-AWB/RTA stats convergence (`AA_AWBMODE_WB_AUTO` still
  yields `awb_gains=0` / monochrome `U=V=128`; manual CCM + WB gains produce
  full color) and clean back-to-back stream teardown without reboot.
