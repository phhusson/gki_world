# MSM8998 Linux CPU frequency scaling

The MSM8998 CPU clusters are driven by the OSM (Operational State Machine)
and the CPR-Hardened (CPRh) power controller, not by a simple mux like the
older MSM8916.  Mainline v7.3.6 has neither the CPR3/CPRh driver nor the
OSM programming, so the Pro1 previously stayed at whatever frequency the
bootloader picked.

This layer carries the porthole MSM8998 cpufreq series, rebased to the
newest release target (`v7.3.6`):

| Patch | What it adds |
|-------|--------------|
| `0001-pmdomain-qcom-cpr3h.patch` | CPR v3/v4/CPRh genpd driver and the QFPROM calibration parsing |
| `0002-cpufreq-qcom-hw-osm.patch` | CPRh-aware OSM programming in `qcom-cpufreq-hw`, plus removing MSM8998 from the `cpufreq-dt` allowlist |
| `0003-arm64-dts-qcom-msm8998-cpufreq.patch` | QFPROM cells, `apc_cprh`, `cpufreq_hw`, silver/gold OPP tables, and the vendor-derived `opp-microwatt` values |

The CPU OPPs carry `required-opps` (CPR corners) rather than raw clock
rates; the OSM solves the frequency for the requested corner.  The
`opp-microwatt` values give the energy model the per-OPP power it needs,
so EAS and schedutil place work on the two clusters instead of treating
them as interchangeable.

Build with the device layer:

```sh
device/fxtec/pro1/linux/build-linux.sh
```

The script applies these patches to a pristine `v7.3.6` checkout, merges
`soc/qcom/msm8998/linux/config.fragment` and the device fragment, and
builds `Image` plus `qcom/msm8998-fxtec-pro1.dtb`.

Expected runtime interface:

```text
/sys/devices/system/cpu/cpufreq/policy0/scaling_driver     qcom-cpufreq-hw
/sys/devices/system/cpu/cpufreq/policy0/scaling_governor   schedutil
/sys/kernel/debug/energy_model/cpu0
/sys/kernel/debug/energy_model/cpu4
```

Runtime validation on the Pro1 is still pending; the second stage and the
battery/charger path are validated separately in the U-Boot harness.
