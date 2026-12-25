# Sony Xperia U (ST25i / kumquat) Mainline Linux Bringup

Minimal mainline Linux (`v6.18.67`) loop for the Sony Xperia U (`kumquat`,
ST-Ericsson NovaThor U8500 / DB8500 v2.2 + AB8500 rev 3.3), booted over
`fastboot boot` from the U-Boot 2ndstage.

## Build

```sh
./global/harness/linux/scripts/fetch-kernel.sh
./device/sony/kumquat/linux/build-linux.sh
```

Produces `.bootloader/build-u8500-kumquat-linux/gkiw-linux-kumquat.img`
(Android v0 boot image with uncompressed ARM32 `Image` at `0x00008000`,
`ste-ux500-sony-kumquat.dtb` in `second` at `0x02000000`, and an ARMv7
FunctionFS `adbd` + Alpine musl busybox initramfs at `0x02200000`).

Uncompressed `Image` is used because U-Boot runs with `CONFIG_SYS_DCACHE_OFF=y`
(stubbing `invalidate_dcache_all()`), and `arch/arm/kernel/head.S` invokes
`v7_invalidate_l1` before enabling MMU/D-cache whereas `zImage`'s
`__armv7_mmu_cache_on` does not.

## Boot & ADB Shell

The initramfs exposes FunctionFS `adbd` directly (skipping ACM) and defaults
to `gkiw.usb_vid=0x18d1 gkiw.usb_pid=0xd00d` (`USB_VID`/`USB_PID` env vars)
so Windows hosts reuse the existing WinUSB `{f72fe0d4-cbcb-407d-8814-9ed673d0dd6b}`
driver binding from 2ndstage fastboot without installing an extra driver.

```sh
fastboot -s BX9030V0CX boot .bootloader/build-u8500-kumquat-linux/gkiw-linux-kumquat.img
adb -s BX9030V0CX shell
```

Keep the DB8500 PRCMU A9 watchdog (`/dev/watchdog`, owned by `/init`) alive
from the host:

```sh
while true; do adb -s BX9030V0CX exec-out pet-wdt >/dev/null 2>&1; sleep 2; done
```

Stopping the heartbeat causes `/init` to log `host lost` to `ramoops` and
reboot cleanly back into the U-Boot 2ndstage (`fastboot -s BX9030V0CX oem
uboot-cmd:"pstore set 0x1fe00000 0x100000 0x20000 0x60000 0x20000 0x20000 0"`
followed by `pstore display console` / `pstore display user`).

## Hardware-Specific Fixes (`soc/stericsson/u8500/linux/patches/`)

1. **`0001-musb-gadget-deliver-pending-rx-packet-on-ep-restart.patch`**:
   Delivers pending `MUSB_RXCSR_RXPKTRDY` packets in `musb_ep_restart()`
   instead of flushing them, preventing dropped `CNXN` handshakes with
   FunctionFS `adbd`.
2. **`0002-usb-phy-ab8500-do-not-pulse-host-en-on-probe.patch`**:
   Removes the 100 us `AB8500_BIT_PHY_CTRL_HOST_EN` pulse from
   `ab8500_usb_restart_phy()` (which back-drives VBUS and trips USB-C PD host
   overcurrent latches), blocks `HOST_EN` in gadget-only builds, and enables
   the peripheral PHY directly when `AB8500_IT_SOURCE2_REG` reports `VBUSDET`
   at boot.
3. **`0003-arm-hw-breakpoint-mask-rt-in-debug-oslsr-hook.patch`**:
   Masks the `Rt` register field (`0xffff0fff` / `0xee110e91`) in
   `CONFIG_ARM_ERRATA_764319`'s `debug_oslsr_hook` so GCC 13's `r7` register
   allocation (`0xee117e91`) is caught cleanly on fused Cortex-A9 r2p1
   (`DBGSWENABLE=0`).
4. **`0004-mfd-db8500-prcmu-handle-sysclk-already-enabled.patch`**:
   Returns immediately from `request_sysclk(true)` when the 2ndstage already
   left `PRCM_REQ_MB3_SYSCLK_MGT == ON`, avoiding a 20 s timeout waiting for a
   redundant `WAKEUP_BIT_SYSCLK_OK` interrupt on PRCMU firmware 3.63.5.
5. **CoreSight disabled in `board.dts`**:
   `ptm@801ae000`, `ptm@801af000`, `funnel@801a6000`, `replicator`,
   `tpiu@80190000`, and `etb@801a4000` are TrustZone/JTAG-locked on retail
   Xperia U units and hang during `of_platform_default_populate()` AMBA ID
   probing if left enabled.
