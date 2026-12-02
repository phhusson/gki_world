# Device identity and port ownership

Status: implemented. `global/tools/gkiw-device` provides `list`, `claim`,
`use`, `release`, `status`, `tty`, `wait`, `fastboot`, `adb` and `console`.
`gkiw-fastboot` uses it as its transport when no explicit `--serial` is given.
The normative layout and policy remain in [ARCHITECTURE.md](ARCHITECTURE.md);
this document specifies the tooling that lets agents and humans say "this port
is the K-Touch i9 I am working on" without relying on a serial number or a
per-device identity file.

## 1. Problem

A phone exposes a different USB identity in every stage of the bringup loop:

| Stage | Typical serial | Typical product | Notes |
|-------|----------------|-----------------|-------|
| stock LK fastboot | `0123456789ABCDEF` (hard-coded fallback) | vendor string | cannot be changed |
| gkiw U-Boot fastboot | SoC chip id (Amlogic SM serial, Exynos chip-id, MTK HRID) | `gkiw-<target>` | stable per board |
| Android adb | `ro.serialno` | `ro.product.*` | may be cloned or blank |
| gkiw Linux ACM gadget | currently the literal `gkiw` | `gkiw ACM` | arbitrary and not unique |
| development board | SoC-specific | board-specific | can collide with a phone |

Serial numbers therefore fail as identity in two directions:

- they **change** when the device changes stage or firmware;
- they **collide** when two boards run the same fallback or the same gadget
  configuration.

An agent that runs `fastboot -s 0123456789ABCDEF flash ...` or opens
`/dev/ttyACM0` is guessing. The guess is usually right with one phone on the
bench and catastrophically wrong with two.

## 2. Design rules

1. **The physical USB port is the identity.** A device on port `P` stays the
   same device across LK → U-Boot → Linux as long as it stays in `P`.
2. **A claim is only `name → port`.** It does not store a serial, a product or
   a device profile. The transport identity is resolved from the port every
   time a command runs.
3. **A serial number is a transport handle, not an identity.** It is used only
   after the claim has selected a port, to address `adb`/`fastboot`.
4. **A claim is required for mutating commands.** `flash`, `boot`, `oem`,
   `reboot`, and opening a root ACM shell require an explicit claim.
5. **Never auto-select from more than one candidate.** Ambiguity is an error
   with a list of ports, not a coin flip.
6. **The resolver runs at command time.** Stage and serial are re-read on every
   invocation; no exported `ANDROID_SERIAL` or `/dev/ttyACM0` is cached across
   a reset.
7. **No repository metadata is required to operate a device.** The tool works
   with whatever the host and the device currently expose.

## 3. Identity model

### 3.1 Portable port id

The host-side canonical key is the USB topology path, not `busnum/devnum`:

```text
pci-0000:00:14.0-usb-0:2.3        # host controller + hub/port chain
platform-xhci-hcd.0-usb-0:1.4     # non-PCI host controller
```

This is the same shape as udev's `ID_PATH` for the USB device, with the
interface suffix removed. It survives re-enumeration and reboots. `busnum` and
`devnum` do not, and must never be written into a claim.

The canonical id is internal. `gkiw-device list` prints a short current name,
`<busnum>-<devpath>`, for humans and agents:

```text
8-5        # port 5 on current USB bus 8
7-1.1.4    # port 4 on a hub behind port 1.1 on bus 7
```

`claim --port` accepts the short name, the canonical id, or an unambiguous
substring of either. The claim stores the canonical id, so a bus number change
after a reboot does not invalidate it. `list --long` shows both, and
`status` shows the canonical id of the claimed port.

The path is derived from sysfs by walking from the USB device up to the root
hub and its PCI/platform parent, then joining the parent's stable path and the
`devpath` port chain. `udevadm info --query=property` may be used when available,
but the tool must work in a container without udev by reading sysfs directly.

A device may have several interfaces. The port id is the device-level path;
interfaces are matched underneath it.

### 3.2 Stage capabilities

A port is not "an adb device" or "a fastboot device"; it has a set of
capabilities. Classify by interface descriptor, not by serial or product:

| Capability | Descriptor match | Host transport |
|------------|------------------|----------------|
| `adb` | interface class `0xff`, subclass `0x42`, protocol `0x01` | `adb devices -l`, `adb -t <transport_id>` |
| `fastboot` | interface class `0xff`, subclass `0x42`, protocol `0x03` | `fastboot -s <serial>` |
| `acm` | CDC ACM interface (`0x02/0x02/0x01`) and a `ttyACM*` child | `/dev/ttyACM*` |
| `dfu`, `mtp`, `ums` | descriptor-specific | future |

VID/PID and the USB product string are recorded as hints for `list` output,
but are not used to choose a port.

`wait --stage` uses exactly this classification. It does not run `adb` or
`fastboot` to ask what the device is: it polls the claimed port in sysfs and
re-reads the current interface descriptors. A stage is a capability, not a
single mutually-exclusive state; a composite device can expose `adb+acm`.
For `acm`, the tty node must also exist, because the interface can appear a
moment before `/dev/ttyACM*`.

### 3.3 Resolving a claimed port to a transport

A claim stores:

```json
{
  "name": "i9-a",
  "port_id": "pci-0000:00:14.0-usb-0:2.3",
  "port": "8-5",
  "owner": {"context": "session/...", "pid": 12345, "cwd": "..."},
  "created": 0,
  "heartbeat": 0
}
```

It deliberately does not store the stage or any identifier. On each command,
`gkiw-device` does:

1. `name` → claimed `port` (from the claim file).
2. `port` → the current USB device in sysfs. If it is absent, fail.
3. Read the port's current USB serial from
   `/sys/bus/usb/devices/<dev>/serial`.
4. For `fastboot`: use that serial. Confirm it appears in `fastboot devices`
   before running the command; if not, fail rather than guess.
5. For `adb`: use that serial to find the device in `adb devices -l`, take its
   `transport_id`, and run `adb -t <transport_id>` (or `adb -s <serial>` on
   older platform-tools).
6. For `acm`: walk the port's interfaces to the `ttyACM*` child and use that
   node.

Consequences:

- After LK hands over to U-Boot, the port does not change; the serial read in
  step 3 changes from `0123456789ABCDEF` to the chip id, and the next
  `gkiw-device fastboot ...` automatically uses the new serial.
- After U-Boot boots Linux, the port still does not change; `gkiw-device tty`
  finds the new `ttyACM*` node without a profile or a cached path.
- A re-enumeration with the same serial is harmless; the port is still the
  key.
- If the USB serial is missing or duplicated, step 4 or 5 cannot uniquely
  select the transport. The tool reports the ambiguity and refuses. No
  metadata file can fix this at the host; the fix is a unique gadget serial
  (section 5.2) or port isolation (section 6).

## 4. Host tool: `gkiw-device`

One Python 3 CLI in `global/tools/`, stdlib-only if possible. It owns discovery,
claims, stage waiting and command wrapping. It never reimplements adb, fastboot
or socat; it resolves the correct device and then calls them.

### 4.1 Commands

```text
gkiw-device [-d <name>] <command> ...

    -d selects the claimed instance. Without it, the tool uses $GKIW_DEVICE,
    then the active claim recorded for the current context (section 4.2).
    There is no "pick the only claim on the host" fallback: a wrapper with no
    active claim in its context fails before touching a device.

gkiw-device list [--all] [--long] [--json]
    Every gkiw-capable USB port with its short port name, capabilities,
    current serial, product and owner claim. This is the "what is on the
    bench" command. --all includes non-gkiw USB devices, --long adds the
    canonical topology id, --json is the agent interface.

gkiw-device claim <name> --port <port>
    Bind a logical instance name to a physical port and make it the active
    claim for the current context. `<port>` is the short name from `list`
    (`8-5`), the canonical id, or a unique substring of either. The name is
    arbitrary: `ktouch-i9`, `i9-a`, `bench-3`. No device profile is read.
    A claim is a lease: owner, pid, cwd, session id, heartbeat and expiry.
    `--force` takes over a live claim and is logged.

gkiw-device claim <name>
    Convenience form. Claims the only unclaimed port that currently exposes a
    device capability; fails if there are zero or several. It never picks a
    port by serial.

gkiw-device use <name>
    Make an existing claim the active one for the current context, without
    changing which port it owns.

gkiw-device release [<name>]
    Drop the lease and log it. If it was active in this context, clear the
    active pointer. Stale leases are reaped by TTL.

gkiw-device status [<name>]
    Current port, capabilities, stage, serials and product.

gkiw-device wait [--stage adb|fastboot|acm] [--timeout N]
    Block until the claimed port exposes the requested capability; without
    --stage, wait only for the port to enumerate anything. The stage comes
    from the USB interface descriptors described in section 3.2, not from
    running adb or fastboot. This is the only command whose job is not covered
    by the wrappers: after a reset the device disappears and comes back in
    another stage, and polling for `/dev/ttyACM0` or sleeping is exactly what
    goes wrong with two devices.

gkiw-device adb [--] <args...>
gkiw-device fastboot [--] <args...>
    Resolve the claim at invocation time and inject the correct transport:
    `adb -t <transport_id>` (or `-s` on old tools), `fastboot -s <serial>`.
    Mutating subcommands require an active claim. These wrappers also check
    that the claimed port is present, is in the required stage, and does not
    have an ambiguous serial, so there is no separate `assert` command.

gkiw-device tty
    Print the `/dev/ttyACM<n>` that belongs to the claimed port, for scripts
    that need the node itself.

gkiw-device console
    `exec socat - <tty>,raw,echo=0` on the claimed port. This replaces the
    current `gkiw-console` default of `/dev/ttyACM0`.
```

`gkiw-device list --json` is the agent-facing interface. A tool-using agent can
read the JSON, choose a port, claim it, and then use the wrappers for the rest of
the session.

### 4.2 State and concurrency

State lives outside the repository:

```text
${XDG_STATE_HOME:-~/.local/state}/gkiw/
  claims/<port-id>.json      # name, lease, owner, heartbeat
  active/<context-id>.json   # current claim name for a session/worktree
  locks/<port-id>.lock       # flock(2), process-safe
  events.jsonl               # audit log
```

There are two different questions, and two different files answer them:

- **Which port does this name own?** `claims/<port-id>.json`. This is global
  because a physical port is a host-wide resource.
- **Which claim is my current shell/session using?** `active/<context-id>.json`.
  This is what makes `gkiw-device tty` work as a separate process later.

The context id is chosen once per invocation, in this order:

1. `-d <name>` on the command line;
2. `$GKIW_DEVICE`;
3. `session:<OPENCODE_SESSION_ID>` when the harness provides a session id;
4. `worktree:<hash of the git top-level>` for an interactive terminal in a
   repository;
5. `cwd:<hash of the current directory>` outside a repository.

`claim` atomically writes both the port claim and the active pointer for the
current context. `use` only rewrites the pointer. `release` removes the claim
and clears any active pointer that referred to it.

That is why no environment variable has to survive between commands, and why
two agents in the same worktree do not fight over the same pointer: their
`OPENCODE_SESSION_ID` values produce different context ids. A human can also
pass `-d` or export `GKIW_DEVICE` explicitly.

A claim is keyed by port, not by name, so two agents cannot both own one
phone. A second claim on the same port fails unless the first is stale or the
operator passes `--force`; `--force` is logged and intended for humans.

Each claim records the repository/worktree and `OPENCODE_SESSION_ID` (when set)
so `gkiw-device status` can show who owns what. Two phones of the same model are
separated by claiming two different ports as `i9-a` and `i9-b`, then using
`-d i9-a` or `gkiw-device use i9-a` to switch.

The claim heartbeat is refreshed by every wrapper invocation. A claim with no
heartbeat for a configurable TTL (default 10 minutes) is stale and may be
reclaimed, with a log entry.

### 4.3 Resolution at command time

For every wrapper invocation:

1. Resolve the name: `-d`, `$GKIW_DEVICE`, or the active pointer for this
   context. If there is no name, fail with "no active claim; run `gkiw-device
   claim` or pass `-d`". Do not search the host for a likely claim.
2. Look up the claim by name. If the name is unknown or its lease is stale,
   fail.
3. Re-read the claimed port from sysfs. If the port is gone, fail with "device
   is not on its claimed port" rather than scanning for a serial.
4. Determine the current capability. `fastboot` requires `fastboot`; `adb`
   requires `adb`; `tty` requires `acm`.
5. Resolve the current serial/node from the port, as in section 3.3.
6. Inject the transport and exec. Never let the caller add a conflicting `-s`;
   strip or reject it. If the transport is ambiguous, fail before running the
   command.

If the claimed device moves to another port (replug, different hub), the claim
becomes detached. The tool does not silently follow a serial; it reports the
new ports and asks for a new claim. If the device exposes a chip id that
matches the old port's last seen identity, the tool MAY suggest the new port,
but still requires confirmation.

### 4.4 Permissions

Resolving a port id needs no special permissions. It is read-only sysfs:
`devpath`, `busnum`, `idVendor`, `idProduct`, `serial`, `bInterfaceClass` and
the `device` symlinks are world-readable on a normal host. `readlink` and
`stat` are enough; the tool does not need to open `/dev/bus/usb/*` or a tty to
list devices.

The privilege boundary is at the transport, not at resolution:

| Operation | Needs | Notes |
|-----------|-------|-------|
| `list`, `status` | read sysfs | no root, no `plugdev`, no `dialout` |
| `tty` (print the node) | read sysfs and `/dev` | no `dialout`; the node is only named |
| `claim`, `release` | write the user state directory | `$XDG_STATE_HOME` or `~/.local/state`, owned by the user |
| `adb` wrapper | whatever `adb` itself needs | normally the adb udev rule / `plugdev`; no extra |
| `fastboot` wrapper | whatever `fastboot` itself needs | normally the fastboot udev rule / `plugdev`; no extra |
| `console` | open the tty | `dialout` or an equivalent udev rule |
| `wait` | read sysfs | no root; it only polls the claimed port |

The `adb` wrapper still runs `adb devices -l` to obtain a `transport_id`, and
the `fastboot` wrapper still runs `fastboot devices` to confirm the serial.
Those calls fail exactly as they would for a human if the usual udev rules are
missing. The tool must surface that failure, not fall back to another device.

`udevadm` and the udev database are optional. If they are unavailable, as in a
container or a minimal CI image, the tool computes the port id from sysfs
directly. The container must still mount a readable `/sys`; that is a
deployment requirement, not a permission the tool can grant itself.

None of this is a security boundary. A claim prevents accidents between agents
sharing a bench; it does not stop a malicious USB device from impersonating a
serial number. Isolation via `authorized` or a switched hub is the mechanical
control.

### 4.5 Relationship to `gkiw-fastboot`

The two host tools have different jobs and should not be merged:

- `gkiw-device fastboot` is a generic passthrough. It resolves the claim to the
  current fastboot serial, checks that the port is still in fastboot and that
  the serial is not duplicated, then execs the stock `fastboot` client. It
  knows nothing about gkiw OEM commands.
- `gkiw-fastboot` is the second-stage helper. It owns `boot`, `oem pstore`,
  `log` and `pstore-display`, including the multiresponse parsing that is
  specific to the gkiw U-Boot. It still uses the stock `fastboot` client.

The shared part is the resolver, not the OEM protocol. `gkiw-fastboot` uses
`gkiw-device fastboot` as its transport when no explicit `--serial` is given,
so there is exactly one implementation of claim and serial resolution. Its
existing `--serial` remains an escape hatch for direct use without a claim.
`-d/--device` selects a claim explicitly; otherwise the active claim for the
calling context is used. The dependency is one-way: `gkiw-fastboot` may call
`gkiw-device`; `gkiw-device` must never know about the second stage.

This is deliberately a process boundary rather than a shared Python package.
It keeps the claim state and locking in one place, lets `gkiw-fastboot` capture
the same output it captures today, and avoids turning two small scripts into an
installed library. If more host tools start needing the resolver, extracting a
module becomes worthwhile; until then the subprocess is the smaller surface.

## 5. Firmware-side requirements

The tool must work with the stock LK serial it cannot change, but every stage we
control should make transport resolution easier:

### 5.1 U-Boot second stage

- Keep the SoC chip id as `serial#` (already done for G12A, Exynos 2400 and
  MT6739).
- Make `board`/`product` consistently `gkiw-<target>` (`gkiw-g12a`,
  `gkiw-ktouch-i9`, `gkiw-e1s`) so `list`, humans and optional `--product`
  checks see a useful string.
- Never fall back to a shared fixed serial when the chip id read fails; if a
  fallback is unavoidable, prefix it (`gkiw-unknown-...`) so the tool can
  recognize it as non-identifying.

### 5.2 Linux ACM gadget

`global/harness/linux/init.c` currently writes `serialnumber = "gkiw"` and
`product = "gkiw ACM"`. Change it to:

- `product = "gkiw-<target> ACM"`;
- `serialnumber = "gkiw-<target>-<asset>"`, where `<asset>` is the SoC chip id
  or a random per-boot value.

Stable is better than random, but unique is the minimum. The bootloader can
pass the chip id in the kernel command line (for example
`gkiw.asset_id=<chipid>`) or in `/chosen/gkiw,asset-id`; `init.c` reads it and
falls back to a random value. A random per-boot serial is still useful because
it avoids duplicate-serial ambiguity; the physical port remains the identity.

Include the same asset id in `gkiw-release` and the evidence bundle.

### 5.3 Stock LK

LK is not ours. Treat its serial as a display string only. If a host has two
devices in LK fastboot, no serial-based selection can work. The tool must
detect the duplicate and refuse, then offer the isolation path in section 6.

### 5.4 Android adb

Use `ro.serialno` as the transport serial and `adb -t <transport_id>` where
available. New platform-tools print `transport_id` in `adb devices -l`; older
tools only offer `-s`. The tool degrades to `-s` only when the serial is unique
among the connected adb ports.

## 6. Duplicate serials and isolation

Two devices with the same serial in the same stage are a real possibility:
two i9s in LK, or two Linux gadgets built before section 5.2.

The policy is:

1. **Detect.** If more than one port in the same stage has the same transport
   serial, mark all of them `ambiguous`.
2. **Refuse.** `gkiw-device fastboot ...` fails with the ports and the reason.
3. **Suggest.** Put one device into U-Boot/Linux (where the serial is unique),
   or use a separate host/VM, or isolate a port.
4. **Isolate if allowed.** As a last resort, deauthorize the competing ports
   by writing `0` to `/sys/bus/usb/devices/<dev>/authorized` (root), then
   restore them with `1`. A per-port USB hub with switching (`uhubctl`, a USB
   relay) provides the same isolation and power-cycle capability.

   This is deliberately not a `gkiw-device` subcommand. It is easy to
   deauthorize the wrong hub or keyboard, and it needs root; it belongs in a
   CI/hardware runbook, not in the normal developer path.

## 7. Worked example: K-Touch i9

One phone on the bench, currently in LK fastboot:

```sh
$ gkiw-device list
PORT     CAPS      VID:PID    SERIAL            PRODUCT     CLAIM
7-1.1.4  acm       043e:9a8a  1BFA0300N635      LG Monitor  -
8-5      fastboot  0e8d:201c  0123456789ABCDEF  ktouch i9   -

$ gkiw-device claim ktouch-i9 --port 8-5
claimed ktouch-i9 on 8-5 (active for session:...)

$ gkiw-device fastboot flash boot gkiw-2ndstage-flash.img
# wrapper resolves the claim to the port, reads the port's current serial,
# and runs: fastboot -s 0123456789ABCDEF flash boot ...

$ gkiw-device wait --stage fastboot
# LK reset the phone; U-Boot enumerated on the same short port, 8-5, with
# the HRID serial. The claim is unchanged; the next command picks it up.

$ gkiw-device list
PORT     CAPS      VID:PID    SERIAL                            PRODUCT              CLAIM
7-1.1.4  acm       043e:9a8a  1BFA0300N635                      LG Monitor           -
8-5      fastboot  0e8d:201c  b265a557786d42b82b5ff631e8a84c88  USB download gadget  ktouch-i9

$ gkiw-device fastboot boot boot.img

$ gkiw-device wait --stage acm
$ gkiw-device console
# opens socat on the ttyACM<n> that belongs to the claimed port, not ttyACM0.

$ gkiw-device release
```

`8-5` is only the current short name. The claim stores the canonical
`pci-0000:0e:00.0-usb-0:5`; `gkiw-device list --long` or `status` shows it.
The short name is what a human copies; the canonical id is what survives a
bus-number change.

Two phones, one in LK and one in U-Boot:

```sh
$ gkiw-device list
PORT     CAPS      VID:PID    SERIAL            PRODUCT
8-5      fastboot  0e8d:201c  0123456789ABCDEF  ktouch i9
8-6      fastboot  0e8d:201c  9a3c...           ktouch-i9

$ gkiw-device claim i9-a --port 8-5
$ gkiw-device claim i9-b --port 8-6

$ gkiw-device -d i9-a fastboot flash boot ...
$ gkiw-device -d i9-b fastboot boot ...
```

Two phones in LK with the same serial:

```sh
$ gkiw-device -d i9-a fastboot flash boot ...
gkiw-device: refusing: two fastboot ports report serial 0123456789ABCDEF:
  8-5  8-6
Boot one into U-Boot/Linux, use a separate host, or isolate a port.
```

## 8. Evidence and audit

The evidence bundle should answer "which physical unit did this come from?".
In addition to the existing files, the host-side capture writes:

```text
gkiw-evidence/
  release
  version
  compatible
  modules
  dmesg
  pstore/
  identity.json      # port id, claim name, stage history, serials, product,
                     # claim owner
```

`identity.json` is produced on the host, not by the device. It is not a trust
anchor; it is provenance for the PR and for the person reading the logs. Every
wrapper invocation is also appended to `events.jsonl` with the port, stage,
serial, argv and exit status.

This catches the classic failure: evidence from the right build accidentally
captured from the wrong phone.

## 9. Implementation plan

1. **Resolver and list.** Done in `global/tools/gkiw-device`: sysfs discovery,
   stable canonical ids, short current port names, capability classification,
   `list --all`, `list --long` and `list --json`.
2. **Claims and stage waiting.** Done: `claim`, `use`, `release`, `status`,
   `tty`, `wait`, port locks, leases and the per-context active pointer.
3. **Command wrappers.** Done: `adb`, `fastboot` and `console`. The claim is
   only `name → port`; transport resolution is live, and the wrappers fail on
   a missing port, wrong stage or ambiguous serial. There is no separate
   `assert`/`run`/`doctor`/`isolate` command to keep in sync.
4. **Firmware identity.** Planned: change the ACM gadget strings and add the
   asset id to `gkiw-release`; make U-Boot product strings consistent.
5. **Evidence.** Planned: add `identity.json` to the host capture and to CI
   artifacts.

Steps 1–3 are the minimum that makes the dangerous commands safe. Step 4
removes most remaining ambiguity at the source. Step 5 makes the result
auditable.

## 10. Alternatives considered

- **Serial-only selection.** Rejected: serials change across stages and
  collide by construction in LK and the current ACM gadget.
- **Per-device `identity.yaml`.** Rejected as a dependency. It would have to
  describe every firmware variant and would go stale. The claim already names
  the port, and the port already leads to the current transport identifiers.
- **udev symlinks by serial.** Rejected for the same reason. A udev rule can
  still create `/dev/gkiw/by-port/<port-id>` symlinks, but it is a convenience,
  not the identity mechanism.
- **First device in `adb devices` / `/dev/ttyACM0`.** Rejected: this is the bug.
- **Per-port adb servers / VMs.** A heavier isolation fallback for CI. The
  normal path must work with the host's single adb server and standard
  platform-tools.
- **Reimplement fastboot over libusb so it can select a bus/port.** Possible
  for the duplicate-LK case, but a large and risky surface for little gain.
  Prefer moving the device into a stage with a unique serial, or isolating the
  port.

## 11. Open questions

- Does any target need a libusb fastboot backend for duplicate LK serials, or
  is "one LK device per host" acceptable?
- Can LK be made to expose the MTK HRID instead of the fixed fallback, or is
  that fixed for all stock images?
- How should a remote agent or CI runner advertise its port (runner label,
  environment variable, or a small `gkiw-device serve` endpoint)?
