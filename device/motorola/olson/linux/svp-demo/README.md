# OLSON SVP demo: OEMCrypto copy-to-secure

`svp_copy_demo` demonstrates the clear-stream secure video path on Motorola
OLSON using the Widevine TA's `OEMCrypto_CopyBuffer` secure-output command
(`0x6102a`, type-1 SG output):

1. Opens `/dev/video13` in secure mode and allocates a CP-owned lowmem V4L2
   bitstream OUTPUT buffer (`GFP_DMA` + `DMA_ATTR_FORCE_CONTIGUOUS`).
2. Exports it as a dma-buf with `VIDIOC_EXPBUF`.
3. Calls `oemcrypto_copytosecure()` -> `wv_driver_copy_to_secure()` ->
   mainline TEE driver `/dev/tee0` (`TEE_IOC_INVOKE` of the QSEECom TEE
   session with private function `0xffff0002`), which builds the `0x6102a`
   request with the clear input physical address and the CP-owned output SG
   entry at request offset `0x24`.
4. Queues the same dmabuf to Venus and decodes it in a secure session.
5. Exports the decoded NV12 capture buffer and imports it into the MSM DRM
   framebuffer with `DRM_MODE_FB_SECURE`, then programs the CRTC for scanout.
   The DPU secure-status bits and `QCOM_SCM_VMID_CP_SEC_DISPLAY` ownership are
   handled by `0017-drm-msm-secure-svp.patch`.

The output stays CP-owned: VMID 9 for the Venus bitstream, VMID `0xA` for the
secure pixel buffer, and VMID `0x11` for secure display. The DRM assign path
transfers each SG entry from CP pixel to CP display and releases it only after
scanout cleanup; no HLOS cache or CPU mapping is performed on the capture
buffer.

## Files

- `svp_copy_demo.c` – demo source (uses `wv_driver_copy_to_secure` from
  `libqcom_wv.so`).
- `build.sh` – cross-build helper.
- `test.h264` – 96x96 clear Annex-B H.264 sample (2147 bytes).

## Build

The build embeds `oss_wv/src/qcom_wv.c` directly and produces a static
AArch64 executable, so it does not require a separate `libqcom_wv.so` or a
musl cross compiler:

```sh
CC=aarch64-none-linux-gnu-gcc \
OSS_WV=/home/phh/Git/oss_wv \
./build.sh
```

## Run on device

Required runtime files:

- `/dev/tee0` (client) and `/dev/teepriv0` (supplicant) from the out-of-tree
  `qseecom.ko` TEE driver built against
  `soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch` and
  OLSON patch `0010`;
  userspace talks to it through the mainline TEE ioctls
  (`TEE_IOC_OPEN_SESSION`, `TEE_IOC_INVOKE` on `/dev/tee0`;
  `TEE_IOC_SUPPL_RECV/SEND` on `/dev/teepriv0`).
- `/tmp/olson-widevine.qsee` (packed OLSON Widevine TA, extracted from modem
  firmware; not stored in this repository).
- `/tmp/libqcom_wv.so` (built from `oss_wv`).
- `/tmp/qcom-supplicant` (built from `gki_world/global/drivers/tee/qseecom/`),
  started as a standalone daemon on `/dev/teepriv0` so it can serve the TA's
  GPFS/RPMB listener
  requests while the playback process only uses `/dev/tee0`.
- A public staging test keybox, e.g. `/tmp/WidevineTestOnlyKeybox000.bin`.
  The demo installs it into RAM-only GPFS (`/tmp/wv_qcom_gpfs`) and never
  touches production keybox files in `/mnt/persist`.

```sh
rm -rf /tmp/wv_qcom_gpfs; mkdir -p /tmp/wv_qcom_gpfs
WV_QCOM_GPFS_DIR=/tmp/wv_qcom_gpfs /tmp/qcom-supplicant /dev/teepriv0 &
/tmp/svp_copy_demo /dev/video13 /tmp/test.h264 \
    /tmp/WidevineTestOnlyKeybox000.bin
```

Expected output includes `oemcrypto_copytosecure=0 rc_out=0x0`, a secure NV12
framebuffer/CRTC scanout setup, and `decoded 1 frame(s), secure scanout=1`
(96x96 NV12, 18432 bytes).
