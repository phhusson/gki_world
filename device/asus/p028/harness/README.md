# Asus ZenPad 10 (P028 / Z301M) second-stage harness

Board data for the gki_world development bootloader on the Asus ZenPad 10
(`P028` / `Z301M`, MediaTek MT8163).  The mechanism is shared; see
[`global/harness/2ndstage/README.md`](../../../../global/harness/2ndstage/README.md).

## Boot flow (via `mtkclient` preloader)

Unlike LK-chainloaded MTK ports, this second stage boots directly from the
MT8163 preloader via `mtkclient` (`plstage`), bypassing both ATF (`tee1`) and
stock LK:

1. Preloader initialises DDR (`0x40000000`), PMIC MT6323 / PWRAP, VUSB33,
   USB clocks, UART0 (`0x11002000`, 921600 8N1) and the 13 MHz MCUCFG generic
   timer (`0x10200670 = 0x201`).
2. `mtkclient` uploads `gkiw-2ndstage-p028-plstage.bin` to `0x40001000` via
   `usbdl_send_da` and jumps to `0x40001000` in **AArch32 Secure SVC** mode.
3. The 4 KiB ARM32 trampoline at `0x40001000` writes `0x40002000` into MCUCFG
   `MP0_MISC_CONFIG_BOOT_ADDR` (`0x10200038`) and sets `RMR.AA64 | RMR.RR`,
   warm-resetting CPU0 into **AArch64 EL3** at `0x40002000` (identical to the
   stock preloader's `jumparch64` routine).
4. U-Boot starts at EL3, sets `CNTFRQ_EL0 = 13 MHz`, re-enables Cortex-A53
   `CPUECTLR_EL1.SMPEN`, configures GICv2 (`0x10221000` / `0x10222000`) for
   Non-Secure Group 1 interrupts, arms TOPRGU (`0x10007000`, 15.984 s),
   relocates to the top of the 512 MiB floor (`~0x5ff00000`), drops Preloader's
   USB-CDC session (`MUSB_POWER_SOFTCONN = 0` for 150 ms), recovers U2PHY at
   `0x11210800`, and enumerates as USB Fastboot (`0e8d:201c`).
5. `fastboot boot boot.img` flushes/invalidates the fastboot buffer, re-arms
   TOPRGU, and drops from EL3 to **Non-Secure EL2** to enter Linux.

## Memory map

| Region | Address | Notes |
|--------|---------|-------|
| ARM32->AArch64 trampoline | `0x40001000..0x40002000` | Preloader `pl_payload_addr` |
| U-Boot initial load | `0x40002000..~0x400b0000` | Relocates to top of 512 MiB floor |
| Fastboot download buffer | `0x50000000..0x58000000` | 128 MiB |
| Linux pstore / ramoops | `0x5c000000..0x5c100000` | 1 MiB, `no-map` in Linux DT |
| 2ndstage console log | `0x5c100000..0x5c120000` | 128 KiB, two 64 KiB slots |
| U-Boot relocated / stack | `~0x5ee00000..0x60000000` | Top of 512 MiB floor |

## Build

```sh
global/harness/2ndstage/scripts/build.sh \
    --soc device/asus/p028/harness/2ndstage.conf

device/asus/p028/harness/mkplstage.sh \
    .bootloader/build-p028/u-boot-dtb.bin \
    .bootloader/build-p028/gkiw-2ndstage-p028-plstage.bin
```

## Boot via `mtkclient`

If the stock preloader has DA signature verification disabled (or is already
running a security-patched preloader):

```sh
python3 mtk.py plstage --pl=gkiw-2ndstage-p028-plstage.bin
```

If the stock preloader enforces DA verification (DAA/SBC), first boot the
device's `preloader.bin` through BROM so `mtkclient` patches DA validation,
then upload the 2ndstage payload to the running preloader:

```sh
python3 mtk.py plstage --preloader=preloader.bin
python3 mtk.py plstage --pl=gkiw-2ndstage-p028-plstage.bin
```

Once the device disconnects from Preloader VCOM (`0e8d:2000`) and enumerates as
Fastboot (`0e8d:201c`):

```sh
fastboot devices
global/harness/2ndstage/host/gkiw-fastboot boot boot.img
global/harness/2ndstage/host/gkiw-fastboot pstore \
    --addr 0x5c000000 --size 0x100000 -o pstore.bin
global/harness/2ndstage/host/gkiw-fastboot log \
    --addr 0x5c100000 --size 0x20000
```
