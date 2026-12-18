# First mainline Linux boot — Archos 55 Diamond Selfie (AC55DISELFIE, MSM8937)

2026-12-18: first successful USB enumeration of mainline Linux on this board,
and the first boot held stable by the designed host-pet watchdog path.

## Boot chain

stock LK fastboot -> 2ndstage U-Boot (`fastboot -s 341a366c boot
boot-linux.img`) -> kernel 7.3.6 + gkiw initramfs.  Image layout:
../../../soc/qcom/msm8937/linux/mklinuximg.sh; memory map:
../../harness/2ndstage.conf.

## Why USB never enumerated (root cause)

The board's 28nm femto PHY never asserts OTGSC BSV even with VBUS present
(observed otgsc=0x8353120, BSV=0, while vdd/vdda1p8/vdda3p3 were all ON).
mainline ci_hdrc declares the session valid only through the BSV detector and
gates the session-valid control registers (GENCONFIG_2 SESS_VLD_CTRL_EN +
USBCMD SESS_VLD_CTRL) behind `vbus_extcon || role_switch` — neither exists on
this board.  Result: USBCMD BIT25 never set, the D+ pull-up never reaches the
host, portsc CCS stays 0 and the gadget never enumerates.

The stock loaders enumerate anyway: LK (`target_usb_init()`,
platform/msm_shared/hsusb.c) and the 2ndstage U-Boot (`ci_udc.c`,
`msm8916-usbh-phy.c`) both enable session-valid control *unconditionally*,
declaring the session valid by configuration instead of by the BSV detector.

## Fix

linux/patches/0001-usb-chipidea-msm-session-valid-and-peripheral-vbus.patch:

1. `ci_hdrc_msm` notify_event: enable GENCONFIG_2 SESS_VLD_CTRL_EN +
   USBCMD SESS_VLD_CTRL unconditionally, matching LK/U-Boot.  No ULPI MISC_A
   VBUSVLDEXT write is needed for the 28nm femtophy (proven on hardware).
2. probe: for `dr_mode = "peripheral"` boards set
   CI_HDRC_DUAL_ROLE_NOT_OTG | CI_HDRC_FORCE_VBUS_ACTIVE_ALWAYS (the
   ci_hdrc_npcm pattern): is_otg=false -> the probe-time
   `ci_handle_vbus_change()` marks vbus_active -> the stock `ci_udc_start()`
   pulls up when the gadget driver binds.  No BSV dependency, no hooks in
   udc.c/core.c/otg.c.

Ruled out with experiments beforehand: PHY init sequence (with
init_seq_num=0 the PHY sat exactly on its POR defaults and *still* did not
enumerate without sess_vld; the sequence is restored), analog rails (all ON,
SIDDQ=0), clocks, retention, FS-vs-HS (U-Boot's CI_UDC is dual-speed too).

## Second failure: the 12.6 s watchdog reboot

busybox ash runs external commands through PATH and never consults the
applet table (only the direct `busybox <applet>` dispatch does).  The
initramfs carried /bin/busybox but no `--install` symlinks, so pet-wdt's
`touch` failed silently (`|| true` masked the 127 and adb still reported
rc=0), the watchdog daemon saw no heartbeat stamps and rebooted the board by
design after 10 s of silence.  See
console-pstore-clean-boot-pre-symlink-fix.txt: adbd spawned /bin/pet-wdt
five times while the daemon logged "host heartbeat started" (its initial
grace window) then "lost".  Fix: linux/build-linux.sh now links the
pro1-rootfs busybox applet symlink set into the initramfs.

## Verification (this boot)

- dmesg.txt: "gkiw: adbd ready (serial 341a366c)", "gkiw: ACM gadget bound
  to ci_hdrc.0", "gkiw: adb available", and "gkiw-wdt: N heartbeats,
  beating" continuously past 210 s uptime.
- pet-heartbeat.log: `adb -s 341a366c exec-out /bin/pet-wdt` rc=0 sustained
  (pet#20 .. pet#160+, ~1 Hz) — the real stamping mechanism, not a workaround.
- usb-topology.txt: 18d1:4ee7 serial 341a366c on port 8-5 with
  product/model strings; note the VID:PID collision with rhodium-4117b362
  (port 8-4) — always target `-s 341a366c`.
- console-pstore-sessvld-proof.txt: the first enumeration boot (TEST build):
  "sess_vld FORCED ON ... usbcmd=0x2080000" -> portsc CCS=1 -> "ACM gadget
  bound" -> "adb available" at [1.48].  Root-cause proof.
- monitor-enumeration.log: host-side timeline of that first enumeration
  (adb present ~1 s after the gadget appeared).

## Reproduce

    device/archos/ac55diselfie/linux/build-linux.sh
    # device in 2ndstage fastboot (Vol-Down+Power -> stock LK fastboot ->
    # `fastboot boot` the 2ndstage image), then:
    fastboot -s 341a366c boot .bootloader/build-msm8937-linux/boot-linux.img
    # keep it alive (designed recovery path): every ~1 s
    adb -s 341a366c exec-out /bin/pet-wdt