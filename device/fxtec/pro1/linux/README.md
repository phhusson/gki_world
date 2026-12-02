# F(x)tec Pro1 Linux

This layer supplies the board opt-in for the MSM8998 CPRh/OSM CPU DVFS
support in `soc/qcom/msm8998/linux/` and a development config fragment.

The mainline `msm8998-fxtec-pro1.dts` already describes the CPUs, PMICs,
UART and USB.  The device patch only turns on the SoC's `apc_cprh` and
`cpufreq_hw` nodes:

```dts
&apc_cprh {
	status = "okay";
};

&cpufreq_hw {
	status = "okay";
};
```

The Pro1 ABL leaves the OSM unprogrammed and does not write-protect it, so
the kernel can own CPU DVFS.

## Build

```sh
device/fxtec/pro1/linux/build-linux.sh
# -> .bootloader/build-msm8998-linux/Image
#    .bootloader/build-msm8998-linux/msm8998-fxtec-pro1.dtb
```

The script expects the `v7.3.6` kernel checkout under `.kernel/v7.3.6`
(or `KERNEL=/path/to/linux`).  It applies the SoC cpufreq series and the
device patch idempotently, merges the config fragments, and builds the
image and DTB.

## Expected result

```text
/sys/devices/system/cpu/cpufreq/policy0/scaling_driver     qcom-cpufreq-hw
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor   schedutil
/sys/devices/system/cpu/cpufreq/policy0/scaling_available_frequencies
     300000 364800 441600 518400 ... 2361600
/sys/kernel/debug/energy_model/cpu0
/sys/kernel/debug/energy_model/cpu4
```

The boot image/initramfs for a full Pro1 Linux boot is not wired into this
script yet; it builds the kernel and DTB that a Pro1 boot image needs.
