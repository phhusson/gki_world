# Sony Xperia U (`kumquat`, ST25i) evidence

## Live stock system captures (`adb` from `ST25i`, `6.1.1.B.1.10`)

- `dmesg.txt` — stock Linux `3.0.8+` boot log (`DB8500 v2.2 [0x008500b2]`,
  `PRCMU firmware: U8500, version 3.63.5`, `AB8500 rev. 3.3`, `ux500_wdt`,
  `musb-hdrc`, `sdi2`/`sdi4`/`sdi1`, Seiko RB443 MIPI/DSI panel, AS3676 LEDs,
  Cypress TTSP SPI touchscreen, `ram_console` at `0x1ffe0000` size `0x20000`)
- `iomem.txt` — confirmed physical memory map:
  - `0x00000000..0x05ffffff` System RAM (96 MiB)
  - `0x06000000..0x06efffff` `db8500-trace-area`
  - `0x08000000..0x09ffffff` System RAM (32 MiB)
  - `0x0e800000..0x1fefffff` System RAM (279 MiB)
  - `0x1ffe0000..0x1fffffff` `ram_console` (128 KiB)
- `cpuinfo.txt`, `interrupts.txt`, `partitions.txt`, `getprop.txt`

## Offline artifacts

Evidence collected from local offline artifacts prior to live device bringup:

- **Device identity** (from `TheBrainsRom_ALL.zip` `system/build.prop`):
  - `ro.product.model=ST25i`, `ro.semc.product.name=XPERIA U`,
    `ro.product.device=ST25i`, `ro.product.board=montblanc`,
    `ro.board.platform=montblanc`
  - `ro.semc.product.user_storage=emmc_only` (no microSD slot)
  - `ro.semc.batt.capacity=1290`
- **Sony S1Boot ELF32 boot image contract** (verified from
  `kernel_go_b54_autoroot.elf`, Rio Grande U8500):
  - ELF32 little-endian, `EI_OSABI=0x61` (ARM), `ET_EXEC`, `EM_ARM`,
    `e_entry=0x00008000`, header padded to `0x1000`
  - `PH[0]`: `PT_LOAD` kernel at `0x00008000` (`p_flags=0x0`)
  - `PH[1]`: `PT_LOAD` ramdisk at `0x01000000` (`p_flags=0x80000000`)
  - `PH[2]`: `PT_NOTE` cmdline at `0x0` (`p_flags=0x20000000`)
  - Stock Rio Grande 512 MiB memory map from cmdline:
    `mem=96M@0 mem_mtrace=15M@96M mem_mshared=1M@111M mem_modem=16M@112M mem=32M@128M mem_issw=1M@160M hwmem=71M@161M mem=280M@232M`
- **Vendor kernel reference** (`android_kernel_xperiago`, branch `ics`, commit
  `70e187af`):
  - `arch/arm/configs/riogrande_kumquat_defconfig` (`CONFIG_UX500_SOC_DB8500`,
    `CONFIG_MACH_U8500_KUMQUAT`, `CONFIG_UX500_CONSOLE_UART_GPIO_PIN=18`,
    `CONFIG_SERIAL_AMBA_PL011`, `CONFIG_USB_MUSB_UX500`, `CONFIG_AB8500_USB`)
  - `arch/arm/mach-ux500/board-rio-grande.c` (`CRASH_LOGS_START=0x1FF00000`,
    `KEXEC_HARDBOOT_START=0x1FE00000`, `.boot_params=0x00000100`)
  - `arch/arm/mach-ux500/include/mach/db8500-regs.h`, `prcc.h`, `clock-db8500.c`,
    `cpu.c` (`U8500_BB_UID_BASE=0x80151fc0`), `reboot_reasons.h`
    (`SW_RESET_BOOTLOADER=0x5500`, `SW_RESET_NORMAL=0x5501`)
  - `drivers/mfd/db8500-prcmu.c`, `dbx500-prcmu-regs.h`,
    `drivers/watchdog/ux500_wdt.c` (PRCMU mailbox 4 A9 watchdog &
    `PRCM_APE_SOFTRST=0x228`)
