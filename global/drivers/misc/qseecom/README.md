# qseecom out-of-tree driver

`qseecom.c` is a standalone `miscdevice` module exposing `/dev/qseecom`
(`GET_VERSION`, `APP_GET_ID`, `APP_LOAD`, `APP_SEND`, `APP_SEND_SHM`,
`APP_SEND_SHM_WL`, `LISTENER_REG/RECV/RESP`, `APP_SEND_DEC_CENC_TZ`, and
`APP_SEND_COPY_BUF_TZ`).

It relies on the in-kernel `qcom_scm` QSEECom transport helpers and on the
exported `fpc1020_tee_clk_enable()/fpc1020_tee_clk_disable()` hooks from the
in-tree FPC1020 helper.

Build against a kernel tree with the OLSON patches applied:

```sh
make -C /path/to/kernel ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
    M=/home/phh/Git/gki_world/global/drivers/misc/qseecom modules
```

Load with `insmod qseecom.ko`. The OLSON `linux/build-linux.sh` builds it and
includes it in the initramfs; `linux/boot.sh` loads it at boot.
