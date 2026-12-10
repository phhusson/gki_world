# Qualcomm MSM8909 (Snapdragon 210)

Shared Linux support for MSM8909/PM8909. Device layers that require this one
(currently `device/archos/ac50fhe`) add their own DTS, config fragment and
initramfs overlay on top. The second-stage bootloader side of this SoC lives
in `harness/README.md`.

Kernel base: `msm8916-mainline/linux`, branch `wip/msm8916/6.18-rc6`. The
patches in `linux/patches/` apply to that tree:

| Patch | What it adds |
|-------|--------------|
| `0001` | APCS mailbox for SMD/RPM, APCS regmap as syscon, `pm8916_wdt` warm reset |
| `0002` | MDP3 DRM/KMS display driver |
| `0003` | `rpmpd` msm8909 descriptor capped at voltage corner 4 |
| `0004` | msm8909 GCC audio clocks |
| `0005` | msm8916-wcd digital PDM output rename (DAPM collision) |
| `0006` | msm8916-wcd analog CONGA defaults |
| `0007` | apq8016-sbc speaker sinks and card pinctrl |
| `0008` | pm8916-bms-vm: enter normal FSM mode at probe |
| `0009` | pm8916-bms-vm: guard the FIFO IRQ before the psy is registered |
| `0010` | qcom_smd: propagate `-EPROBE_DEFER` from edge registration |
| `0011` | Venus VPU resources for msm8909 (core0 clock/domain, non-fatal HFI 0x1006), pre-auth secure-IOMMU setup, resume restore, runtime-PM links; 720p H.264 decode works with the stock firmware |
| `0015` | Venus: release clocks and power domains when probe fails before HFI init (avoids leaving the VPU clocks running when the firmware is missing) |
| `0016` | a3xx: make the `gfx-mem` interconnect path optional (MSM8909 has no ICC provider yet) |

## RPM / regulators

The APCS mailbox works and the RPM regulator, clock and power-domain drivers
probe, so devices can use the real PM8909 rails from
`qcom-msm8909-pm8909.dtsi`.

`CONFIG_POWER_RESET_QCOM_PON` is required: it binds the PON node, which then
populates its children. Without it the `qcom,pm8916-wdt` device is never
created, so nothing pets the PMIC watchdog armed by the second stage and the
phone resets about 60 s after every boot.

## CPU frequency scaling

CPU frequency scaling uses the upstream `qcom-cpufreq-nvmem` driver with
`cpufreq-dt` and `schedutil` (the latter two are already in `qcom_defconfig`;
the fragment adds `CONFIG_ARM_QCOM_CPUFREQ_NVMEM`, `CONFIG_QCOM_A53PLL` and
`CONFIG_QCOM_CLK_APCS_MSM8916`). The pieces are:

* `cpu0..3` take their clock from the APCS mux/divider (`clocks = <&apcs>`),
  registered by `qcom-apcs-msm8916-clk` from the mailbox device. Its
  `clocks = <&a7pll>, <&gcc GPLL0>` must stay on the mailbox node.
* The OPP table (`cpu_opp_table`) is filtered by the QFPROM `cpu_speedbin`
  cell; `required-opps` scale `MSM8909_VDDCX_AO` (rpmpd corner).
* The APCS divider is the half-integer RCG: the register field is
  `2*parent/rate - 1`. The mainline driver handles this (`mux_div_set_src_div`
  writes `div - 1`), so 200/400/533/800 MHz come from GPLL0 and 998.4/1094.4
  MHz from the A7PLL.

The A7PLL at `0xb016000` works on this SoC: it locks when enabled and the mux
runs from it. Crossing 800 MHz makes the clock core enable the PLL and switch
the APCS mux (and disable it again when the CPU moves back to GPLL0); the
APCS notifier parks the mux on GPLL0 while the PLL is reprogrammed. The full
200 MHz..1.094 GHz range is stable, including hard schedutil flapping across
the boundary (200 mixed transitions verified).

The APCS clocks also change the probe order: the mailbox now waits for the
A7PLL/GCC, which can be after the SMD bus probes. `qcom_smd_probe()` used to
ignore `qcom_smd_register_edge()`'s `-EPROBE_DEFER`, leaving the RPM (and
therefore every regulator and rpmpd) dead. `patches/0010` propagates the
error and the SMD bus is retried.

Verified on the AC50FHE (speed bin 2):

```text
/sys/devices/system/cpu/cpufreq/policy0/
  scaling_driver                cpufreq-dt
  scaling_governor              schedutil
  scaling_available_frequencies 199999 399999 533333 799999 998400 1094400
  scaling_cur_freq              199999 .. 1094400
```

`cpuinfo_cur_freq` follows, and a fixed busy loop takes 10.0 s at 200 MHz,
4.94 s at 400 MHz, 2.45 s at 800 MHz and 1.99 s at 998.4 MHz (exact steps),
confirming the real clock changes rather than only the framework's
bookkeeping.

## CPU idle (SPC)

The fragment enables the SAW/SPM cpuidle driver (`CONFIG_QCOM_SPM` and
`CONFIG_ARM_QCOM_SPM_CPUIDLE`); the DT's `qcom,idle-state-spc`
(`CPU_SLEEP_0`) is backed by the per-CPU SAW and ACC nodes and the SCM
power-down call.  With `cpuidle.off=0` the kernel registers `qcom_spm` with
a WFI state and the `cpu-sleep-0` standalone power-collapse state; on an
idle AC50FHE the SPC state is entered hundreds of times in the first
minute.  The image builder's default cmdline no longer disables cpuidle or
limits the kernel to one CPU: all four CPUs come up with
`qcom,msm8909-smp` and each enters SPC independently.

## Display (MDP3)

The MDP3 DRM/KMS driver (`patches/0002-mdp3-drm.patch`) takes over the primary
DMA and the DSI-video timing generator that the bootloader left running. It
exposes one primary plane, one cursor plane and a DPI connector; `enable()`
programs the DSI-video timing, the DMA geometry and the interface enable, and
page flips write the buffer's DMA address to the MDP3 primary DMA (register
`0x90008`). The MDSS clocks/GDSC are held on.

The cursor plane is the DMA_P cursor blend block: DRM_FORMAT_ARGB8888, up to
64x64, positioned through the standard cursor ioctl, with per-pixel alpha (or
constant alpha through the plane alpha property). It is a real second
hardware plane, but only for a pointer; the MDP3 has no general overlay
scanout layer.

The primary plane accepts RGB888, XRGB8888 and RGB565 framebuffers; the DMA
unpacks the input format and always outputs 8-bit RGB to the DSI video
interface.  The fbdev client format can be selected at boot with
`mdp3_drm.client_format=rgb888` (default), `xrgb8888` or `rgb565`; the three
paths have been verified to configure fb0 at 24/32/16 bpp with 2160/2880/1440
byte strides; the RGB888 path is the one verified end-to-end on the panel.

The primary plane scans out the framebuffer at its native 720x1280 size;
primary-plane scaling, placement/panning, rotation, alpha/blending, YUV/CSC,
gamma/dither and general overlay planes are not implemented yet.  A plane check
that tried to enforce this was removed again: it rejected
the fbdev's initial atomic commit, so the driver never programmed the DMA and
the panel kept scanning LK's splash buffer (garbage once that memory was
reused).
The hardware's second DMA pipe (`DMA_S`) has a full source descriptor
(format, position, size, stride), but it is the secondary-display pipe, not
an overlay on the primary DSI path: the vendor display code allocates
`DMA_P` (capability `ALL`) for the panel, leaves `DMA_S` (capability
`DITHER`) for a second interface, and the MDP3 has separate primary/
secondary vsync/start/status blocks.  The DSI-video block itself has no
blend/mixer register; only the `DMA_P` cursor blend and the PPP blit engine
can blend.  A direct 32-bit read of `DMA_S` at `0x1aA0000` with the
primary-only clock setup wedged the AXI bus and reset the SoC, so do not
touch that block until the secondary-display clocks/power are enabled.

The only general compositor is the PPP blit engine (scaling, rotation,
alpha, CSC, dither, gamma), which writes to a memory destination.  There is
no hardware composer: userspace has to compose all layers into a single
full-screen buffer, or use the PPP through a separate blit path that is not
wired into DRM.

Framebuffers are physically contiguous GEM DMA buffers, not shmem behind the
apps SMMU. The `qcom,msm-iommu-v2` driver binds and allocates IOVAs, but the
MDP3's SID 0xc00 fetches are not translated (LCDC underflow, no context
fault), so board DTs detach the MDP3 from the IOMMU and the driver uses
`drm_gem_dma` (`CONFIG_DRM_GEM_DMA_HELPER`). The IOMMU path is left commented
out until the SMMU stream mapping is understood.

Vblank and page-flip completion use the MDP3 interrupt (GIC SPI 72).  The
driver requests the line, enables the LCDC start-of-frame bit in the pipe's
`enable_vblank` callback, calls `drm_crtc_handle_vblank()` from the handler and
arms the pending atomic event after programming the DMA address;
`drm_crtc_vblank_on/off()` bracket the pipe enable/disable.  The interrupt runs
only while a client holds a vblank reference (the DRM core's disable timer),
so the idle `/proc/interrupts` count stops rising.  Without the event arming,
the atomic helper's per-commit `flip_done` never fires and every later commit
waits 10 s, so this is required for fbcon and compositors alike.

The DSI host, PLL and PHY are programmed by the MDP3 driver as part of
`pipe.enable()`, before the DSI-video timing generator.  The hardware is the
standard 28 nm LP D-PHY plus the ILI9881C "haifei" 720x1280 video panel
(htotal 950, vtotal 1318, 67.796 MHz, 4 lanes, burst mode).  The DSI
controller (`0x1ac8000`), PLL (`0x1ac8300`) and PHY (`0x1ac8500`) sit inside
the MDP3 driver's `0x1a00000..0x1b00000` mapping and the MDSS clocks/GDSC are
already on, so the driver can program them directly.

The controller is the msm8916-class 6G v1.3.1 block (the HW version register
at `0x1ac8000` reads `0x10030001`) whose register window is shifted by four
bytes; the real CTRL register is at `0x1ac8004`.  The driver disables the
video engine, powers the PLL down, programs its 406.776 MHz VCO (XO doubled
to 38.4 MHz, fractional divider, `/6` pixel and the divided byte-clock path
the GCC muxes expect), runs the LP power-up and lock-detect sequence, enables
the D-PHY (internal LDO, lane timing from the stock panel timings, four data
lanes), then resets and enables the controller in burst RGB888 video mode
with the panel's R/B swap.  Two details are essential for the byte clock:
`POSTDIV1_CFG` is left bypassed (`0`) so the analog divider output is the
VCO itself, and the D-PHY's per-lane `LN_CFG_4` delay trims are
`{0, 5, 10, 15}` as the bootloader sets them.  Getting either wrong leaves
the link clocking at the wrong rate (DSI FIFO overflow/underflow and a dead
panel).

The state ABL leaves was captured from the running kernel with `devmem` and
is kept in `../../../../device/archos/ac50fhe/evidence/dsi-abl-state`; the
driver's registers match it (`CAL_CFG1 = 0x34`, `0x97`/`0xbb`/`0xc0` lane
strengths, `TIMING_CTRL_*` equal to the stock
`qcom,mdss-dsi-panel-timings`).  After the takeover the PLL status reads
`0x1`, `DSI_CTRL` reads `0x1f3` (clocks, four lanes, video mode, enable),
the lanes report HS (`LANE_STATUS = 0x1f00`) and the fbcon scans on the panel
after the Linux re-init.  The DSI video-FIFO status can retain an underflow
bit from the hand-over; it has not affected the visible output.

Panel power-on/reset and the ILI9881C init sequence are also Linux's now.
The board DT carries the reset GPIO (TLMM 25), the VDD/VDDIO rails (PM8909
L17/L6), the reset timing and the stock 188-command DCS init list.  The
driver enables the rails, puts the link in idle command mode, pulses reset,
and replays the list over the command DMA in LP mode.  Two controller quirks
matter: the command DMA needs `FROM_FRAME_BUFFER` set (it is the DMA-engine
enable), and the command engine hangs on DCS short packets (`0x05`), so the
two no-parameter commands (exit sleep and display on) are sent as DCS long
writes.  With that the panel comes up from a Linux reset and the fbcon scans
on it.

The mainline `msm` DSI host/PHY cannot be reused as-is: it is a component of
the msm KMS (MDP5/DPU), while this SoC uses the standalone MDP3 pipe.

The MDP3 device is runtime-PM managed.  `pipe_enable()` takes a runtime PM
reference, and `pipe_disable()` stops the MDP3 video block and the DSI video
engine, masks the MDP3 interrupts and drops the reference.  The DSI
PLL/PHY and panel are kept powered and initialised across a runtime
suspend, and the MDSS clocks stay on: re-enabling those clocks after gating
them wedges this display path, so the current safe blank only stops the
video/DMA traffic.  The driver stops the primary and cursor DMA before
dropping the runtime-PM reference; a `mdp3_drm.clk_gate_mask` module
parameter (bit per MDSS clock, default 0 = keep all) is left for
experiments with individual gates.  The fbdev blank path (`fb0/blank` 4/0) drives this, and
the battery daemon blanks the fb together with the backlight after a 30 s
startup delay so the first blank does not race the modem/WCNSS boot and the
GCC sync_state.  Gating the MDSS clocks and the `mdss_gdsc` (which still
reports on; its genpd exposes only S0), and powering down the DSI
PLL/PHY/panel, are the next power items.  The panel rails are shared with
the touchscreen and sensors, so they stay on.

There is no system suspend/resume path yet.

## Video (Venus)

The MSM8909 has Qualcomm's Venus VPU at `0x1d00000` (IRQ 44).  Unlike the
msm8916 Venus it has two power domains (`venus` and the hardware-triggered
`venus_core0`) and four clocks (`core`, `core0`, `iface`, `bus`); the VCODEC
core runs at 266.67 MHz for 1080p30 decode and 307.2 MHz for encode.
`patches/0011` adds the `qcom,msm8909-venus` resource (1080p30
load/frequency table, register presets), the core0 clock/domain handling,
the pre-auth secure-IOMMU setup, the resume-time secure-cfg restore and the
runtime-PM device links.  The driver is upstream `qcom-venus`; the fragment
enables `CONFIG_VIDEO_QCOM_VENUS` and `CONFIG_V4L_MEM2MEM_DRIVERS`.  The
stock firmware is `VIDEO.VE.3.0-00044` (HFI 1xx).  If the firmware is not
installed, `venus_probe()` fails before HFI is initialised; `patches/0015`
releases the clocks and power domains on that path so the VPU does not stay
clocked while the device sits idle.

Hardware capabilities, from the stock `msm_vidc` data for this SoC:

* max load 244800 (1920x1088 @ 30 fps) for decode and encode;
* load/frequency points: 1080p30 decode 266.67 MHz, 1080p30 encode
  307.2 MHz, 720p30 decode 133.33 MHz, 2x VGA60 266.67 MHz, HVGA90 encode
  133.33 MHz;
* the firmware advertises H.264, MPEG-4, H.263 and VP8 sessions; HEVC/VP9
  are compiled into some Venus builds but the firmware gates them on the
  core ("HEVC is not supported in this core"), so this core should be
  treated as H.264/MPEG-4/H.263/VP8;
* the VPU is stateful V4L2 M2M (`video-decoder`/`video-encoder`), so
  userspace needs a stateful client (ffmpeg `h264_v4l2m2m`, GStreamer's
  `v4l2h264dec`), not the stateless `v4l2codecs` plugin.

The firmware authenticates once the secure IOMMU state is set up the way the
stock vidc driver does it before `subsystem_get("venus")`:

1. `qcom_scm_iommu_secure_ptbl_size/init` (94 KiB of secure page tables);
2. `qcom_scm_restore_sec_cfg(0x11, asid)` for the four Venus secure context
   banks (`0x13..0x16`).

With that, `PAS_AUTH_AND_RESET` returns 0, HFI initialises,
`/dev/video0` (`qcom-venus-decoder`) and `/dev/video1`
(`qcom-venus-encoder`) exist, and the codec list is enumerated.  The same
SCM path also loads and authenticates WCNSS (PAS 6), so the TZ/SMC plumbing
is confirmed.  The non-TZ fallback is impossible: the wrapper's FW/CPA
window (`wrapper+0x1000`) is behind the secure VBIF block and any access
there stalls the NoC.

Four non-obvious pieces are needed for the mainline driver on this SoC:

* **core0**: the `venus_core0` GDSC gates the `core0` clock, so the clock is
  stuck off until the domain is powered.  The stock vidc driver powers the
  domain in software mode, enables `core0`, then hands the domain back to the
  hardware trigger; the mainline driver does the same (`HW_CTRL_TRIGGER`,
  with `dev_pm_genpd_set_hwmode()` around the clock enable).  The clocks also
  have to be enabled after the domains, and the `tbu` clock has to be voted
  (it is the TBU clock for the Venus SMMU).
* **resume**: a power collapse loses the secure SMMU configuration, so
  `venus_set_hw_state(resume=true)` re-runs
  `qcom_scm_restore_sec_cfg(0x11, 5)` before the TZ video resume.
* **runtime PM**: the video nodes are children of the Venus core device but
  do not resume it by themselves.  Without a
  `device_link_add(..., DL_FLAG_PM_RUNTIME)` link the first
  `VIDIOC_REQBUFS` touches a suspended HFI and fails with `-ETIMEDOUT`.
* **HFI 0x1006**: this firmware answers `SESSION_RELEASE_BUFFERS` with
  `HFI_ERR_SESSION_INCORRECT_STATE_OPERATION` (0x1006) while the driver
  reallocates its internal scratch buffers.  It is harmless - the firmware
  keeps decoding - but the upstream driver treats it as fatal and tears the
  queues down, so userspace sees `POLLERR` even though frames are produced.
  It has to be added to the non-fatal session errors.

With those, decoding works.  ffmpeg 7.0.2 (`-c:v h264_v4l2m2m`) decodes the
720p test clip to 60 frames, and the first decoded frame is byte-identical to
the software decoder (`-c:v h264`, NV12).  A 1-2 frame shortfall at EOS is a
client drain artefact, not a firmware error.  The session runs
`SESSION_INIT`, `LOAD_RESOURCES`, `START`, the per-frame
`EMPTY_BUFFER`/`FILL_BUFFER` cycle, then a clean `END`/`RELEASE`.

### Stream IDs and the earlier "SID blocker"

The earlier conclusion that the apps-SMMU stream-ID routing was missing was
wrong.  The stock `venus_ns` context (CB5 at `0x1e25000`) maps the non-secure
SIDs `0x800/0x807/0x808/0x811`; the secure contexts map `0x900..0x9c0`
(`venus_sec_pixel`, `venus_sec_bitstream`, `venus_sec_non_pixel`,
`venus_fw`).  Nothing in the boot chain programs SMR/S2CR from Linux: SBL1
and the stock LK only use the SCM `restore_sec_cfg`/secure-page-table calls,
and TZ's handler table has no SMR/S2CR writer.  The NS table is therefore
installed statically by TZ (or the pre-TZ stage), and it is already correct:
the HFI queues work and the video core runs without a single SMMU fault.
The "hang on the first data buffer" was the core0 power state plus the fatal
handling of 0x1006, not an unmatched SID.

The secure/non-secure split is not an HFI field.  `session_domain` in
`SYS_SESSION_INIT` is `HAL_VIDEO_DOMAIN_DECODER`/`ENCODER`, and the HFI
buffer flags have no secure bit.  Security is selected out of band: the
`_sec` device node selects the secure session and the driver allocates the
buffers with `SMEM_SECURE` from the secure ION/CP heap.  The SID (`0x8xx`
non-secure, `0x9xx` secure) is a fixed property of the Venus master port and
the transaction, so the firmware does not choose it.

The TZ SMC handler table was still extracted and checked.  It has no handler
that writes SMR/S2CR; `tzbsp_sec_cfg_restore` only handles the secure Venus
contexts `0x12..0x15`, `tzbsp_smmu_set_pt_mem` only installs the secure
page-table buffer, and `tzbsp_vmidmt_set_memtype` is a stub.  This is
consistent with the NS table being static, and it is not a blocker for the
non-secure path.

### Memory carveouts

The stock boot image's DT (extracted from `boot.img`) reserves:

* `external_image_mem` at `0x87a00000`, 6 MiB, which contains the QSEECom
  secapp region at `0x87a00000`, 2 MiB;
* `modem_adsp_mem` at `0x88000000`, 85 MiB;
* `peripheral_mem` at `0x8d500000`, 5 MiB;
* `cont_splash_mem` at `0x83000000`, 12 MiB;
* `venus_qseecom_mem` (ION heap 27) and `audio_mem` (heap 28) are reserved
  dynamically below `linux,memory-limit = <0x90000000>`; their DT `reg`
  bases are 0, so the stock ION allocator picks the addresses at boot.  This
  is why the earlier generic DMA buffer could not be "the" QSEECom log
  buffer: the heap has no fixed physical address.

The CP/secure video buffers come from the secure ION heap, not from
`venus_qseecom_mem`; the CP/VA ranges are programmed with
`qcom_scm_mem_protect_video_var(0, 0x5dc00000, 0x1000000, 0x24800000)`.

## GPU (Adreno)

The MSM8909 Adreno 304 (a306) is brought up with the mainline `msm` DRM
driver in render-only mode. The GPU node is at `0x1c00000` (IRQ 33), with the
GPU IOMMU at `0x1f08000`, the `OXILI_GDSC`, and the `gfx3d`/`ahb`/`bimc`
clocks. Because the display is the separate MDP3 driver, the kernel is booted
with `msm.separate_gpu_kms=1` so the GPU probes standalone instead of waiting
for a display master; `/dev/dri/renderD128` is the resulting render node.
`patches/0016` makes the `gfx-mem` interconnect path optional (MSM8909 has no
mainline interconnect provider yet). The `a300_pfp.fw`/`a300_pm4.fw` firmware
must be in the initramfs under `/lib/firmware/qcom/`.

Current state: the GPU probes, loads its firmware, creates its IOMMU group
and exposes `renderD128`. `gkiw-gputest` reports `msm 1.13.0`,
`gpu_id=0x133`, `chip_id=0x3000600` (Adreno 304/a306), `max_freq=409.6 MHz`
and successfully allocates/frees a GEM buffer.

Devfreq works with the `simple_ondemand` governor (`19200000` /
`409600000` Hz). The GPU runs at 409.6 MHz while a client is active and
runtime-suspends when idle: `power/runtime_status` becomes `suspended`,
`gcc_oxili_gfx3d_clk` gates and `oxili_gdsc` turns off. `MSM_PARAM_SUSPENDS`
increments across `gkiw-gputest` runs.

A real command-submission test (Mesa/kmscube or a submit ioctl) is still
needed; `MSM_PARAM_VA_START`/`VA_SIZE` return `EINVAL` on this setup, which
only matters once VM_BIND is used.

Mesa 22.3.6 (Debian bookworm armhf) renders through the surfaceless EGL
platform on `renderD128`:

```
EGL 1.5 vendor=Mesa Project version=1.5 apis=OpenGL OpenGL_ES
GL_VENDOR=freedreno
GL_RENDERER=FD307
GL_VERSION=OpenGL ES 3.0 Mesa 22.3.6
clear ok
```

`global/harness/linux/gkiw-egltest.c` does
`eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA)` +
`eglCreateContext` + `glClear`/`glFinish`. The initramfs needs the Mesa
runtime (`libEGL`/`libGLESv2`/`libGLdispatch`/`libglapi`/`libgbm`,
`dri/msm_dri.so`), `libLLVM-15` and the GLVND vendor JSON
(`/usr/share/glvnd/egl_vendor.d/50_mesa.json`); the set is ~83 MB
compressed, which fits the 112 MB fastboot buffer. `es2_info`/`eglinfo`
without a platform override use the default X11 display and fail; use the
surfaceless test above. `fastboot flash userdata` is unsupported by the
second-stage U-Boot (only `boot`), so the Mesa rootfs has to live in the
initramfs (or be written from Linux).

## Camera (CAMSS)

The MSM8909 CAMSS is the VFE 3.2 generation (CSIPHY 3.1, CSID 3.1). Mainline
CAMSS supports the 8x16/VFE 4.x family but not VFE 3.2, so image capture is
not available from mainline yet. The board layer enables the camera I2C bus
and the DW9714 focus motor; see
[`device/archos/ac50fhe/linux/README.md`](../../../device/archos/ac50fhe/linux/README.md).

## Audio

Playback and capture use the mainline msm8916 audio blocks directly, without
the DSP: `lpass-cpu` at `0x7708000`, the LPASS digital codec at `0x771c000`
(`qcom,msm8916-wcd-digital-codec`) and the PM8916-compatible WCD analog block
inside PM8909 at SPMI `0xf000` (`qcom,pm8916-wcd-analog-codec`). The part
reports CODEC version 2, which is Qualcomm's "CONGA" (MSM8909) variant, not
the PM8916 2.0 register map.

The bring-up needed these fixes:

* `patches/0004` adds the msm8909 GCC audio clocks (upstream only had the ULT
  reset); the codec MCLK runs at 9.6 MHz and the primary I2S bit clock at
  1.536 MHz.
* `patches/0005` renames the digital codec's PDM outputs so the machine-level
  digital -> analog PDM route is not overwritten by the analog codec's
  identically named widgets.
* `patches/0006` adds the CONGA register defaults. The critical one is
  `MASTER_BIAS_CTL = 0x30`: the PM8916 defaults leave it at zero, which leaves
  the analog block dead for both DAC and ADC even though every DAPM widget
  reports "On".
* `patches/0007` adds Speaker/Ext Speaker/Earpiece sinks to the machine driver
  and applies the card pinctrl at probe.
* The codec rails are wired in the board DT: `vdd-cdc-io = pm8909_l5`,
  `vdd-cdc-tx-rx-cx = pm8909_s2`, `vdd-micbias = pm8909_l13`.
* The LPASS/PMIC PDM link runs over TLMM GPIOs 59-64 (`cdc_pdm0`); the sound
  node's `cdc_pdm_default` state muxes them.

Loudspeaker playback (PMIC class-D amp, RX3 chain):

```text
gkiw-amixer set "RX3 Digital Volume" 64   # 0 dB = 84, 1 dB/step => -20 dB
gkiw-amixer set "SPK DAC Switch" 1
gkiw-amixer set "RX3 MIX1 INP1" 3
gkiw-aplay 3 100          # seconds, Hz
```

Device overlays can apply those at boot (ac50fhe does, at -20 dB), so plain
`gkiw-aplay` works. `gkiw-audiotest [secs] [Hz]` plays a tone and compares the
accelerometer RMS idle vs playing; 200 Hz gives about 3.7-4.0x on ac50fhe.

Handset capture (AMIC1 -> ADC1, mic bias 2.8 V):

```text
gkiw-amixer set "ADC1 Volume" 1
gkiw-amixer set "DEC1 MUX" 1     # ADC1
gkiw-arec 3                      # RMS per channel + 100 Hz/1 kHz bins
```

Capture uses a second DAI link (`WCD-Capture`, tertiary MI2S + codec DAI 1),
matching the stock layout (playback on MI2S0, capture on MI2S2). Recording
1 kHz while `gkiw-aplay 6 1000` plays shows a clear 1 kHz peak (Goertzel ~660
vs ~0.4 idle), which is also the quickest way to check the speaker headlessly.

Still open: headphone/earpiece routing and jack detection, analog gain tables,
and the Q6/AFE voice path.

### Audio power management

Gating the LPASS/codec clocks from Linux is not safe while the Q6 modem is
running. The modem's `apr_audio_svc` firmware accesses the LPASS/codec and
expects `gcc_ultaudio_ahbfabric_ixfabric_clk` and
`gcc_ultaudio_codec_digcodec_clk` to stay enabled; disabling either (or the
LPASS PCNOC clocks) makes it report `ABTimeout: AHB Bus hang is detected` and
crash/recover in a loop. The audio clocks and codec rails are therefore left
always-on. A proper audio idle policy needs the modem audio service to be
quiesced or disabled first.

A stale build made this show up in a confusing way. Restoring the baseline
audio sources with `cp -a` preserved their old mtimes, so `make` reused the
object files from the earlier bias-level PM experiment. Those gated the codec
MCLK and the analog rails, and the modem then hit the same `ABTimeout: AHB
Bus hang` on its first AFE access. Touching/rebuilding the audio objects
(`msm8916-wcd-digital.o`, `msm8916-wcd-analog.o`, `apq8016_sbc.o`) fixes it:
with the codec MCLK back on, the modem boots and the APR services
(`aprsvc:service:3:3/4/7/8`) come up cleanly. The stock QoS for the modem's
`mas-snoc-bimc-1` master is `bypass` too, so the hang was not a missing RAM
controller priority.

## Battery gauge

The PM8909 VM-BMS (`pm8909_bms`, SPMI 0x4000) is driven by the mainline
`pm8916-bms-vm` driver (`CONFIG_BATTERY_PM8916_BMS_VM`). Device layers enable
the node and point `monitored-battery` at a `simple-battery` profile (capacity,
design voltages and an `ocv-capacity-table-0`). The gauge exposes
`/sys/class/power_supply/pm8916-bms-vm` with `capacity`, `voltage_now`,
`voltage_ocv`, `health` and `status`.

`patches/0008` puts the BMS FSM into normal sampling mode at probe. The
upstream driver only does that on resume; without it the hardware samples once
and then stops, so `voltage_now` and `capacity` never update.

The VM-BMS only measures the true OCV while the system is suspended; in normal
operation the driver estimates it from the FIFO voltage samples (up to ~157 mOhm
of IR drop for this pack).

### Charger

The PM8909 linear charger (`pm8909_charger`, `qcom,pm8916-lbc`,
`CONFIG_CHARGER_PM8916_LBC`) is enabled by device layers with
`monitored-battery` and the safe voltage/current limits. It registers a
`pm8916-lbc-chgr` power supply and an `EXTCON_USB` provider.

Two things are required on this PMIC:

* The USB controller and PHY must take their extcon from the charger
  (`extcon = <&pm8909_charger>`), not from the PMIC misc extcon
  (`pm8909_usbin`): both use the same VBUS interrupt, so only one of them can
  probe. With the misc extcon in use, the charger fails to get IRQ 41 and the
  USB controller stays in deferred probe.
* The BMS node needs `power-supplies = <&pm8909_charger>;` so
  `power_supply_am_i_supplied()` finds the charger and `status` becomes
  "Charging" when VBUS is present.

`patches/0009` guards the BMS FIFO IRQ: with the charger enabled the IRQ can
fire during probe, before the battery power supply is registered, and the
upstream handler then calls `power_supply_changed(NULL)` and oopses.

The mainline LBC driver does not program the USB input current limit, so board
DTS files should keep a conservative `qcom,fast-charge-safe-current` (e.g.
500 mA for a standard USB port; the stock 1440 mA is for a proper charger).

## Modem Q6 and audio services

The modem Q6 also runs the audio services: the stock `adsp-loader` loads the
`modem` image (`qcom,proc-img-to-load = "modem"`), and APR talks to
`APR_DOMAIN_MODEM`. The board DT enables `&mpss` with
`firmware-name = "qcom/msm8909/mba.mbn", "qcom/msm8909/modem.mdt"` and adds the
APR node (`apr-v2`, channel `apr_audio_svc`) with the q6core/q6afe/q6asm/q6adm
services under the modem's SMD edge.

The modem firmware is the stock `mba.mbn` + `modem.mdt`/`modem.b*` from
`NON-HLOS.bin`; the initramfs installs them under `/lib/firmware/qcom/msm8909`
when built with `AC50FHE_FW`. The modem does not auto-boot. It also needs
`rmtfs` serving the `modemst1`/`modemst2`/`fsc`/`fsg` partitions, otherwise its
watchdog reports "stalled initialization" and resets. The initramfs can carry
a static `rmtfs` (`RMTFS=/path/to/rmtfs`, built from
https://github.com/andersson/rmtfs with `-DANDROID` and static libqrtr) and a
helper that creates the `by-partlabel` links and starts both:

```text
# gkiw-modem-up
# dmesg | grep -i apr
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:3
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:4
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:7
qcom,apr ...: Adding APR/GPR dev: aprsvc:service:3:8
```

With `CONFIG_SND_SOC_QDSP6`, the APR services bind to q6core/q6afe/q6asm/q6adm
and the AFE/ASM DAIs register. This Q6/APR path is available for voice and
telephony, but media playback uses the direct LPASS path described in the
audio section instead; the old modem firmware rejects the mainline AFE clock
configuration before the port is set up.

QMI runs over QRTR (`CONFIG_QRTR` + `CONFIG_QRTR_SMD`, the `IPCRTR` rpmsg
channel). The modem publishes the QMI control and every QMI service on **QRTR
node 0**, so the client device is `qrtr://0` (node 1 is a different node).
`qmicli -d qrtr://0 --dms-get-operating-mode` works as soon as the Q6 is up;
a freshly booted modem is in `shutting-down` mode, and `--dms-set-operating-
mode=online` is needed before a NAS scan. With no SIM the UIM reports
`no-atr-received`, the serving system is `not-registered-searching`, and a
full `--nas-network-scan` still returns the surrounding PLMNs (verified:
MCC 208, MNC 1/10/15/20 with Orange/SFR/BYTEL). A scan can take up to a
minute.

## SMP2P and the remote processors

The current kernel's `qcom_smp2p` and `qcom_smd` drivers only accept the
mailbox binding (`mboxes = <&apcs N>`); the deprecated `qcom,ipc` syscon
binding was removed. The MSM8909 dtsi still used `qcom,ipc` on the hexagon
(modem), WCNSS and SMSM nodes and on the two SMD edges, so the modem, WCNSS,
irq-router and APR deferred forever (`mbox_request_channel: can't parse
"mboxes" property`). Patch `0012` converts them to the `msm8916.dtsi`
channels (`14`, `18`, `12`, `17`, and `<0>, <13>, <0>, <19>` for SMSM).

The WCNSS additionally needs its iris regulators (the board maps
`vddxo/vddrfa/vddpa/vdddig`) and must be started **after** the deferred-probe
storm: auto-booting it at probe hangs `wait_for_device_probe`, so boards can
set `qcom,no-auto-boot` (patch `0013`) and start it from userspace.

## USB console

The USB PHY is driven by `ci_hdrc` in peripheral mode and the shared initramfs
builds a two-port USB ACM gadget (`1b8e:fada`): `/dev/ttyACM0` on the host is
the root shell, `/dev/ttyACM1` is the watchdog heartbeat. There is no UART
console: the second stage hangs when it touches the debug UART.

## Watchdog

The second stage arms the PMIC PON watchdog for 60 s just before booting Linux.
`pm8916_wdt` (patched to warm reset so ramoops survives in `patches/0001`)
takes it over, but the kernel no longer pets it: `/init` forks a small daemon
that owns `/dev/watchdog` and only sends keepalives while the host keeps
writing to the second ACM port (`/dev/ttyACM1`, gadget `/dev/ttyGS1`).

The port is not a shell, any byte counts as a heartbeat:

```sh
global/harness/2ndstage/host/gkiw-heartbeat /dev/ttyACM1
```

The image uses a 120 s timeout (`GKIW_WDT_TIMEOUT` in
`global/harness/linux/init.c`, 5 s heartbeat window).  With the host tool
stopped, the heartbeat drops and the PMIC watchdog resets the phone back into
the second stage in about 130 s (120 s timeout plus enumeration).

`/init` stays PID 1 and supervises the console shell as a child, so a console
hangup (including the gadget disappearing across suspend) cannot panic the
kernel with "Attempted to kill init".  The daemon also:

* reopens `/dev/ttyGS1` when the gadget tty is re-created after a resume;
* re-issues `WDIOC_SETTIMEOUT` every 30 s (and therefore right after a
  resume), because the driver's resume path does not reload the stage-1
  timer;
* keeps the PMIC watchdog armed across `s2idle` (the driver's
  `pm8916_wdt_suspend()`/`pm8916_wdt_resume()` are no-ops here).  This is what
  makes it a real safety net: if the RTC wake does not happen the watchdog
  still fires while suspended.

A reset comes back with `POFF reason 0x2` and an empty `bootstatus`; the
`PON reasons:` line is logged at probe.  Across runs the `warm=` field showed
both `02` (`PS_HOLD`) and `04` (`PMIC_WD`), so it is a hint, not a reliable
discriminator; the reset timing (and, now, whether the APCS watchdog is
disarmed) identifies the source.

## Suspend (s2idle)

`/sys/power/state` advertises `freeze mem`, but `/sys/power/mem_sleep` only has
`[s2idle]`; there is no `deep` state yet.  The RTC alarm wake path works:

```sh
echo 0 > /sys/class/rtc/rtc0/wakealarm
echo +20 > /sys/class/rtc/rtc0/wakealarm
echo mem > /sys/power/state
```

The log shows `PM: suspend entry (s2idle)`, a 15-36 s gap, then
`PM: suspend exit` driven by `pm8xxx_rtc_alarm` (`/proc/interrupts` shows the
IRQ firing), and `/sys/power/suspend_stats/success` increments.

### The post-resume reset (APCS watchdog)

U-Boot arms the **APCS watchdog** at `0xb017000` before booting Linux and
expects the OS to take it over.  This build has no `qcom-wdt` driver
(`CONFIG_QCOM_WDT` is off) and no DTS node, so nothing petted it, and its
clock keeps running across `s2idle`.  It bit the SoC about 20 s after every
resume, with no kernel message.

The fix is in `/init`: `apcs_wdt_disarm()` maps the register through `/dev/mem`
and writes 0 to `0xb017008` (`EN`) at boot.  Linux keeps using the PMIC PON
watchdog as its safety net.

Before this was found, the reset was narrowed down on the a300/GPU image:

* PMIC watchdog: keeping it armed across the suspend and petting it
  continuously (120 s) does not change it; the reset is far below 120 s.
* Kernel panic: `panic=0` (a panic hangs instead of rebooting) still resets.
* CPU idle / SPC: four post-resume busy loops and disabling `cpu-sleep-0` do
  not change it.
* Modem and WCNSS: stopping `remoteproc0`/`remoteproc1` does not change it.
* Display / GPU: blanking `fb0` does not change it.  (Unbinding `mdp3-drm`
  hangs the kernel and is recovered by the watchdog, so the MDP3 remove path
  is fragile, but it is not the resume reset.)
* USB gadget: unbinding the UDC so the host cannot re-enumerate it still
  resets.
* `gkiw-power` low-battery protection: earlier resets predate the 3.767 V
  threshold.
* Reading the APCS watchdog registers (`devmem 0xb017008`, `0xb017014`)
  showed `EN=1`, BITE=30 s; writing `EN=0` made the resume stable for the
  first time, which identified it.

### Console across resume

The USB gadget is re-created across suspend, so the `ttyGS0` fd opened at boot
goes stale.  `/init` now reopens `/dev/ttyGS0` and re-attaches it as the
controlling tty before each console shell, so the console comes back after a
resume (the heartbeat daemon does the same for `/dev/ttyGS1`).

### Safety net

The PMIC watchdog is kept armed across `s2idle` (see "Watchdog").  With a long
RTC alarm and no host heartbeats, a suspended device is reset by the PMIC
watchdog at ~124 s (120 s timeout) and returns to U-Boot fastboot; this was
verified end-to-end.

Verified on the a300 image:

```text
PM: suspend entry (s2idle)   # 31.6 s
PM: suspend exit             # 47.4 s, pm8xxx_rtc_alarm count 1
suspend_stats/success = 1
gkiw: APCS watchdog disarmed   # and EN=0 after the resume
```

### Deep suspend (experimental WIP)

There is no `deep` state out of the box, and no generic firmware path:

* The SoC boots CPUs with `qcom,msm8909-smp`, not PSCI.  Adding a
  `psci { compatible = "arm,psci-1.0"; method = "smc"; }` node makes the
  probe read `PSCIv65535.65518` (`0xFFFFFFFF` = not supported) and then oops
  in the SCM/IOMMU path, so there is no PSCI `SYSTEM_SUSPEND`.
* Mainline has no RPM/SPM system-suspend driver for MSM8909: `spm.c` only
  has STBY/SPC, `qcom_smd-rpm` sends regulator/clock votes but no RPM "sleep"
  request, and there is no `suspend_ops` outside the PSCI path.
* After a plain `s2idle`, the RPM `vlow`/`vmin` counters
  (`/sys/kernel/debug/qcom_stats/`) stay **0**, so the RPM never sleeps.

Experimental WIP (branch `experimental/deep-suspend`):

* `qcom_smd-rpm`: cache every `QCOM_SMD_RPM_SLEEP_STATE` vote and, in a
  `platform_suspend_ops` `.enter`, re-send the sleep set atomically
  (`rpmsg_trysend`, no ack wait).  The RPM SMD edge IRQ (GIC SPI 168, the
  `/proc/interrupts` "rpm" line) is masked around the flush so its ack does
  not abort the collapse.
* vMPM hand-off: the AP slice at RPM-msg-RAM `0x601d0` is **six arrays of
  2 words** (`MSM_MPM_NR_MPM_IRQS = 64`): timer(0), enable(1), falling(2),
  rising(3), polarity(4), status(5).  The earlier stride-4 layout wrote
  enable/polarity into the wrong registers.  With the correct layout, a
  timer of `~0ULL` (no arch-timer wake) and pin 62 (SPMI summary, level-high)
  enabled, the slice is handed to the RPM with an APCS IPC write (bit 1);
  the RPM wake IRQ (GIC SPI 171) is requested with `IRQF_NO_SUSPEND` and
  wake-enabled.
* Power collapse: `.enter` sets the boot CPU's SPM to `PC_MODE|SLP_CMD`
  (`spm_set_system_sleep`) and calls `qcom_scm_cpu_power_down()` from
  `cpu_suspend()`, with `qcom_scm_set_warm_boot_addr(cpu_resume_arm)` (the
  vendor's `SCM_CMD_TERMINATE_PC` path).  A plain WFI was the earlier bug:
  it returned immediately.
* `platsmp.c`: during suspend (a flag set from `platform_suspend_ops.prepare`)
  the secondary CPUs are parked in their own SPM power collapse too, via
  `qcom_rpm_spm_sleep_cpu()`, instead of a bare hotplug WFI, so the RPM sees
  the whole cluster asleep.  `qcom_smp_reset_cold_boot()` re-registers the
  cold-boot vector so they come back through the ACC release.

**Current state / remaining blocker: the RPM still never enters Vlow.**
With the above, a `deep` + 10 s RTC alarm run no longer resets at ~20 s: the
AP genuinely power-collapses and stays asleep until the 120 s PMIC watchdog
recovers it.  Verified at the WFI:
* all four SPMs hold `SPM_CTL=0x3005f` (`PC_MODE|SLP_CMD|index5|0xf`);
* the vMPM hand-off and the RPM SMD IRQ masking run;
* the XO (`MISC_CLK` 0) and PCNOC (`BUS_CLK` 0) sleep votes are explicitly
  pushed to 0 (the RPM send succeeds);
* with both MPSS and WCNSS remoteprocs stopped (`offline`) the result is
  unchanged;
* a `.cpu_kill` wait (the analogue of the downstream
  `msm_pm_wait_cpu_shutdown`) is added so the boot CPU does not collapse
  before the secondaries park; still `Count: 0`.

**Stock-kernel cross-check (from the `~/tmp/ac50fhe` dump).**  The stock
`boot.img` was unpacked and its DTB decompiled; it is the same 8916
`lpm-levels`/`msm-pm`/`mpm-of`/`rpm-smd` stack.  Its exact suspend setup:
* `qcom,lpm-levels` cluster level `l2-pc` has `qcom,notify-rpm`;
* a separate **`qcom,spm@0xb012000` system L2 SPM** (`qcom,name =
  "system-l2"`) is set to `pc` before the RPM is asked to sleep; the
  sequences lay out as `ret@0`, `gdhs@4`, `pc@26`;
* `qcom,lpm-workarounds { qcom,lpm-wa-skip-l2-spm; }` (TZ sets the L2 SPM
  enable bit) and `qcom,pm { qcom,pc-mode = "tz_l2_int"; qcom,use-sync-timer;
  qcom,synced-clocks; qcom,tz-flushes-cache; }` (`pc-mode` is not parsed by
  this kernel at all);
* the stock cmdline carries `lpm_levels.sleep_disabled=1` (this only gates
  idle, not `lpm_suspend_enter`).

The L2 SPM PC programming was implemented (verified `L2 SPM in PC (idx 26)`),
and `ramp_down_last_cpu()` was approximated by forcing CPU0 to the lowest OPP
in `prepare_late` (verified `cpu0 OPP -> 199999951 Hz`, whose `required-opps`
is `rpmpd_opp_ret`), but `vlow`/`vmin` still stay at 0.

Everything the APSS can express is now in place: all four CPU SPMs plus the
system L2 SPM in `PC_MODE|SLP_CMD`, vMPM hand-off, XO/PCNOC/NoC/DDR sleep
votes off, CPU OPP at retention, modem/WCNSS offline.  The RPM still never
enters Vlow.

The stock `rpm.mbn` was also disassembled: the `vlow`/`vmin` names belong to
the **VDD_BIMC (DDR) rail** voltage corners (the function at code vaddr
`0x185ac` initializes "VDD_BIMC" with those state names), and the firmware
contains `HAL_MPM_V2` plus the NPA rail/clock resource tree.  Voting the
DDR/NoC clocks off at sleep did not change the counter either.  So the RPM's
Vlow entry is decided inside its NPA/rail sleep state machine from votes that
mainline does not reproduce (vendor `acpuclock`/CPR and RPM-internal
resources); the APSS-visible side is exhausted.

**Forgotten sleep votes (cross-check against the stock clients).**
* `CONFIG_INTERCONNECT_QCOM_MSM8909` is **off** and the DT has no interconnect
  nodes, so the APSS never votes the BIMC/NoC **bus master/slave bandwidth** at
  all; the RPM keeps the bootloader's (active) bandwidth votes, which keeps
  BIMC/EBI and VDD_BIMC active.
* `qcom_smd-regulator` only ever writes `QCOM_SMD_RPM_ACTIVE_STATE`; the vendor
  keeps separate active+sleep requests (`qcom,set = <0x03>`), so the PMIC
  regulator **sleep** voltages are never set by the APSS.
* The CX/MX corners are covered: `rpmpd` sends the sleep corner (0 for the
  active-only CPU/MX rails).

A blind withdrawal of the bus votes to 0 (hardcoded APSS/BIMC/SNOC/EBI IDs)
crashes the AP a few seconds into suspend -- the RPM applies them while the AP
is still running.  The correct fix is to enable the msm8909 interconnect
provider and let it vote the sleep context (or implement the regulator sleep
set), not to poke the bus resources directly.

The msm8909 interconnect provider was then enabled
(`CONFIG_INTERCONNECT_QCOM_MSM8909=y` plus the `qcom,msm8909-{bimc,pcnoc,snoc}`
DT nodes).  It boots and votes the bus (some peripheral IDs return `-ENXIO`
from the RPM, harmless), and a deep suspend now enters and exits -- but
`vlow`/`vmin` are still 0.  So withdrawing the bus bandwidth alone does not
trigger Vlow; the remaining forgotten vote is the PMIC regulator sleep set
(the mainline `qcom_smd-regulator` never writes it).

The regulator sleep set was then mirrored in `qcom_smd-regulator`: every
active write also programs `QCOM_SMD_RPM_SLEEP_STATE`, like the vendor's
`qcom,set = <0x03>`.  It boots and a deep suspend enters/exits, but
`vlow`/`vmin` still stay 0.  So the APSS-visible sleep votes (bus and
regulator) are now all present, yet the RPM still refuses Vlow -- the last
gap is the RPM's own Vlow state machine / the DDR rail's retention corner,
which mainline does not drive.

**RTC wake test.**  The RTC alarm itself is fine: while awake, setting
`/sys/class/rtc/rtc0/wakealarm` to `+10` raises `pm8xxx_rtc_alarm`
(IRQ 36, count 0 -> 1) and the device's RTC `power/wakeup` is `enabled`.
But a `deep` suspend with that alarm does not wake: the console (USB) is
suspended by the suspend itself, the alarm fires while the AP is
collapsed, and the device stays down until the 120 s PMIC watchdog resets
it.  So the RTC cannot wake the power-collapsed AP: without RPM Vlow the
RPM never monitors the vMPM (pin 62, the SPMI summary), and the alarm has
no path back to the core.  The earlier "wakes at ~20 s" runs were the USB
gadget, not the RTC.  Unbinding the USB controller (`ci_hdrc.0`) and
suspending also leaves the RTC alarm unable to wake the AP: the device
sleeps the full ~120 s to the PMIC watchdog.  (An earlier note here
blamed that unbind crash on the kernel console disappearing; that was
wrong -- the kernel console is `tty0`, not the gadget `ttyGS`.  The real
cause of the early resets was the sleep-flush overflow below.)

The bus votes are also no longer re-flushed at suspend: the interconnect
provider already voted them to 0 at boot, and re-sending the full set
overflowed the SMD ring (75 requests, 46 failed) and wedged the RPM,
which reset the SoC a few seconds into the collapse.  With the overflow
gone the same unbind test sleeps cleanly to the 120 s watchdog.
Skipping `QCOM_SMD_RPM_BUS_MASTER/SLAVE` in the flush gives 21 requests,
0 failed.

The `s2idle` path remains the supported, reliable suspend state.

## Build

From the kernel tree, merge this layer's fragment (and the device layer's):

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- qcom_defconfig
./scripts/kconfig/merge_config.sh -m .config \
    $REPO/soc/qcom/msm8909/config.fragment \
    $REPO/device/archos/ac50fhe/linux/config.fragment
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- olddefconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- -j16 zImage dtbs
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- modules   # Module.symvers
```

`linux/mklinuximg.sh` wraps the zImage, DTB and initramfs in the v0 Android
boot image with the MSM8909 load addresses the second stage expects.
