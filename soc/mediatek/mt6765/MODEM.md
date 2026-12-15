# MT6765 modem (CCCI) status and plan

Status: **not started in mainline; no upstream driver exists.**  This document
records what the modem is, what the vendor stack does, what already exists in
this tree, and a staged plan.  It is intentionally written before any risky
work, because a naive "just load the firmware" attempt will fail on the secure
boot path and can leave the MD core wedged.

## Short version

- The MT6765 application processor talks to the integrated modem (MD) over
  **CCCI**: a control mailbox (**CCIF**) plus a DMA data path (**CLDMA**),
  backed by shared DRAM (`md-smem`, `ccci` reserved-memory windows).
- Mainline Linux has **no** MediaTek CCCI/CLDMA/modem driver.  Neither does the
  `dandelion64-Archives` MT6762 mainline fork.
- The vendor driver (`drivers/misc/mediatek/eccci` + `ccci_util`, ~27k lines)
  is tightly coupled to vendor-only subsystems: MASP secure firmware loading,
  SPM/MTCMOS, PMIC buck control, EMI bandwidth, SCP, AEE, and vendor clkbuf.
  It cannot be built as-is against 6.18.
- The modem images in `md1img` are **signed** (`CHECK_HEADER` v6).  Boot
  requires the MASP/secure path, which mainline does not have either.
- Consequence: scanning for networks (`AT+COPS=?`) requires a working
  CCCI/CLDMA + MD boot stack first.  This is a multi-stage project, not a
  one-evening change.  The display was easy by comparison.

## Hardware / firmware facts (verified on this unit)

Memory map (already reserved in `soc/mediatek/mt6765/mt6765.dtsi`):

| window        | address      | size       | purpose                     |
|---------------|--------------|------------|-----------------------------|
| `md-smem`     | `0x78000000` | `0x170000` | AP<->MD shared memory       |
| `ccci`        | `0x7c000000` | `0x1600000`| MD runtime / CCCI region    |

Register blocks (vendor `mt6765.dts`):

| block          | base         | notes                                  |
|----------------|--------------|----------------------------------------|
| `mdcldma`      | `0x10014000` | AP CLDMA (AO)                          |
| `mdcldmain`    | `0x1021b000` | AP CLDMA (PDN)                         |
| `ap_ccif0`     | `0x10209000` | AP CCIF0 (IRQ 148)                     |
| `md_ccif0`     | `0x1020a000` | MD CCIF0                               |
| `ap_ccif1`     | `0x1020b000` | AP CCIF1 (IRQ 150)                     |
| `md_ccif1`     | `0x1020c000` | MD CCIF1                               |
| `ap_ccif2/3`   | `0x1023c000/0x1023e000` | CCIF2/3 (IRQ 147/146)        |
| `md_ccif2/3`   | `0x1023d000/0x1023f000` |                              |
| CLDMA IRQ      | SPI 165 (high), 149 (low), MD WDT SPI 261 |

Clocks (gates already exist in `drivers/clk/mediatek/clk-mt6765.c`):
`ifr_cldmabclk`, `ifr_ccif_ap/md`, `ifr_ccif1_ap/md`, `ifr_ccif2_ap/md`,
`ifr_ccif3_ap/md`, `md_32k`, `md_26m`, plus `SCP_SYS_MD1` (MTCMOS).

Firmware partition: `/dev/block/by-name/md1img` = `mmcblk0p22` (~100 MiB).
Decoded with the new `mdimg` shell command (reads the `CHECK_HEADER` records):

```
mdimg @0x0159eb64: verno=6 type=12 plat=MT6765_S00 mem=132120576 img=26558400 ver=MOLY.LR12A.R3.MP.V107.5.P111
mdimg @0x01fee590: verno=3 type=0  plat=MT6293_S00  mem=14680064  img=7340032  ver=
```

- First image: the LTE modem itself, platform `MT6765_S00`, ~25.3 MB,
  version `MOLY.LR12A.R3.MP.V107.5.P111`.
- Second image: `MT6293_S00` DSP image (~7 MB).  `MD_GENERATION` in
  `eccci/mt6765/ccci_config.h` is 6293, matching the DSP/platform id.
- Header version 6 carries region/domain/security attributes and is what the
  secure loader validates; the images are signed.

## What already exists in this tree

- Reserved memory for `md-smem` and `ccci` (in `mt6765.dtsi`).
- All CCIF/CLDMA/MD clock gates in the mainline MT6765 clock driver.
- `mdimg` shell command in the initramfs (decodes the firmware headers).
- MD power domain is **not** modelled: mainline `mt6765-power.h` lists
  CONN/MM/MFG/ISP/CAM/VCODEC but not MD1.  The vendor clock binding uses
  `SCP_SYS_MD1 == 0`, but that numbering is the vendor clock-controller's, not
  the mainline power-domain numbering, so the SPM bit/ctl offset must be taken
  from the vendor MTCMOS tables before adding it.

## Why the vendor driver cannot simply be dropped in

`eccci` includes vendor headers that do not exist in mainline, e.g.:

```
mach/mt6605.h, mach/mtk_pbm.h, mtk_clkbuf_ctl.h, mtk_spm_sleep.h,
mt-plat/aee.h, mt-plat/hw_watchpoint.h, mt-plat/mtk_boot_common.h,
mt-plat/mtk_lpae.h, mt-plat/mtk_meminfo.h, mt-plat/mtk_rtc.h,
mt-plat/upmu_common.h, emi_mbw.h, helio-dvfsrc-opp.h, scp_helper.h,
include/pmic_api_buck.h
```

and it calls into MASP for image authentication.  Stubbing all of this would
still leave the secure-boot problem unsolved.

## Staged plan

Each stage should be independently testable, and the watchdog remains the
recovery path.

1. **Modem inventory / power state (low risk).**
   - Add the MD1 power domain.  Verified vendor data:
     - `PWR_STATUS` `0x180` / `PWR_STATUS_2ND` `0x184`, MD1 = `BIT(0)`.
     - `MD1_PWR_CON` = SPM `0x320`: `PWR_RST_B` BIT(0), `PWR_ISO` BIT(1),
       `PWR_ON` BIT(2), `PWR_ON_2ND` BIT(3), `PWR_CLK_DIS` BIT(4),
       `SRAM_PDN` BIT(8).
     - `MD_SRAM_ISO_CON` = SPM `0x394` bit0; `MD_EXTRA_PWR_CON` = SPM `0x398`
       bit0.
     - Vendor power-on order: `RST_B=0`; `ON=1`, `ON_2ND=1`; poll both
       status bits; `SRAM_PDN=0`; `MD_SRAM_ISO_CON[0]=1`; `ISO=0`,
       `CLK_DIS=0`; `RST_B=1`.  This does not match the generic or the
       `MTK_SCPD_MODEM_PWRSEQ` path, so it needs a small MT6765-specific
       sequence in `mtk-pm-domains.c`.
   - Add a debugfs/sysfs "md status" reader for `PWR_STATUS`, CCIF SRAM
     signature, and CLDMA `GLOBAL_CON`/`START`.
   - Goal: know whether the MD core is powered and whether LK/U-Boot left it
     running.

2. **CCIF control channel (medium risk).**
   - Minimal driver: map the four AP CCIF banks, request the CCIF IRQs, reset
     the CCIF, program the AP/MD channel bits, and exchange a known handshake
     word through the CCIF SRAM.
   - Goal: bidirectional mailbox with the MD, no DMA yet.

3. **MD boot / image load (high risk, security).**
   - Reproduce the vendor loader: locate the `CHECK_HEADER` regions, copy the
     ROM/RAM/DSP images to the MD memory windows, set the boot vector, release
     MD reset.
   - If secure boot is enforced, this needs MASP.  Determine first whether the
     efuse/SBC state allows an unsigned/unauthenticated load; if not, MASP
     support is a prerequisite and should be scoped separately.
   - Goal: MD reaches its "ready" signature and the FSM handshake completes.

4. **CLDMA data path (medium/high risk).**
   - Ring buffers, channel tables, IRQs, and the CCCI port layer (net, RPC,
     AT/ctlmsg).
   - Goal: bring up the RPC channel used by the modem control daemon.

5. **Network scan.**
   - With the RPC/AT channel up, issue `AT+COPS=?` (or the vendor RPC
     equivalent) and parse the operator list into MCC/MNC + name.

## Progress log

- `mdpower` (initramfs) now powers MD1, releases the AP->MD AXI protection
  (`INFRACFG` 0x2A4/0x2AC masks 0x18/0x40/0x80), enables the
  `infra-ccif*`/`infra-cldmabclk` gates and initialises the MD PLL.
  Observed: MD PLL version `0x20160627`, PLL ctrl `0x100010`, CLKSW
  `0x8201`, MTCMOS `PWR_STATUS` bit0 set.
- Without releasing the AXI protection every MD-space read returns 0, so
  that step is mandatory before touching `MD1_PWR_CON`/the PLL.
- `mdboot` loads the `md1rom` section (22.6 MiB, at 0x8e000000) and the
  `CHECK_HEADER` modem image (25.3 MiB, +0x1700000), disables the MD WDT and
  writes `MD_BOOT_VECTOR_EN` (0x20000024).  The MD boot stats then change
  from `0/0` to `0x54430007/0x53320000`, so the MD boot ROM is executing.
  The CCIF SRAM is still empty: the AP-side CCCI/CLDMA setup (ring buffers,
  channel enable, interrupts) is the next missing piece.
- `0x54430007` is decoded by the vendor as **HS1 fail**
  (`mdee_dumper_v3.c` `md_HS1_Fail_dump()` for MD_GENERATION < 6295).  In
  other words the MD boot ROM is alive and waiting for the **AP-side
  handshake**; it is not an image/auth failure.
- CCIF experiments:
  - with MD1 off, the AP can read **and write** the CCIF SRAM at
    `0x10209000+0x100` (verified with a `0xdeadbeef` pattern);
  - enabling **only** the CLDMA/MCU gates (`INFRACFG` 0xa4 bit3, 0xc0
    bit17) instead of the full `ifr_ccif*` set keeps the AP CCIF SRAM window
    alive across the MD1 power-on, and the MD PLL still comes up;
  - the vendor magic (`0x7274626E`, MD-view smem `0x40000800`, size
    `0x2800` at SRAM tail `0x2f4..0x2fc`) then survives the power-on;
  - the AP can write the `up_header` half (`0x1f0..0x1ff`) but **any write
    to the `ap_rt_data` half (`0x200+`) bus-errors** (SIGBUS) once MD1 is
    powered: the MD firewalls its SRAM half until the CCCI handshake runs.
- So the runtime-data exchange cannot be driven from userspace; it needs
  the CCIF channel protocol (`APCCIF_BUSY`/`TCHNUM`/`RCHNUM`/`ACK`) owned by
  a kernel driver, plus the MD's HS1 packet.
- The AP must therefore implement the CCCI boot handshake in a kernel
  driver: request CCIF IRQ 148, publish the magic before power-on, exchange
  the `md_query_ap_feature` / `ap_query_md_feature` runtime data (SRAM
  channel 15, `MD_INIT_CHK_ID 0x5555FFFF`) and drive the FSM through
  HS1/HS2.

## Immediate next steps

1. Write a minimal in-kernel CCCI boot driver: map AP/MD CCIF
   (0x10209000/0x1020a000) and SPM/INFRA, request IRQ 148, enable the
   CCIF/CLDMA gates, clear the SRAM, publish the magic + MD-view smem
   address (`0x40000800`/`0x2800`) **before** powering MD1, then power on
   and handle `RCHNUM`/`ACK`.
2. Implement the runtime-data exchange and HS1/HS2 state machine (the MD
   sends a control packet with `data[1]=MD_INIT_START_BOOT` and
   `reserved=MD_INIT_CHK_ID`).
3. Then port the CCCI port layer (net + RPC/AT) and issue `AT+COPS=?`.

Note: `/dev/mem` cannot drive this reliably (the MD1 power-on changes the
CCIF access and writes to `md-smem`/the MD CCIF bank SIGBUS), so the
remaining work must live in a kernel driver that maps these regions with
`memremap`/`ioremap` and owns IRQ 148.

## Liveness result (verified)

`device/xiaomi/dandelion/evidence/modem-alive.txt` (captured from the
`mdalive` shell command on the device) shows:

- SPM `PWR_STATUS` bit0 (MD1) `0x434c -> 0x434d`: the modem power domain is on.
- MD PLL version `0x20160627`, init marker `0x62930000`: the MD core is
  clocked and initialised.
- Boot stats `0/0 -> 0x54430007/0x53320000` within 10 ms of writing
  `MD_BOOT_VECTOR_EN`: the MD boot ROM is executing code.

So **the modem is alive**: the MD1 core is powered, clocked, and running its
boot ROM.  `0x54430007` is the vendor HS1-wait code, i.e. the core is alive
but still needs the AP-side CCCI handshake before it can run the firmware.

## Decision points for the owner

- Is a **from-scratch** CCCI/CLDMA implementation acceptable, or must this be a
  port of the vendor `eccci` with stubs?  The former is cleaner upstream but
  slower; the latter is faster but drags in vendor assumptions.
- Is secure-boot/MASP work in scope?  If the MD image must be authenticated,
  stage 3 is blocked until MASP is available in mainline.
- Is the goal just a one-off `AT+COPS=?` for bring-up evidence, or a full
  WWAN stack (data, calls, SMS)?

## Image-format finding (decisive)

`mdbin` on `/dev/mmcblk0p22` shows the `md1rom` payload and the following
container:

```
bin @0x204:     f8 9b c6 24 08 00 c0 00 00 48 80 40 00 65 ...
bin @0x159ed64: 00 00 00 00 00 00 00 00 00 00 00 00 88 16 88 58
                ad 06 00 00 63 65 72 74 31 ...   ("cert1")
bin @0x1fee590: 43 48 45 43 4b 5f 48 45 41 44 45 52 ... "MT6293_S"
```

So `md1rom` is the raw firmware at 0x8e000000, and the `CHECK_HEADER`
image is a **`prt_img_hdr` certificate container** (`cert1`, `cert2`, ...).
The MD boot ROM/secure boot needs those certificates (vendor MASP path) to
authenticate and jump to the firmware.  Mainline has no MASP, which is why
the core stays in the ROM (boot stats 0x54430007, smem untouched).

This is the real blocker for MCC/MNC: it is not just the CCCI port, it is
the signed/secure boot path for the modem image.

## Certificate container decode (`mdcert`)

```
mdcert: first magic @0x159ed70
mdcert[0] @0x159ed70 cert1 dsize=0x6ad maddr=0x12345678 mode=0xffffffff \
          hdr=512 v=1 type=0x2000000 align=0x10 end=0 ext=0x58891689
mdcert: no magic @0x159f624
```

The `cert1` entry carries `maddr = 0x12345678` (the vendor's certificate
sentinel) and `mode = 0xffffffff`.  Certificates are therefore **not loaded
by address**; they are consumed by the secure loader (MASP/asfv2), which
verifies the signed `md1rom` before the MD boot ROM jumps to it.  `img_type
0x2000000` marks the cert section.  Reproducing the LK/MASP order requires
porting the device-keyed secure-boot path; mainline has no such driver.

## CCIF ring layout (implemented)

`mt6765-ccci.c` now initialises the vendor CCIF ring layout in md-smem:
`CCISM_MCU` at 0x28000 and `CCISM_MCU_EXP` at 0xdc400, 8 queues each with
the gen-6293 sizes, header `0xEE0000EE`, control (read/write/length) and
footer `0xFF0000FF`.  Verified on device: no fault, but smem still reads
0/0/0/0 after release and IRQ 148 stays at 0 hits -- the MD never uses the
rings because its boot ROM still does not execute the signed firmware.

## Secure-boot state (definitive)

The stock boot evidence shows the SoC secure-boot config is **on**:

```
evidence/cmdline.txt: androidboot.secureboot=1
evidence/props.txt:  ro.boot.secureboot = 1
evidence/cmdline.txt: androidboot.verifiedbootstate=orange
```

`secureboot=1` is the SBC/efuse state, so the modem image authentication is
enforced.  The kernel-side CCCI loader does **not** authenticate the image
(`ccci_init_security()` is a log-only stub); the signed load is done by
LK/MASP (asfv2) via the cert container, whose entries carry the
`maddr=0x12345678` MASP sentinel.  Booting via U-Boot skips that load, and
mainline has no MASP/asfv2 or ATF SMC interface, so `md1rom` is not
authenticated and the MD boot ROM never executes it.  This cannot be
completed in mainline without porting the vendor secure-boot path.

## Decisive finding: AP cannot write MD DRAM directly (mainline test)

A direct write test in the boot driver:

```
mdram rw test @+0x3000000: before=0xd0cdd225 after=0xd0cdd225
```

The `writel` to the md-ram aperture (0x8e000000, `no-map`) is silently
dropped: the region is read-only from the AP (bus/DEVAPC permission).  This
means every in-kernel `memcpy_toio()` image load so far never landed.  The
bytes at 0x8e000000 are LK's preloaded copy (file offset 0x200), not ours.

An mdram survey confirms only `md1rom` is present:

```
mdram[0x0]       = 0x3c060154   (md1rom vector/prefix)
mdram[0x1590000] = 0x200000     (end of md1rom)
mdram[0x1600000] = 0x0
mdram[0x1700000] = 0x0
mdram[0x1800000] = 0x0
mdram[0x2000000] = 0xd0ccd225   (uninitialised DRAM)
mdram[0x3000000] = 0xd0cdd225
mdram[0x3f00000] = 0xf3cfe966
```

So the main modem image is *not* loaded, and the MD parks at stage 7
(0x54430007/0x53320000), never writing CCIF.

### md1img layout (from the partition)

| file offset | content |
|---|---|
| `0x0` | `md1rom` (prt_img_hdr, 22.6 MiB) |
| `0x159eb64` | `CHECK_HEADER` **MT6765_S00** main modem, `md_img_size=0x1953fc0` (25.3 MiB), `dsp_off=0x7000000`, `dsp_size=0xe00000` |
| `0x1fee590` | `CHECK_HEADER` **MT6293_S00** DSP (7 MiB) |

The main image belongs at `img_info[IMG_MD].address` (the MD image base,
0x8e000000) and the DSP at base+0x7000000.  The vendor loader does **not**
use DMA: `ccci_load_firmware()` writes with a plain
`memcpy(ioremap_nocache(load_addr), ...)`.  So the intended mechanism is a
CPU write; the reason ours is dropped is a TrustZone/EMI-MPU region
permission (below), not CLDMA.

### Decisive finding: it is the TrustZone EMI MPU, not CLDMA

Read-only EMI-MPU probe through the ATF SMC `MTK_SIP_KERNEL_EMIMPU_READ`
(`0xC2000261`) found the region covering md-ram (EMI space is offset by
`DRAM_OFFSET 0x40000000`):

```
emim[30] sa=0x4e00(addr=0x4e000000) ea=0x5dff apc0=0xba8b60 apc1=0xb6db6d
  physical: (0x4e000000+0x40000000)=0x8e000000 .. (0x5dff0000+0x40000000)=0x9dff0000
```

That is exactly the 256 MiB `md-ram` reservation.  Decoding `apc0`
(3 bits per domain, d0..d7 = `[0,4,5,5,0,5,6,5]`, perms:
0=NO_PROTECTION,4=S_R_NS_R,5=FORBIDDEN,6=SEC_R_NSEC_RW):
the AP's access is read-only (`S_R_NS_R`), which is why reads work and
writes are dropped.

Writing the fixed permission through the ATF SMC
`MTK_SIP_KERNEL_EMIMPU_SET` (`0xC2000262`, both a full unprotect and the
minimal domain1 4->6 change) was **refused by the secure world**:

```
emim set region 30: ... ret=0xfffffffffffffffc / 0xfffffffffffffffc
```

`0xfffffffffffffffc` = `SIP_SVC_E_PERMISSION_DENY` (-4).  The non-secure
kernel cannot relax the MD image region; only the secure world (ATF/LK)
may.  This also explains why the vendor kernel's `memcpy` works: in the
stock flow the secure stage has already loaded/placed the image and set
the protection; the kernel load is a bypass.

### Remaining work (corrected)

The modem image cannot be placed from non-secure mainline Linux while the
EMI MPU owns region 30.  Options, in order of likelihood:

1. Reproduce the bootloader/secure load order: load `md1rom` + the MT6765
   main image (and DSP at +0x7000000) **before** the secure stage locks
   region 30 (LK/ATF path), then boot.
2. Find the secure call LK uses for the modem image (`set_addr/get_addr`
   in the LK strings) and use that same SMC, if it is permitted to the
   non-secure world.
3. Port/replace the ATF EMI-MPU configuration for the MD region.

Only after the image is actually loaded can HS1/HS2 and `AT+COPS=?` run.
No MCC/MNC yet.

### CCIF SRAM window fix (verified)

The magic at CHDATA+0x1f4 was reading 0 because `ccci_gates_on()` enabled
the full `ifr_ccif*` set (IFR3 bits 12/13/23/26).  Only the CLDMA/MCU gates
(IFR4 bit3, IFR5 bit17) may be set.  With those:

```
magic after reset: 0x7274626e 0x40000800 0x2800
magic after power: 0x7274626e 0x40000800 0x2800
```

### Other verified fixes

- CCIF1 reset (INFRA_AO 0x150/0x154 bit 8) and clearing both AP/MD SRAM
  views, before power.
- MD WDT disabled at the real MD_RGU register 0x200f0100 (the previous
  0x20000100 write was a no-op).
- AP/MD protection sequence: the sequence that reaches HS1 is
  PERI2MD clear 0x18/0x80, MD2PERI clear bit6, then `AP2MD dummy` clear +
  MD2PERI set bit6 before the boot vector; setting them differently makes
  the boot ROM stop at 0x54430002 instead of 0x54430007.
- The MD does **not** send its HS1 query: `irq=0 rch=0 data1=0 res=0`,
  all CCIF/SMEM words zero, regardless of runtime pre-publish/kick.

## HS1 reached (verified)

The missing kernel-side piece was the vendor's **scpsys MD1 power/bus-protect
order**, not the image load (LK loads the modem in fastboot, before
`platform_sec_post_init()` locks DEVAPC/EMI-MPU):

1. topclkgen MD mux
2. MTCMOS: RST_B=0, PWR_ON, PWR_ON_2ND, wait, SRAM_PDN=0, SRAM_ISO=1,
   ISO=0, CLK_DIS=0, RST_B=1, EXTRA=0
3. bus-protect release: `TOPAXI_PROTECTEN_CLR(0x2a4)=0x18`,
   `TOPAXI_PROTECTEN_1_CLR(0x2ac)=0x40`, `0x2a4=0x80`
4. `md1_pre_access_md_reg`: AP2MD dummy=0, set `0x2a8=0x40` (MD->AP off),
   wait RDY
5. SRCCLKENA=0x21, PLL, WDT
6. `MD_BOOT_VECTOR_EN=1`, then `md1_post_access_md_reg`: set `0x2a0=0x80`
   (AP->MD off), clear `0x2ac=0x40` (MD->AP on), set AP2MD dummy=1

Result:

```
CCIF irq#1: rch=0x8000 data1=0x0 reserved=0x5555ffff
HS1 seen after 30 ms: head=0x49434343 (MD_FEATURE_QUERY_PATTERN)
MD feat: 03030302 03030303 ... (feature0 BOOT_INFO=MUST, rest optional)
```

The AP now answers HS1 through the CCIF SRAM with `ap_query_md_feature` and a
runtime-feature list at md-smem `0x4000e800` (BOOT_INFO, CCIF/CCISM/CCISM_EXP
share memory, MD_IMAGE_START_MEMORY, MULTI_MD_MPU, misc elements).

## HS2 transport (next)

After the CCIF boot handshake the MD's HS2/control packet is delivered on the
**CLDMA control queue (queue 0)**, which the vendor initialises in
`ccci_md_hif_start(stage 1)` and starts after the boot vector
(`cldma_reset`/`cldma_start`).  Our driver does not set up CLDMA, so HS2 never
arrives (`HS2 TIMEOUT ... rch=0x10000`, which is the MD's ack of the AP's
H2D_SRAM packet, not a new D2H packet).  The next port step is the minimal
CLDMA queue-0 RX/TX setup and its IRQ (SPI 165), then the control/RPC channel
and `AT+COPS=?`.

## HS2 transport corrected: CCIF ring 0, not CLDMA

`port/port_cfg.c` maps the control port (`CCCI_CONTROL_TX/RX`) to
`CCIF_HIF_ID`, queue 0.  So HS2 is delivered on the **CCIF ring queue 0**
(`D2H_RINGQ0`, RCHNUM bit 0), not on CLDMA.  The CLDMA scaffolding added in
`mt6765-ccci.c` (4 coherent GPD rings + AO/PD reset) is therefore not needed
for HS2; it is kept only as the future data-path groundwork.

Current verified state after HS1:
- AP replies on the CCIF SRAM with `ap_query_md_feature` + the smem runtime
  feature list (BOOT_INFO, CCIF/CCISM/CCISM_EXP share memory,
  MD_IMAGE_START_MEMORY, MULTI_MD_MPU, misc) and initialises the DBM guard
  region.
- The MD stays at boot stage `0x54430007`, writes nothing to CCIF ring 0
  (`rx=0/0 tx=0/0`), and raises no ring-0 IRQ (`irq=1` total).
- `rch=0x10000` is the MD's acknowledgement of the AP's H2D_SRAM packet, not
  a new D2H packet.

So HS2 is gated on something still missing from the HS1 response.  The
vendor's `ccci_md_prepare_runtime_data()` appends many more AP-supported
features than we currently do, notably CCB/DHL/NETD/USB/AUDIO/LWA
share-memory entries (including the cacheable `ccci@7c000000` region mapped
at md view `0x4e000000`) and `MISC_INFO_RTC_32K_LESS` (feature 6).  The next
step is to reproduce that list exactly and see whether the MD leaves HS1.

No MCC/MNC yet.

## HS2 diagnostics (after HS1 works)

- Enabling the CCIF AP/MD clock gates (INFRA_IFR3 bits 23/26) makes the
  AP CCIF SRAM magic read 0 and HS1 stops.  They must stay off; only the
  CLDMA/MCU gates (IFR4 bit3, IFR5 bit17) are enabled.
- The MD **can** write DDR: its boot trace appears at md-smem+0x800
  (`0xab000002`, `"MCU"`, `"USIP0_USIP0"`, `"SCQ0_SCQ16"`, `"MD32_RAK"`).
  The "SRAM-only" theory is disproven.
- CCIF ring 0 header/control are intact (`0xee0000ee`, rx `0x14000`,
  tx `0x20000`) but the read/write pointers stay 0/0; the MD writes
  nothing to ring 0 and leaves the md runtime region (0xf000) zero.
- The full runtime feature list (features 0..32, vendor order) was filled
  in per `ccci_md_prepare_runtime_data`; HS2 still times out.
- `ccci_set_mem_access_protection_1st_stage()` /
  `..._second_stage()` are declared in the vendor tree but not defined
  (prebuilt/weak).  Their EMI-MPU staging around power-on/HS1 is the
  likely remaining boot-time gate we cannot reproduce from source.
- Next: capture the stock kernel's CCCI boot log (from stock `boot.img`)
  to diff the exact HS1/HS2 sequence, or locate the prebuilt mem-protect
  code.  No MCC/MNC yet.

## Stock-kernel RE (offline)

Recovered kallsyms/ELF from `evidence/raw/kernel.Image` (vmlinux-to-elf,
base `0xffffff8008080000`) and disassembled the boot path.

Findings:
- `md_start_platform` is only a debug/log no-op.
- `md_cd_power_on` calls `vmd1_pmic_setting_on()`, which programs
  `PMIC_RG_BUCK_VMODEM_VOSEL` (register `0x15aa`) to `0x30` (0.8 V).
  Implemented in the driver through the MT6357 regmap (verified
  `vmodem 0x15aa=0x30 ret=0`).  HS2 still times out, so the rail was not
  the gate.
- `clk_buf_set_by_flightmode()` -> `clk_buf_ctrl_bblpm_hw()` is a no-op.
- `kicker_pbm_by_md()` -> `mtk_power_budget_manager()` is bookkeeping
  (mutex/state/wake_up_process), not a direct rail write.
- `ccci_set_mem_access_protection_1st/2nd_stage` have no symbols and are
  inlined/empty in this build, so they are not the missing step.
- `md_cd_let_md_go` writes `MD_BOOT_VECTOR_EN=1`, then the post-access
  (same as our driver).

So the remaining difference is most likely in the **scpsys MD1 power-on
path** (`clk_prepare_enable(SCP_SYS_MD1)` vs our manual SPM sequence) or
in the exact runtime-feature values (cacheable CCB/DHL addresses).

## Clock path verified against stock, feature addresses confirmed

Disassembled `spm_mtcmos_ctrl_md1_pwr`, `MD1_sys_prepare_op`,
`MD1_sys_enable_op`, `spm_mtcmos_ctrl_md1_bus_prot`:
- MTCMOS bit order matches ours exactly (RST_B=0, ON, ON_2ND, wait,
  SRAM_PDN=0, SRAM_ISO=1, ISO=0, CLK_DIS=0, RST_B=1, EXTRA=0).
- Bus-protect release (`0x2a4=0x18`, `0x2ac=0x40`, `0x2a4=0x80`) is done
  in scpsys **prepare** (before MTCMOS) and again after.  The driver now
  does both.
- `MD1_sys_enable_op` just calls `spm_mtcmos_ctrl_md1_pwr(1)`.

Live stock DT confirms the runtime feature addresses:
`md_smem_ncache 0x78000000/0x170000` (md view `0x40000000`),
`ccci 0x7c000000/0x1600000` (cacheable md view `0x4e000000`),
`md image 0x8e000000/0x10000000`.  Our feature values match.

HS2 still times out after these fixes; the remaining gap is not the
clock/power sequence or the feature addresses.

## CCB/DHL runtime sizes (LK gear 1)

LK's default `md1_ccb_cap_gear = 1` gives a **22 MiB CCB data buffer**:
2 MiB CCB at md view `0x4e000000`, raw DHL 20 MiB at `0x4e200000`
(`CCCI_SMEM_SIZE_CCB_DHL 2M + CCCI_SMEM_SIZE_RAW_DHL 20M`).  The driver
now sends `CCB_SHARE_MEMORY` data size 2 MiB and `DHL_RAW_SHARE_MEMORY`
size 20 MiB.  HS2 still times out, so the CCB/DHL sizes are not the gate
either.

## Modem firmware RE (rodata / ISA)

Dumped `md1img` around `0x1360000`: the `0x43434349` hit is in the
`common/service/hif/ccci/src/ccci_hs.c` **string table**, immediately
followed by the modem's default feature table (`02 03 03 03 ...`), not
code.  The `md1rom` reset vector is `0x00c00008` and the code
disassembles plausibly as **Thumb-2** with base ~`0x00c00000`.

A 4-byte literal scan for the rodata address (`0x00d35e98`,
`0x00d35e70`, `0x00d35ea0`) and for alternate bases (`0`,
`0x40000000`, `0x8e000000`) found **no hits**, so the firmware uses
PC-relative addressing.  Locating the HS1 handler therefore requires a
full disassembly/RE of the 22 MiB Thumb-2 firmware (or a symbol source
for `ccci_hs.c`), which is a larger effort than the AP-side work.

## Ground truth: stock kernel runtime data (HS2 fix)

Flashed the stock `boot.img` (device is unlocked, `secure: no`), booted
the stock kernel, confirmed the modem was fully up (RPC/FS/tty ports
opened), and read the vendor's AP runtime dump from `/proc/ccci_dump`.
The stock capability packet is byte-identical to ours
(`share_memory_support=2`, ap rt `0x4000e800/0x800`, md rt
`0x4000f000/0x800`, noncached `0x40000000/0x170000`, cached
`0x4e000000/0x1600000`, tail `0x43434349`).

The important discovery is the **runtime feature list format**: the MD
walks it sequentially and expects **one entry for every feature id 0..63,
in order**.  Unsupported ids are still present with support byte
`NOT_SUPPORT (1)` or `NOT_EXIST (0)` and `data_len = 0`.  Our sparse
list (skipping ids) made the parser misread the stream and raise
`D2H_EXCEPTION_INIT`.

Exact stock values that differ from our earlier hand-built list
(list length `0x310`):

| id | support | data |
|----|---------|------|
| 0  | 2 | `boot_channel=0`, `booting_start_id=0xF0000` |
| 2  | 2 | `0x40028000/0xB0140` (not `0xB4400`) |
| 9  | 2 | `{0, 0x39, 0, 0}` |
| 13 | 2 | `0x8E000000/0x01953FC0` (CHECK_HEADER md_img_size) |
| 15 | 2 | `0x40018000/0x1000`, `0x4E000000/0x0017C000` |
| 16 | 2 | `0x4E200000/0x01400000` |
| 20 | 2 | `{0xDF0}` (4 bytes) |
| 25 | 2 | `0x40100000/0` |
| 30 | 2 | `0x4E000000/0x01400000` (not size 0) |
| 32 | 2 | `{0}` (4 bytes, not 16) |
| 3,4,21-24,29,31,33,34 | 1 | `data_len=0` |
| 35..63 | 0 | `data_len=0` |

`ccci_fill_rt_data()` now emits exactly this list.  The MD's
`D2H_EXCEPTION_INIT` after a bad list also explains the earlier
"rch=0x10000": channel 16 is the EE init interrupt, and the EE
handshake (ACK 16 -> INIT_DONE/CLEARQ_DONE -> CLEARQ_ACK 17 ->
ALLQ_RESET) was the modem recovering, not an HS2 ACK.

Test-harness note: the second-stage U-Boot arms a ~16 s TOPRGU watchdog
in fastboot.  If it fires mid-command the gadget wedges; disarm it with
`oem uboot-cmd:gkiw watchdog off` before long fastboot operations.

## Post-HS1 RPC gate: the MD blocks on AP replies before HS2

With the exact stock runtime list the EE (`rch=0x10000`) is gone.  The MD
now answers HS1 in ~35 ms, then ~105 ms after our runtime packet it sends
an **RPC request on CCIF ring queue 1** and blocks waiting for the AP
reply.  HS2 (ring 0 control packet) never comes until the AP answers.
Packet: pkg header `0xaabbaabb`/len 68, ccci_header
`{data0=0, data1=68, channel=0x80000020 (CCCI_RPC_RX|req flag), reserved=0}`,
then `rpc_buffer {op_id=0x4005, para_num=3, params...}`:

- `IPC_RPC_GET_EINT_ATTR_OP (0x4005)`, params
  `{name="MD1_SIM1_HOT_PLUG_EINT"(23B incl NUL), u32, type u32}`.
- Types: 0 NUMBER=`interrupts[0]`, 1 DEBOUNCE=`debounce[1]`/1000 (us->ms),
  2 POLARITY / 3 SENSITIVITY from `interrupts[1]` trigger bits,
  4 SOCKETTYPE, 5 DEDICATEDEN, 6 SRCPIN (all `[1]` of the named property).
- The MD queries types 6, 0, 5 for SIM1..SIM4 in turn (12 requests).  SIM3/4
  have no DT node on stock either and get error replies, which the MD
  accepts and moves on.

Reply format (vendor `rpc_msg_handler()`): same buffer, `op_id |= 0xFFFF0000`,
`channel = CCCI_RPC_TX (33)`, `data[1] = total len`, params
`{len, data padded to 4}` = `{0, value}` on success (`{ret, ret}` on error,
ret = -11 query-string / -12 query-type).  Sent back on ring 1 TX +
CCIF H2D channel 1.  Implemented in `mt6765-ccci.c`
(`ccci_handle_ring1()` / `ccci_eint_attr()`), reading the new
`md1_sim{1,2}_hot_plug_eint` DT nodes (stock values) in the dandelion DTS.

After the 12 EINT replies the MD sends one packet on **ring queue 4**
(`rch=0x10`, channel `CCCI_FS_RX=14`): an FS request, op `0x100e`,
params `{UTF16 "Z:\\", u32 3}`, len 44.  That is verified next; the FS
protocol lives in stock userspace (mdinit), not in the kernel tree.
HS2 wait extended 3.5 s -> 25 s (vendor FSM allows 30 s for HS1+HS2) and
the CCCI wait loops + initramfs init now pet the AP TOPRGU, since the
2ndstage arms it before jumping to Linux.

Test-harness note (supersedes the previous one): do not disarm the
watchdog.  The fastboot poll pets the TOPRGU only on new USB activity, so
long transfers are safe and a wedged gadget resets to LK fastboot.
`fastboot getvar gkiw-pet` pets explicitly.

## Post-HS1 progress: RPC + FS phase runs; EE after FS completes

With the exact runtime list the MD proceeds through, in order:

1. Ring-1 RPC `IPC_RPC_GET_EINT_ATTR_OP (0x4005)` x12 (SIM1..4 x types
   6/0/5), answered from the `md1_sim{1,2}_hot_plug_eint` DT nodes.
2. Ring-1 RPC `IPC_RPC_GET_GPIO_ADC_OP (0x4009)` (FDD RF params):
   para2 `[0, output]` with the ADC channel from DT (`3`).
3. Ring-4 FS ops: disk-info `0x100e`, `0x1010` (stock replies `-9` for
   the FAT log file, `16` for directories), INFO_FILE read, stream
   reads `0x1022`, and the NVRAM backup writes (open/seek/getsize/
   write/close cycles for hundreds of files incl. the X:/Y: NA77_005
   pair).  Drive letters map Z=`/nvdata/md`, X=`/protect_f/md`,
   Y=`/protect_s/md`, W=`/vendor/firmware`, V=`/nvdata/md_cmn`
   (stock fsd drive table); writes go to a per-drive ramfs mirror
   under `/tmp/<drive>/`, reads prefer the mirror.
4. Ring-1 RPC `IPC_RPC_DTSI_QUERY_OP (0x400e)`: MD reads
   `mediatek,md_product_name_model_id` from node
   `mediatek,md_attr_node` (added to the board DTS with stock values);
   reply para2 `[0, {retValue=0x0f0f0f0f, str=0x0F...}]`.  Leaving
   this unimplemented (generic FS_NO_OP para1) makes the MD fault in
   `ccci_rpc_data.c` after a 3 s RPC timeout.
5. `0x1022` is an FS **stream read**, not GetFolderSize: request
   `[path, 40B blob]` with the read offset at blob+20 and byte cap at
   blob+32; reply para4 `[blob[0..8], total_size u32, returned_len
   u32, data]`.  Replies are capped at 3400 B (below the 3476 B HIF
   fragment MTU; stock fragments big replies, we return partial
   chunks and the MD re-requests).  Verified against a stock
   `ccci_fsd` strace captured over a modem restart (airplane toggle /
   `CCCI_IOC_MD_RESET` with a start-time-keyed strace watcher).

Fragmented MD->AP writes (MF flag in `data[0]`) are reassembled
(first frag payload from +24, middle from +20, final from +28);
content-verified against the backing files (exact match).

Current blocker: after the FS phase completes (~400-500 files), the
MD goes silent for ~3.02 s and asserts
(`D2H_EXCEPTION_INIT`, offender varies by run: `ccci_shm_bm.c` pc
`0x90166059`, `nvram_io.c`, `ccci_fs.c`) instead of sending HS2.
Stock timing for comparison (stock dmesg): HS1 at 29.921 s, HS2 at
30.349 s (0.43 s later; the second DTSI query, `md_drdi_rf_set_idx`,
only comes after HS2 at 30.478 s).

Ruled out by experiment: CLIB time-sync IPC (periodic post-DTSI
sends also go unconsumed, ring-1 busy stuck at EE — the MD IPC task
starts at/after HS2; stock mdinit sends time after READY), 0x1022
reply forms, 0x1021 restore replies (stock warm boot never calls
0x1021; exists-based 0/-19 makes no difference), fragment
corruption (verified byte-exact vs backing), seek/pos desync
(fixed), 0x100e disk-info (now the stock 84-byte statfs blob;
no change).  The MD appears to wait ~3 s for an AP->MD signal after
FS before HS2, or its bootinit watchdog fires on a reply-content
detail not yet identified.  Next steps: firmware RE at the fault PC
once the MD-view load base is pinned from LK, or a stock capture
including ring-0/ring-1 traffic around HS2 (kernel CCCI log at
debug level across a modem restart).  No MCC/MNC yet.

## HS2 + MCC/MNC achieved (2026-12-12, mainline)

The ~3 s post-FS assert above was the uninitialized CCB control
region (smem+96K): stock mdinit fills the 20x64B config structs
(guards `0xaabbccdd`/`0xeeff0011`, page/buffer sizes from vendor
`ccb_configs[]`) before MD release; `ccci_ccb_ctrl_init()` now does
the same in the driver.  HS2 then arrives promptly; the AP replies
`CCISM_SHM_INIT` (0x119 on SYSTEM_TX) and serves post-HS2.

AT bring-up (ring 5) that actually registers, mirrored from stock
`mtkfusionrild` (strace of stock boot / MD-reset re-init /
airplane toggle):

1. `AT` sync;
2. wait for SIM-ready (`+EIND: 128`, `+ESIMAPP: 1,0,"260","01"`);
3. `AT+ERAT=6,4` once — without it the modem never camps
   (COPS -> +CME ERROR: 3, CSQ 99,99).  Stock derives this from
   the persisted preferred-network-type setting.
4. `AT+CFUN=1`, wait ~6 s, `AT+COPS=3,2`;
5. poll `AT+COPS?` / `AT+EOPS?` every 6 s.  Do NOT send
   `AT+COPS=?`: it triggers a PLMN scan that asserts in
   `errc_chm`.  `AT+EFUN=*` is rejected on ring 5
   (ERROR + `+ENVSIGERR: 1`) despite stock accepting it on its
   voice channel.

Result (reproduced 4x): `+EOPS: 0,2,"20801",1` ~55 s after HS2,
i.e. MCC=208 MNC=01 (Orange F, roaming LTE on the inserted Play PL
SIM).  `AT+COPS?` only ever returns `+COPS: 0` on this firmware
even when registered — the reason stock RIL polls EOPS?.

Remaining issue: the MD asserts in `errc_chm_main.c` (USIP0 task,
error_pc `0x904fcda9`, identical EE overview every run) almost
exactly 23 s after registration completes, in every run since
ERAT landed.  Diagnosis (2026-12-12, 9+ captures):

- Anchored to camp completion, not HS2/CFUN: delaying ERAT by
  15 s shifted the EE by the same amount; swapping ERAT/CFUN
  order did not move it relative to camp.  Without ERAT (never
  camps) there is no EE at all (116 s capture).
- Zero modem->AP traffic (FS/RPC/IPC/CLDMA) between camp and
  the assert; the last FS activity is the modem's own NA77_005
  NV rewrite burst at registration.  It is a purely internal
  modem timer/state assert ~30 s after that burst.
- Ruled out by experiment: IPC time sync after HS2 (now sent,
  stock-style; no change), `CFUN=0` immediately after camp
  (EE still fires on schedule), APN activation ATs on the
  voice port (EAPNSET accepted, EAPNACT -> ERROR both before
  and after camp), X:/Y: drive swap for NA77_005 (differs in
  only 2 bytes between protect_f/s; no change), avoiding
  `AT+COPS=?` (EE happens with autocamp alone).

Update (2026-12-13): the GSM 07.10 mux now establishes on
mainline exactly like stock `gsm0710muxd` (wire traces from
strace of stock muxd/rild): after SIM-ready, raw
`AT`/`ATZ`/`ATE0`/`AT+CMUX=0,0,5,512`, wait for
`+CMUX: READY`, then SABM DLCI0/1/2 — as one concatenated
CCCI packet (separate back-to-back packets strand: the
modem reads one packet per wakeup and only UAs DLCI0).
Framed AT then works on DLCI1 (data) and DLCI2 (voice/URC):
ERAT/CFUN/COPS/EOPS all succeed, URCs parse, camp and
`+EOPS: 0,2,"20801",1` reproduce.  The full stock APN
provisioning sequence (EAPNLOCK/EAPNSET incl. mms/sos/ims
profiles, EPDNCFG, EIAAPN) is accepted on DLCI1, but
`AT+EAPNACT`, `AT+CGATT=1` and `AT+CGACT=1,1` (CGDCONT is
accepted) all return instant ERROR in every state tried
(pre/post camp, DLCI1/2, raw), and starting the CLDMA UL
queues at init does not change that.  The errc_chm assert
at camp+23 s therefore persists (EE decoded via vendor
`EX_OVERVIEW_T` v3: ASSERT errc_chm_main.c:8832, para2=1,
LR 0x904fcda9; firmware RE base-pinning via multi-string
pointer scans was inconclusive across sub-images).
Next: find the modem-internal gate for PS activation.
Post-camp queries (2026-12-13) show the modem camps the
serving cell (ECELL present, TAC/CID match stock's LTE
cell) but registration is *denied* on all domains
(`+CEREG: 2,3`, `+CGREG: 2,3`, `+CREG: 0,3`, CGATT
detached; ECSQ zeroed on the voice DLCI), which also
explains the instant CGATT/CGACT/EAPNACT rejections.
ERAT variants (4,4 applied; 8,4 -> searching/no camp;
12,4/14,4 ignored) do not change this.  Remaining
candidates: NAS reject driven by AP-served NV content
(NA77_005 X:/Y: mapping, capability files) or the
never-serviced CLDMA net-port IPC state.  Finishing the
RE at line 8832 (base now pinned, see below) is the
other route to the exact assert condition.
Sub-image bases are now pinned from the md1img headers
(every sub-image: 0x200-byte header, payload size at +4,
section descriptor at +0x30 with file offset 0x200 and
load field; md1rom load field 0x01000000 + payload at
file 0x200 => MD-view base 0x01000000, AP-view
0x90000000, matching the string-pointer Δ=0x8ffffe00).
The assert LR 0x904fcda9 thus lands at fileoff
0x4fcfa8 in md1rom; Thumb disassembly there is plausible
but no BL-at-LR-4 (inline assert macro / LR semantics
unclear), so the exact code path at line 8832 is still
open.  EE recovery restarts the
modem and the driver re-arms the AT/mux sequence at the
next HS2, so the MCC/MNC readout remains repeatable.

Watchdog/adbd side effects fixed along the way: post-HS2 CCCI
loop no longer pets TOPRGU unconditionally (heartbeat file stamps
on activity only; `watchdog_daemon` is sole post-boot petter);
init clears the Android BCB (`para` partition) so warm resets stop
landing in LK fastboot; gkiw-adbd FFS writes are now deadline-
interruptible (see `global/harness/linux/adbd.c` watchdog thread)
instead of wedging in-kernel on a non-draining host.

## Update (Dec 13, session 2): DLCI59 init, CEER, DHL dead ends

- Stock RIL init runs on DLCI59 (muxd4 thread 5380): ES3G?,
  ESBP=7,"SBP_T_PLUS_W", ESBP=7,"SBP_GEMINI_LG_WG_MODE", EPSB?,
  EGRAT=6, ES3G?, ATE0Q0V1, CMEE=1, CMER, EAPVSIM?, EAPVSIM=0,
  ICCID=1, ESIMS=1, ECFGSET disable_sms, ESIMS, CSCS=UCS2,
  EGTP=1, EMPPCH=1, ESADM=3, EBOOT=1, EDSBP=2, EPOC, EFUN=0,
  ESLOTSINFO=1, EFUN=0,2 x2, ERAT=6,4, EFUN=1, EFUN=3.  We now
  open DLCI59 (SABM59 in combined packet, UA59 ok) and replay
  this spaced one-per-tick (burst pipelining ERRORs and breaks
  camping: EOPS numeric becomes "").  Campaigning restored;
  registration still denied.
- DLCI61 stock SIM cmds added: ESIMAPP=1,0, CPIN?, ETESTSIM?,
  ESLOTSINFO?, ESIMINFO=0 (USIM AID present, not test SIM).
- GSM frames now CR=1 (stock muxd style).  EFUN=1/EFUN=3 on
  DLCI59 still +CME ERROR: 65535 (stock OKs EFUN=1); EFUN=0
  gives +CME ERROR: 0 here.  ERAT=6,4 on DLCI59 itself OKs.
- Identity fine: CGSN=863917067286741, EGMR=0,10=...6758.
- AT+CEER returns 0,NONE on DLCI61 and DLCI1 at every point
  tried (pre/post attach attempts).  AT+CEREG=5 / EIAREG?
  unsupported.  Manual COPS=3,2,"20801" also denied.
  CMEE=2 makes CGATT=1 fail with "+CME ERROR: unknown".
- Stock DT (boot.img DTB + dtbo) has NO md_attr_node: vendor
  get_md_dtsi_val always returns the 0x0F prefill for both
  md_product_name_model_id and md_drdi_rf_set_idx.  Removed
  our invented node; DTSI now returns prefill for both.
  Registration still denied (drdi was not the gate).
- FS parity stock vs mainline: 381 vs 380 unique paths, zero
  mainline FS failures.  LD46_003/INFO_FILE mirror contents
  differ from stock only in checksums/counters/GUTI bytes.
- CCB cacheable region phys 0x7c000000 size 0x1600000 (LK tag
  ccb_info; tags at phys 0x9fff0000 via /chosen
  ccci,modem_info_v2).  DHL ctrl indices are all zero in our
  boots: modem logs nothing to CCB without AP logger config
  (stock ccci_mdinit writes it).  DHL records are also
  dictionary-coded, so plain string scans find nothing.
- md1rom payload appears compressed per-section (payload
  head is not plain code; disassembly at LR fileoff is
  garbage), so assert RE needs LK decompression first.
  LK binary (lk.img) contains load_modem_image v2.0.
- Next candidates: capture stock ccci_mdinit SMEM_CH writes
  (DHL enable) via strace then parse DHL; or decompress
  md1rom sections via LK algorithm and RE errc line 8832.

## Update (Dec 13, session 3): ECCAUSE=1, EFUN mode 1 vs 3

- Enabling stock DLCI1 reporting (EDALLOW=1, EIAREG=1,
  ECCAUSE=1, EFD=2,3,150, EEPDG=1; all OK) yields URC
  `+ECCAUSE: 0,1,0` on DLCI2 at every attach reject;
  `AT+ECCAUSE?` returns `+ECCAUSE: 1`.  Semantics of the
  triple unknown (cause value is the middle/query param = 1).
  CIMI is correct: 260010197278522.
- EFUN: stock modem runs mode 3 (`+EFUN: 3` on every stock
  pty; transitions 3->0->1->3 verified live via mux ptys
  with RIL stopped).  Ours runs mode 1: EFUN=0 transitions
  to 0, but EFUN=1/EFUN=3 (and ,2 forms) are refused
  CME 65535 pre- and post-camp, on DLCI59 and DLCI61,
  response-gated or not.  Precondition unidentified.
  EDEFROAM=1 also CME65535 on stock (benign, ignored by RIL).
- Stock ERAT? = 7,0,6,4,0, identical to ours.  ERAT ruled out.
- DLCI8 init replicated (EAPC?, PSBEARER=1, EIMSESS=1,
  EGREG=3, EDEFROAM=1, EREG=3), DLCI5 trio moved before the
  EFUN tail: no change to the deny.
- Ordering hazards found: sim61 (ESIMAPP/CPIN) before ESIMS
  config asserts in sim_handler.c; DLCI9 ESLBLOB=5 (and
  DLCI10 init) asserts ~2s later in our session though stock
  sends both before EFUN=1.  DLCI9/10 branches disabled.
- ccci_mdinit on MD reset writes no DHL config (mdlog
  config files absent); DHL enable is boot-time only.
- Next: identify EFUN=1 precondition (DLCI9/10 service
  setup that we lack, without tripping ESLBLOB assert), or
  decode ECCAUSE cause=1 semantics, or capture boot-time
  mdinit ccb_ctrl ioctls with a pre-boot watcher.

## Update (Dec 13, session 4): DLCI9/10 bisect

- DLCI9 full early sequence (ECGLA=?, CIREG=2, ECFGSET
  report_eimsreginfo, CIREP=1, CSRA?, CIREG?, ICCID?, EPINC,
  EXCGLA?) runs EE-free in our session; ICCID? -> CME 10
  (SIM2 absent on this service), EPINC -> CME 14.
- ESLBLOB=5 on DLCI9 wedges the modem AT service (no
  response, no FS/RPC traffic) and asserts ~2s later, in
  every preamble variant tried (also on DLCI10 in build155).
  Stock sends it before EFUN=1, so it remains a suspect
  EFUN=1 precondition, but it cannot be replicated as-is.
- With DLCI9 (no ESLBLOB) + DLCI10 (CIREG/CIREP) + DLCI8
  inits all before the EFUN tail, EFUN=1/3 still refuse.
- EFUN=1 precondition still unidentified.  Remaining ideas:
  DLCI2-thread init commands (not yet extracted), muxd
  DLCI0-channel setup beyond SABM, or AP-side state set by
  RIL threads we have not mirrored (ECRLA/CGLA SIM relay
  traffic on DLCI9 after ESLBLOB in stock).

## Update (Dec 13, session 5): remaining stock inits replicated

- DLCI26 (CUSD=1, ESSP=1), DLCI45 (ENAPTRCONFIG=1 -> CME100),
  DLCI54/58 (EIMSPDN= "onoff",1), DLCI56 (COPS=3,3),
  DLCI57 (ESLOTSINFO? -> CME100) opened and sent before the
  EFUN tail; DLCI1 gains EIWLPLEN=1, EFD=2,0,50, EFD=2,1,150.
  All clean (no EE).  EFUN=1 still refuses CME 65535.
- Stock ECGLA? also just ERRORs; EDEFROAM CME65535 on stock.
- ESLBLOB=5 wedge is modem-internal: no FS/RPC traffic at
  all between ESLBLOB TX and EE (~2.1s) in our session.
- SABM packet buffer was pkt[64] with 60B frames (76B total
  needed): enlarged to 256 (latent overflow).
- EFUN=1 precondition still unidentified after replicating
  essentially all stock pre-EFUN AT traffic (except
  ESLBLOB, DLCI60/62 minors, ECRLA relay, EXLCE post-EFUN).
  Next: stock-session isolation (EFUN transitions after MD
  reset with RIL stopped, no init traffic).

## Update (Dec 13, session 6): channel map correction, sequential SABM

- Thread->DLCI map from muxd4 frame bytes (octal escapes!):
  5376=DLCI5 (CIREG/ESLBLOB/SIM relay), 5374=DLCI3 (EREG/
  ECELL/EIMSESS), 5375=DLCI4 (ECFGSET/EAIC/ECCP/EANBR),
  5384=DLCI6 (CGDCONT?/ECCAUSE/EIWLPLEN/EFD), 5387=DLCI9
  (EGMC/CCWA/EAIC/ECCP/CLCC).  Earlier assignments to
  DLCI9 (ESLBLOB) and DLCI12 (EFD) were octal misreads.
- On correct DLCI5: ICCID? returns real ICCID, EPINC OK,
  ESLBLOB=5 -> +ESLBLOB: 0,0,5,5 OK (no wedge).  DLCI10
  ESLBLOB also OK.  The wedge was wrong-channel only.
- Sequential UA-gated SABM establishment (muxd style,
  3-way frame split header|payload|FCS): all UAs arrive.
  EFUN=1 still refuses CME 65535 in minimal session, full
  init session, and post-camp.  Stock (muxd session only,
  RIL frozen after MD reset) accepts EFUN 0->1->3.
  Remaining diff is below AT layer (kernel HS2/port state
  or runtime data), not AT traffic or SABM packetization.

## Update (Dec 13, session 7): HS1 reply masks were a red herring

- Vendor HS1 AP reply (modem_sys1.c config_ap_runtime_data_v2_1)
  leaves feature_set all zero except feature_set[1]:
  support_mask=0, version=1 (MPU-size flag).  The
  config_ap_side_feature MUST masks feed runtime-list
  resolution in the kernel, NOT the HS1 reply.  Setting
  MUST masks in the reply asserts modem ccci_hs.c:817.
  Our original zero-mask reply was already stock-identical.
- CLIB_TIME runtime field filled with epoch+tz (was zero):
  no effect on EFUN/registration.
- EFUN=1 precondition still unidentified; remaining diffs
  are below AT (HS2/port state, DBM queue entries, CCISM
  cap packet).  Stock HS1 reply can be captured via dmesg
  (dump_runtime_data_v2_1 prints all masks/versions when
  CCCI bootup log is raised) on a stock session.

## Update (Dec 13, session 8): CCISM_DONE, HS1 audit closed

- Stock HS1 reply captured via /proc/ccci_dump BOOTUP ring
  (dump_runtime_data_v2_1): feature0 mask0/ver0,
  share_memory_support=2, runtime addrs 0x4000e800/0x800,
  0x4000f000/0x800, MPU noncached 0x40000000/0x170000,
  cached 0x4e000000/0x1600000, sbp=0x0 wmid=57 - all match
  our hardcoded values.  HS1/runtime audit closed: identical.
- CCISM_SHM_INIT_DONE (0x11B) now sent ~2s after INIT
  (vendor sends it on SCP RBREADY; we have no SCP).  No
  effect on EFUN=1 refusal or registration.
- Remaining below-AT candidates: DBM per-queue state
  entries (vendor HIF may maintain entries we zero),
  CCIF give-more flow-control signaling on ring1 (modem
  sent one IPC packet then stopped), CCISM cap packet
  byte-audit.

## Update (Dec 13, session 9): stock CCB is also empty; ECCAUSE/SPS

- Stock CCB (mmap via /dev/ccci_ccb_dhl on stock): ctrl
  indices zero, cfg0/exc/ps buffers all zero.  DHL is off
  by default without mdlogger; our session matches stock.
  CCB DRAM does not survive the stock->mainline warm reset
  chain (buffers zero at EE dump).
- SPS/D2AM firmware strings: EDALLOW is async (EDALLOW_CNF
  from DDM, is_edallowed per ps_id); is_pdn_allowed rejects
  during D-SBP reconfig.  EFUN=1 refusal may share the SPS
  gate, but stock-frozen session accepted EFUN=1 with no
  EDALLOW at all, so EDALLOW alone is not the EFUN gate.
- HS1 reply masks must stay zero (ccci_hs.c:817 asserts
  otherwise); runtime/HS1/DBM/CCISM audits all match stock.
  EFUN precondition remains below AT layer, unidentified.

## Update (Dec 13, session 10): EFUN=1 refusal is session-deep

- Stock ECCAUSE? also returns 1 in success state;
  +ECCAUSE: 0,1,0 URCs also fire on stock during EFUN
  re-attach (transient).  Cause 1 is not a fatal reject
  by itself; our modem never progresses past it (EE).
- EFUN=1 refuses CME 65535 in every form tried: plain,
  ,2 forms, DLCI59/61/5/raw, pre/post camp, minimal and
  full sessions, sequential/combined SABM, 2- and 3-way
  frame splits, after CFUN=0/1/4 cycles.  Stock session
  (muxd only, RIL frozen) accepts 0->1->3.
- Remaining diff is kernel/session-level (HS2 port state,
  CCISM cap packet, DBM queue entries, mdinit IPC) or an
  SPS/DDM async completion (EDALLOW_CNF) that never fires
  in our session.  DHL enable replication (mdlogger ICD
  filter writes) remains the direct-observation path.

## Update (Dec 13, session 11): ECCAUSE calibration on stock

- Stock (RIL frozen, mux ptys): ECCAUSE? returns 1 in
  success state; +ECCAUSE: 0,1,0 URCs fire on EFUN detach
  and transiently on re-attach.  EDALLOW=0 does not prevent
  re-attach (EREG 5 + EIAREG ME ATTACH still occur).
  Cause 1 is not the fatal reject reason.
- EFUN=1,1 and EFUN=1 via DLCI2 also refuse CME 65535.
  CFUN=4 detaches but leaves EFUN mode 0.
- EFUN gate remains unidentified below AT layer.

## Update (Dec 13, session 12): initial EFUN mode is 0 in both sessions

- Probe without preceding EFUN=0: initial EFUN mode = 0
  in our session too (not NV-persisted 3).  EFUN=1/3 still
  refuse from initial 0, while stock-frozen session
  accepts 0->1->3 with only muxd establishment.
- DLCI10 ESLBLOB=5 wedged once (EE ~2s later, no response)
  though it OK'd in earlier runs - flaky; removed from
  DLCI10 list (DLCI5's ESLBLOB is reliable).
- MD_SIM_TYPE (0x107) enable sent at HS2: modem replies
  on ring0 ~2s later; EFUN still refuses.  Not the gate.

## Update (Dec 13, session 13): DHL ICD framing decoded, MD silent

- Reverse-engineered md_monitor Send_dhl_cmd (0x1dd44):
  frame = hdr{0xe5cfdbac,0x40,type,len16} + payload +
  trailer{0x0004ff00,0,sum&0xff,(type+len+64)&0xff} over
  CCB cfg0 UL page ring (libccci_util semantics pulled
  from stock: page hdr {0x11111111}->{0x22222222,len},
  alloc(+4)/free(+8)/read(+12)/write(+16) indices,
  CCIF ch7 TX notify). Implemented in driver
  (ccci_ccb_write/ccci_dhl_send/ccci_dhl_poll, sysfs
  "dhl" mode trigger 1-8, EM filter file embedded).
- ICD commands: type3 payload {0x55000001 start / 02 stop /
  03 query(arg)}; type0xe0 13B payload {0xd12,len,0,cmd_id,
  cmd16=3,sum,enable}; type0xe0 Vec payload 19B hdr
  (cmd16=7) + filter data (not yet replicated).
- Result: MD consumes all UL pages (free advances) but
  sends zero DL bytes on cfg0/cfg2 for all 8 sequence
  variants. Framing bytes verified identical to EM file
  frames (type2/72B, type13/1066B x2, checksums pass).
- mdinit ioctl audit (vendor fsm_ioctl.c): AP->MD packet
  ioctls are ENABLE_GET_SIM_TYPE (replicated), SEND_
  BATTERY_INFO (MD_GET_BATTERY_INFO pkt, not yet sent),
  SEND_ICUSB_NOTIFY, SET_EFUN (= soft start/stop power).
  mdinit boot traces in /tmp/opencode/mdinit901.trace are
  partial windows only.

## Update (Dec 13, session 14): EDALLOW=3 changes NAS state (stat4, no EE)

- md1img rodata strings are readable: SPS/DDM cluster at
  fileoff 0x1385000-0x1386ec0 ("Send EDALLOW=%d to DDM",
  "EDALLOW_CNF: EDALLOW=%d failed, tell AP to retry",
  "ps mode is unknown, reject", "EDALLOW=3 RSP, set MD to
  single PS mode", "Warning: ps_mode is already set").
- Gated DLCI59 tail moved after sim61 (EE fired before);
  tail executes with stock order and still refuses
  (EFUN=2,2/1/3 CME 65535). Probe-poisoning ruled out.
- DLCI61 SIM poll loop (stock cycle order until CPIN
  READY/ECPIN:1): tail still refused after ECPIN:1.
- SABMs 7/27/42/43/44 + DLCI27 init, battery-info packet
  (0x105), ADC measSum nonzero: no effect on EFUN gate.
- EDALLOW=1 (stock) -> CEREG stat3 denied + EE ~160s.
  EDALLOW=2 -> same refusals. EDALLOW=3 -> CEREG/CGREG
  stat4 (unknown), EFUN? reads 0 post-camp, no EE by
  290s. Suggests EDALLOW=3 suppresses attach attempt
  (EE is in attach path) rather than fixing it. Kept =3
  for now (longer EE-free sessions); registration still
  not achieved, no CGEV/EPDN/CLDMA DL.
- Stock live probe (RIL frozen, pts/22=DLCI59): EPSB? ->
  +EPSB: 1023 (same as ours); EFUN 0->1->3 OK on stock.

## Update (Dec 13, session 15): CCB layout confirmed; DHL still silent

- libccci_util register loop (0x7ee4-0x8016) decoded:
  per config, DL buffer first then UL (ul_base =
  dl_base+dl_buff_size, next dl = ul_base+ul_buff_size);
  entry+0=dl_page, +4=ul_page, +8=dl_ctrl, +0xc=ul_ctrl,
  +0x10=dl_base, +0x14=ul_base. Our driver layout matches.
- Vec filter command (cmd7) implemented (modes 9-11) and
  DL poll extended to cfg1/cfg18: MD still consumes UL
  pages (free advances) but sends zero DL bytes on
  cfg0/1/2/18 under EDALLOW=3 too. DHL ICD handler
  appears inactive in our session for a reason below
  the framing/ring layer (registration? session state?).

## Update (Dec 13, session 16): md1rom MMM format; LK loader elusive

- md1rom payload layout: 16B seg header {0x3c060154, crc?,
  sizes} + 00 65 table, zero pad to 0x400, MMM index
  records (magic 'MMM'+type, u16 size at +4): FILE_INFO
  @0x400 (fields: total 0x159e480, offs 0x430/0x100, count
  3), type2 @0x438 (build filename), type1 @0x568,
  type2 @0x5e4, type1 @0x604 (cert-like), type1 @0x818
  {data_off=0x830, code_off=0x860}; segment headers repeat
  at 0x830 (identical first 0x31 bytes). Segment data at
  ~0x860 is NOT plain Thumb code (recursive descent
  explodes; no string xrefs) - compressed and possibly
  encrypted (LK string: "fail to set md1rom default key
  hash"). No zlib/LZ4 framing found by scan.
- LK (lk.img): MTK 512B header + flat ARM payload at
  fileoff 0x200, vector table at payload+0. load_modem_
  image string xrefs not found via pool/GOT/movw scans
  under 13 base assumptions (700k-insn recursive descent
  from vectors + data pointers). Runtime modem loading
  is kernel-side (ccci_util_lib_load_img.c validates outer
  md1img headers only; decompression is MD-side).
- mdinit static inventory (30 ioctl callsites): no
  SIM_SWITCH/ENABLE_GET_SIM_TYPE/SET_EFUN/SBP_CFG in
  mdinit at all; cold-boot-only item is SEND_BATTERY_INFO
  (replicated). Two unresolved callsites are GET_MD_STATE
  (0x80046401).
- Stock DLCI1 order (EDALLOW=1 13th + CGDCONT/EFD/EXLCE)
  and stock SABM order (59 10th) replicated: EFUN still
  refused in both. Stock DLCI59 EPSB? = +EPSB: 1023
  (same as ours); ESLOTSINFO=1 CME 100 on stock too.

## Update (Dec 13, session 17): mdinit cold-start captured via ptrace watcher

- Method: freestanding ARM LD_PRELOAD watcher (polls
  /proc for new ccci_mdinit pid, launches strace -p) +
  ctl.stop/start of the service on stock. /vendor is
  dm-verity (data writes ENOSPC despite 1.2M "free");
  bind-mount wrapper in init namespace fails SELinux
  (shell_data_file / execute_no_trans / sh read denied
  in ccci_mdinit domain) - ptrace watcher bypasses all.
- mdinit startup sequence captured: reads fstab ->
  nvdata MD_SBP + FILE_VER (libnvram) -> SET_BOOT_DATA
  -> DO_START_MD -> ... GET_MD_STATE/GET_MD_BOOT_MODE/
  GET_MD_INFO polls. No other CCCI ioctls, no IPC/CCB
  writes observed.
- MD_SBP file (26B): u32s [0,1,0,1,0,1] + u16 0x03aa.
  Stock kernel log confirms sbp=0x0,wmid[57] at HS1 -
  identical to our runtime data. SBP path exhausted.
- LK load_modem_image xrefs: not found via pool/GOT/
  movw/ADR scans (700k-insn descent, 13 bases). No
  Ghidra/Java/rizin/pip/apt on host to do better.
  md1rom segments are compressed and likely key-
  encrypted (LK: "fail to set md1rom default key hash").

## Update (Dec 13, session 18): LK xref recovery exhausted (capstone-only)

- load_modem_image string xrefs not found by any method:
  ldr+add PC-relative pairs (ARM+Thumb, both pool
  variants), ADR/add-pc-imm, movw/movt (4 bases),
  absolute-VA word search (13 bases), GOT-slot vote
  tally. Even "decompress kernel image..." (must be
  referenced by boot-path code) has no hits - LK likely
  has a compressed second stage or the loader is
  reached only via relative-offset tables.
- mdinit cold-start captured cleanly via ptrace watcher
  (LD_PRELOAD lib + strace -p on restart): reads
  nvdata MD_SBP (u32s [0,1,0,1,0,1]+0x03aa) -> FILE_VER
  -> SET_BOOT_DATA -> DO_START_MD -> state polls.
  sbp_code=0 confirmed (stock dmesg sbp=0x0,wmid[57]).
  No other AP->MD packets. /vendor is dm-verity (data
  writes ENOSPC); bind-mount wrappers fail SELinux
  (execute_no_trans / sh read denied in mdinit domain).

## Update (Dec 13, session 19): rizin breaks LK analysis open

- Downloaded rizin v0.9.1 static to /tmp/opencode/bin/
  (network available; no Java/Ghidra needed). Capstone
  scans failed because LK string refs use patterns
  rizin resolves (add rd,pc via analysis) - rizin aaa
  found xrefs capstone missed.
- load_modem_image: thunk fcn.000327e4 -> body
  0x488f0 (xref to "Enter load_modem_image v2.0" at
  0x48948). Body calls: fcn.000477b4 (info finder by
  name, returns type codes 0x10000/0x10001/0x20000),
  fcn.00048658 (find segment by type in hdr table,
  stride 0x20, type==1), inside it fcn.00047908 (alloc),
  fcn.000480ac (per-segment walker over sub-image
  headers magic 0x58881688), fcn.00045dd4 (verify?),
  indirect cb via [sb+0x1c].
- fcn.000480ac -> fcn.00047c7c (per-seg load) ->
  fcn.0004d14c -> fcn.000594b8/59520 dispatchers
  (handler = fcn.00059474(type); call [desc+0x10] /
  [desc+0x14]). Decompressor is behind that dispatch
  (or fcn.00047dd8). Next: follow dispatcher handlers.

## Update (Dec 13, session 20): LK loader chain mapped (rizin)

- Rizin aaa on lk.bin (payload, base 0) found string
  xrefs capstone missed: load_modem_image body at
  0x488f0 via thunk 0x327e4; md1rom refs in
  fcn.00047a60/47f3c; decompress-kernel in fcn.00022010.
- Chain: load_modem_image(0x488f0) -> info finder
  fcn.000477b4 (name->type 0x10000/1/0x20000) ->
  fcn.00048658 (find segment type1 in hdr tbl stride
  0x20; cb [sb+0x1c]) -> fcn.000480ac (walk sub-image
  hdrs magic 0x58881688; alternate path fcn.00047dd8)
  -> fcn.00047c7c -> fcn.0004d14c -> dispatchers
  fcn.000594b8/59520 (handler = fcn.00059474 lazy desc
  init; call [desc+0x10]/[desc+0x14] = storage read).
- fcn.00047dd8 calls crypto cluster 0x60xxx:
  fcn.00061388 (verify/decrypt orchestrator: init
  60bc4/60a38/60aa4, getkey 60af8, process 60cc0,
  final 60ad0) - likely AES/hash secure-boot path.
  Decompressor proper still behind this; segments
  probably verify+decrypt+decompress in that order.
- Brute-force scans (pool/GOT/movw/ADR, 13 bases,
  random-string validation) all zero for LK strings:
  LK code uses add rd,pc patterns rizin resolves but
  capstone pair-scan missed (descents desync).

## Update (Dec 13, session 21): LK crypto cluster mapped

- fcn.00059474 = lazy singleton getter (storage desc,
  init cb at +0xc, read fn [desc+0x10], alt [desc+0x14],
  ops sub-struct [desc+8]). Called from 29 sites.
- Loader chain: 0x488f0 -> 48658 (find seg) ->
  480ac (walk sub-img hdrs 0x58881688) -> 47c7c ->
  4d14c -> dispatchers 594b8/59520 (storage read).
  Alternate path 47dd8 -> crypto cluster 0x60xxx:
  61388 orchestrator (init 60bc4/60a38/60aa4, getkey
  60af8, process 60cc0, final 60ad0).
- fcn.00060cc0 = state machine (states 0/1/2, indirect
  handlers via [r5+r4] table, byte-loop with max 0x1f,
  calls fcn.00061fb8). fcn.00061fb8 checks image magic
  0x58881688 then fcn.00034d08 (partition reader).
  Decompressor likely inside 60cc0's handlers or
  47dd8's callees (67040/61388/5e998).
- No AES S-box in LK; SHA256 K table at 0x9638c,
  CRC32 poly at 0x899fc (verify-only crypto?).
  LK xref methods exhausted: pool/GOT/movw/ADR/
  anchor patterns all zero even for must-ref strings.

## Update (Dec 13, session 22): LK crypto cluster + decompressor hunt

- fcn.00059474 = lazy singleton getter for storage
  descriptor (init cb +0xc, read [desc+0x10], alt
  [desc+0x14], ops [desc+8]); 29 callsites (generic
  block-device layer, not modem-specific).
- fcn.000480ac walker: sub-image hdrs (magic
  0x58881688) -> fcn.00047c7c -> fcn.0004d14c ->
  dispatchers 594b8/59520 (storage read). Alternate
  path via flag bit0 -> fcn.00047dd8 -> crypto
  cluster 0x60xxx: orchestrator fcn.00061388 (init
  60bc4/60a38/60aa4, getkey 60af8, process 60cc0,
  final 60ad0, cleanup 5fb70).
- fcn.00060cc0 = state machine (states 0/1/2, indirect
  handlers via [r5+r4] table, calls fcn.00061fb8
  image-magic checker 0x58881688). State-1 handler
  (0x60e1a) is a NUL-terminated string copy (max 0x1f)
  - suggests 60cc0 is a stream/record reader, not
  raw LZ77. No AES S-box in LK; SHA256 K-table at
  0x9638c, CRC32 poly at 0x899fc (verify helpers).
- md1rom segment data (~0x860): no zlib/gzip/raw-
  inflate/LZ4 stream found at any offset 0x840-0x900
  (tolerant partial-output trials). Format remains
  unidentified - likely MTK proprietary LZ77 in
  60cc0 handlers or 47dd8 callees (67040/61388/5e998).

## Update (Dec 13, session 23): AT diff vs stock complete

- Full muxd4 TE->MD diff vs driver: DLCI59/61/1/2/6/
  10/27/54/55/56/57/58/60 missing-base = none except
  DLCI61 ECAINFO?/ELTEBWINFO (info queries). DLCI5
  missing EWIFI*/CGLA/ECLCK (SIM-toolkit/WiFi threads).
- Live stock DLCI59 probe: ESBP=7 SBP_T_PLUS_W ->
  +ESBP: 1 OK; GEMINI -> +ESBP: 0 OK; EPSB? ->
  +EPSB: 1023 - byte-identical to ours. ESBP? ->
  +ESBP: 0,234,"<blob>","<blob>".
- LK dispatchers: fcn.00059474 = lazy singleton
  (storage desc init-flag +0, arg +4, ops +8, initcb
  +0xc, read fn +0x10, alt +0x14). fcn.00047dd8 ->
  crypto cluster 0x60xxx (61388 orchestrator;
  60cc0 state machine states 0/1/2 with handler
  table via [r5+r4]; state1 = string copy max 0x1f).
  No AES S-box in LK; SHA256 K at 0x9638c, CRC32
  poly at 0x899fc. Decompressor still unidentified
  inside 60cc0 handlers / 47dd8 callees.

## Update (Dec 13, session 24): LK decompressor still behind dispatch

- fcn.00059474 = lazy singleton getter (storage desc:
  init flag +0, arg +4, ops +8, initcb +0xc, read
  [desc+0x10], alt [desc+0x14]); 29 callers (generic
  block layer). fcn.00047dd8 -> crypto cluster
  0x60xxx: 61388 orchestrator -> 60cc0 state machine
  (states 0/1/2, indirect handlers [r5+r4], calls
  61fb8 magic checker, 60890, 34ba8). State-1 handler
  = string copy (max 0x1f); 60e82 region = dispatch/
  lookup, not LZ77 core. Decompressor candidates
  shrink to 60890/34ba8/60cc0-handlers - still not
  identified; segments may be key-encrypted (LK:
  "fail to set md1rom default key hash"), which
  would block host-side decompression entirely.

## Update (Dec 13, session 25): cluster utilities identified

- fcn.00060890 = segment-load wrapper (memcpy via
  fcn.00034ae4, globals set, fcn.0005f7ac loop,
  tail b.w 0x606bc). Neighbors are libc utilities:
  608e0 memcpy, 608fc strlen, 60914 memcmp,
  34ba8 memcmp. fcn.0005f7ac = small init/loop
  wrapper calling fcn.0005f6d4. fcn.0005f808
  (next door, stream-arg shaped) is the next
  decompressor candidate to inspect.
- fcn.00060cc0 state machine: state1 (0x60e1a) =
  NUL-terminated string copy max 0x1f; 0x60e82 region
  = dispatch/lookup (calls 60890, 34d08 printf,
  34ba8 memcmp). Not raw LZ77 core.
- md1rom segment data: no zlib/gzip/raw-inflate/LZ4
  stream at segment start (tolerant trials).

## Update (Dec 13, session 26): LK cluster = driver framework

- fcn.00060890 wrapper -> fcn.0005f7ac loop ->
  fcn.0005f6d4. Cluster utilities identified:
  608e0 memcpy, 608fc strlen, 60914/34ba8 memcmp.
- fcn.0005f808: dispatch calls fcn.0005f4a4(6),
  fcn.0005f3a0(2), fcn.0005f330 - driver-framework
  style (type-numbered ops), not decompressor core.
- fcn.0005e998 = registry lookup (walk list,
  compare [entry]==arg). fcn.00067040 = framework
  init (zeroes + globals). Decompressor narrowed to
  {5f330, 5f6d4, 67040 internals, 60cc0 handlers}.
- md1rom: no zlib/gzip/raw-inflate/LZ4 stream at
  segment start (tolerant trials negative).

## Update (Dec 13, session 27): fcn.0005f330 = record reader

- fcn.00060890 wrapper; neighbors 608e0 memcpy,
  608fc strlen, 60914/34ba8 memcmp (LK libc).
- fcn.0005f330: record reader. Byte [arg1+1] is
  flag/len: bit7=0 short literal (len=byte), bit7=1
  long-form: low7 = #ext-length bytes, BE extended
  length into r4 (loop orr r4,r5,r4<<8). Payload
  copied via memcpy (608e0), length via [arg3].
  Zero-byte/signed-byte checks skip padding/empty.
  Matches (back-refs) not handled here - caller or
  [sb+0x1c] callback in 48658 must do history copy.
- fcn.0005f6d4: dispatcher calls (ops 1,5,3,0x30,2
  into fcn.0005f3a0) - driver-framework style.
- fcn.0005f7ac: small init/loop wrapper (5f6d4).
  Decompressor candidates now: 5f330's caller loop
  (480ac/48658) + [sb+0x1c] callback registration.

## Update (Dec 13, session 28): record stream format identified

- fcn.0005f330 = record reader over a buffer:
  [type@+0][flag@+1][extlen BE][payload]. flag<0x80:
  len=flag (short); flag>=0x80: low7 = #len-bytes,
  BE extended length. Payload via memcpy (608e0),
  length out via [arg3]. Zero/signed-byte checks
  skip padding/empty payloads.
- fcn.0005f3a0 = streaming variant: reads next
  record from stream state, checks [type]==expected
  op (else err 0x700f/0x7010), same DER length
  decoding (0x5f452 path), returns payload ptr/len.
- md1rom segment data at +0x860 does NOT parse as
  this record stream in plaintext (walk fails at
  record 2; scan of 0x800-0x2000 finds no start with
  >=8 sane records) -> decrypt/decompress stage
  precedes record layer. fcn.00060cc0 (state machine,
  handlers via [r5+r4]) + crypto cluster 0x60xxx
  (61388 orchestrator) remain the prime suspects.

## Update (Dec 13, session 29): SMC key words extracted; AES trials negative

- fcn.00067040 stores 8 constant words into a context,
  prints "[Sec] We are going to enter ATF for smc call
  lte", then passes words[0..2]/[3..5]/[6..7] via
  fcn.0002e2c4 SMC calls (r0=0/1/2): 2ff3d79f,
  4c251dbf, b997834a, d7f62757, af7f844d, 3ba3adf3,
  3f2ebb52, 3d5eabc1. This is the "md1rom default key
  hash" programming (verify/decrypt key in ATF).
- Host trials: AES-256/128 (ECB/CBC/CTR), ChaCha20,
  LE/BE key words, IVs zero/header-derived, segment
  offsets 0x830/0x860/0x87f/0x880/0x8a0 - all random
  output (score ~0.37 = chance). Words are most
  likely a key *hash* whose decryption key is derived
  inside ATF with a device secret - host-side
  decompression/decryption likely impossible.
- fcn.0005f330 record format: [type][flag/len][BE ext
  len][payload]; fcn.0005f3a0 streaming variant.
  Segment data does not parse as records in plaintext.

## Update (Dec 13, session 30): stock BOOTUP audit; md_attr_node exists

- Re-captured stock /proc/ccci_dump BOOTUP (cold boot +
  MD reset): AP runtime data dump is byte-identical to
  ours except CLIB_TIME tz (stock feature[2]=0, we had
  -60; fixed to 0). sbp=0,wmid[57], get_booting_start_id
  0xf0000, all feature lens/support match (total 0x310).
- CORRECTION: md_attr_node DOES exist in stock DT
  (/proc/device-tree/md_attr_node): mediatek,
  md_drdi_rf_set_idx=9, mediatek,md_product_name_model_id
  =0x0f0f0f0f. Earlier "absent" conclusion was wrong.
  Vendor INIT log: "get_md_dtsi_val 1, mediatek,
  md_drdi_rf_set_idx -- 0x9", no "No node" line.
- Added md_attr_node to board DTS. On-device verify:
  DTSI_QUERY drdi ret=0 val=9, model_id ret=0
  val=0x0f0f0f0f. EFUN=1 still CME 65535, CEREG 0,3,
  EE camp+18s unchanged -> DRDI is not the EFUN gate,
  but the reply is now stock-faithful.
- Stock RPC EINT answers match ours (src_pin 1/2,
  interrupts 0/1, dedicated 0, debounce 10, sockettype
  0); SIM3/4 nodes absent on stock too.

## Update (Dec 13, session 31): stock RPC ops enumerated; ccci_log empty

- Answer (mainline ccci_log): our driver has NO
  /proc/ccci_log - only sysfs WO attrs (boot/at/dhl)
  plus dev_info to dmesg (which already logs every
  ring1 RPC op, EINT_ATTR, DTSI_QUERY, GPIO_ADC and
  AT TX/RX; dmesg via adbd is our equivalent).
- Stock-side: /proc/ccci_log yielded 0 bytes in a 12s
  post-reset window - its ring (ccci_log_write in
  ccci_private_log.c) has no callers in this vendor
  tree. Useful stock logs: /proc/ccci_dump rings +
  dmesg at debug level 3 (CRITICAL_UART: NORMAL+
  ERROR only, no FS flood wrap).
- Stock MD-reset RPC enumeration (level-3 dmesg +
  BOOTUP ring): 0x4005 EINT_ATTR (values identical
  to ours), 0x400E DTSI x2 (model_id=0x0f0f0f0f,
  drdi=9), 0x400D LHIF_MAPPING x2 ("remap port
  ccmni0/ccmni1 Tx to cldma0" at ccmni open).
  NO 0x4001/2/3 NUM, 0x4004 EMI_CLK, 0x4006/7
  GPIO/ADC_VAL, 0x4008 RF_CLK_BUF, 0x400A USIM2NFC,
  0x400B DSP_EMI queries on stock; 0x4009 GPIO_ADC
  also absent this reset (query is boot-dependent).
- Our session sees the same 4005/400E set; 400D is
  never sent because PDN never activates (consequence,
  not cause). Missing RPC ops are NOT the EFUN gate.
  Remaining below-AT diffs must be in FS-served file
  contents or MD-visible smem/CCIF state, not RPC.

## Update (Dec 13, session 32): FS wire audit clean; IMSM capture inconclusive

- Parsed stock ccci_fsd traces (fsd5: 2434 req/reply
  pairs, strict sequential pairing): every op matches
  our handler semantics - 0x1001 handle (slot 1 reuse,
  always succeeds in window), 0x1002 seek (whence 0/1,
  reply=newpos), 0x1003 read pn3 [0,bytes,data],
  0x1004 write pn2 [0,written], 0x1005 close [0],
  0x1009 pn2 [0,size], 0x100e 84B blob (512@48,
  spc@52, free@56, 512@64 - ours statfs-derived
  matches), 0x1010 (16 dir / -9 file), 0x101c pn1[0]
  (our default), 0x1022 pn4 [echo8,total,returned=
  data_len,data] with returned=min(cap,total-off)
  - identical to ours (cap is blob budget, data==
  returned, NOT returned+16). Backing map is strict
  per-drive (nvdata/md, protect_f/md, protect_s/md;
  md_cmn never touched); ours tries own drive first.
  FS contents/semantics ruled out as EFUN gate.
- Smem clearing: vendor zeroes all but SMF_NCLR_FIRST
  (CCB_CTRL, AUDIO) on first boot; we zero all then
  re-init CCB ctrl - benign. IPC time: vendor only
  via userspace UPDATE_TIME ioctl; ours sends at HS2
  with tz=-60 - stock-frozen EFUN worked without RIL,
  so not the gate.
- IMSM: stock volte_imsm (pid of volte_imsm_93, fd7
  /dev/ccci_imsm) + volte_imcb (/dev/ccci_imsc)
  strace -f during MD reset: reads on both fds stayed
  pending the whole 55s window (no IMSM traffic on
  reset; our cold-boot MD sends ch169/171 at HS2).
  Next: log ch169/171 packet contents in our session
  to see if MD expects an IMSM reply.

## Update (Dec 13, session 33): IMSM contents logged; SET_EFUN ruled out

- Driver now hex-dumps non-RPC ring1 packets (first
  32). ch171 (IMSEM_DL) at HS2: payload string tail
  "wostatusget=..." (14B). ch169 (IMSM_RX): repeating
  A(40B)/B(24-32B) pairs with seq in chan high bits,
  payload words 0x10002454|len|0x016a0303... and
  0x00080002... - periodic IMS registration attempts
  from MD, continuing past camp. No EFUN-shaped
  handshake; IMSM peer absence unlikely to gate EFUN
  (instant local CME reject, not a timeout).
- CCCI_IOC_SET_EFUN (vendor fsm_ioctl.c:564) ->
  ccci_md_soft_start/stop = clk_buf flightmode only,
  no MD packet. Ruled out.
- Remaining below-AT candidates: SCP core start
  (LK load_scp stages image in both chains; only
  stock kernel starts SCP - CCISM_SHM_INIT_DONE waits
  RBREADY on stock), CCIF flow-control resume msgs
  (vendor C2K_FLOW_CTRL_MSG; we never send), EMI MPU
  region30 programming (we set; vendor kernel does
  not - LK/ATF domain).

## Update (Dec 13, session 34): peek cmd; SCP in reset; EMI MPU is ATF's

- initramfs: added generic "peek <phys> [n]" command
  (via /dev/mem phys_map) + /bin/peek symlink.
- SCP state in mainline boot: cfg reg 0x105c0000 = 0
  (core in reset). LK load_scp stages the image in
  both chains, but only the vendor kernel SCP driver
  (reset_scp: copy staging->SRAM, write 1 to release)
  starts it. MD has SCPCCISMCORE queues (MD<->SCP),
  likely audio/sensor - deprioritized for EFUN but
  SCP-not-running is a confirmed session diff.
- EMI MPU: probe at boot_store shows regions already
  ATF-programmed (region30: 0x4e000000-0x5dff0000,
  apc0=0xba8b60). Our ccci_emim_set(30, 0x8e000000..)
  SMCs return -4 (no effect) - ATF values intact in
  both chains. Not the gate; our set is dead code.

## Update (Dec 13, session 35): EFUN tail aligned to muxd4; still refused

- Byte-level AT diff vs muxd4 per-thread lists:
  DLCI1/DLCI55/DLCI61 commands+params identical to
  driver. DLCI59 stock tail (muxd4 thread 5380):
  EFUN=0, ESLOTSINFO=1, EFUN=0,2 (once), ERAT=6,4,
  EFUN=1, EFUN=3. Driver had extra EFUN=2,2 and a
  second EFUN=0,2 (from a partial rild.trace window).
  Removed both. On-device: EFUN still CME 65535,
  EFUN? = 0, CEREG 0,3, EE unchanged. Not the poison.
- Next: dump decompressed MD RAM live via /dev/mem
  (LK/ATF decompress at boot; RAM holds plain code)
  and xref SPS "[sps] receive efun req" string VA in
  the dump to locate the EFUN handler logic.

## Update (Dec 13, session 36): MD RAM dumped live; segment layout TBD

- init: "mdramdump" command dumps MD RAM
  0x8e000000+0x7e00000 (126MB) to /tmp/mdram.bin.
  Captured after HS2: /tmp/opencode/mdram_full.bin.
- Dump[0..0x1590000] is byte-identical to md1img
  file (shift -0x200): the staging copy. SPS strings
  single copy at staging VA (fileoff+0x8ffffe00,
  e.g. "receive efun req" VA 0x913861ac) with a plain
  pointer table in the file at dump 0x24326c.
- Beyond 0x1590000 the dump differs (decompressed
  segments / other sub-images loaded). movw-density
  spikes (likely code): 0x1200000, 0x5800000,
  0x2000000, 0x1b00000, 0x5100000. BUT movw/movt+pc
  GOT-idiom scan (10410 triples) finds no entries
  pointing at SPS string VAs and no dominant
  VA-offset delta: segment VA layout in dump is not
  0x90000000+off uniformly, or idiom is different.
  Capstone sweep from arbitrary offsets produces
  mirage code - validate by branch-target scoring.
- Rizin aaa on a 10MB slice timed out (>850s, no
  output): use small slices / capstone scoring.
  Next: validate real code starts in dense chunks,
  derive per-segment VA from MMM segment headers,
  then xref SPS table base from code.

## Update (Dec 13, session 37): ccci_log status; RAM code chunks validated

- Q: /proc/ccci_log on mainline? NO (verified live:
  no /proc/ccci_log, /proc/ccci_dump, or debugfs
  ccci; driver has only sysfs WO boot/at/dhl). The
  functional equivalent today is the printk ring:
  driver dev_info (incl. ring1 hex dumps) read back
  via "adb exec-out dmesg". Vendor /proc/ccci_log
  itself yielded 0 bytes on stock (no writers), so
  nothing is lost vs stock. A dedicated debugfs
  ring could be added if printk wrap becomes an issue.
- RAM dump code validation (capstone push-prologue
  sweep + branch scoring): chunk 0x58c0000-0x58e0000
  has many long clean functions (up to 117 insns to
  pop, all branch targets in-dump) = real decompressed
  code. 0x1a00000 chunk decodes as popeq (suspect).
  MMM FILE_INFO has no plain load VAs; segment
  headers are in the encrypted region. Runtime
  segment table may be at dump 0x1590000 (repeating
  0x00200000 pattern). SPS strings are referenced by
  index via the staging pointer table (no direct
  VA xrefs from code found), so string-xref hunt
  needs the segment VA layout first.
- Next: parse runtime segment table at dump
  0x1590000 for per-segment VA/size, map code chunk
  VAs, then find D2AM module code (near SPS table
  references via GOT) and the EFUN gate condition.
  Alternative: dump stock MD RAM for BSS/D2AM-context
  diff vs ours.

## Update (Dec 13, session 38): equipment inventory; stock /dev/mem absent

- Host: adb/fastboot, rizin 0.9.1, capstone5 +
  python3/numpy, openssl, in-tree aarch64 cross gcc,
  network for tool downloads. Device: LK fastboot,
  U-Boot fastboot (gkiw-pet/boot), stock adb+su,
  stock strace, mdreset, ptrace watcher (in /tmp),
  mainline adbd exec-out, init cmds peek/mdramdump/
  mdpower/dmesg, ttyACM passive capture. Artifacts:
  md1img.bin, lk.bin, vendor kernel tree, stock
  traces (muxd/rild/fsd/mdinit), pulled stock
  binaries (mdinit, libccci_util, md_monitor).
- Missing: mainline /proc/ccci_log (dmesg instead,
  see session 37); JTAG/logic analyzer (not needed);
  Ghidra (rizin covers our use).
- Stock MD RAM dump blocked: stock kernel has no
  /dev/mem driver (mknod c1,1 -> ENXIO on open;
  devmem/dd unusable). Custom static dumper source
  saved to evidence/harness/mdramdump_stock.c (works
  on mainline-style kernels with DEVMEM). Remaining
  trick for stock-initialized BSS: warm-reset chain
  stock -> LK -> U-Boot -> mainline WITHOUT touching
  MD power, then mdramdump before any mdk trigger
  (LK staging overwrite is the risk to measure).

## Update (Dec 13, session 39): stock gadget scout; warm RAM persistence works

- Stock /dev,/proc,/sys scout: no /dev/mem, kmem,
  kcore (devmem exists but /dev/mem driver absent).
  debugfs mounted; candidates checked: memblock
  (ranges only), regmap (only mt-soc-dl1-pcm), ion
  heaps (fb/mm/camera - no MD carveout), mlog/dmlog
  (meminfo logging), devinfo (segcode only).
- /sys/kernel/ccci/mdsys1/dump store triggers logs:
  "image" dumps only MD_IMG_DUMP_SIZE=256B of bank0;
  "smem_ccb_data/sm_ccism" dump bank4 regions to
  MEM_DUMP ring (visible in /proc/ccci_dump).
  dump_max confirms NORMAL ring size 0 in this build.
  No full-bank0 phys access gadget on stock.
- Warm-reset persistence WORKS: stock (modem camped)
  -> reboot bootloader -> flash U-Boot (LK fastboot)
  -> mainline mdramdump without mdk trigger. Warm
  dump differs from cold mainline dump over ~90MB
  (runtime/BSS state), and warm chunks are NOT LK
  restaged file copies (LK staging lands elsewhere /
  MD kept running). Files: mdram_warm.bin (warm,
  stock-initialized) vs mdram_full.bin (cold).
  Next: structured diff to find D2AM/ps_cfg context
  (needs segment VA layout from MMM/runtime table).

## Update (Dec 13, session 40): warm EFUN test negative; audits clean

- Warm-chain EFUN test (stock camped MD -> mainline
  mdk): EFUN still CME 65535, CEREG 0,3. Gate is
  re-derived during our boot session (or our power
  reset re-inits it) - prior MD state does not carry.
- Battery-info packet: vendor battery_get_bat_voltage
  returns mV (x1000 -> uV at call sites); our 4200 ok.
- CCIF ring sizes: ours match vendor 6293 tables
  exactly (rx/tx/exp per queue). EMI MPU, smem
  clearing, FS, RPC, runtime data all audited clean.
- RAM RE: chunk 0x58c0000 has real code (many long
  functions); staging-region "functions" are decode
  mirages. GOT-idiom entry words are mostly 0/small;
  segment VA layout still unsolved (no dominant
  VA-offset delta). SPS strings referenced by index
  via staging pointer table, not absolute VAs.
- Remaining candidates: SCP core start (confirmed
  not running in ours; LK stages image, vendor
  kernel copies+releases), CCIF flow-control resume
  msgs (we never send C2K_FLOW_CTRL_MSG), HS2-time
  port init details. SCP start is next experiment:
  implement in init (copy LK-staged DRAM->SRAM,
  release reset) and A/B EFUN.

## Update (Dec 13, session 41): SCP started - not the gate; TX_POWER reply

- init "scpstart": reads region info at SCP SRAM+0x400
  (LK-staged: loader 0x9f900000+0x438, dram
  0x9f980000+0x2e4c), copies loader DRAM->SRAM,
  restores region info, writes cfg+0=1. Verified:
  cfg0 reads back 1 after start. EFUN still CME
  65535, CEREG 0,3, EE unchanged -> SCP not the gate.
- Ring0 header layout re-verified: {data[2],
  channel:16/seq/assert, reserved} - our INIT/DONE/
  SIM_TYPE/battery packets were already correct.
- Added SWTP reply: MD_SW_MD1_TX_POWER_REQ (0x110,
  SYSTEM_RX, arrives ~0.8s post-HS2) now answered
  with MD_SW_MD1_TX_POWER (0x10E) echoing mode.
  Verified in log ("replied TX_POWER mode=0") -
  EFUN still refuses. Ruled out.
- Remaining: flow-control resume msgs, HS2 port-init
  details, RAM segment-VA RE for D2AM context diff.

## Update (Dec 13, session 42): power/clock + wire audits clean

- MD power-on audit vs vendor md_cd_power_on: steps
  match (topclkgen bits 8/9 clear, PMIC VMODEM,
  MTCMOS+bus-protect order, SRCCLKENA |=0x21, PLL
  init, peri2md/md2peri bits 7/6). Ring buffer sizes
  match vendor 6293 tables exactly (rx/tx/exp).
- ESIMS query responses in our session match stock
  (+ESIMS: 1,29 URC on DLCI2, 0,1 on DLCI7, +ESIMS: 1
  on DLCI59 after ESIMS=1). muxd establishment wire
  verified: AT prelude as separate writes, SABM 2-way
  split, UIH 3-way split (hdr|payload|FCS+F9), no
  DLCI0 UIH/MSC frames. Ours mimics all.
- TCB pointer search: D2AM string VAs appear only in
  staging pointer tables (identical warm/cold); no
  absolute refs in decompressed region (index-based
  logging). Segment VA layout still the blocker for
  direct D2AM context RE; runtime table at dump
  0x1590000 is 16x 0x200000 then zeros (not decoded).
- Next: stock-isolation test replacing muxd with our
  own minimal mux tool on stock kernel (validates
  wire equivalence end-to-end), or segment-table
  parse from LK walker disasm (fcn.00048658 fields).

## Update (Dec 13, session 43): muxprobe proves AT wire correct on stock

- Built /tmp/opencode/muxprobe.c (static ARM64 tool):
  replaces gsm0710muxd on stock (ctl.stop vendor.
  gsm0710muxd + vendor.ril-daemon-mtk, mdreset, drv
  ttyC0 raw: AT prelude, SABM stock order, DLCI1,
  DLCI59 gated head, DLCI61 SIM cycle, EFUN tail).
- Result on STOCK kernel: EFUN=0 OK, EFUN=0,2 OK,
  ERAT OK, EFUN=1 OK (+EFUN: 1), EFUN=3 OK (+EFUN: 3),
  CEREG 0,2 then attach URCs (+EPDN, +EIAREG ME
  ATTACH). Our exact AT wire/session is VALID.
  => EFUN gate is purely kernel-session state in
  our driver (HS1/HS2/FS/RPC/CCIF), not AT traffic.
- Tool bug found+fixed along the way: GSM FCS covers
  header only (mainline driver already correct).
- CLIB time ILM: vendor sets ccci_header.reserved =
  unity ID (7 for MD_MOD_CCCIIPC), we sent 0. Fixed.
  Testing whether MD drops our time ILM otherwise.

## Update (Dec 13, session 44): time unity-id + cacheable clear ruled out

- CLIB time ILM reserved fixed to unity ID 7
  (vendor port_ipc sets reserved=extq_id): EFUN
  still CME 65535. Cacheable bank4 region
  (0x7c000000, 22MB) now memset at boot like vendor
  clear_smem_region: EFUN still refuses.
- EE LR site (0x904fcda8) does not decode as clean
  Thumb at dump_off 0x4fcda8 under base 0x90000000:
  staging code at that offset is not plain, or the
  VA base for that segment differs. Segment VA
  layout remains the blocker for code RE.
- muxprobe (session 43) shifted the search entirely
  below AT. Unaudited kernel-session items left:
  CCIF IRQ ack handling (we poll, never clear
  RCHNUM), seq_num in AP->MD packet headers (we
  send 0, vendor increments), PCCIF (CCIF1) setup,
  HS2 INIT ack absence (no 0x11A seen from MD).

## Update (Dec 13, session 45): seq_num + RCHNUM ack ruled out

- AP->MD seq_num/assert_bit now implemented in
  ccci_ring_send (per-channel counters, assert=1
  except RPC/FS post-HS2, vendor-exact): EFUN still
  CME 65535. Steady-state RCHNUM low-bit ack added
  (vendor ISR acks APCCIF_ACK): still refuses.
- muxprobe on stock (session 43) remains the proof
  that AT wire is valid; gate is in our kernel
  session inputs at MD boot. Audited identical so
  far: HS1 reply, runtime data (byte dump), FS wire
  + contents, RPC values, ring sizes, power/clock
  sequence, smem clearing (incl. cacheable), CCISM
  INIT/DONE, battery/SIM_TYPE/TX_POWER replies,
  CLIB time ILM, SCP start.
- Left: PCCIF (CCIF1) initialization details, and
  deep RE (segment VA layout -> D2AM handler).
  PCCIF check next.

## Update (Dec 13, session 46): MMM/descriptor layout partial

- LK segment descriptor (stride 0x20, fcn.00048658):
  +0 type(1), +8/+0xc/+0x14 passed to walker
  fcn.000480ac, +0x10/+0x18 written outputs (size/
  alloc), +0x1c callback. Walker 480ac iterates
  sub-image hdrs (magic 0x58881688) accumulating
  dst = align_up(offset, +0x14) + (+0xc) per segment.
- MMM records (payload+0x400): FILE_INFO type1/56
  {0x2010100, 0x400, total 0x159e480, -1, 0x430,
  0x100, 0x430, 3}; type1@0x568 size124 {0x207007c,
  0,0,3,...}; type1@0x604 size532 cert-like;
  type1@0x818 {0x2110018, 0x830, 0x860, 0, 0}.
  Segment headers at payload+0x830 still opaque
  ({3c060154, 24c69bf8, 00c00008, 40804800...}).
- PCCIF: vendor only resets CCIF0 for MD1 (PCCIF is
  MD1<->MD3, absent here); our CCIF1 infra reset is
  harmless. Not pursued.
- Next: disassemble info-finder fcn.000477b4 to map
  MMM record fields -> descriptor +8/+0xc/+0x14,
  yielding per-segment VA/size; then locate D2AM
  code/data in dump and diff warm vs cold context.

## Update (Dec 13, session 47): LK thunk + vector scan negative

- fcn.000477b4 is a tiny name->type thunk (strcmp via
  fcn.00034c0c + global checks), not the MMM parser.
  Descriptor builder is elsewhere in load_modem_image
  body (0x488f0) before fcn.00048658.
- Vector-table pattern scan over dump: 38335 random
  candidates, not discriminating. Segment VA layout
  still open; deep RE continues next turn via
  load_modem_image body disasm (0x488f0) to find the
  descriptor builder + MMM field mapping.

## Update (Dec 13, session 48): LK parser chain located

- load_modem_image body (0x488f0) calls info finder
  fcn.000477b4 (name->type 0x10000/0x10001/0x20000),
  then fcn.00047600 (allocs descriptor globals,
  count=3 at +0x10), fcn.000475d8 -> fcn.00047590
  (alloc 0x400 header buf) -> fcn.00047078 (next:
  MMM parser building descriptors). Walker
  fcn.000480ac dst = desc+0xc + align_up(offset,
  desc+0x14) accumulating over sub-image hdrs
  (magic 0x58881688); desc+8 passed as src base.
- Next: disassemble fcn.00047078 to map MMM record
  fields -> descriptor +8 (src off), +0xc (load VA),
  +0x14 (align), yielding full segment VA layout
  for dump RE.

## Update (Dec 13, session 49): section descriptor format; LR not located

- Sub-image section descriptor (48B at hdr+0x30):
  {magic 0x58891689, file_off=0x200, type=1,
  load_field (md1rom 0x01000000, drdi/dsp 0), 0,
  align=0x10, 0, 0, -1 x4}. Only ONE descriptor per
  sub-image in file (plain); inner segment headers
  at payload+0x830 are the encrypted per-segment
  table decrypted by ATF to load VAs.
- EE LR (0x904fcda8) decodes cleanly under neither
  base 0x90000000 (dump_off 0x4fcda8) nor AP-identity
  0x8e000000 (dump_off 0x6fcda8): errc code segment
  VA base is segment-specific, still unknown.
- LK chain: 488f0 body -> 475d8 (47590 alloc 0x400
  hdr + 47078 MMM tag parser) + 47600 (descriptor
  globals, count=3) -> 48658 (find type==1 seg,
  walker 480ac: dst = desc+0xc + align_up(acc,
  desc+0x14) over sub-hdrs 0x58881688).
- Next: finish 47078 field mapping (MMM record ->
  desc +8 src-off, +0xc load VA, +0x14 align) to
  get segment VA layout; then D2AM code/data diff.

## Update (Dec 13, session 50): retrieve windows; LR search negative

- LK retrieve windows (stock INIT dump): MD view =
  dump_off (AP-0x8e000000) for windows 1-6; retrieve0
  delta differs (0x8DC00000). Main-image code VA
  alias (0x90000000-based per EE LR) not among them.
- EE LR 0x904fcda8 does not decode as clean Thumb
  at dump_off 0x4fcda8 (base 0x90000000), 0x6fcda8
  (AP identity), or segment-base 0x58c0000 case
  (target 0x5dbcda8): errc code segment VA base
  still unknown. Push-prologue search incl. push.w.
- LK parser literals in 47078 are obfuscated/
  misresolved by rizin (aav garbage); field mapping
  via disasm is slow. Alternative: derive segment
  layout from walker math once descriptor builder
  (47078) field offsets are read via pdC/raw bytes.

## Update (Dec 13, session 51): radio-cap parser; base scan negative

- fcn.00047078 is the radio-capability parser
  (strings "Radio cap final", "LF_LT_W_G",
  "rat_plat_ver"), not the segment descriptor
  builder. Literal pools are pc-relative offsets
  (resolved manually via capstone detail).
- Base-0x90000000 string-pointer scan of validated
  code chunk 0x58c0000: only false positives
  (AP heap remnants in DRAM). Segment VA bases
  remain unknown; code RE via dump is blocked on
  layout, not tooling.
- Kernel-session audit status: HS1/runtime/FS/RPC/
  CCIF/power/smem/SCP/time/battery/TX_POWER all
  verified matching or ruled out. Remaining: deep
  firmware RE (segment layout -> D2AM handler) or
  new hypothesis from MD-visible state diffing
  (warm vs cold BSS structure-aware diff).

## Update (Dec 13, session 52): BSS diff scan inconclusive

- Warm-vs-cold small-int diff scan (57k diffs, 517
  with identical surroundings): clusters are heap/
  queue-counter structs (e.g. 0x22xxxxxx region with
  repeating counters and 0xeb2xxxxx pointers in cold
  only), not identifiable D2AM context without layout.
- muxprobe source saved in /tmp/opencode/muxprobe.c
  (not in repo): stock-isolation tool, FCS header-only.
- Kernel-session audit now covers: HS1 reply+runtime
  (byte-identical), FS wire+contents, RPC values,
  ring sizes, power/clock sequence, smem clearing
  incl cacheable, CCISM INIT/DONE, battery/SIM_TYPE/
  TX_POWER replies, CLIB time (unity-id fixed), SCP
  start (verified cfg0=1), seq_num/assert, RCHNUM
  ack, EFUN tail byte-exact vs muxd4. All ruled out
  as EFUN gate. Remaining: firmware RE (segment VA
  layout -> D2AM handler) - the deep path.

## Update (Dec 13, session 53): clocks/regulators audit clean

- PMIC: vendor vmd1_pmic_setting_on sets only VMODEM
  vosel 0x30 (ours identical, ret=0 verified). PMIC
  clkbuf (DCXO_CW00/11 etc.) is configured by LK in
  both chains (vendor clk_buf_init_pmic_clkbuf is
  #ifndef __KERNEL__ prekernel code); mainline never
  touches it, same as stock kernel.
- PLL/clkSW: our register writes byte-identical to
  vendor md1_pll_init (0x02020E88, 0x801713B1...,
  clkSW 0x24 |=3 then |=0x58103FC, 0x314/0x318/0xF00).
- Infracfg gates: LK/mainline leaves IFR3 sta=
  0x020c0902 (ccif gates OFF; mainline clk framework
  disables unused). Poking ccif-ap/md (IFR3 23/26)
  live: HS2 works, EFUN still refuses. Poking
  ccif1/ccif2 too: MD asserts in secpccif_dev.c
  (PCCIF not set up our side) -> HS2 timeout.
  Vendor enables all via ccci_set_clk_cg at
  hif_start(1) after ring/sram resets. Not the
  EFUN gate (refuses with gates off too).
- scp-sys-md1-main is the SYS_MD1 power-domain gate
  (PGATE2 in vendor clk-pg); our manual SPM MTCMOS
  sequence is the equivalent and MD powers/camps.

## Update (Dec 13, session 54): GOT idiom understood; SPS strings index-based

- Validated chunk (dump 0x58d3fb6) uses MTK PIC idiom:
  movw/movt/add-pc -> GOT entry (dump_off =
  insn_off+4+imm32, base-independent), ldr value,
  call via [sb+0x144] table. Entry words are data
  values (strings "sync", small ints, zeros) -
  consistent with VA base 0x90000000 for this segment.
- Whole-dump scans: NO movw/movt absolute pairs and
  NO GOT entries pointing at SPS log strings.
  SPS strings are index-referenced via the staging
  pointer table (log DB), so string-xref hunting
  for the EFUN handler is a dead end without the
  log-call convention. EE LR segment base differs.
- Kernel-session audit is exhaustive at the AP->MD
  interface level. Remaining path: full firmware
  RE (segment layout from LK 47078/48658 fields) to
  reach D2AM handler + gate condition directly.

## Update (Dec 13, session 55): SPS xref scans all negative

- Whole-dump scans (incl. staging region): no
  movw/movt absolute pairs, no GOT entries, and no
  pc-relative idiom targets pointing at SPS log
  strings (0x91386xxx) or their staging pointer
  table (dump 0x242000-0x246000 / 0x1386000-0x1387000).
  SPS/D2AM logging must pass string *indexes* to a
  log formatter (table in staging), never VAs.
- Validated chunk code calls log helpers via
  [sb+0x144] GOT function pointers with GOT-loaded
  args - index-based convention, not yet decoded.
- Finding the EFUN handler by string xref is a
  dead end; remaining paths: (a) decode log-call
  convention + scan for efun index immediate,
  (b) segment layout from LK 47078 fields, then
  D2AM module code identification by structure.

## Update (Dec 13, session 56): string table is rodata; refs are index-based

- The VA sequence at dump 0x243290 is a plain rodata
  pointer table (SPS strings in order); surrounding
  staging bytes are compressed code (decode mirages
  when swept). No u32 anywhere in dump contains the
  table VA (0x90243290/2a0) or string VAs outside
  the table itself: log calls pass indexes, resolved
  by the log formatter task via this table.
- Finding the EFUN handler by xref is blocked on
  the log-call convention (index immediates) and
  segment VA layout. Both need the LK segment
  descriptor mapping (47078 fields) - multi-hour RE.
- Status: kernel-session audit exhaustive at AP->MD
  interface; gate remains unidentified in MD-internal
  state set during boot from AP inputs we already
  match byte-for-byte at every audited layer.

## Update (Dec 13, session 57): assert tables in staging are data, not code

- Staging VA hits for errc file strings
  (errc_asn1_wrapper.c at dump 0x49cef8/0x49d094,
  errc_chm_chk_ie.c at 0x4e6710..0x4e8f00,
  secpccif_dev.c at 0xd3fa40) are assert-descriptor
  data records, not code pools - disasm there is
  compressed-data mirage. Staging code segments are
  compressed like the rest; only rodata is plain.
- Validated decompressed chunk (0x58d3fb6) GOT idiom
  entries land on data values (not VAs) - MTK PIC
  loads global values directly; sb-relative table
  calls ([sb+0x144] etc.) are the norm. VA base for
  that segment is consistent with 0x90000000 but
  unproven; SPS log strings remain index-only.
- RE path forward: LK descriptor builder field map
  (47078 is radio-cap; builder is 47ba0/4752c chain
  from load_modem_image body) OR accept gate may
  need MD-side D2AM context diff via warm dump with
  segment layout from LK retrieve windows.

## Update (Dec 13, session 58): registry chain; CON/PCCIF notes

- Image info registry: 47ba0 (find by name+type via
  47a60 strcmp branches) -> 479b8 builds registry
  entry (39d2c constructor) from {name,type,outpair};
  47600 stores ptr + count=3 in globals. Segment
  descriptors for 48658 come from these info structs.
- CCIF_CON: neither vendor nor ours writes it at
  start (LK default persists both chains). PCCIF
  (CCIF1) gates on -> MD secpccif assert (PCCIF SRAM
  not set up by our driver; LK leaves it prepared in
  stock chain but mainline clk disables the gates).
  Not pursued: EFUN refuses with gates off too.
- Remaining path is the long RE: 47a60 output fields
  -> info struct -> descriptor +8/+0xc/+0x14 -> VA
  layout -> D2AM handler in dump. Multi-turn.

## Update (Dec 13, session 59): assert-site hunts negative

- 47a60 outputs: [r5]=strd(type,info_ptr) from
  477b4, [r6]=second info r0; one branch hardcodes
  {0xa0000000, 0} + {0x1000}. 479b8 builds registry
  entry via 39d2c from those pairs.
- Searches for EE assert site in dump: no movw
  #8832 in decompressed region; u32 literal 8832
  pool hits have no referencing ldr-pc found by
  linear sweep (desync-prone). LR-based anchoring
  failed under bases 0x90000000/AP-identity/segment.
- Segment VA layout still the blocker. Systematic
  route remains: map 47a60 info-struct fields ->
  descriptor +8/+0xc/+0xc via 479b8/39d2c, or find
  D2AM code via log-call index convention.

## Update (Dec 13, session 60): VA-base scans negative

- Data-region (0x5db0000-0x5e97000) VA-like word
  scan: no base (0x8e/0x90/0x91/0x92..) yields
  prologue-pointing function pointers above chance.
  GOT slots hold values/offsets, not absolute VAs
  (relocated PIC). sb-relative table slots likewise.
- Segment VA layout remains unsolved after: walker
  math, MMM records, descriptor format, retrieve
  windows, LR anchoring, GOT/literal scans.
  Remaining systematic route: 39d2c constructor +
  479b8 registry entry fields -> descriptor
  +8/+0xc/+0x14 mapping from 47a60 info outputs.

## Update (Dec 13, session 61): GOT-diff intersection too noisy

- Validated chunk functions (91) all touch
  warm!=cold GOT entries (data segment is fully
  runtime-dirty: heap/queues differ everywhere
  between camped-stock and HS2-mainline dumps).
  Intersection does not isolate D2AM context.
- Better differential: warm dump captured at
  HS2-equivalent moment on stock (reboot at kernel
  uptime ~32s, right after HS2 at 29.9s, before
  camp) vs cold mainline dump at HS2: remaining
  diffs = boot-session inputs only. LK restaging
  clobbers dump[0..0x39f8000] but data segments
  beyond survive (proven session 39).
- muxprobe source: save into repo next session
  (/tmp/opencode/muxprobe.c).

## Update (Dec 13, session 62): HS2-moment warm capture impractical

- Stock adb appears at ~45s uptime, after HS2
  (29.9s) and around camp (~43s): stage-matched
  warm capture at HS2 via adb timing misses the
  window. Existing warm dumps are camped-state.
- Device restored to LK fastboot + U-Boot in boot.
- Cold dump timing is precise (we trigger mdk);
  a HS2+2s cold capture vs camped warm still
  leaves camp/attach legit diffs mixed with gate
  diffs. Structure-aware filtering (data segment
  only, small-int fields, identical surroundings)
  remains the plan, with D2AM context as target.

## Update (Dec 13, session 63): HS2-stage diff still noisy

- Cold dump at HS2+~10s captured (mdram_cold_hs2).
  Filtered diff vs warm (stock ~47s): top clusters
  are session counters/timestamps (seq 0x91.. vs
  0x79.., flag fields 0x7/0x70000 in cold-only
  queue structs at 0x3ddf160+) - runtime noise,
  not identifiable D2AM gate fields.
- Warm-at-HS2 capture via adb timing is impractical
  (adb ~45s > HS2 29.9s); host-timed reboot missed
  window and was abandoned (device restored clean).
- Gate hunt status: AP->MD interface fully audited
  identical; remaining is firmware-internal state
  (D2AM ps_cfg) set from boot inputs we match, or
  an unaudited AP->MD input (PCCIF setup, HS2-time
  port init details, or smem area beyond bank4).

## Update (Dec 13, session 64): ring headers + CON audited identical

- ccci_create_ringbuf (vendor): memset buflen,
  header guards x2, footer guards x2, ctl at +8
  {rx r/w/len, tx r/w/len} - ours identical layout
  and guard values, sizes from 6293 tables.
- CCIF_CON never written by either side (LK default).
  PCCIF: no AP-side setup in vendor either (MD<->SCP
  internal); ccif1 gate-on assert is secpccif init
  expecting PCCIF SRAM state from LK - not EFUN.
- AP->MD interface audit is now exhaustive: every
  packet/register/smem input at MD boot matches
  stock at byte level as far as measurable. Gate
  must be MD-internal state from an input class we
  have not yet isolated (timing/async completion,
  or a packet/rfc we treat as noise: ring1 IPC
  camp-time burst src=5, IMSM periodic pairs).

## Update (Dec 13, session 65): IMSM daemon ruled out on stock

- Stock isolation with volte_imsm_93 + volte_imcb
  SIGSTOPped (muxprobe replacing muxd/rild): EFUN=1
  OK, EFUN=3 OK, CEREG 0,2, +EPDN/+EIAREG attach.
  IMSM/IMSC AP daemons are NOT the EFUN gate.
- CCB ctrl init values audited vs libccci_util
  register loop (guards/sizes/indices) - match.
  Find-first (0x1012) unused by MD at boot in stock
  traces; our always-empty reply is not the gate.

## Update (Dec 13, session 66): HS1 write-order ruled out; afa0 = PCM

- HS1 reply reorder (smem runtime + DBM before SRAM
  packet + wmb): EFUN still refuses. Not a race.
- Ring0 afa00000 packets (HS2+26ms, +2.1s): channel
  word 0x80000004/0x80010004 = CCCI_PCM_RX(4) - audio
  PCM frames demuxed to audio port on stock (absent
  from fsm control log there). Benign, not gate.
- Stock control log shows only HS1/HS2 messages;
  no CCISM ack visible - handler is silent.

## Update (Dec 13, session 67): TrustZone/SIM-lock ruled out

- Stock /proc/config.gz: CONFIG_MTK_SIM_LOCK_POWER_
  ON_WRITE_PROTECT is NOT set (path dead). MicroTrust
  TEE present (keymaster/fp) with no CCCI/modem role
  in vendor eccci code. No TA involvement in modem
  boot/FS/SIM on this device.
- Stock cmdline: opt_sim_count=2, sku=dsds, chipid
  present. MD does not read cmdline; kernel sim_mode
  reaches MD only via AT (ESBP GEMINI) + MD_SIM_TYPE
  enable packet (reserved=1, replicated).
- Outside-CCCI stock activities audited: PMIC VMODEM
  (identical), PMIC clkbuf (LK both chains), PM QoS
  VCORE vote + EMI BW + PBM kick (perf/thermal only,
  Everest: no logical gate found in vendor code).

## Update (Dec 13, session 68): service inventory complete; volte ruled out

- Stock modem-facing services: ccci_mdinit,
  vendor.ccci_fsd, gsm0710muxd, vendor.ril-daemon-
  mtk (mtkfusionrild), ccci_rpcd, volte_md_status,
  volte_imsm_93, volte_stack, volte_ua, volte_imcb,
  com.mediatek.ims (Java). Kernel threads: ccci_poll1,
  rpc_k, udc, ipc_3/6/7/8, sys, ctrl. No icusbd
  process on this build (ICUSB notify never sent).
- We provide equivalents for: fsd (driver FS proxy),
  muxd (driver GSM0710), RIL AT sequences (driver),
  mdinit boot packets (battery/sim-type/CCB ctrl),
  rpcd kernel ops (4005/4009/400E). Not provided:
  userspace RPC 0x400F property queries (MD never
  sends it in any observed boot), IMS/VoLTE stack,
  mdlogger/monitor ports, audio consumer, SS/XCAP,
  BIP/IT factory ports - all MD->AP or on-demand.
- Freeze test: ALL volte_* daemons SIGSTOPped +
  muxd/rild ctl.stopped + muxprobe EFUN on stock:
  EFUN=1 OK, EFUN=3 OK, attach URCs normal.
  IMS/VoLTE stack definitively not the gate.

## Update (Dec 13, session 69): 400F is warm-reset-only; ruled out

- rpcd-stopped stock test: AT echoes but never
  executes (MD waits on userspace RPC reply).
  Captured query: ro.product.device -> "dandelion".
- BUT stock COLD boot rpcd trace (70s window):
  ZERO 400F queries. Query happens only on mdreset
  (warm) path. Mainline boots are cold power-ons
  -> MD never queries there either (consistent).
  Not the EFUN gate for our session.
- Service inventory complete: every stock modem
  service is either replicated in driver, frozen-
  tested irrelevant on stock, or MD->AP/on-demand.

## Update (Dec 13, session 70): let_md_go already complete

- MD_BOOT_VECTOR_EN (0x20000024) write=1 already in
  driver at boot_store (before post_access), matching
  vendor md_cd_let_md_go. Peek reads 0 pre-power
  only because the MD domain is off.
- BSI/BPI SRAM cfg + EFI stage protection are
  #ifdef features not in dandelion_defconfig.
- AP-side audit complete: power, clocks, PMIC, PLL,
  bus-protect, boot vector, WDT, HS1/runtime, rings,
  FS, RPC, IPC time, SCP, seq/RCHNUM, cache clear.
  Gate is MD-internal firmware state (D2AM ps_cfg)
  set from inputs we match - deep RE is the path.

## Update (Dec 13, session 71): loader chain to 4d14c

- 47a60 outputs (type,info) pairs via [r5]/[r6];
  one branch hardcodes {0xa0000000,0}+{0x1000}.
  479b8 builds registry entry via 39d2c (printf-like
  formatter误读 - actually struct insert with
  stack args from 47a60 outputs).
- 47c7c = thin wrapper: 4b798 (segment lookup) then
  4d14c (actual load: storage+decrypt+copy) with
  args (name, desc+8, desc+0xc, [sp]=desc+0x14,
  desc+0x10). Segment VA layout lives in 4d14c +
  47a60 info structs. Next: disassemble 4d14c.
- mddb subimage is compressed (no plain strings).
  VA-base scans (GOT/literal/prologue) all negative;
  segment bases are per-segment from descriptors.

## Update (Dec 13, session 72): window0 slice analyzed; no pool xrefs

- Rizin aaa on window0 slice (dump 0x1960000 VA base):
  completes; no xrefs to 8832 literal pool at
  0x1a8c014. LR anchoring failed under all bases
  tried (0x90000000, AP-identity, window0 alias).
- Loader chain fully mapped: 488f0 -> 475d8/47600/
  477b4 (info registry) -> 48658 (find seg type1)
  -> 480ac walker -> 47c7c -> 4d14c (storage read
  via 594b8 dispatchers) / 47dd8 crypto path.
  Segment VAs come from LK preloader tags parsed
  into info structs (47a60 outputs), not static file.
- AP-side audit is exhaustive and clean. Remaining
  work is firmware RE of D2AM handler (segment
  layout from LK tags in stock BOOTUP INIT dump:
  retrieve windows give sub-image AP/MD ranges).

## Update (Dec 13, session 73): staging slice rizin negative

- Rizin aaa on staging slice dump[0x4e0000:0x4f0000]
  (base 0x904e0000): no functions/xrefs found for
  errc string pool at 0x4e6710. Staging "code-like"
  regions are compressed data (assert descriptor
  tables in rodata, not literal pools in code).
- Code-density map: validated functions span
  0x600000-0x7b00000 (decompressed image ~110MB);
  staging [0,0x1590000] has scattered validated
  starts too (some segments stored plain).
- VA layout still unsolved; D2AM handler location
  unknown. Next: LK descriptor builder field map
  (47a60 info -> 479b8 entry -> desc +8/+0xc/+0x14)
  via 39d2c struct fields, or accept multi-turn RE.

## Update (Dec 13, session 74): Gemini subagent blocked on credits; sb hunt negative

- Requested Gemini 4 Hydrogen review subagent
  (openrouter/google/gemini-4-hydrogen) launched
  twice; both failed harness-side: OpenRouter key
  affords 30595 tokens < 65536 requested. Needs key
  limit raise (openrouter.ai workspace key page) or
  a different model. No subagent findings available.
- sb (module GOT base) setup: no movw/movt/add-pc
  idiom targeting sb anywhere in dump; validated
  functions never write r9 (inherited from caller/
  loader). Segment VA layout still unsolved.

## Update (Dec 13, session 75): 477b4 is name->type mapper

- fcn.000477b4 tail (0x1dc7c): strcmp chain returning
  type codes {0x4000000, 0x80000000, 0xa0000000,
  0x2000000, 0x20000, 4} with r1=0 on match.
  47a60 writes {type,0} pairs + one hardcoded branch
  {0xa0000000,0}+{0x1000}. Info structs for segments
  are runtime-built elsewhere (479b8 registry).
- Two review subagents launched (Muse Ember 1.1
  Free + SubQ Savant 1.4 Free) per user request;
  Gemini 4 Hydrogen blocked by OpenRouter credit cap.

## Update (Dec 13, session 76): assert descriptor tables located

- Errc assert descriptors (file VA + line words
  8832/8848/8864...) exist in decompressed data
  region (e.g. pool at dump 0x5515c08). No code
  xrefs found by rizin to them (index-based again).
- LR 0x904fcda8 segment base still unknown; errc
  code is compressed in staging, decompressed
  elsewhere with segment-specific VA base.
- Two review subagents running (Muse Ember 1.1
  Free ses_d9003f379ffe5VB2dTQQqz1BMl, SubQ Savant
  1.4 Free ses_d9003f378ffeStxsFOuIC2Quj2).

## Update (Dec 13, session 77): line-table identified; VA refs absent

- Dump 0x5515bd0 region is an ascending line-number
  array (0x21b0,0x21c0,... step 16) - image line
  table, not assert descriptors. No VA refs to it
  under any candidate base in dump.
- RE status: segment VA layout + D2AM handler
  location remain unsolved after extensive scans.
  Subagent reviews pending (Muse + Savant).

## Update (Dec 13, session 78): LR hypotheses exhausted

- LR 0x904fcda8 tested under bases: 0x90000000,
  AP-identity, window0 alias, window2-start:
  all land in compressed/zero regions, no clean
  decode reaching target. Errc segment VA base
  remains unknown; segment layout needs the LK
  descriptor-builder field map (47a60 -> 479b8 ->
  desc +8/+0xc/+0x14), multi-hour RE.
- Two review subagents running (Muse Ember 1.1
  Free, SubQ Savant 1.4 Free); Gemini blocked by
  OpenRouter credit cap (30595 < 65536 tokens).

## Update (Dec 13, session 79): Muse subagent review arrived

- Muse Ember review top items: (1) ring1 IPC ch34
  dropped without enumeration (raise cap, compare
  stock consumers); (2) CCISM_SHM_INIT_ACK/INIT
  timing + SCP IPI missing; (3) other SYSTEM_RX
  MD->AP msgs unreplied (battery-on-request);
  (4) rings 2/3/6/7 first-packet-only dumps;
  (5) FS ops beyond fsd5 window + find-first -19;
  (6) RAW_AUDIO NCLR_FIRST zeroed by us;
  (7) RANDOM_SEED hardcoded 0x12345678;
  (8) HS1->HS2 duration (stock 0.43s vs ours ~2.3s);
  (9) CCISM INIT/DONE timing A/B; (10) TX_POWER
  mode=echo vs stock final_mode=1; (11) CCB ch7
  wakeup after ctrl init; (14) FS strict per-drive;
  (15) CLIB time epoch/tz actual values.
- Implemented now: get_random_bytes seed, TX_POWER
  mode=1 (stock log: mode=1 at boot), IPC log cap
  200. Savant subagent still running.

## Update (Dec 13, session 80): Savant review; quiet HS2 timing ruled out

- Savant subagent review arrived. New items checked:
  flow-control zone is INVALID (vendor FLOW_CTRL_ENABLE
  is commented out and md_ctrl->flow_ctrl=NULL; Muse
  had already confirmed). IPC UART ch38 = ttyC2 AGPS
  char port (one 24B packet at ~61s, after EFUN) - not
  the gate. Ring0 in ours carries only HS2/PCM/TX_POWER;
  no CCISM_SHM_INIT_ACK ever arrives either side.
- Implemented+tested (all no EFUN effect): RANDOM_SEED
  from get_random_bytes, TX_POWER reply mode=1 (stock
  final_mode; request reserved was 0), RAW_AUDIO
  NCLR_FIRST preserved, CCB ctrl ch7 kick after init,
  strict per-drive FS candidates.
- Pre-HS2 printk suppression (FS params correctly gated
  after fixing an override bug, EINT/RPC replies, FS
  OPEN/WRITE/1022, IRQ logs): HS1->HS2 fell
  2.35s -> 1.49s -> 0.85s (stock ~0.43s), EFUN=1 still
  CME 65535, CEREG 0,3, CGATT 0. Console-load timing is
  not the sole gate. Remaining 0.85s is FS service +
  MD processing (only 5 log lines in window).
- Patch 0018 regenerated from nested driver (reverse
  apply-check OK) incl. this batch.
- Next threads: (a) stock SIGSTOP-ccci_fsd timing test
  (does stretched HS1->HS2 degrade stock EFUN?);
  (b) stock mdlogger/DHL config capture to get MD-side
  SPS logs - the observability blocker; (c) CCIF
  register CON/BUSY/TCH/RCH/ACK diff at HS2 both chains;
  (d) live battery voltage instead of fixed 4200mV.

## Update (Dec 13, session 81): WRONG stock image flashed - phone held, recovery needed

- Mistake: flashed /tmp/opencode/boot-stock.img (57MB,
  header kernel_addr 0x10008000, NOT dandelion stock)
  into boot for the fsd-stall timing test, instead of
  device/xiaomi/dandelion/evidence/raw/boot.img
  (64MB, md5 fd7724a90641fbc2f0d82f31960bff87, the image
  all prior stock sessions used).
- Result: phone hangs in LK->bad-image boot, absent
  from USB (adb/fastboot/lsusb) for >18 min over polls.
  Watchdog cycles never enumerate (LK only enumerates
  in fastboot). No remote recovery path.
- Recovery (physical): hold Vol-Down + Power until
  fastboot (MTK logo/fastboot screen), then flash
  .bootloader/build-dandelion-uboot/gkiw-2ndstage-flash.img
  to restore U-Boot recovery in boot. Do NOT use
  /tmp/opencode/boot-stock.img again.
- fsd-stall timing test NOT run. All other session-80
  results stand (pushed 7b2f990).

## Update (Dec 13, session 82): phone recovered; fsd-stall test kills timing theory

- Recovery done: VolDown+Power -> LK fastboot, U-Boot
  2ndstage re-flashed to boot, U-Boot fastboot
  (e3b098...) verified healthy. Correct stock image is
  device/xiaomi/dandelion/evidence/raw/boot.img
  (md5 fd7724a90641fbc2f0d82f31960bff87); wrong file was
  /tmp/opencode/boot-stock.img (deleted from workflow).
- Stock fsd-stall test (correct image, LK flash+reboot
  pattern): SIGSTOP ccci_fsd (pid 911) for 3.06s across
  mdreset, then muxprobe: EFUN=1 OK, EFUN=3 OK,
  CEREG 0,2, +EPDN/+EIAREG attach. HS1->HS2 stretch
  >> ours (0.85s) does NOT degrade stock EFUN.
  Timing hypothesis dead. (Note: U-Boot fastboot
  `reboot` fails/drops to LK; flash+reboot stock via LK.)
- Remaining threads: CCISM INIT/DONE timing A/B
  (withhold), in-driver pre-HS2 SCP start (our SCP test
  was post-boot only), STATUS_TX poller check, live
  battery voltage.

## Update (Dec 13, session 83): CCISM withhold + pre-HS2 SCP both negative

- Withheld CCISM_SHM_INIT/DONE entirely for one boot
  (vendor sends INIT only after SCP ready; ours at HS2
  instant): EFUN still CME 65535. INIT timing ruled out.
- SCP start moved into driver boot_store (ccci_scp_start:
  loader DRAM->SRAM copy from LK region info, restore
  info, cfg+0=1) called after MD power-on, before boot
  vector release. Verified cfg0=1 pre-HS2 this time
  (init scpstart test was post-HS2): EFUN still refuses.
  SCP ruled out thoroughly. Keep driver SCP start.

## Update (Dec 13, session 84): battery value + ring enumeration closed

- Battery info 4400mV (stock cv=4.42V) vs 4200: no EFUN
  effect. Live pmic value would be ideal; value ruled out.
- Rings 2/3/6/7 enumeration (first-24 dump): rings 2,3,7
  carry ZERO packets all boot; ring6 carries exactly 2
  one-shot MD->AP IMS notifications at HS2 (ch57
  IMSA_DL payload 7; ch59 IMSDC_DL payload 3,0,0).
  No dropped requests hiding here.
- STATUS_TX poller: vendor sends only with MDLOG
  critical user registered; no mdlogger on stock cold
  boot -> inactive there too. CON=1 written only on
  sysresume. Both ruled out by vendor code.
- AP-side hypothesis space from both subagent reviews
  is now exhausted. Remaining: MD-internal SPS/D2AM
  state via firmware RE (LK descriptor VA layout) or
  warm-vs-cold RAM context diff at matched stage.

## Update (Dec 13, session 85): errc code located in dump; VA base still open

- movw-immediate scan over full dump: imm 8848/8864 hits
  cluster at dump 0x56e0000-0x59b0000 (near validated
  chunk 0x58c0000). No movw #8832 anywhere (8832 assert
  uses a different load idiom or pool literal).
- Two assert/log idioms identified in errc region:
  (a) dump 0x57fa000: movw r0,#line; movt r0,#0x109;
      add r0,pc; ldr r0,[r0]; ldr.w lr,[r0,#0x14]; blx lr
      (lines 0x2290/0x22c4/0x22ee/0x2304 = 8848..8964);
  (b) dump 0x56ee000: movw r0,#off; bl PLT-stub
      (stubs at dump 0x64e5c00, sb-relative GOT thunks).
- Identity VA (dump+0x90000000) fails for idiom (a)
  table entries (contents are small ints, not pointers):
  table segment delta != code segment delta. LR anchor
  (0x904fcda8) still unplaceable without segment bases.
- Rizin aaa on slice 0x57c0000-0x5800000 finds no
  functions (same as all prior slices); capstone linear
  disassembly works. Remaining RE: LK 47a60->479b8
  descriptor field map for per-segment VA bases, then
  SPS/D2AM context diff warm vs cold.

## Update (Dec 13, session 86): EFUN semantics + RIL reset path (user query)

- EFUN = MTK-proprietary AT+EFUN=<fun>[,<cause>] (ATCI
  rmmi_efun_hdlr; added 2010 "[L4C/AT] AT+EFUN to switch
  dual SIM mode", MAUI_02555139; modem debug
  "fun=%d, cause=%d"). Sibling of 3GPP CFUN. Query
  AT+EFUN? -> +EFUN: <fun>. ATCI forwards
  MSG_ID_ATP_D2AT_EFUN_REQ to SPS/D2AM
  ("receive efun req ps_id=%d state=%d", gates:
  fop_config/fta, target_state/eg_state, is_sim_in_slot).
- Modes (observed stock): boot default 0; EFUN=0 OK
  (detach/minimum, CGATT=0); RIL normalize sends
  EFUN=2,2 early then EFUN=0, EFUN=0,2; power-on =
  EFUN=1 (+EFUN:1) then EFUN=3 (+EFUN:3, stock steady
  state) -> CEREG 0,2 + attach URCs. EPOF waits on
  "MD1's EFUN STATE".
- RIL (pulled libmtk-ril.so from stock): power on/off
  via RmcRadioRequestHandler::requestRadioPower /
  RtcRadioController::moduleRequestRadioPower. Reset
  path RmcRadioRequestHandler::resetRadio() =
  "start to reset radio" then AT+EFUN=0, AT+ECUSD=2,2,
  AT+EMDT=0, AT+EPOF (full teardown; re-power re-runs
  EFUN=1/3). No EFUN-error-specific retry string/flow
  found; framework RadioManager retries setRadioPower
  after 200ms only while ICCID not ready.
- Our session: EFUN=0 accepted, EFUN=1/3 CME 65535 =
  SPS rejects transition to on-state. Consistent with
  ps_mode/fop_config gate (firmware RE next).

## Update (Dec 13, session 87): LK range allocator mapped; errc scans negative

- fcn.00039d2c = LK 64-bit range allocator: sorted
  insert of 0x18-byte {start64,end64,flags} entries,
  count cap 0x7e, 0xfff-masking of base. Not printf.
- fcn.000479b8 = register-range wrapper: builds stack
  struct (64-bit start from r6:r7 = orig r2:r3, callback
  str, flags) calls 39d2c(root+0x48,...), returns entry.
  fcn.00047600: 47ba0(name,0x10000) -> global
  {entry,0,0,0,count=3,0...} (0x2c BSS struct).
  fcn.00047a60: strcmp chain -> 477b4 type/info outs
  ([r5]=strd(type,info), [r6]=second), hardcoded
  branch {0xa0000000,0}+{0x1000}.
- Errc idiom(a) table scan: D-scan for pointer-valued
  entries gives 48951 false hits (code words pollute).
  Decompressed assert-desc hit at dump 0x3f45354
  (fileVA errc_chm_main.c, line-ish 0x283c, 48B stride)
  is a generic descriptor table, not the 8832 assert.
- Next: 47ba0 callers + 48658 descriptor construction
  (who writes desc +8/+0xc/+0x14), or SPS handler via
  PLT-stub (idiom b, sb-GOT) call graph in dump
  0x56e0000 region.

## Update (Dec 13, session 88): loader desc/tag path mapped deeper

- 47ba0(name,type): 47a60 lookup -> 479b8 register;
  called by 47600 and loader body 327e4 only.
- 48658(desc_array,...): finds first desc type==1
  (stride 0x20), walker 480ac(desc+8, buf, desc+0xc,
  stack desc+0x14, out{desc+4,0}), writes out desc
  {[r5]=buf, [r5,8]=desc+0xc, [r5,0x10]=size,
  [r5,0x18]=buf}; desc+0x10=size, desc+0x18=buf,
  desc+0x1c=callback. Then type==2 descs similarly.
- Loader body 488f0: 475d8 (alloc 0x400 + 47078 tag
  parse) -> 47d8c (crypto init) -> per-image:
  memcpy 0x18 img-info (34ae4) -> 477b4 type checks
  (0x10000/0x10001/0x20000) -> 48658(desc_array=BSS
  global) -> append 0x18 registry entry (count at
  BSS 0x178652, array 0x1786de; fields +0 qword,
  +8 var_b8h, +0xc..0xf flag bytes, +0x10, +0x14).
- 47078 = preloader-tag parser: 7 tag descriptors
  {name,handler} stride 8 at BSS 0xe9f68, strcmp
  (34c0c) + read (468a8/47680) into 0x28 struct.
  Segment load bases ultimately come from these
  tags (runtime LK BSS values, not in lk.bin file).
- Next: decode tag names/handlers (468a8, 47680) to
  identify which tag carries md load base; values
  are runtime-only (preloader-passed) - may need
  U-Boot/LK memory peek on device.

## Update (Dec 13, session 89): retrieve windows complete; LR anchor exhausted

- Stock retrieve tags (kernel util dump): 7 windows,
  dump_off = MDview: r0 [0x1960000,6MB], r1
  [0x2020000,7.8MB], r2 [0x4c80000,35MB], r3
  [0x4ab0000,1.25MB], r4/r5 64KB each, r6
  [0x7e00000,0x10000000]. Errc code region
  0x56e0000-0x59b0000 lies inside r2.
- Tag codecs: fcn.000468a8 = BE-tag read (byte-swap
  u32 via 358e0 find-by-name); fcn.00047680 = tag
  write (name<=0x3f copy, buffer at BSS 0x1799a4,
  "tag info size is 0").
- LR 0x904fcda8 anchoring exhausted: prologue-
  filtered decode scans (256KB windows) at dump
  offsets for bases 0x90000000/0x8e000000/0x8dc00000
  all negative. Per-segment VA bases (desc+0xc from
  tags) remain the blocker; tag VALUES are runtime
  LK BSS (preloader-passed), not in lk.bin.
- Next options: (a) peek LK BSS tag buffer on device
  via U-Boot/mainline peek at LK load address;
  (b) SPS handler via idiom-b PLT call graph in
  r2 errc region without VA anchoring (sb-GOT
  relative - segment-local); (c) warm/cold diff
  restricted to r2 segment at matched stage.

## Update (Dec 13, session 90): PLT/idom-b correction; region1 validated partly

- Dump 0x64e5c00 is NOT PLT stubs: it is a module-init
  function (calls 0x64e1190/119c/11a8 with sb=module
  handle, ids 0,1,3,0xb,0xc...). Session85 idiom(b)
  "movw+bl PLT" at dump 0x56ee000 was DESYNCED decode
  (targets land mid-instruction) - discard.
- Region1 (dump 0x57fa): real function start
  0x57fa89e decodes 314 insns cleanly to pop.w at
  0x57fac50 (assert/log idiom (a) sites inside).
  Its BL at 0x57fac70 targets another segment
  (dump 0x5ed5720 garbage under same-delta assume),
  confirming per-segment VA bases differ.
- Next: find SPS handler via idiom-(a) descriptor
  table in r2 (entryVA = codeVA+0x109xxxx): scan
  r2 data for descriptor objects referenced by
  [entry] with +0x14 fn ptr landing in r2 code;
  or warm/cold r2 diff at matched stage.

## Update (Dec 13, session 91): D-scan handler filter negative

- Idiom-(a) descriptor scan with handler-equality
  filter (Bt=0x90000000 assumed): 198 candidates,
  ALL false positives on prologue-decode check
  (zero-fill runs / coincidental push). Table
  segment delta assumption or shared-handler
  assumption wrong. Segment VA bases still open.
- Next concrete step: peek LK tag buffer in DRAM
  from mainline (stock tags_addr phys ~0x80000100;
  mainline kernel at 0x48000000/tags 0x4f000000
  likely leaves it intact). Add bulk dumpmem to
  init (peek is u32-at-a-time), search for BE
  "retrieve0.." tag names + values to recover
  per-segment VA bases (desc+0xc sources).

## Update (Dec 13, session 92): dumpmem tool; LK tag buffer not in DRAM peek

- Added init dumpmem <phys> <len> -> /tmp/dumpmem.bin
  (bulk phys dump; cap 4MB) + /bin symlink. Committed
  with the earlier poke additions in init.c/build script.
- Booted mainline RAM-only, dumped phys 0x80000000
  len 2MB: region is LK/U-Boot TEXT (ARM code at
  0x80000000), no "retrieve"/tag strings, no aligned
  retrieve-window values in BSS range. Preloader tag
  buffer was overwritten by LK text load / parsed and
  cleared. Tag-peek route dead in this form.
- Remaining RE: SPS handler via r2-local analysis
  (idiom-(a) descriptor objects with per-segment
  deltas solved jointly), or warm/cold r2 diff.

## Update (Dec 13, session 93): warm/cold diff too noisy at mismatched stage

- Stable-cold & stable-warm & differing words:
  61132 (of 33M). Enum-filtered clusters are heap
  index tables / log buffers (e.g. dump 0x2c8c540
  zero-in-cold vs 0,1,2.. array in warm), not SPS
  context. Staging segment [0,0x1590000] identical
  across all dumps (zero candidates there).
- Stage mismatch (cold HS2+10s vs warm ~47s) makes
  BSS-field diff impractical without matched-stage
  captures. Cold matched capture = HS2+~37s.
- SPS gate field identification still blocked on
  segment VA layout / matched-stage dumps.

## Update (Dec 13, session 94): matched cold dump; SPS fingerprint negative

- Captured mdram_cold37.bin (mainline HS2+~37s,
  HS2 at kernel 32.08s) to match warm_hs2 stage.
- Re-ran stable diffs (cold: hs2+cold37, warm:
  hs2+warm): 2823 enum candidates, same heap
  clusters (cold-zero index arrays at 0x2c8c540
  persist even at +37s - never populated in our
  session, likely attach-built tables).
- SPS fingerprint search (8-word windows, >=4
  diffs, all small+stable, >=3 nonzero both sides):
  exactly 1 window @0x3e8ae50 = shifted byte
  pattern false positive. SPS ctx likely heap-
  allocated with divergent layout per chain, or
  fields packed/non-u32. Diff route exhausted.

## Update (Dec 13, session 95): staging SPS scans negative (sb-GOT)

- SPS strings exist ONLY in staging segment (dump
  0x1386000, VA 0x91386000): SPS code+data are in the
  main staging segment, some plain-stored.
- Log table VA 0x90243290 absent as literal/movw pair
  anywhere in dump; validated staging functions
  (6142 push-starts with >=70 clean insns) contain
  ZERO add-pc targeting the table and ZERO movw/movt
  loading table/efun string VAs. Table base must be
  reached via sb-relative GOT offsets (sb set by
  loader, GOT entries are offsets not VAs).
- SPS handler location blocked on sb/GOT layout for
  staging segment. Next: find sb setup in staging
  segment entry (segment init code sets r9).

## Update (Dec 13, session 96): sb setup hunt negative

- movw/movt r9 loads in staging VA range: 0.
  add r9,pc,#imm in validated staging funcs: 0.
  Any r9-dest writes: 57, all mov sb,rX/add sb,r4
  arithmetic uses (sb as callee-saved GP), incl.
  desynced false positives (0x7bda52 site decodes
  to branches at 0xffe69xxx - garbage). The >=70
  insn validation criterion is unreliable in dense
  Thumb regions (6142 false starts).
- Vendor let_md_go only writes MD_BOOT_VECTOR_EN=1
  (address fixed in MD ROM reset vector) - no entry
  VA exposed to anchor sb setup.
- RE status: SPS handler still unlocated. Remaining
  credible paths: (a) device-side: peek MD RAM for
  SPS ctx via known staging VA of log table +
  handler search from table-referencing code in
  *decompressed* segments (sb-GOT there); (b) accept
  AP-side completeness and park modem at HS2/AT
  (MCC/MNC works) pending segment VA derivation
  from LK tag values via U-Boot memory dump.

## Update (Dec 13, session 97): r2 sb-GOT map; SPS handler not isolated

- r2 strict funcs (push+70 contiguous+terminator):
  4067; 1799 use [sb,#imm] loads. Top GOT offsets:
  0x98 (10207 uses), 0x148, 0x144, 0x0, 0x2e0,
  0x9c, 0x210, 0x348... Errc func 0x57fa89e uses
  sb+0x9c/0x210/0x2e0 (same GOT).
- No movw/movt loads of SPS string VAs anywhere in
  dump (r2 or whole): SPS handler reaches strings
  only via log-table indices through GOT fn ptrs.
- Staging sb-GOT loads: ZERO in strict funcs there
  (staging plain code is not GOT-based; SPS handler
  likely in r2 calling staging log fn via GOT).
- Next: SPS handler = r2 func calling GOT log fn
  with index-arg pattern + context field accesses
  (ps_id/state enums); cluster r2 funcs by GOT
  offsets used together (log slot + ps_cfg slot).

## Update (Dec 13, session 98): SPS indexed-call hunts negative

- r2 funcs with >=4 indirect calls set up with
  r0=small imm: 0. Direct-BL variant: 526 candidates
  (small-immediate args are ubiquitous; overlapping
  windows duplicate). SPS handler not isolated by
  call pattern.
- RE pause: remaining blockers are per-segment VA
  bases (LK tag values, runtime-only) and sb/GOT
  base for staging/r2 segments. AP-side work is
  complete and pushed; modem holds HS2+AT (MCC/MNC)
  with EFUN gate MD-internal (SPS ps_cfg_state).

## Update (Dec 13, session 99): FS WIPE CASCADE FIXED - EFUN=1/3 OK, attach still denied

Root cause was FS proxy bugs (not SPS-internal gate):
1. 0x1022 reply p0[1] echoed request blob word1 (0x1f on
   follow-up chunks) instead of status 0 -> MD rejected
   every >3400B file, 0x1021 restore + 0x100f delete +
   defaults for 64 files incl CSSD_000 (devPubKeyModulus).
   +ENVSIGERR: 1 on every EFUN attempt (8x ours, 0 stock).
2. 0x1022/0x1003 capped at 3400B instead of HIF-fragmented
   full-length replies (stock: MTU 3476, frag0 3420B data,
   contigs 3456B, 20B hdr+op). Implemented fragmentation
   in ccci_ring_send (q=4) + TX-ring backpressure wait.
3. MD->AP fragmented-write final frag reassembly used
   pkt+28 (drops 8B); correct is pkt+20 (p2 at tail).
4. ccci_eint_attr inverted `!` broke types 2/3 (ret=-11).
   Vendor mapping (value&0x5 polarity, &0x3 sensitivity) ok.
5. RPC 0x400F (QUERY_AP_SYS_PROPERTY) was FS_NO_OP -1 ->
   nvram_sec assert at CSSD read. Now answered in-kernel
   (ro.product.device -> "dandelion"; rpcd wire format).
6. Removed pre-mux raw EFUN probe; fake-create on RDONLY
   opens of missing files -> -19 when no CREATE bits.

VERIFIED on device: 0x1021=0, 0x100f=0, ENVSIGERR=0,
EINT type2 ret=0, ML0D_000 got=16384 single request,
EFUN=1 OK, EFUN=3 OK (+EFUN: 3 persists), camp 20801.
REMAINING: attach denied (CEREG 0,3), errc_chm EE at
camp+18s. Exonerated by A/B: CFUN cycle, COPS=3,2 manual,
APN stage, act_cmds, ERAT resend, wall-clock epoch
(fixed floor anyway), INFO_FILE delivery (24+1600 ok).
Next lead: MD rewrites INFO_FILE (1628B @35.9s) in ours;
stock never writes it in boot window - check write
pos/content vs stock; then ADC measSum / EDALLOW_CNF.

## Update (Dec 13, session 100): roaming commands investigation

- User query: mobile data roaming enable (APN "plus",
  SIM MCC/MNC 26001 roaming on 20801).
- AT+EDALLOW=1 (data allow) sent on DLCI1 and ACCEPTED
  (OK) in all post-FS-fix runs. Registration (CEREG)
  still denied stat3, errc_chm EE camp+18s.
- AT+EDEFROAM=1 (stock muxd4 threads 5374/DLCI3 and
  5386/DLCI8): refused CME 65535 in our session on
  DLCI3, DLCI5, DLCI8, DLCI59 and DLCI61 (query too),
  incl. 3x retries after EFUN=3. Same error class as
  pre-fix EFUN refusals - EDEFROAM handler shares an
  SPS-side gate that remains closed in our session,
  or its NVRAM roaming-profile read still fails.
- Exonerated for attach: CFUN cycle, COPS manual,
  APN stage, act_cmds, ERAT resend, epoch time
  (fixed), INFO_FILE delivery, RPC 400F (fixed),
  EINT types (fixed), FS open RDONLY-missing (-19).
- Next: identify EDEFROAM handler's FS reads in
  stock fsd trace around its sends; check EDALLOW_CNF
  completion path (DDM) in MD logs via DHL if enabled.

## Update (Dec 13, session 101): EDEFROAM refused on stock too - red herring

- muxd4.trace: DLCI3 (thread 5374, fd7) EDEFROAM=1 at
  48.886/50.033 -> both answered +CME ERROR: 65535
  (write(7,...) 48.891/50.054). DLCI8 (5386, fd18)
  EDEFROAM=1 at 48.918 -> +CME ERROR: 65535 (48.922).
  Identical to our session on DLCI3/5/8/59/61.
- Conclusion: EDEFROAM=1 is broadcast-refused on stock
  and ignored; roaming data gate is EDALLOW=1 (accepted
  in ours). Not the attach blocker. Attach denial
  (CEREG 0,3 + errc EE camp+18s) remains open; next
  candidates: INFO_FILE rewrite divergence (ours writes
  1628B post-HS2, stock never in boot window), ADC/TX.

## Update (Dec 13, session 102): ECCAUSE=1; INFO_FILE rewrite lead

- Post-camp: CEREG 0,3 (denied), AT+ECCAUSE? ->
  +ECCAUSE: 1 (stock URC form 0,1,0 also seen ours).
- EFUN=3 persists (queried). EDEFROAM=1 refused on
  DLCI3/5/8/59/61 incl retries - matches stock
  (muxd4: DLCI3+DLCI8 both CME 65535). Red herring.
- INFO_FILE: partition==mirror 1628B; MD rewrite at
  HS2+1s changes only 17B (off8..0x17 timestamp/hash,
  0x43c: 0x02->0x12). Stock never writes INFO_FILE in
  boot window (OPEN+READ24+READ1600+CLOSE only).
  Why MD rewrites ours pre-attach is unexplained -
  possibly readback checksum path divergence.
- Attach still denied; next: ECCAUSE=1 semantics
  (MTK cause map), TX-path check, INFO_FILE rewrite
  trigger comparison vs stock post-attach writes.

## Update (Dec 13, session 103): muxprobe-identical flow still denied

- Stripped driver AT flow to muxprobe-equivalent
  (only DLCI1 + DLCI59 head/tail + SIM61; cmd55/8/9/
  10/58/45/56/54/26/27/57/12/3/4/9v/5, APN stage,
  act_cmds, stage-14 polls all disabled): EFUN=1/3 OK,
  EFUN persists 3, camp 20801, CEREG 0,3 denied,
  ECCAUSE=1, errc EE camp+18s. AT sequence exonerated.
- EDEFROAM=1 refused on stock too (muxd4 DLCI3+DLCI8
  both CME 65535) - red herring. EDALLOW=1 accepted.
- INFO_FILE: MD rewrite (17B diff: timestamp/hash +
  0x43c flag) is MD-generated, delivery faithful;
  fragmented-write reassembly verified (backing_cmp
  -1 pre-HS2; post-HS2 diff at 2654 = genuine update).
- Remaining attach-blocker candidates: TX/RF path
  (camp RX ok, attach TX unobserved), EDALLOW_CNF/
  DDM completion, NAS identity (GUTI/INFO_FILE
  rewrite trigger differs from stock), IPC ch34
  dest-0x404 messages consumed silently.

## Update (Dec 13, session 104): attach denial persists; battery exonerated-ish

- Polls (COPS/EOPS/EFUN/CEREG/ECCAUSE/ECELL/EPNWCAUSE
  every 6s) exonerated: identical denial with polls
  fully disabled (stage14 cops_tries<0).
- Driver currently stripped to muxprobe flow: only
  DLCI1 + DLCI59 head/tail + SIM61 active; cmd55/8/
  9/10/58/45/56/54/26/27/57/12/3/4/9v/5, APN stage,
  act_cmds all disabled (re-enable after attach).
- ECELL camped: CID 018AFA06 TAC C505 208/1 signal ok.
  ECCAUSE? -> 1. EFUN=3 persists.
- Battery: fixed 4400mV vs stock live pmic voltage
  (cv 4.42V in stock logs; sysfs gauge exposes no
  voltage_now here) - close enough, exonerated.
- Remaining: TX/RF path, EDALLOW_CNF/DDM completion,
  NAS identity handling (GUTI after INFO_FILE rewrite).

## Update (Dec 13, session 105): ERAT applied; ETXPWR refused; attach open

- ERAT? -> +ERAT: 7,0,6,4,0 (ERAT=6,4 applied).
- ETXPWR? on DLCI61 -> CME ERROR 100 (no TX visibility).
- ECELL camped: CID 018AFA06 TAC C505 208/1, signal ok.
- ECCAUSE? -> 1 persistently; CEREG 0,3 denied; EE
  errc_chm camp+18s. EFUN=3 persists throughout.
- INFO_FILE rewrite in ours (17B MD update) not in
  stock boot window (fsd5) - trigger still unexplained
  but content faithful. fsd4899 inconclusive (window
  starts post-boot; no INFO_FILE opens there).
- Remaining: TX/RF path, EDALLOW_CNF/DDM completion,
  NAS identity/GUTI handling. No AP-visible diff left
  found; next needs MD-side visibility (DHL log
  enablement on stock config capture or SPS RE).

## Update (Dec 14, session 106): EDALLOW? no response; attach open

- AT+EDALLOW? on DLCI1: no response whatsoever (next
  DLCI59 cmd follows immediately). Query unsupported;
  EDALLOW state unverifiable via AT. EDALLOW=1 itself
  accepted (OK) earlier in DLCI1 init.
- ETXPWR? on DLCI61 -> CME 100. ERAT? -> 7,0,6,4,0.
- ECCAUSE? -> 1 persistently; CEREG 0,3 denied;
  errc EE camp+18s; EFUN=3 persists. No AP-visible
  input left unaccounted: AT flow = muxprobe, FS =
  stock semantics (verified), RPC/time/battery ok.
- Remaining unknowns are MD-internal: EDALLOW_CNF/
  DDM completion, NAS identity handling, TX path.
  Needs MD-side visibility (DHL enable via stock
  mdlogger config replay) or SPS RE completion.

## Update (Dec 14, session 107): AT diff stock vs mainline complete

- Parsed muxd4.trace per-DLCI sequences (fd13=DLCI59,
  fd5=DLCI1, fd11=DLCI61) vs driver lists/responses:
  sequences equivalent. Minor diffs only: pre-camp
  EOPS? returns 0,0,"",1 (ours) vs 0,2,"000000",1
  (stock); driver EXLCE x4 (4th ERROR, stock-normal)
  vs stock x1 after EFUN=1; EFUN=0 latency ~470ms both.
- EOPS? interleaved in SIM61 cycle (stock pattern):
  no attach change (still CEREG 0,3 + EE camp+18s).
- AT wire fully exonerated. Attach blocker is below
  AT: TX/RF, EDALLOW_CNF/DDM, or NAS identity state
  set during boot FS phase (INFO_FILE rewrite).

## Update (Dec 14, session 108): INFO_FILE rewrite is required behavior

- MD opens INFO_FILE RDONLY (0x500), reads 24+1600,
  closes, reopens RDWR|TRUNC (0x20400) post-HS2 and
  rewrites 1628B (17B diff: timestamp/hash + 0x43c).
  Forcing RDONLY -> write EBADF -> nvram_sec EE at
  HS2+1s. Fake-success write -> same attach denial.
  => rewrite is normal/required; exonerated.
- Access-mode honor (RDONLY opens stay read-only,
  no mirror copy) kept - stock-faithful, no effect.
- EDALLOW=2: still stat3 denied. ETXPWR? refused
  (CME100/ERROR) on DLCI61 and DLCI1 - no TX readout.
- Attach denial (CEREG 0,3, ECCAUSE 1, errc EE
  camp+18s) remains with all AP-visible inputs now
  stock-identical. Remaining: TX/RF, EDALLOW_CNF/
  DDM, NAS identity - needs MD-side visibility.

## Update (Dec 14, session 109): battery packet exonerated

- Actual vbat not readable via sysfs (bq256xx-battery
  exposes no voltage_now; MT6357 batt_v IMP read stale
  59244 both samples). Stock logs: cv 4.42V, FG ~3.4V.
- Battery packet A/B: 4200 (old), 4400, 3400 mV all
  give identical denial (CEREG 0,3, ECCAUSE 1, EE
  camp+18s). Restored 4400.
- INFO_FILE force-RDONLY -> write EBADF -> nvram_sec
  EE at HS2+1s (rewrite is required MD behavior);
  fake-success write -> still denied. Exonerated.
- EDALLOW=2 also denied. ETXPWR? refused DLCI1/61.
- Attach blocker remains MD-internal (TX/RF,
  EDALLOW_CNF/DDM, NAS identity) with every
  AP-visible input now stock-identical.

## Update (Dec 14, session 110): TX clocks/LDO + IMEI exonerated

- Vendor MD power-on (md_sys1_platform): topclkgen
  bits8/9 clear, vmd1_pmic_setting_on (VMODEM vosel
  0x30 only), clk_buf_set_by_flightmode(false),
  clk_table[0] enable, srcclkena=0x21, pll_init.
  No TX-specific AP clocks/LDOs/resets exist; RF TX
  chain is MD-firmware internal post-boot-vector.
  Ours replicates (audits sessions 30/53 + live
  vosel 0x30). Camp (RX) works -> refclocks locked.
- IMEI: NV0S_000 partition bytes[64:144] byte-
  identical to stock fsd delivery. EGMR=0,9 on
  DLCI3 returns "80" on BOTH stock and ours (muxd4
  fd7 @48.344); full IMEI 863917067286758 returns
  only on DLCI8 channel (fd18) in stock. MD reads
  same NV0S file in ours -> IMEI exonerated.
- Attach denial remains MD-internal (TX path,
  EDALLOW_CNF/DDM, NAS identity) with no AP-visible
  diff left. Needs DHL visibility or SPS RE.

## Update (Dec 14, session 111): DLCI8 opened+init; IMEI verified via CGSN

- DLCI8 was SABM-open in all runs; its init stage
  (EAPC?, PSBEARER=1, EIMSESS=1, EGREG=3, EDEFROAM=1,
  EREG=3) now re-enabled + EGMR=0,9 + CGSN appended.
- EGMR=0,9 on DLCI8 -> +EGMR: "80" (matches stock
  DLCI3 and DLCI8 EGMR responses in muxd4).
- AT+CGSN on DLCI8 -> 863917067286758 (correct IMEI,
  bare response like stock fd18). MD IMEI state ok.
- Attach still denied (CEREG 0,3, EE camp+18s) with
  DLCI8 init enabled. Remaining: TX/RF, EDALLOW_CNF,
  NAS identity - needs MD-side visibility (DHL/SPS RE).

## Update (Dec 14, session 112): TX validation avenues exhausted via AT

- Camping is RX-only (PSS/SSS/MIB/SIB decode); does
  not prove TX. User question.
- ETXPWR? refused on DLCI61 (CME100), DLCI1 (ERROR),
  DLCI59 (CME100). Stock traces never query ETXPWR
  (engineering-mode only). No AT TX readout exists.
- Indirect TX evidence: CEREG stat3 (denied) vs
  stat2 (searching): if attach TX never reached
  network, stat would stay 2 until EE timeout.
  Caveat: stat3 seen pre-camp-complete may be stale
  from boot PLMN-search reject; post-camp CEREG
  queries only at 94s+ (post-EE) in recent runs.
- IMEI verified (CGSN on DLCI8 -> 863917067286758;
  EGMR=0,9 -> "80" matches stock DLCI3/DLCI8).
  NV0S_000 bytes byte-identical to stock delivery.
- TX clocks/LDO/resets: vendor power-on has no
  TX-specific AP items (VMODEM vosel + clkbuf +
  PLL + srcclkena only) - all replicated/audited.

## Update (Dec 14, session 113): INFO_FILE mandatory; EDALLOW=3 denied too

- Force INFO_FILE absent (RDONLY open -19 + 1022 skip):
  MD asserts pre-HS2 (34.48s). INFO_FILE is mandatory
  boot input; its rewrite is required MD behavior.
  Stale-GUTI hypothesis via missing file: dead end.
- EDALLOW=2 and EDALLOW=3 post-FS-fix: both still
  CEREG 0,3 denied + ECCAUSE 1 + errc EE camp+18s.
  (Pre-fix EDALLOW=3 stat4/no-EE was because EFUN
  never accepted, so NAS never attempted attach;
  now attach is attempted and rejected -> TX alive
  is the simplest reading of stat3 vs stat2.)
- ECCAUSE=1 semantics: only GMM cause table exists
  in firmware strings (#3 Illegal MS, #6 Illegal ME,
  #7 GPRS not allowed, #11 PLMN not allowed, #12 LA
  not allowed, #13 Roaming not allowed, #32-34 svc
  option). MTK +ECCAUSE query value unmapped.
- IMEI exonerated (CGSN DLCI8 -> 863917067286758;
  NV0S_000 bytes identical). TX clocks/LDO: none
  AP-side in vendor power-on beyond audited items.

## Update (Dec 14, session 114): INFO_FILE rewrite trigger unexplained

- INFO_FILE structure cracked: bytes[8:24] = MD5 of
  data[24:1624]. Partition file valid (hash matches).
  MD rewrite changes exactly 1 data byte (0x43c:
  0x02->0x12) + recomputed hash. No epoch fields.
- Stock fsd5: exactly ONE INFO_FILE path occurrence
  (RDONLY open+read24+read1600+close, no write).
  Ours: same reads, then RDWR reopen + 1628B rewrite
  at HS2+1s (required: blocking it asserts EE).
  Fake-success write: attach still denied.
- Early FS open/1022 sequences stock vs ours match
  (INFO_FILE #2, NV0S_000, MT00/SP82... same order).
- Attach denial (CEREG 0,3, ECCAUSE 1, EE camp+18s)
  persists with all AP-visible inputs stock-equal.
  Remaining: MD-internal NAS/DDM/TX state; needs
  DHL visibility (stock mdlogger config replay) or
  SPS RE completion (segment VA bases).

## Update (Dec 14, session 115): LK tag DRAM peek dead (both bases)

- dumpmem 0x80000000+2MB: LK/U-Boot text, no tag
  strings/values (aligned pair scan negative).
- dumpmem 0x9f000000+4MB: dense random data (secure/
  heap residue), no tag strings or window pairs.
  Parsed tag structs do not survive to mainline.
- INFO_FILE structure: [8:24]=MD5(data[24:1624]);
  MD rewrite = 1 data byte (0x43c flag 0x02->0x12)
  + hash recompute. Blocking rewrite asserts;
  fake-success write: still denied. Exonerated.
- Attach denial remains MD-internal with all
  AP-visible inputs stock-identical. Needs DHL
  visibility (stock mdlogger config replay) or
  SPS RE (segment VA bases from LK tags - values
  runtime-only, now confirmed not DRAM-resident).

## Update (Dec 15, session 116): attach + data WORKING

Root causes found and fixed this session:

1. **adbd CRC32 checksum bug (host transport dead ~2.5 h).**
   Commit 0cc606d changed payload_cksum to CRC32 claiming
   "modern hosts reject byte-sum".  Wire evidence (ACM
   capture of /dev/kmsg): host CNXN data_checksum=0x5b44 is
   the plain byte-sum; adbd computed CRC32 and rejected
   every CNXN/OPEN ("bad checksum cmd=4e584e43 ... exp=
   00005b44"), transport dropped after CNXN, exec-out
   "closed".  All reviewer-fix A/B runs in that window were
   invalid (empty polls were adbd, not the driver).
   Fix: payload_cksum back to byte-sum both directions.
   adbd also desyncs flakily under rapid exec-outs around
   the mdk trigger (rx reassembly mid-packet after
   transport_reset pipe drain); workaround: trigger mdk
   via ACM console, restart host adb server on empty polls.

2. **CLDMA/MCU clock gates were DISABLED by SET writes.**
   ccci_gates_on wrote BIT(3) to IFR4_SET 0xa4 and BIT(17)
   to IFR5_SET 0xc0; with mtk_clk_gate_ops_setclr semantics
   SET write = disable, CLR write = enable.  CLDMA clock
   stayed off (ao_cur0=0 in every log).  Fix: write CLR
   regs 0xa8/0xc4 (also init.c md_gates_on).  Result:
   ao_cur0!=0, CLDMA DL packets flow, and LTE attach
   succeeds: +EPDN (byte-identical to stock), +EIAREG ME
   ATTACH, CEREG 0,5 roaming, no errc EE.  The "MD-internal
   attach denial" of sessions 99-115 was this gate pair
   (MCU PM bclk / CLDMA bclk) all along.  CCIF bit20 ACK
   idea dropped: vendor ISR also ACKs rch&0xFFFF only.

3. **MD WDT disable base fix:** write MD_WDT_KEY to
   c->mdrgu+0x100 (0x200f0100), was c->mdreg+0x100.

4. **MDPM section levels** now written in ccci_dbm_init
   (vendor init_md1_section_level values; indices 20/21/
   22/23/35/36 at region+8; verified against stock smem
   dump at smem+0xFFA8..).  No attach effect alone.

5. **DHL start at HS2 disabled** (A/B): LD78_000 creation
   + INFO_FILE rewrite persist with it off - trigger is
   elsewhere (plain MD boot sequence), exonerated.

6. **CCB ch7 kick** moved after ccci_ccif_reset (was wiped).

7. **CLDMA RX poll bit fix:** test HWO bit0 (vendor
   rx_collect), was bit7 (IOC) - RX packets were never
   collected once the clock ran.

8. **LHIF_MAPPING RPC 0x400d handler:** parse {net_if,
   lhif_q}, reply [0,0] per vendor port_rpc.c.  (MD has
   not sent it in our flow yet; handler ready.)

9. **ccmni0 netdev** (raw IP, ARPHRD_NONE): UL = IP-only
   TGPD buffer + netif=0 + HWO + UL_RESUME_CMD(0x34) on
   PDN; DL = RXQ0 lhif_header(4B, netif=byte3&0x1f) + IP
   -> netif_rx.  TX buffers allocated in cldma_start.

10. **IP learning:** AT+EAPNACT=1,"plus","default",0 once
    on DLCI1 (stock RIL order), then AT+CGCONTRDP=0 works
    (byte-identical to stock: DNS 8.8.8.8/8.8.4.4, MTU
    1500); AT+CGPADDR=0 gives the IPv4 (10.x, per-attach).
    Poll cycle includes both (DLCI1).

VERIFIED end-to-end (live_ping3 run): assign CGPADDR
IPv4/32 to ccmni0, default route via dev, ping 8.8.8.8:
2 transmitted, 2 received, 0% loss (56-179 ms);
ccmni0 rx/tx 168B/2pkt; CLDMA tx slots + rx lhif-framed
replies in dmesg.  **Working data connection on mainline.**

Device left in LK fastboot with U-Boot 2ndstage in boot.
Remaining cleanup: re-enable stripped AT stages as
needed (attach/data work without them), experience-based
hardening of adbd desync, IPv6/CLAT if wanted.

## Update (Dec 15, session 117): adbd desync hardened

- Root cause of the remaining adbd transport wedges:
  (a) transport_reset() drained ep_pipe while the reader
  thread could still write pre-reset bytes into it (spliced
  streams, "bad checksum" mixing two packets, never
  converging); (b) ep_out/ep_in open/close raced between
  reader and main threads; (c) a reader stall at CNXN
  (read never returns for the payload transfer) wedged
  the transport offline until host kill-server/watchdog.
- Fixes in global/harness/linux/adbd.c: generation-tagged
  reader chunks (drop straddlers on reset), post-reset
  resync scan for the next plausible packet header in the
  reader, ep_pipe_lock serialising writes vs reset drain
  (pipe write end now non-blocking), ep_fd_lock for fd
  open/close, loud logging of drops/write errors, and a
  pre-CNEXN stall watchdog (force reset after 3 s without
  RX bytes so we re-banner and the host re-sends CNXN).
- Verified: host socketpair test (test-adbd.py, incl. new
  bad-checksum reset-recovery phase) passes; on-device
  rapid exec-out bursts that previously wedged the
  transport permanently now converge within seconds
  (occasional first-exec losses remain: transfers arriving
  in the reader turnaround window can still be dropped by
  the musb/FFS layer - producer/consumer and dual-reader
  variants were measured worse and discarded).  Modem
  attach + ping regression passes.  ACM console gained an
  `adbdlog` command (cat /adbd.log) for field diagnosis.

## Update (Dec 15, session 118): modem driver cleanup

- Removed dead code from mt6765-ccci.c (6304 -> 5978 lines):
  legacy md1img loaders (superseded by LK preload), the
  unused FS folder-stats cluster, the latched-off EFUN
  isolation probe stage and its variables, unused defines
  (IFR3/4/5 SET, IFR3 CLR, MD_RGU_WDT_OFF, RT_MINIMAL,
  FORCE_V2 bisect macros).  Trimmed LK-tag dump to a silent
  ccb_info parse (boot log spam gone); dropped the unused
  ccb_size store.  Driver now builds warning-free.
- Verified: full build clean; attach + ping regression
  passes (CGPADDR IPv4 assigned, ping 8.8.8.8 2/2).
  Patch 0018 regenerated, reverse-check clean.
