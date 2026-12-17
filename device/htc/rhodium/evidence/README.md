# HTC Touch Pro2 (Rhodium) — Live Linux 6.18.65 Evidence

Captured over `adb -s rhodium-4117b362 shell` from a clean (no debug beacons)
build of Linux 6.18.65 booted via headless HaRET → U-Boot 2ndstage →
`fastboot boot`:

- `uname.txt` — `Linux (none) 6.18.65-dirty #10 ... armv6l GNU/Linux`
- `cpuinfo.txt` — ARM1136EJ-S r1p2 (`0x4117b362`), pure ARMv6TEJ (`swp half thumb fastmult edsp java tls`)
- `meminfo.txt` — 225 MiB usable across dual-bank EBI1 (`0x10000000..0x16c00000` + `0x20000000..0x27e00000`)
- `iomem.txt` — System RAM regions, `ci_hdrc.0` (`0xa0800000`), and `htc-msm7k-reboot` MMIO windows
- `interrupts.txt` — `msm7k-vic` dispatching IRQ 8 (`msm7k_dgt`) and IRQ 47 (`a0800000.usb`)
- `udc.txt` — `ci_hdrc.0` ChipIdea UDC bound to USB gadget
- `dmesg.txt` — Full kernel boot log from CPU init through `gkiw-adbd` readiness
