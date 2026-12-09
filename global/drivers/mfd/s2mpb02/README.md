# S2MPB02 camera PMIC

A small out-of-tree MFD/regulator driver for the Samsung S2MPB02 camera PMIC
on the S10e.  The chip is on the camera-PMIC bus `hsi2c24` at I2C address
`0x59`; it supplies the front-camera rails.

The driver registers all 18 LDOs, BUCK1, BUCK2 and the back-bias converter
with the standard regulator framework.  Only the rails described in the
board's `regulators` node are registered, so a board can expose just the
outputs it uses.

## Device tree

```dts
&hsi2c24 {
	s2mpb02: pmic@59 {
		compatible = "samsung,s2mpb02";
		reg = <0x59>;

		regulators {
			s2mpb02_buck2: s2mpb02-buck2 {
				regulator-name = "VDD_EXT_1P3_PB02";
				regulator-min-microvolt = <1300000>;
				regulator-max-microvolt = <1300000>;
				regulator-boot-on;
				regulator-always-on;
			};

			s2mpb02_ldo5: s2mpb02-ldo5 {
				regulator-name = "VDDD_1.05V_VT";
				regulator-min-microvolt = <1050000>;
				regulator-max-microvolt = <1050000>;
				regulator-boot-on;
				regulator-always-on;
			};

			/* s2mpb02-ldo6, -ldo13, -ldo16 ... */
		};
	};
};
```

Node names must be `s2mpb02-ldoN`, `s2mpb02-buckN` or `s2mpb02-bb`; the
driver uses them to match the regulators.

## Build and load

```sh
make -C .bootloader/linux-exynos9820 ARCH=arm64 \
     CROSS_COMPILE=aarch64-none-linux-gnu- \
     M=$PWD/global/drivers/mfd/s2mpb02 modules
install -D -m 0644 global/drivers/mfd/s2mpb02/s2mpb02.ko \
     .bootloader/alpine-root/lib/modules/s2mpb02.ko
insmod /lib/modules/s2mpb02.ko
```

`regulator_summary` should then list the rails defined in the board DT.

## Boot hook

The S10e board overlay
(`device/samsung/beyond0lte/harness/overlay/etc/gkiw/boot.sh`) insmods the
module.  The initramfs build copies the overlay and every `.ko` under
`global/` into the image, so a normal boot has the camera rails enabled
before userspace starts the camera probe.
