# Exynos9820 CSIS bring-up

The first capture-stack step: power CSIS0 through `PD_ISPPRE`, read its
version register, and register a V4L2 subdev with a sink pad (from the
S5K3J1) and a source pad (to the future WDMA/ISP path).

Verified on the S10e:

```text
exynos-csis 17030000.csi: CSIS version 0x05020000 (v5.2.0)
```

The D-PHY and the VCDMA/DMAOUT capture path are not implemented yet;
`s_stream` is a no-op and the driver keeps ISPPRE/clocks on from probe.

## Vendor references

- `fimc-is2/sensor/csi2/fimc-is-hw-csi-v5_2.{c,h}`: CSIS v5.2 registers,
  version fields, D-PHY and VCDMA/DMAOUT programming.
- `fimc-is-device-csi.c`: power/PHY/V4L2 glue.
- `flexpmu_cal_local_exynos9820.h`: `isppre_on/off/save` sequences and the
  QCH save/restore list.

## Power

`PD_ISPPRE` is at `0x15862500` (bit 0).  The vendor CAL-IF also calls an EL3
TZPC restore (`SMC_CMD_PREAPRE_PD_ONOFF`, `need_smc = 0x17010204`); that SMC
**hangs** on this mainline setup because the ACPM/secure firmware is not
running.  The bootloader leaves the TZPC open, so the plain PMU power bit is
enough.  The board DT exposes `pd_isppre` without `need_smc`, and the driver
keeps the domain on (the vendor power-off also needs the QCH save/restore
sequence).

## Kernel config

The V4L2 core is built in, as for the `s5k3j1` subdev:

```text
CONFIG_MEDIA_SUPPORT=y
CONFIG_VIDEO_DEV=y
CONFIG_V4L2_FWNODE=y
CONFIG_V4L2_ASYNC=y
```

The module links against those built-in symbols; build it with
`KBUILD_MODPOST_WARN=1` if `Module.symvers` is stale.

## Device tree

```dts
&soc {
	pd_isppre: power-domain@15862500 {
		compatible = "samsung,exynos9820-pd";
		reg = <0x15862500 0x20>;
		#power-domain-cells = <0>;
		label = "ISPPRE";
	};

	csis0: csi@17030000 {
		compatible = "samsung,exynos9820-csis";
		reg = <0x17030000 0x1000>, <0x19160b00 0x500>;
		reg-names = "csi", "phy";
		interrupts = <GIC_SPI 309 IRQ_TYPE_LEVEL_HIGH>;
		interrupt-names = "csi";
		clocks = <&cmu_top CLK_GOUT_CMU_ISPPRE_BUS>,
			 <&cmu_top CLK_DOUT_CMU_CIS_CLK1>;
		clock-names = "bus", "cis";
		power-domains = <&pd_isppre>;
		status = "okay";

		port {
			csis0_ep: endpoint {
				remote-endpoint = <&s5k3j1_ep>;
				clock-lanes = <0>;
				data-lanes = <1 2 3 4>;
			};
		};
	};
};
```

## Build

```sh
make -C .bootloader/linux-exynos9820 ARCH=arm64 \
     CROSS_COMPILE=aarch64-none-linux-gnu- KBUILD_MODPOST_WARN=1 \
     M=$PWD/global/drivers/media/platform/exynos-csis modules
```

The board boot hook (`harness/overlay/etc/gkiw/boot.sh`) loads the module.
