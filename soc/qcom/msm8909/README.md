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
| `0012` | msm8909 DTS: convert SMP2P/SMSM/APCS IPC users to mailbox properties |
| `0013` | wcnss: support `qcom,no-auto-boot` for user-space remoteproc start |
| `0014` | pm8916-bms-vm: clamp OCV while charging |
| `0015` | Venus: release clocks and power domains when probe fails before HFI init (avoids leaving the VPU clocks running when the firmware is missing) |
| `0016` | a3xx: make the `gfx-mem` interconnect path optional (MSM8909 has no ICC provider yet) |
| `0017` | pm8916_wdt: keep armed across suspend and decode PON/POFF reasons |
| `0018` | msm8909 RPM/SPM deep-suspend WIP: APSS/vMPM sleep, CPU park, regulator sleep votes, RPM SMD and stats |
| `0019` | msm8909 modem/SMD support: SMD packet preallocation, RPMSG char/tty, SMSM and BAM-DMUX fixes |
| `0020` | PM8909 VADC, VM-BMS debugfs/FIFO and linear-charger control updates |
| `0021` | Venus msm8909 firmware/CP/VA/secure-IOMMU updates |
| `0022` | pm8916_wdt: nowayout so the safety watchdog cannot be disarmed |
| `0023` | Audio Q6 fixes: LPASS PCNOC clocks, IOMUX restore at PCM startup, WCD regcache removal |
| `0024` | MSM8909 QCE crypto nodes and QCE hardware-version logging |
| `0025` | MDP3 DSI pixel-clock/VCO override and runtime refresh-rate/vfp control |
| `0026` | legacy BIMC bandwidth monitor poller (CPU port 0 and SNOC/MDP port 3) |
| `0027` | MDP3 LSB pack alignment and DMA descriptor reprogramming on framebuffer format/pitch change |
| `0028` | board DTS: add the SNOC_BIMC_0 (port 1) and GPU (port 2) BIMC monitor slices |
| `0029` | board DTS: fix FT6436 raw touch range to 720x1280 (capacitive keys below) |
| `0030` | board DTS: use factory WLAN/BT MAC addresses from QMI DMS |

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

The fetch path must hold an interconnect bandwidth vote while scanning.
With the RPM ICC providers registered, `icc_sync_state` pushes the
aggregated vote to the RPM a few seconds into the boot; an MDP3 with no
vote of its own then gets a zero BIMC vote, the fetch FIFO starves, and
the panel collapses to the first few scan lines (recovering only while
another master, e.g. the modem during its boot, votes the bus up).  The
driver therefore votes on the cross-provider path `MAS_MDP` (SNOC) ->
`SLV_EBI` (BIMC) in `pipe.enable()` (frame-size x refresh as the average,
x3 as the peak) and drops the vote in `mdp3_dsi_disable()`, which covers
both pipe-disable and runtime suspend.  The vote must end at `SLV_EBI`:
`mas_mdp` is AP-owned QoS, so a SNOC-local path sends no RPM vote at
all.  With the providers disabled instead, the RPM keeps the
bootloader's votes and the display also works, but VDD_BIMC scaling is
lost.

The cursor plane is the DMA_P cursor blend block: DRM_FORMAT_ARGB8888, up to
64x64, positioned through the standard cursor ioctl, with per-pixel alpha (or
constant alpha through the plane alpha property). It is a real second
hardware plane, but only for a pointer; the MDP3 has no general overlay
scanout layer.

The primary plane accepts RGB888, XRGB8888 and RGB565 framebuffers; the DMA
unpacks the input format and always outputs 8-bit RGB to the DSI video
interface.  The fbdev client format can be selected at boot with
`mdp3_drm.client_format=rgb888` (default), `xrgb8888` or `rgb565`; the three
paths configure fb0 at 24/32/16 bpp with 2160/2880/1440 byte strides.

The vendor MDP3 driver always programs `PACK_ALIGN_LSB`; earlier versions of
this driver used `PACK_ALIGN_MSB`, which shifts the 24-bit DSI output and
corrupts the picture.  Both DRM RGB888 (B,G,R) and XRGB8888 (B,G,R,X) have
B,G,R in their low three bytes, so `PACK_PATTERN_RGB` with LSB alignment is
correct for both.  In addition, `mdp3_pipe_update()` must reprogram
`DMA_P_CONFIG`/`SIZE`/`Y_STRIDE` when a flip changes framebuffer format,
size or pitch: a same-mode `SETCRTC` does not call `pipe_enable()`, so
without that check a switch from fb0 (RGB888, stride 2160) to an EGL
XRGB8888 scanout (stride 2944) kept fetching with the old geometry and
displayed a garbled, nearly monochrome image.  RGB888 fbcon and XRGB8888
EGL/FBO scanout are now verified end-to-end on the panel.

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

The pixel clock can be overridden with the module parameter
`mdp3_drm.pixel_clock_khz=<kHz>` (default 67796 = 54.15 Hz with the stock
950x1318 timing).  The DSI VCO is 6x the pixel clock for 4-lane RGB888 and
is constrained to the mainline 28 nm LP PHY range 350-750 MHz.  The driver
recomputes the PLL SDM fractional seed/DC offset, loop-filter resistance
(LPFR LUT), VCO calibration, D-PHY timing registers (scaled from the known
good 406.776 MHz stock values) and DSI CLKOUT timing for the new rate.
Tested on ac50fhe with stock porches at 60, 65, 72, 90 and 99.8 Hz
(VCO 450.7, 488.3, 540.9, 676.1 and 749.99 MHz): PLL locks, panel init
succeeds, MDP3 vblank interrupt rate matches the requested refresh and no
LCDC underflow is logged.  99.8 Hz is the 750 MHz VCO ceiling with these
porches (pixel clock 125 MHz); going higher needs blanking reduction or
exceeding the documented 28 nm LP PHY VCO range.

At runtime the refresh rate can be changed without reprogramming the PLL by
writing an integer target in Hz to the MDP3 platform device's `refresh_rate`
sysfs attribute (`/sys/class/drm/cardN/device/refresh_rate`, `card1` on
ac50fhe).  The driver keeps htotal, the pixel clock and the DSI VCO fixed
and varies only vfp/vtotal (rounding to the nearest integer vtotal),
updating the MDP3 DSI-video `VSYNC_PERIOD` and DSI `TOTAL` registers live
after a vblank.  Reading the attribute returns the actual rate, which can
differ slightly from the requested integer.  The selected porch persists
across fb blank/unblank; invalid targets are rejected.  At the 750 MHz VCO
ceiling (125 MHz pixel clock, htotal 950) the range is about 2.0-101.1 Hz,
bounded by `vfp >= 0` and the 16-bit total field.  Tested on ac50fhe at 50,
60, 72, 90 and 100 Hz: the MDP3 vblank interrupt rate matched each target,
rapid 60<->100 Hz toggling logged no underflow or DSI errors, and the rate
survived blank/unblank.  The DRM connector still advertises the boot mode.

### BIMC bandwidth monitor

The legacy Qualcomm BIMC bandwidth monitor (`qcom,bimc-bwmon2`) is
supported by a small polling driver in `drivers/soc/qcom/bimc-bwmon.c`
(`CONFIG_QCOM_BIMC_BWMON=y`).  It keeps the monitor interrupt masked and
exposes the measured traffic as a read-only `bytes_per_sec` sysfs file on
each monitor slice.  Each read takes a counter delta over `sample_ms`
(module parameter `bimc_bwmon.sample_ms`, default 250 ms, range 10-500 ms).

Monitor slices are indexed by BIMC hardware master port, at base
`0x408000 + 0x4000 * mport`; the global interrupt/control block is at
`0x401000`.  All four master-port monitors are instantiated in the board
DTS:

* master port 0 at `0x408000`: APSS/CPU traffic,
  `/sys/devices/platform/soc@0/408000.bwmon/bytes_per_sec`.
* master port 1 at `0x40c000`: SNOC_BIMC_0 traffic,
  `/sys/devices/platform/soc@0/40c000.bwmon/bytes_per_sec`.
* master port 2 at `0x410000`: OXILI/GPU traffic (the same slice the vendor
  `gpu-bwmon@410000` uses),
  `/sys/devices/platform/soc@0/410000.bwmon/bytes_per_sec`.
* master port 3 at `0x414000`: SNOC_BIMC_1 traffic, which carries the
  MDP3 display fetch (and Venus) to EBI,
  `/sys/devices/platform/soc@0/414000.bwmon/bytes_per_sec`.

Verified on ac50fhe: with the panel scanning RGB888 at 100 Hz the port 3
monitor reports ~276 MB/s (matching 720 x 1280 x 3 bytes x ~100 Hz); with
the XRGB8888 EGL gears demo at stride 2944 it reports ~369 MB/s (matching
the 4-byte/pixel fetch stride).  It follows the dynamic refresh rate down
through 72/60/50 Hz and reads 0 when `fb0` is blanked.  Port 0 reports
~2.18 GB/s during a ~2.14 GB/s CPU memory load.  While the 100 Hz EGL
gears demo runs, the GPU port 2 reports ~719 MB/s of Adreno RAM traffic
(idle: 0), and port 1 stays in the hundreds of kB/s.  The monitors count a
single BIMC master port's traffic, not total DDR traffic, and do not vote
for interconnect bandwidth.

`gkiw-refresh-demo` (built by `global/harness/linux/build-initramfs.sh`) is a
visual refresh-rate test: it mmaps `/dev/fb0`, paces drawing on the MDP3
CRTC vblank and renders moving bars plus on-screen FPS and HZ counters.
`--rate <Hz>` sets a fixed refresh rate; `--cycle` cycles 100/60/90 Hz every
4 seconds, and the original refresh rate is restored on exit.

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

`MSM_PARAM_VA_START`/`VA_SIZE` return `EINVAL` on this setup, which only
matters once VM_BIND is used.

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

### 100 Hz EGL gears on MDP3

`global/harness/linux/gkiw-eglgears.c` is a self-contained GLES2 gears demo
that renders directly into the MDP3 display pipeline at 100 Hz. Because the
MDP3 has no IOMMU it needs physically contiguous scanout buffers, while the
Adreno renders through the GPU IOMMU. The demo allocates two XRGB8888 dumb
GEM-DMA buffers on `/dev/dri/card1`, exports them with
`DRM_IOCTL_PRIME_HANDLE_TO_FD`, imports them into Mesa/freedreno with
`EGL_LINUX_DMA_BUF_EXT` as linear EGLImages, attaches each to an FBO and
draws the gears, calls `glFinish()`, then flips with legacy
`DRM_IOCTL_MODE_SETCRTC` (which blocks until the next vblank in the MDP3
simple-pipe driver).

Bring-up details specific to a3xx + linear MDP3 buffers:

* the dumb buffer is allocated 736 px wide so the GEM-DMA pitch is 2944,
  satisfying freedreno's 128-byte pitch alignment (`gmem_align_w=32`, cpp 4);
  the DRM framebuffer and EGLImage remain 720 px wide.
* `FD_MESA_DEBUG=sysmem` is set by the demo. The binning/GMEM resolve path
  into an imported linear dma-buf produces periodic 36-row blank bands; sysmem
  rendering writes the linear scanout buffer directly and is fast enough.
* no depth attachment: the a3xx sysmem depth clear/test path is ~10x too slow
  (~70 ms/frame), and in this setup the depth path can also hang the GPU
  (IOMMU faults at IOVA 0 and hangcheck recovery).  Back-face culling keeps
  the outward faces, which look correct for the gears.
* the vertex shader negates Y for MDP3 scanout order (memory row 0 is the
  panel top) and `glFrontFace(GL_CW)` compensates for the reversed winding.

Measured on the AC50FHE at `refresh_rate=100` (vtotal 1316, vfp 14, pixel
clock 125000 kHz, 99.984 Hz): 499 frames in 5.0 s (99.8 FPS), average render
+ GPU finish ~6.9 ms and vblank flip wait ~3.0 ms, with an on-screen
`FPS`/`HZ` overlay. `--rate N` sets the target refresh rate, `--seconds N`
runs for a fixed duration, and `--dump FILE` writes the last scanout buffer
as a PPM for offline checking. On exit the original CRTC framebuffer and
refresh rate are restored.

Build with the armhf Mesa runtime and the full runtime on the target:

```sh
MESA_ROOT=~/armhf-root-mesa MESA_SRC=~/Other-Git/mesa \
    global/harness/linux/build-eglgears.sh
```

If the Mesa runtime is not installed at the standard `/usr` paths, point
`LD_LIBRARY_PATH`, `LIBGL_DRIVERS_PATH` and `__EGL_VENDOR_LIBRARY_DIRS` at
its `lib`, `dri` and `egl_vendor.d` directories (for the development image
these can be pushed under `/tmp/mesa`).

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

Headphone playback (stereo HPHL/HPHR, speaker muted):

```text
gkiw-amixer set "SPK DAC Switch" 0
gkiw-amixer set "RX3 MIX1 INP1" 0         # mute speaker path
gkiw-amixer set "RX1 Digital Volume" 64
gkiw-amixer set "RX2 Digital Volume" 64
gkiw-amixer set "RX1 MIX1 INP1" 3         # RX1 (left)
gkiw-amixer set "RX2 MIX1 INP1" 4         # RX2 (right)
gkiw-amixer set "RDAC2 MUX" 1             # RX2
gkiw-amixer set "HPHL" 1                  # Switch
gkiw-amixer set "HPHR" 1                  # Switch
gkiw-aplay 3 440 segment                  # left, right, both
```

Jack detection uses the PM8909 MBHC. The board DT needs the stock
properties `qcom,hphl-jack-type-normally-open` (stock
`qcom,msm-mbhc-hphl-swh = <1>`, GND normally closed) and the standard
`qcom,mbhc-vthreshold-{low,high}` arrays; without them the switch IRQ never
fires and button detection is disabled. With them the MBHC switch IRQ
reports `Headphone Jack` (and `Mic Jack` for a 4-pole headset) through the
ASoC jack, exposed as `SW_HEADPHONE_INSERT` on the `Archos 50f Helium
Headset Jack` input device. `gkiw-jack [-q] [name]` reads that switch state,
and the ac50fhe boot hook polls it to switch between the speaker and
headphone routes. The MBHC accessory classification reports
`headphone=1 microphone=0` for a headset without button-press events (3-pole
headphones, and also some 4-pole headsets such as the test unit); this does
not prevent AMIC2 headset mic capture.

Handset capture (AMIC1 -> ADC1, mic bias 2.8 V):

```text
gkiw-amixer set "ADC1 Volume" 1
gkiw-amixer set "DEC1 MUX" 1     # ADC1
gkiw-arec 3                      # RMS per channel + 100 Hz/1 kHz bins
```

Headset mic capture (AMIC2 -> ADC2 -> DEC1, MIC BIAS Internal2):

```text
gkiw-amixer set "ADC2 Volume" 1
gkiw-amixer set "ADC2 MUX" 1     # INP2 = AMIC2
gkiw-amixer set "DEC1 MUX" 2     # ADC2
gkiw-arec 3
```

The board DT audio-routing must include `"AMIC2", "MIC BIAS Internal2"`
(stock routes `MIC BIAS Internal2` -> `Headset Mic` and `AMIC2` -> bias2);
without it the AMIC2 capture path produces silence/noise. The ac50fhe boot
hook selects ADC2/DEC1 when the jack input reports inserted and ADC1/DEC1
otherwise; verified with Q6 running (`ch0 rms ~687`, `ch1 0`, no clipping).

Capture uses a second DAI link (`WCD-Capture`, tertiary MI2S + codec DAI 1),
matching the stock layout (playback on MI2S0, capture on MI2S2). Recording
1 kHz while `gkiw-aplay 6 1000` plays shows a clear 1 kHz peak (Goertzel ~660
vs ~0.4 idle), which is also the quickest way to check the speaker headlessly.

Still open: earpiece routing, analog gain tables, MBHC button classification,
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

Booting the modem Q6 also interferes with the direct LPASS audio path in
three ways, all now handled:

* Q6 zeroes the LPASS sound IOMUX registers (`sound@7702000` `mic-iomux` and
  `spkr-iomux`, stock values `0x00200002` and `0x00030000`). The machine
  driver programmed them only once at DAI init; `apq8016_sbc` now re-applies
  them in the link startup op on every PCM stream (and at DAI init). Without
  this the LPASS MI2S ports are disconnected from the WCD codec and audio is
  silent/noisy even though all codec registers and DMA state look right.
* Q6 resets the LPASS digital codec registers (`0x771c000` block: MCLK_EN,
  mux controls, digital volumes, ...). With `REGCACHE_FLAT`, `regmap_read()`
  returned stale cached values, so `regmap_update_bits()` skipped rewriting
  cleared bits (playback silent, capture zeros/noise while DMA advanced).
  `msm8916-wcd-digital` now has no register cache.
* Q6 clears the `gcc_ultaudio_pcnoc_mport_clk` gate behind the clock
  framework: CBCR bit 0 is cleared while `qcom_q6v5_mss` powers up even
  though `lpass-apq8016` still holds its reference (enable_count=1). With the
  gate off, LPASS DMA never advances, LPASS IRQs stop, and `gkiw-aplay` writes
  ~12 periods before failing with `EIO` (ALSA "playback write timeout (DMA or
  IRQ trouble?)", `hw_ptr` stuck). `lpass-cpu` checks the LPASS PCNOC clocks
  in stream startup/prepare and drops/re-takes the reference if the gate is
  off (dmesg: `LPASS clock pcnoc-mport-clk is off, re-enabling`).

Because Q6 also wipes the digital codec mixer registers while booting, the
ac50fhe boot hook waits for `remoteproc0` to reach `running` plus 2 s before
applying its mixer/route settings. Q6 auto-starts normally (`gkiw-modem-up`).
Verified with Q6 running: playback works (speaker at -50 dB gives an
accelerometer ratio ~1.3x vs 1.0x when silent) and headset mic capture works.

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

## Cellular data

### Working path: DPM Open Port + BAM-DMUX

The missing step for mobile data is a **QMI DPM Open Port** request over QRTR.
Before it the modem never allocates `DATA5_CNTL`, and WDS over QRTR returns
`InvalidOperation`.  Once DPM maps the embedded control port `DATA5_CNTL` to
BAM-DMUX channel 0, the modem allocates the SMD channel and opens the data
path:

```sh
qmicli -d qrtr://0 --dpm-open-port='ctrl-ep-type=embedded,ctrl-ep-iface-number=0,ctrl-port-name=DATA5_CNTL,hw-data-ep-type=bam-dmux,hw-data-ep-iface-number=0,hw-data-rx-id=5,hw-data-tx-id=4'
```

The `DATA5_CNTL` rpmsg channel is bound by `rpmsg_chrdev` and exposed as
`/dev/rpmsg0` (its `/sys/class/rpmsg/rpmsg*/name` is `DATA5_CNTL`).  QMI works
directly over that device.  The WDS client must bind to the BAM-DMUX data port
and start the network on the same allocated client ID (reusing it with
`--client-cid` works over rpmsg; over QRTR the client context is separate):

```sh
# APN is site-specific; keep it in /etc/gkiw/modem-apn via the local overlay.
out=$(qmicli -d /dev/rpmsg0 \
    --wds-bind-mux-data-port='mux-id=0,ep-type=bam-dmux,ep-iface-number=0' \
    --client-no-release-cid)
cid=$(printf '%s\n' "$out" | sed -n "s/.*CID: '\([0-9]*\)'.*/\1/p")
qmicli -d /dev/rpmsg0 --wds-start-network="apn=$APN,ip-type=ipv4" \
    --client-cid="$cid" --client-no-release-cid
qmicli -d /dev/rpmsg0 --wds-get-current-settings \
    --client-cid="$cid" --client-no-release-cid
```

`wwan0` is the BAM-DMUX raw-IP interface.  The current-settings reply gives the
IPv4 address/subnet, gateway, DNS and MTU; configure `wwan0` statically with
the bearer address, a gateway `/32` route and a default route (metric 700 is a
good fallback below WiFi).  `gkiw-modem-data-up` automates this on boot when
`/etc/gkiw/modem-apn` exists.  Verified on the AC50FHE with a roaming LTE SIM
on the PLUS home network (registered on Orange F, PS attached): APN `plus`
started the call, `wwan0` received an IPv4 bearer, ICMP and HTTP/HTTPS passed
over the cellular route, and the modem packet counters increased.

The stock `modem` partition firmware (`MPSS.JO.1.2.c3-00196`) works with
`rmtfs` and `/etc/gkiw/use-device-fw`; the NON-HLOS `00209` copy can be
selected without that flag.  `qmicli` 1.39.1 is recommended (see
`build-qmicli.sh`); it understands `/dev/rpmsg0`, DPM and the WDS bind/start
options.

The remainder of this section records the earlier QMUX/SMD investigations.
Statements such as "`DATA5_CNTL` never appears" or "data calls cannot be
started" were observed **before** DPM Open Port was sent; they are kept for
history and explain the abandoned SMD/SMSM/prealloc experiments.

### Earlier QMUX/SMD investigation

The stock Android image ships **no QRTR at all**; its RIL uses `qmuxd` over
the modem's SMD packet channels (`libqmi_client_qmux.so`).  The modem does
expose QMI over QRTR on this firmware, but the WDS service there is
control-only: profile reads, `Bind Subscription`, `Set IP Family`, attach
parameters and packet-status work, while `Start Network`, autoconnect
get/set and `Bind Mux Data Port` fail with `InvalidOperation`/`Internal`.
Data calls cannot be started over QRTR.

The vendor QMUX control channel is `DATA5_CNTL` (`/dev/smdcntl0`).  The
modem does not advertise it at boot together with `DATA1..4`, `DIAG*`, `DS`
and `IPCRTR`, because the stock SMD/SMSM init performs a handshake that the
mainline `qcom_smsm` driver does not:

- stock `smsm_init` clears the APPS state word and sets the modem entry's
  subscription mask to `LEGACY_MODEM_SMSM_MASK`
  (`SMSM_RESET | SMSM_INIT | SMSM_SMDINIT` = 0x49);
- `smsm_irq_handler` reads the modem state and mirrors it in the APPS state
  word:

  ```c
  if (modm & SMSM_INIT)    apps |= SMSM_INIT;
  if (modm & SMSM_SMDINIT) apps |= SMSM_SMDINIT;   /* only if the modem has it */
  if (apps != old_apps) { write(APPS_STATE, apps); kick subscribed hosts; }
  ```

Mainline `qcom_smsm` instead clears that subscription mask and never echoes
INIT, so the AP is not kicked and the modem keeps the QMUX/data channels
closed.

The vendor sources were found in `android-linux-stable/msm-3.18`
(`kernel.lnx.3.18.r34-rel`, commit `60a8d8af`):

- `drivers/char/msm_smd_pkt.c` — `smd_pkt_open()` only calls
  `smd_named_open_on_edge()`; it **waits** for the channel to exist and never
  creates it.
- `drivers/soc/qcom/smd.c` — `smd_alloc_channel()` is only reached from
  `scan_alloc_table()`, which allocates entries the modem already advertised
  (`ref_count != 0` and a non-empty name).
- `drivers/soc/qcom/smd_init_dt.c` — stock `smsm_post_init()` runs
  `smsm_init()` + `smsm_irq_handler()` at SMSM probe, i.e. the AP is ready
  before the modem is started.

The AP cannot request `DATA5_CNTL`; it can only acknowledge `SMSM_INIT` and
let the modem allocate it.  On a live boot the words are:

```text
MODEM_STATE (entry 1) = 0x08000009   (SMSM_INIT | SMSM_SMDINIT | bit 27)
APPS_STATE  (entry 0) = 0x00000000   (mainline never mirrors INIT)
SMEM state array      = 0x87d00000 + 0x6578 (item 85)
APCS SMSM kick        = 0xb011008, bit 13
```

Doing the mirror live from userspace (`devmem`: write `APPS_STATE |= 0x9`,
then `devmem 0xb011008 32 0x2000`) **hangs the kernel** if it happens during
modem bring-up (~8-10 s): the console stops responding immediately.  USB may
re-enumerate later, but the console does not come back, and the device does
not return to fastboot on its own — treat it as requiring a power-cycle.
The same write after boot (>200 s) is safe but the modem has already made up
its mind and does not allocate `DATA5_CNTL`.  This
matches the earlier in-kernel attempts and shows the handshake itself is
correct, but the mainline SMD/SMSM stack cannot absorb what the modem does
in response without the vendor reset/SSR handling.  Do not retry it on
mainline without porting the stock `smd.c`/`smsm` reset path first.

Note: the `no free SMD slot for 'DATA5_CNTL'` messages seen in the qmux6
image came from an abandoned `qcom_smd_prealloc_worker` hack that tried to
pre-create DT-requested channels from free alloc-table slots.  That message
is not firmware behaviour; the prealloc worker itself is now back in the
tree as part of the recovered qmux6 patch.

### SMSM/SMD reset port (WIP)

The lost `qcom_smd.c` and `smsm.c` patches from the qmux6 image were
recovered by replaying the recorded edits from the OpenCode session database
onto HEAD.  The rebuilt `#335` kernel boots and its symbol layout matches
qmux6; the key missing piece was an early `qcom_smd_probe()` patch that
populates the child edges.

On that base the SMSM port now does what stock `smsm_init()` +
`smsm_irq_handler()` do:

- subscribe the AP to the modem entry's `INIT | SMDINIT | RESET` kicks
  (mask `0x49`);
- mirror `INIT | SMDINIT` into the APPS word when the modem asserts INIT;
- clear them again on `SMSM_RESET`.

Observed at runtime: `MODEM=0x08000009`, `APPS=0x00000009`, modem mask
`0x084b`, host 1 has a working mailbox kick, and the modem's own kick is
delivered:

```text
qcom-smsm smsm: SMSM INIT echo: remote=0x08000009 local=0x00000000
```

The earlier remoteproc stop/start hang was caused by the DT preallocation
hack writing into the shared SMD allocation table.  With that write disabled
(the code is kept for reference, but not scheduled) and the stock
`ref_count != 0` check restored, a full modem SSR is clean:

```text
# echo stop > /sys/class/remoteproc/remoteproc0/state
remoteproc remoteproc0: stopped remote processor 4080000.remoteproc
# echo start > /sys/class/remoteproc/remoteproc0/state
... SMD channels re-created, APR services re-added ...
state=running
```

One thing is still open: `DATA5_CNTL` is not allocated even with the APPS
INIT/SMDINIT state acknowledged before the modem boots.  The missing trigger
is the stock userspace DS/QMI port-open, not SMSM.

Data-path findings (all verified on hardware):

- The device's own `modem` partition (FAT16, `/dev/mmcblk0p1`) carries
  firmware build `MPSS.JO.1.2.c3-00196`; the NON-HLOS copy used by the
  initramfs is `00209`.  00196 boots only when `rmtfs` serves the EFS
  partitions; with rmtfs it exposes the full SMD/QMI service set, without it
  only `IPCRTR`.
- PDC is available and works: the generic `mcfg_sw.mbn`
  (`common/default/default`) loads and shows `Status: Active`, and it
  persists across a modem/boot restart.  It does not make WDS data work.
- QRTR WDS is control-only on both firmware builds: `Start Network`, WDA
  `get/set data format`, autoconnect get/set and data-port bind all fail with
  `InvalidOperation`, `Internal` or `DeviceUnsupported`.  Autoconnect,
  profile 1 (APN `plus`, IPv4, roaming allowed, enabled) and LTE attach
  parameters are otherwise correct.
- `rpmsg_tty` was extended to bind `DATA1/4/11/21` and `DS`; DATA11 and DS
  are stream channels exposed by relaxing the packet-only scan.  AT probes
  on the DATA1/DATA4/DATA11 ttys get no response, and the rpmsg endpoints do
  not reach `SMD_CHANNEL_OPENED`.
- The modem never advertises `DATA5_CNTL`, `DATA22` or `DATA40_CNTL` in its
  SMD allocation table.  The stock userspace (`qmuxd`/`netmgrd`) expects
  `/dev/smdcntl0` and `/dev/rmnet_mux_ctrl`, which require those vendor SMD
  SIO/QMUX ports plus the `rmnet_data` mux control.
- IMEI and EFS were re-checked after the golden `fsg` was restored onto
  `modemst1`: the modem reports IMEI `866270029506385` (Luhn-valid), SIM
  present/ready, and registers on LTE (MCC 208 / MNC 01, Orange F,
  roaming).  The restore replaced the WDS profiles: default is 1 (Orange)
  and the `plus` APN is profile 5.  Starting with profile 5 still returns
  `InvalidOperation`, so the call failure is not a missing/invalid IMEI or
  a wrong profile.
- The stock kernel's EFS daemon cannot run as shipped: `rmt_storage`
  exits with `Remote storage service is not supported on unknown target`,
  the stock zImage has no `rmt_storage` driver strings, and only the
  `msm_sharedmem` client `rmtfs` is created.  The stock `qmuxd` therefore
  never gets `/dev/smdcntl0`.
- DPM exists on QRTR, but the stock config has `qmi_dpm_enabled=0` and
  qmicli's DPM open needs hardware rx/tx ids; the mainline BAM-DMUX
  driver is still a stub (no `rmnet_data`), so the vendor data plane is
  not reproduced.

### qmicli 1.39.1 and the WDS bind subscription

The stock armhf initramfs carries qmicli 1.32.2, which lacks even
`--wds-get-default-settings`.  qmicli 1.39.1 is built from libqmi git
with:

```sh
global/harness/linux/build-qmicli.sh
# or, to update the initramfs runtime tree:
ARMV7_ROOT=~/armhf-root global/harness/linux/build-qmicli.sh
```

The script uses `~/armhf-sysroot`, the `arm-linux-gnueabihf` cross
toolchain and applies `patches/0002-qmicli-wds-bind-subscription.patch`.
The patch adds `--wds-bind-subscription` / `--wds-get-bind-subscription`
and allows the bind to be combined with one autoconnect action so both
run in the same QMI client (the QRTR client id is per-process;
`--client-no-release-cid` + `--client-cid` reuse fails with
`Unknown client` over QRTR).

Result on the Archos (00209 firmware, provisioned EFS):

```text
qmicli -d qrtr://0 --wds-bind-subscription=0 --wds-get-autoconnect-settings
[qrtr://0] Subscription bound successfully
error: couldn't get autoconnect settings: QMI protocol error (70): 'InvalidOperation'
```

So the subscription is not the WDS context the autoconnect handlers check.
Disassembly of `qmi_wdsi_get_autoconnect_setting` (`0xc103e688`) sets
`r16 = #70` after checking bytes at client-context offsets `+489/+490`;
`qmi_wdsi_start_network_interface` checks the same context.  Profile 5
(`plus`) still reports `No roaming: 'no'`, so the per-APN roaming flag is
not the cause either.  The missing context is the data port
(BAM-DMUX / `rmnet_data`), which QRTR WDS cannot bind
(`DeviceUnsupported`/`Internal`).

### QMUX channel creation attempt

`global/harness/linux/gkiw-smd-prealloc.sh` writes `DATA5_CNTL` into the
APPS SMD allocation table before the modem starts (the stock LK
equivalent), and `qcom_smd.c` now also scans the APPS table and creates
local channels from it.  The new zImage boots with the stock initramfs.

With the prealloc initramfs the device resets just as the modem starts,
while the modem state is still `offline`; the AP-side QMUX entry alone is
not enough without the vendor BAM-DMUX/`rmnet_data` data service.  Images:
`linux-qmux1.img` (prealloc, resets) and `linux-qmux1a.img` (new zImage +
stock initramfs, boots; modem `MPSS.JO.1.2.c3-00209`).

Instrumenting the mainline BAM-DMUX driver (`bam_dmux_send_cmd`,
`bam_dmux_skb_dma_submit_tx`, `bam_dmux_tx_done`) shows the OPEN really is
transmitted:

```text
bam_dmux: send_cmd cmd=1 ch=0 len=8 tx=00000000
bam_dmux: runtime resume pc=0 rx=00000000 tx=00000000
bam_dmux: pc_irq new_state=1
bam_dmux: power_on
bam_dmux: got rx=(ptrval)
bam_dmux: rx slave_config ret=0
bam_dmux: request tx
bam_dmux: got tx=(ptrval)
bam_dmux: prep/submit tx desc=(ptrval) cookie=2 len=8
bam_dmux: issue_pending
bam_dmux: ndo_open ret=0
bam_dmux: tx_callback idx=0
bam_dmux: tx_done idx=0
bam_dmux: pc_irq new_state=0
```

The modem powers up (`pc=1`), the TX completes, then the modem drops the
BAM power vote (`pc=0`) and still does not allocate `DATA5_CNTL`.  So the
BAM OPEN reaches the modem, but the modem data service is not started.
Image: `linux-bamlog.img`.

Adding the missing TX DMA slave configuration (`dma_tx_conf`,
`dst_maxburst = BAM_DMUX_BUFFER_SIZE`) returns 0 and the TX still
completes, but the modem still drops the BAM power vote (`pc=1 -> 0`) and
`DATA5_CNTL` does not appear.  The AP-side OPEN/header/pipe path is
therefore correct; the modem-side data service is the remaining gate.
Image: `linux-bamlog2.img`.

The mainline A2 BAM pipe mapping also matches the vendor:
`dmas = <&bam_dmux_dma 4>, <&bam_dmux_dma 5>` corresponds to the vendor
`tx_connection.dest_pipe_index = 4` and
`rx_connection.src_pipe_index = 5`.  The remaining work is the
modem-side A2/SPS data-service handshake (vendor `a2_props` +
`tx_connection`/`rx_connection` registration) or the stock RMTS/EFS
stack; the AP-side header, DMA channels and pipes are already correct.

Retesting the SMD prealloc found a real bug in
`global/harness/linux/gkiw-smd-prealloc.sh`: it read the free SMEM
offset (`0x106F8`) and then passed that value directly to `devmem`, so it
zeroed low physical RAM instead of `SMEM + offset`.  A write there can
reset the AP as the modem starts.  With the address fixed (`B + INFO` /
`B + FIFO`), stopping the modem, writing the APPS table entry and
restarting it created the AP-side channel cleanly and did not reset:

```text
remoteproc0:smd-edge: created local smd channel 'DATA5_CNTL' tbl=0 cid=0
```

The modem still does not open or advertise `DATA5_CNTL`: setting the AP TX
state to `OPENING` and kicking APCS SMD bit 12 leaves the modem RX state at
`0`, so the modem-side data service is still the gate.  The prealloc must
also not run before the modem's *first* start: the AP hangs during boot once
the modem comes up, before the console is usable.  The boot hook therefore
only runs the helper when `/etc/gkiw/smd-prealloc` exists (opt-in).

The `00209` modem image contains the A2/SIO data-port strings
`RDM_SMD_DATA5_DEV`/`SMD DATA5`, `ps_dpm_a2.c` and the EFS NV item
`/nv/item_files/modem/utils/a2/max_sio_port_open_delay`, so the data port
open is delay/config-gated.  The device's own `00196` image (on
`/dev/mmcblk0p1`) is the next firmware to test with rmtfs and the corrected
prealloc, since it is the image the stock LK/Android stack expects.

The stock system partition (`/dev/mmcblk0p21`) mounts read-only and the
vendor userspace runs under the Android linker:

```text
# mount -t ext4 -o ro /dev/mmcblk0p21 /mnt/system
# mount --bind /mnt/system /system
# /system/bin/qmuxd
(runs; no output, retries on the missing /dev/smdcntl0)
```

`/system/etc/data/netmgr_config.xml` is the legacy MSM profile:
`control_ports = rmnet0..7`, `single_qmux_ch_name = SMDCTL0`,
`qmi_dpm_enabled = 0`, `rmnet_data_enabled = 0`.  The vendor `qmuxd`
therefore needs `/dev/smdcntl0` (DATA5_CNTL); the vendor `smd_pkt` driver's
open only waits on an existing SMD channel and calls the vendor
`subsystem_get("modem")` PIL, which mainline does not provide.  Running the
stock userspace alone does not create the QMUX channel.

So a working mobile data connection on mainline needs the vendor SMD SIO
port-open (or the stock boot chain / `qmuxd` stack), not another SMSM or
firmware tweak.

Other pieces built while investigating (kept as WIP):

- `drivers/net/wwan/qcom_bam_dmux.c` pre-creates channel 0 so `wwan0`
  exists; `ip link set wwan0 up` sends the BAM-DMUX OPEN/power vote.
- `drivers/rpmsg/rpmsg_char.c` binds `DATA5_CNTL`/`DATA40_CNTL`, and the
  device DTS requests `DATA5_CNTL`; once the modem creates it,
  `/dev/rpmsg_ctrl2` + `RPMSG_CREATE_EPT_IOCTL` exposes `/dev/rpmsgN`.
- a small `qmux.c` implements the 6-byte QMUX framing, CTL Allocate CID and
  WDS Start/GetCurrent; it is the userspace half once the channel exists.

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
`pm8916_wdt` (patched to warm reset so ramoops survives, and to
`watchdog_set_nowayout(true)` so closing the fd cannot disarm it) takes it
over, but the kernel no longer pets it: `/init` forks a small daemon that
owns the watchdog and pets it **only** on fresh host heartbeats — explicit
petting, no autonomous feeding anywhere (no attach grace, no degraded
loop, no periodic rearm). Verified on ac50fhe 2026-12-13: with no host
heartbeat the phone returns to second-stage fastboot ~20 s after boot;
with the host loop running it stays up indefinitely; stopping the loop
resets it again ~20 s later. No manual power cycle is needed to recover
a wedged boot — that is the development loop.

Two heartbeat transports:

* ACM-shell images: any byte on the second ACM port (`/dev/ttyACM1`,
  gadget `/dev/ttyGS1`; the port is not a shell):

  ```sh
  global/harness/2ndstage/host/gkiw-heartbeat /dev/ttyACM1
  ```

* adbd images: the host stamps `/gkiw-heartbeat` every second:

  ```sh
  while true; do adb -s <serial-or-ip:port> exec-out pet-wdt; sleep 1; done
  ```

  (`pet-wdt` in the ramdisk; this also works over the wireless adbd TCP
  listener.)  An explicit `/etc/gkiw/field-heartbeat` local-overlay marker lets
  `init` also accept `/gkiw-field-heartbeat` from an on-device field app such
  as `gkiw-gnss-screen`.

The image uses a 120 s hardware timeout (`GKIW_WDT_TIMEOUT` in
`global/harness/linux/init.c`, 5 s heartbeat window, 10 s stale →
daemon `reboot()`). The daemon reboot is the normal fast recovery
path (~20 s back to fastboot, PSCI warm reset → second stage); the
120 s PMIC timer is the backstop when the kernel itself is wedged
and the daemon cannot run.

`/init` stays PID 1 and supervises the console shell as a child, so a console
hangup (including the gadget disappearing across suspend) cannot panic the
kernel with "Attempted to kill init".  The daemon also:

* reopens `/dev/ttyGS1` when the gadget tty is re-created after a resume;
* measures heartbeat staleness with `CLOCK_MONOTONIC`, which stops
  across `s2idle`: suspend duration does not count as host silence
  (the host physically cannot pet while USB is suspended). Using
  realtime here caused a phantom reset ~10 s after every ≥10 s
  resume for weeks — see "The post-resume reset" below;
* keeps the PMIC watchdog armed across `s2idle` (the driver's
  `pm8916_wdt_suspend()`/`pm8916_wdt_resume()` are no-ops here).  This is what
  makes it a real safety net: if the RTC wake does not happen the watchdog
  still fires while suspended (≤120 s after the last pre-suspend pet).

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

### The second post-resume reset (daemon realtime staleness, 2026-12-13)

After the APCS fix, s2idle cycles on the cleaned-up tree still reset
~10–25 s after wake, which read as a kernel resume hang. A bisect
exonerated the obvious suspects one variable at a time — GDSC
`ALWAYS_ON`, skipping atomic suspend/resume, stubbing
`mdp3_runtime_resume` clock enable — nothing changed the outcome.

The actual cause was in `/init`: the watchdog daemon measured
heartbeat staleness with `time(NULL)`. The realtime clock advances
across s2idle (RTC wake), so the first post-thaw iteration always saw
>10 s of "host silence" and called `reboot()` — a completely
successful resume was killed by the watchdog daemon ~10 s later.

Fix: monotonic staleness (`CLOCK_MONOTONIC` stops across s2idle;
adbd stamp mtime *changes* are converted to monotonic times).
Verified: three consecutive unattended s2idle cycles (init susp-test
hook, RTC wake +12 s, atomic display resume with "panel kept" +
framebuffer intact) all resume and stay up while petted. Two
non-fatal `WARNING` splats remain in the atomic commit paths
(`drm_atomic_helper_suspend` disable-all and
`drm_atomic_helper_wait_for_vblanks` on resume); vblank waits appear
to time out around the modeset but the commit completes.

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

### Deep suspend (APSS + XO shutdown + 4-CPU RTC wake working; Vmin verified with MPSS off)

There is still no PSCI `SYSTEM_SUSPEND` (adding a `psci` node reads
`PSCIv65535.65518` and oopses in SCM/IOMMU), so `deep` is implemented
as platform `suspend_ops` in `drivers/soc/qcom/smd-rpm.c`:

* `prepare` sets `qcom_rpm_suspending`; secondaries park in
  `qcom_cpu_die` with SPM plain-PC (no notify bits) + WFI.  SCM
  terminate-PC from dying cores wedges TZ (the downstream uses a TZ
  remote-spinlock handoff we don't have), and polling the hardware
  sleep-status register hangs once the ACC block is powered down —
  `qcom_cpu_kill` waits on the parked flag instead.
* `prepare_late` drops CPU0 to its lowest OPP.
* `enter` masks the RPM SMD IRQ, programs the L2 SPM to PC, flushes
  cached RPM sleep votes (paced retries; bus-bandwidth votes are
  excluded — re-sending them resets the SoC mid-flush), votes
  XO/NoC/DDR clocks off, hands the vMPM to the RPM (pin 62, SPMI
  summary; verified by register readback), puts CPU0's SPM in
  RPM-assisted PC, then `cpu_suspend` with a WFI-only finisher (the
  SCM terminate-PC finisher wedges in TZ, APCS bite ~10 s).

Verified on hardware (2026-12-13): offline + enter complete cleanly
with a per-CPU milestone trace in the ramoops console zone
(`0x9d061000`, survives warm reset).  A wake IRQ already pending at
collapse time resumes correctly (all cores back, adb returns).
**But** the RPM never enters Vlow/Vmin (`qcom_stats` counts stay 0,
XO stays on), and a wake alarm that fires *after* the collapse does
not wake the APSS — the SoC resets ~10 s after collapse (PS_HOLD).
So `deep` is not yet usable for timed wakes; `s2idle` remains the
shipped state (regression-checked against this kernel).

Next steps for the wake path: read the RPM firmware log (downstream
`rpm_log.c`, SMEM) to see why the RPM refuses/ fails the transition;
check SPM wake-config/APCC wakeup routing vs the downstream LPM
levels (`drivers/cpuidle/lpm-levels.c` in the CAF tree, reference
copy in `/home/phh/caf/`); consider whether a full LPM port (cluster
sync, `msm_rpm_enter_sleep`, remote-spinlock handoff) is required.

Follow-up experiments (2026-12-13, all on hardware):

* The vMPM wakeup timer is now programmed (`cntpct + 30 s`,
  hardcoded) instead of "never" — no change.
* Stopping the modem/WCNSS remoteprocs first — no change.
* The RPM log lives at phys `0x29dc58` (header `0x29dc00`:
  version/len/mask/tail/head), 8 KiB circular ULog (length in
  bits[31:16], payload = tick u64 + event u32 + resource fourcc).
  Indices/ticks reset on PS_HOLD resets, so the log only survives
  attempts that resume (pre-fired alarm).  No error burst was
  visible around the enter phase there.
* **Bus-bandwidth sleep votes are poison in our current timing**:
  re-sending them (cached payloads or explicit BW=0, paced in
  `prepare_late`, burst immediately before `cpu_suspend`, blocking
  writes with IRQs on, reversed order, with or without L2 SPM)
  resets the SoC part-way through the flush every time.  Death
  tracks ~40 cumulative fresh votes in the enter window
  (filtered+release+bus), or ~41 bus votes alone in
  `prepare_late`, and even an aborted suspend dies during resume
  once ~24–40 unified votes were flushed — the RPM appears to
  commit to a transition on vote-set completion and drops
  rails/clocks under a still-running AP.  Downstream avoids this
  by flushing with blocking writes an instant before the last
  core's WFI (IRQs on, ack-drained, milliseconds total).  Our
  flush takes far longer: blocking ack-writes deadlock in
  `->enter` (the ack mutex can be held by a frozen thread and
  jiffies are frozen), spin-paced trysend at the 200 MHz suspend
  OPP stretches to seconds, and with IRQs off the ack fifo fills
  and the RPM stops reading requests altogether.  The remaining
  piece is a downstream-equivalent fast flush (blocking writes
  with IRQs on, bypassing the ack mutex — e.g. `rpmsg_send` —
  completed immediately before `cpu_suspend`, with the completing
  vote landing last).  Until then the vote set stays incomplete,
  the RPM never enters Vlow/Vmin, and wake-after-collapse fails.

  Follow-up experiments (2026-12-13): `rpmsg_send` blocking flush
  (fifo-space waits only, no ack mutex) with IRQs on hangs: the
  RPM stops reading SMD right after the XO-off vote (and after
  the first bus vote in other orderings), wedging cpu0 until the
  PMIC watchdog.  Sending all 54 bus votes in the device-suspend
  phase (`suspend_late` dev_pm callback, cached payloads) works —
  the RPM reads them all while the APSS is awake — but then the
  transition faults ~2 s after collapse (PS_HOLD reset) even with
  a pre-fired wake alarm, and with the modem stopped.  The
  shipped config therefore keeps the proven filtered-only enter
  (spin-paced trysend, SPM/L2 before flush, XO vote last, WFI
  finisher): enter completes and collapse happens, a wake IRQ
  pending at collapse sometimes resumes, alarm-after-collapse
  never does.  The missing piece is whatever makes the RPM
  transition itself succeed (vote completeness in the firmware's
  view, cluster-sync/SPM handshake details) — the RPM ULog
  (`0x29dc58`) shows no error burst in resumed attempts, so
  decoding its event codes around a faulting attempt (which
  resets the log indices) is the next forensic step, ahead of a
  full downstream LPM port.

  Follow-up (2026-12-13): a PF_NOFREEZE capture kthread now copies
  new RPM ULog messages into the trace zone during deep attempts
  (`0x9d062000`, header `0x9d064000`; parked in `wait_event` when
  idle so s2idle/idle are unaffected).  Captured attempts (with
  the device-phase bus flush that has since been removed) show
  the RPM processing every vote normally right up to collapse;
  the fault itself happens while the APSS is collapsed, beyond
  capture reach, and the log indices reset with the PS_HOLD
  (the firmware also zeroes the buffer beyond the new tail, so
  stale-epoch messages do not survive for post-mortem parsing).
  Sending the 54 bus votes in the device-suspend phase
  (`suspend_late`, blocking sends, cached payloads) completes
  cleanly (54/54 acked) but the transition then faults ~2 s
  after collapse even with a pre-fired alarm and with the modem
  stopped — worse than no bus votes, so it was removed again.
  L2 SPM programming was exonerated by a disable test.  The
  shipped enter sequence remains the proven filtered-only config
  (spin-paced trysend, SPM/L2 before flush, XO vote last, WFI
  finisher, capture thread parked); s2idle regression-checked
  clean.  Remaining paths to working deep wake: decode the RPM
  firmware's ULog event codes (not in the HLOS tree) and find a
  way to capture the post-collapse fault window, or port the
  downstream LPM ordering wholesale (cluster sync + TZ handoff
  lock + `msm_rpm_enter_sleep` semantics in
  `drivers/cpuidle/lpm-levels.c`, reference in `/home/phh/caf/`).

  **Resolved (2026-12-17, `0031-msm8909-deep-suspend-wake-and-vmin.patch`)**:
  post-collapse wake tracing (`MEMREMAP_WC` at `0x9d061000`, armed only across
  deep `cpu_suspend`) pinpointed the wake failure to an infinite `0x0F -> 0x10
  -> 0x12 -> 0x11 -> 0x0F` reset loop right at MMU enable (`cpu_resume_mmu`),
  triggered by `BIT(16)|BIT(17)` (`PC_MODE | SLP_CMD` = `0x30000`) on the
  SAW2 v3.0 SPMs (`0xb089000` CPU0 and `0xb012000` L2):

  * **CPU0 & L2 SPM fix**: use plain `PM_SLEEP_MODE_SPC` (`0x0005f`) on CPU0
    and L2 SPM PC (`idx=26`, `ctl=0x1af` without `0x30000`), with
    `qcom_scm_cpu_power_down(QCOM_SCM_CPU_PWR_DOWN_L2_OFF)` in the finisher.
    Also drain `qcom_smd_rpmsg_drain_rx()` during the flush and include all 83
    cached sleep requests (including the 54 `BUS_MASTER`/`BUS_SLAVE` votes,
    which are safe once `0x30000` is removed).
  * **4-CPU resume**: park secondaries in `qcom_cpu_die()` via
    `qcom_scm_cpu_power_down(QCOM_SCM_CPU_PWR_DOWN_L2_ON)` after re-enabling
    SGI 0 (`IPI_WAKEUP`) in `GICD_ISENABLER0`, and restore `cpu_resume_arm` +
    `PM_SLEEP_MODE_STBY` in `qcom_secondary_init()`.
  * **VMAP_STACK**: clean the task stack down to DRAM in
    `__cpu_suspend_save()`.
  * **Hardware verification**: with MPSS running, deep suspend + RTC wake
    completes cleanly (`online: 0-3`, `APSS Shutdown count: 1`, `XO shutdown
    count: 1`, `7.11 s` XO shutdown).  With `remoteproc@4080000` (MPSS)
    disabled in DT, the SoC enters full system **Vmin** (`vmin Count: 1`,
    `4.707 s`) and wakes cleanly back to `adb`.  Remaining item for Vmin
    with modem up: `MPSS` itself currently stays at `Active cores bitmask:
    0x1, Shutdown count: 0` (does not idle on its own).

### Power measurement

There is no hardware coulomb counter on PM8909 (VM-BMS is
voltage-only; downstream `CHARGE_COUNTER` is SOC×FCC bookkeeping,
and IBAT is measured by the charger via VADC in downstream, not
accumulated).  Mainline IIO does have a hardware-FIFO buffer API
(`INDIO_BUFFER_HARDWARE`, `hwfifo_set_watermark`/
`hwfifo_flush_to_buffer`, `buffer/hwfifo_*` sysfs, reads via
`/dev/iio:deviceX`), but the PM8909 VADC has no sample FIFO
(single result register; fast-averaging is internal), so it does
not apply here.  What exists:

* `vadc@3100` (`qcom,spmi-vadc`, built in): IIO direct reads of
  VBAT_SNS (ch 6), DIE_TEMP, USBIN, VSYS, refs, batt_therm/id.
  Absolute calibration is not yet verified for PM8909 (downstream
  uses DIG_PARAM decimation shift 3 vs mainline 2).
* `pm8916_bms_vm` debugfs `fifo` file: FSM state, FIFO count and
  raw samples (µV), S3 OCV, fake_ocv/vbat_now.  The VM-BMS FSM
  samples autonomously in HW (S3 OCV during suspend — the driver
  forces S3 — and ≤8-sample FIFOs in S1/S2 while awake); there is
  no power_supply history API, hence debugfs.  Verified after an
  s2idle cycle (fifo_count=2 @ ~4.205 V).  Sleep-energy estimates
  therefore stay endpoint-based (OCV/voltage before-after over
  timed suspends), which is also what downstream effectively
  does across suspend.

### Storage crypto

The SoC's Qualcomm CE crypto engine works on mainline (kernel
commits `c4f316aca`, `6713bf1a2`).  Stock boots with FDE
(`encryptable=footer` = dm-crypt) and its qcrypto/qcedev drivers
use CE; mainline enables it via:

* CE core registers are at **`0x73a000`** (downstream `qce50`
  `qcryptohw_50.h` offsets are mainline `regs-v5.h` + `0x1A000`),
  node `crypto@73a000`, `compatible = "qcom,crypto-v5.1"`, clocks
  `iface`/`bus`/`core` = GCC_CRYPTO_{AHB,AXI,CLK}.
* CE BAM at `0x704000`: `qcom,ee = <1>`, `qcom,num-ees = <2>`,
  `num-channels = <16>`, `qcom,controlled-remotely`, no clocks,
  pipes 4/5 (`dmas = <&cryptobam 4>, <&cryptobam 5>` = pipe pair
  2 as in the stock DT).  Static channel/EE props are required so
  the bam_dma probe does not read BAM registers before the
  interconnect is voted (same class of bug as sc7280/sm8350,
  where that read resets the device).
* The QCE node must vote `interconnects = <&pcnoc MAS_CRYPTO
  &bimc SLV_EBI>` (name "memory"): without the RPM NoC vote, both
  BAM and CE register reads hang the CPU from HLOS.  The probe
  calls `icc_set_bw` before touching CE registers; qce also keeps
  the three GCC crypto clocks enabled (shared with the SCM node,
  which toggles them around SMC calls).

Verified on hardware: QCE 5.3.1 probes; `xts(aes)`, `cbc(aes)`,
`ctr(aes)`, `ecb(aes)`, `sha256` (plus AEAD/HMAC) register at
priority 175–275; XTS-AES-256 output matches a reference
implementation and all ciphers roundtrip; SHA-256("abc") matches.
AF_ALG throughput (16 MiB, best of 3, Cortex-A7): **AES-XTS
~63–65 MB/s, CBC 63, CTR 63, ECB 66–69** vs **ChaCha20 NEON
~72 MB/s** and generic AES-XTS ~16 MB/s.  s2idle still works with
QCE active.  Either QCE AES-XTS or ChaCha20 easily keeps up with
the ~80 MB/s eMMC read bandwidth; QCE AES-XTS additionally matches
stock FDE and accelerates in-kernel users (fscrypt/dm-crypt).
`CONFIG_CRYPTO_USER_API_HASH=y` is set so AF_ALG hash reaches QCE.

### Fingerprint sensor (Coretek FPS998)

Mainline driver in `drivers/input/misc/fps998.c` (kernel commits
`62ee497ff` bring-up, `27f8d626e` protocol, `048cfdd86` review
fixes), reverse engineered from the stock kernel binary
(kallsyms recovered from the raw stock vmlinux in
`~/tmp/ac50fhe/`; evidence pack in `ac50fhe-fp/` at repo root):

* SPI on `blsp_spi6` (78ba000), CS0, **mode 0** (stock driver
  forces mode 0 in probe despite MODE_3 in the stock DT), at
  **2 MHz** — the sensor cannot stream frame packets at the stock
  DT's 6 MHz, though init packets work either way.  All exchanges
  are single full-duplex transfers (`spi_write_then_read` splits
  phases and the sensor never answers).
* Power: `vdd` (pm8909_l17, 2.80–2.85 V) + `vcc_i2c`
  (pm8909_l6, 1.80 V) regulators, power1=gpio16, power2=gpio36,
  rst=gpio32 (held low through power-up, released after ~50 ms),
  touch IRQ = gpio38 (rising edge; note gpio38 is also claimed as
  sdc2 CD in the board DT — the fingerprint IRQ currently wins).
* Probe ID check: strobes `0x0c`/`0x18`, then 7-byte packet
  `21 66 66 b5 00 43 00` expecting `rx[5]==rx[6]==0x70` (verified:
  `00 00 00 05 00 70 70`).
* Vendor ioctl ABI (magic `0xfb`) implemented for HAL parity:
  `dev_init` (reg21/start packet sequence, arg echoed in rx[5]),
  `read_image` (16 KiB burst, 96 packets × 112 B reassembled to a
  10752-byte image; idle frame is deterministic, ref pixels at
  cols 15/32/48/80), `mod_init` modes 0/1/2 (threshold via
  `config_interrupt`), `check_interrupt` (threshold calibration
  scan), release-wakelock.  IRQ + debounce timer + event thread
  mirror stock (`KEY_FINGERPRINT` in mode 1, fasync in mode 0,
  clear strobes `0x18/0xa3/0x14`).
* Touch capture verified on hardware: calibrated threshold
  234 is quiet at idle; a held finger produces an IRQ storm
  (571 edges, each ACKed), thread press report, and a frame
  differing from the finger-up baseline by 46× the up-vs-up
  noise, localized to the contact region.  Matching/enroll
  remain userspace (stock HAL does them in the REE; see the
  QSEE TA inventory: keymaster + widevine + cmnlib only).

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
