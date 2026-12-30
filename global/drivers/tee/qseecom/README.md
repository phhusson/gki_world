# qseecom out-of-tree TEE driver

`qseecom.c` is a standalone Linux TEE driver exposing `/dev/tee0` as the client
device and `/dev/teepriv0` as the privileged supplicant device through the
mainline TEE subsystem (`tee_device_alloc()` / `tee_driver_ops`).  It wraps the
in-kernel `qcom_scm` QSEECom transport helpers and uses the exported
`fpc1020_tee_clk_enable()/fpc1020_tee_clk_disable()` hooks from the in-tree
FPC1020 helper around calls that need the QUP clock.

## Userspace API

All communication uses standard `/dev/tee0` ioctls:

- `TEE_IOC_OPEN_SESSION` with UUID `QSEECOM-TEE-0001`:
  - `param[0]` (`UBUF_INPUT`): TA image or NUL-terminated app name.
  - `param[1]` (`VALUE_INPUT`): MDT length for a TA image, or `0` to look up an
    already-loaded app by name.
  - `param[2]` (`VALUE_OUTPUT`): returned QSEECom app ID.
- `TEE_IOC_INVOKE` with the session ID:
  - `func` is the raw 32-bit TA command ID.
  - `param[0]` `UBUF_INPUT` is the request buffer; `param[1]` `UBUF_OUTPUT` is
    the response buffer.
  - Private function `0xffff0001` invokes the DecryptCENC secure-memory helper
    and `0xffff0002` invokes the OEMCrypto `CopyBuffer` secure-output helper;
    `param[0]` is a `UBUF_INOUT` pointer to the corresponding `qcom_scm` struct.
  - Private function `0xffff0003` invokes the legacy SHM send helper (struct
    with `shm_len/shm_ptr/req_len/rsp_len/rsp_ptr`), and `0xffff0004` invokes
    the whitelist SHM send helper (same plus `sglist_ptr/sglist_len`).  The
    session's app ID is used, overriding the struct's `app_id` field.  The
    non-whitelist SHM helper sends the FPC/keymaster request header
    `{shm_size, shm_phys}` with the shared data staged at `0x9f400000`.
  - Private function `0xffff0005` returns the QSEECom version in
    `param[0].u.value.a` (`VALUE_OUTPUT`).
- `TEE_IOC_SUPPL_RECV` / `TEE_IOC_SUPPL_SEND` on `/dev/teepriv0` bridge QSEECom
  listener callbacks (SFS, RPMB and GPFS) to a userspace supplicant (for OLSON
  playback this is the standalone `qcom_supplicant.c` and `qcom_supplicant.mk`
  in this directory):
  - `func` in the recv argument is the listener ID (`0x000a`, `0x2000` or
    `0x7000`).
  - A single `UBUF_OUTPUT` parameter carries the listener shared buffer.

`/dev/qseecom` and its custom ioctl ABI are no longer provided.

## Build and load

Build against a kernel tree with
`soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch` and
the device's clock-hook patch applied (e.g. OLSON `0010`):

```sh
make -C /path/to/kernel ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=/home/phh/Git/gki_world/global/drivers/tee/qseecom modules
```

Load with `insmod qseecom.ko`.  The OLSON `linux/build-linux.sh` builds it and
includes it in the initramfs; `linux/boot.sh` loads it at boot.

The standalone userspace supplicant is built separately from the kernel module:

```sh
make -f qcom_supplicant.mk CROSS_COMPILE=aarch64-linux-musl-
```
