# SK / TEEgris architecture (as relevant)

## What SK is

SK = Samsung **Secure Kernel**, the BL32 kernel of SecureOS /
TEEgris, running at S-EL1 with trustlets as tasks at S-EL0.
It's a full little OS (threads, signals, panic handling — strings
in its rodata tail: "Secure Kernel stack corruption detected",
"Kernel panic at addr", signal names). EL3 monitor (separate
Samsung BL31 firmware) does world transitions; NWd SMCs land
there and are forwarded to SK.

"blowfish" = SK's SPI driver (`tlSecSPI*` functions, logs
`blowfish : tlSecSPIGetMode mode 1`). NWd SMC summary
(`drivers/misc/tzdev/tzdev.h`): CONNECT=1, TELEMETRY=2,
SCHEDULE=3, SHMEM_LIST=6/7, SYSCONF=9, PANIC_DUMP=12,
CHECK_VERSION=13, MEM_REG=14, BOOT_LOG_READ=16,
PROFILER_CONTROL=17. No log-level SMC exists.

## Layering inside a trustlet

```
TA code (e.g. FINGER fp-ta.elf)
  └─ libteesl.so  TEES_* APIs (SPI, crypto, storage, RPMB...)
       └─ libtzsl.so  open/ioctl/mmap over IPC sockets
            └─ SK drivers (blowfish SPI, SRPMB proxy counterpart,
               phys driver, crypto, storage...)
                 └─ hardware
```
Siblings: libscrypto.so, libpthread.so, libmath.so,
libtee_debugsl.so. **libtzld.so** (in startup container) is
SK's TA loader/linker: hash-verifies container entries against
ACSD, maps TA + NEEDED libs, resolves UND symbols, jumps to
entry points. Our `libteesl64.so` host copy was extracted from
`startup_old.tzar` (`bin/libteesl.so`); NWd `/vendor/lib64`
carries only the client lib `libteecl.so` (TEEC_* API).

`dev://` nodes are SK IPC endpoints opened via libtzsl:
`dev://spi` (blowfish), `dev://crypto`, `dev://rpmb`,
`dev://storage`, `dev://smc`, `dev://tzasc`, `phys://`
(bare phys-mmap service used by FINGER/eseDrv/etc for MMIO).

## SRPMB (working)

NWd in-kernel service (`drivers/scsi/scsi_srpmb-teegris.c`,
bootloader tree): registers WSM+IRQ via
`SMC_SRPMB_WSM (0x82003811)` at probe (also clk_prepare_enable
of USI00 pclk/ipclk — the "clock hold" our bringup relies on),
listens on `rpmb_socket`, proxies SECURITY PROTOCOL IN/OUT to
UFS RPMB wlun (found by polling `scsi_device_lookup` for
0xC144). ACSD DB loads clean. Its clk holds are the reason
USI00 gates show framework enable counts; raw gate clears
still take effect in hardware terms.

## Secure log tap

`TZDEV_SMC_BOOT_LOG_READ` (boot log read SMC): kernel allocates
log pages, SK fills them, printed as `SW>` lines in dmesg
(`tz_iw_boot_log.c`, PG_CNT=8). All quoted SW evidence comes
through this.

## What we have of SK from flash (boot LUN sdb, 4 MB)

Plaintext:
- S-Boot binary (~0xb6000–0x1b5000; vector table at 0xb6800;
  rodata contains "Secure Payload" loader, EFUSE, spi_csmc_hdr)
- Both CSMC packages (generic + FP_CSMC — see 04)
- startup_loader ELF (~0x2d8027) + container region
- SK-rodata-bearing span 0x1c6378–0x2a0078: kernel exception
  strings (ESR_EL1/FAR_EL1), kallsyms-style symbols
  (_raw_spin_lock…), signal names, `dev://spi` string at
  0x29febd — but no vector table, no ADRP/ADR xrefs from
  plaintext code, binary table data at its head.

Encrypted:
- Span 0x210000–0x24ffff (~256 KB, entropy 8.0): the Secure
  Payload S-Boot loads (decrypted by BL31/S-Boot with eFuse
  keys). **No `tlSecSPI*` strings anywhere in the dump** —
  blowfish driver code/strings are in the encrypted span or
  obfuscated; not disassemblable from flash.
- Other LUNs: sdc empty, sdd empty, sde = PIT.

## EL3 legacy SMCs tested

- `SMC_SRPMB_WSM` (above) — works.
- `SMC_CMD_REG (-101)` SFR R/W (abox_gic.c pattern for ABOX's
  private GIC): EL3 returns −1 for SW_CONF/GICD/USI/gpp0
  addresses (allowlist excludes them). Encoding verified from
  vendor `arch/arm64/kernel/exynos-smc.S` (`smc #0`, x0=cmd,
  x1=class|(addr>>2)); both sign/zero-extended w0 tried.
- `MC_FC_FP_PM_RESUME/CS_SET/SUSPEND` (NWd etspi driver):
  suspend/resume-cycle only, compiled out under
  CONFIG_TZDEV=y (stock). Not boot-relevant.
