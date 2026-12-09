# S5K3J1 front camera subdev

Minimal V4L2 subdev for the Samsung S5K3J1 front camera (10 MP, 4-lane MIPI
CSI-2, RAW10) on the S10e.

The driver:

- powers the sensor through the four S2MPB02 rails, the reset GPIO and an
  optional MCLK;
- reads the 16-bit chip-ID register `0x0002` and requires `0xA101`;
- registers a source pad with the vendor's default mode
  (3648x2736, `MEDIA_BUS_FMT_SGRBG10_1X10`);
- exposes `chip_id` and `power_state` sysfs attributes for bring-up.

Streaming is a no-op for now: the FIMC-IS/CSIS receiver and the sensor mode
tables will be added with the capture stack.

## Device tree

```dts
&hsi2c_cam2 {
	s5k3j1: sensor@10 {
		compatible = "samsung,s5k3j1";
		reg = <0x10>;
		reset-gpios = <&gpg2 5 GPIO_ACTIVE_HIGH>;
		clocks = <&cmu_top CLK_DOUT_CMU_CIS_CLK1>;
		clock-names = "mclk";
		vddaf-supply = <&s2mpb02_ldo16>;
		vdda-supply = <&s2mpb02_ldo13>;
		vddio-supply = <&s2mpb02_ldo6>;
		vddd-supply = <&s2mpb02_ldo5>;
		status = "okay";

		port {
			s5k3j1_ep: endpoint {
				clock-lanes = <0>;
				data-lanes = <1 2 3 4>;
				link-frequencies = /bits/ 64 <1807000000>;
			};
		};
	};
};
```

The S2MPB02 rails are described in the board DT and are currently
`regulator-always-on` for the probe.  The board no longer has the `cam-rst`
LED; the driver owns `gpg2-5` through `reset-gpios`.

The MCLK on this board is `&cmu_top CLK_DOUT_CMU_CIS_CLK1`, which the mainline
CMU_TOP driver already leaves running at 26 MHz.  The driver enables it with
the rails; no separate CIS clock driver is needed.

## Kernel config

The V4L2 core must be built into the kernel:

```text
CONFIG_MEDIA_SUPPORT=y
CONFIG_VIDEO_DEV=y
CONFIG_V4L2_FWNODE=y
CONFIG_V4L2_ASYNC=y
```

After switching the core from modules to built-in, `Module.symvers` can still
be stale, so build the module with `KBUILD_MODPOST_WARN=1`; the running kernel
exports the V4L2 symbols and resolves them at insmod time.  The module also
uses `-fno-stack-protector` because this kernel has per-task stack protection
and does not export the global canary.

## Build and load

```sh
make -C .bootloader/linux-exynos9820 ARCH=arm64 \
     CROSS_COMPILE=aarch64-none-linux-gnu- KBUILD_MODPOST_WARN=1 \
     M=$PWD/global/drivers/media/i2c/s5k3j1 modules
install -D -m 0644 global/drivers/media/i2c/s5k3j1/s5k3j1.ko \
     .bootloader/alpine-root/lib/modules/s5k3j1.ko
insmod /lib/modules/s5k3j1.ko
```

Then:

```sh
echo 1 > /sys/bus/i2c/devices/5-0010/power_state
cat /sys/bus/i2c/devices/5-0010/chip_id   # 0xa101
```
