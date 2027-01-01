# fbx7hd SVP userspace test tools

Minimal test tools used to verify QSEECom TA loading, Widevine OEMCrypto
`copy_buf_tzmem`, Venus 3xx secure decode, and live secure NV12 HDMI scanout
via `secure-display-cb` (`<&mmss_smmu 1>`, `vmid=10`).

## Build

Requires `wv_driver.h` from `oss_wv`:

```sh
aarch64-linux-gnu-gcc -O2 -Wall tee_load.c -o tee_load
aarch64-linux-gnu-gcc -O2 -Wall -I/path/to/oss_wv/include -I/path/to/oss_wv/src \
  svp_copy_demo_fbx.c qcom_wv_fbx.c -o svp_copy_demo_fbx -ldl -lpthread
aarch64-linux-gnu-gcc -O2 -Wall -I/path/to/oss_wv/include -I/path/to/oss_wv/src \
  svp_copy_demo_live.c qcom_wv_fbx.c -o svp_copy_demo_live -ldl -lpthread
```

## Run on board

1. Pack `cmnlib64` and `widevine` from `signed_freebox/` using `soc/qcom/qsee-pack.c`:
   - `cmnlib64.mdt`: `mdt_len=13896`
   - `widevine.mdt`: `mdt_len=7120`
2. Load `qseecom.ko` and start `qcom-supplicant` on `/dev/teepriv0`.
3. Load the TAs and run the one-time `wrap_keybox`/`install_keybox` init quirk:
   ```sh
   head -c 128 /dev/zero >/tmp/dummy-keybox.bin
   ./tee_load /tmp/qp-cmnlib64.qsee 13896
   ./tee_load /tmp/qp-widevine.qsee 7120
   ./svp_copy_demo_fbx /dev/video0 /root/test.h264 /tmp/dummy-keybox.bin
   ```
4. Decode and scan out live over HDMI (supports `64x64` clamped to `512x512` and `3840x2176` -> `3840x2160`):
   ```sh
   ./svp_copy_demo_live /dev/video0 /root/test.h264 /tmp/dummy-keybox.bin
   ./svp_copy_demo_live /dev/video0 /root/smpte4k60.h264 /tmp/dummy-keybox.bin
   ```
