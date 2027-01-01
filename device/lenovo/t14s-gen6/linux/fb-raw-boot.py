#!/usr/bin/env python3
"""Raw fastboot download+boot over Linux usbdevfs (no Android header wrapping)."""

import fcntl
import glob
import os
import struct
import sys

# Linux usbdevfs ioctl numbers (x86_64/arm64 standard).
USBDEVFS_BULK = 0xC0185502
USBDEVFS_CLAIMINTERFACE = 0x8004550F
USBDEVFS_RELEASEINTERFACE = 0x80045510


def find_device(serial: str):
    for p in glob.glob("/sys/bus/usb/devices/*/serial"):
        try:
            if open(p).read().strip() != serial:
                continue
        except OSError:
            continue
        d = os.path.dirname(p)
        bus = int(open(os.path.join(d, "busnum")).read().strip())
        dev = int(open(os.path.join(d, "devnum")).read().strip())
        ep_in = ep_out = None
        iface = 0
        for ep in sorted(glob.glob(os.path.join(d, "*:*/ep_*"))):
            if open(os.path.join(ep, "type")).read().strip() != "Bulk":
                continue
            direction = open(os.path.join(ep, "direction")).read().strip()
            addr = int(open(os.path.join(ep, "bEndpointAddress")).read().strip(), 16)
            if direction == "in":
                ep_in = addr
            elif direction == "out":
                ep_out = addr
            ifc_name = os.path.basename(os.path.dirname(ep))
            if "." in ifc_name:
                iface = int(ifc_name.split(".")[-1])
        if ep_in is not None and ep_out is not None:
            return f"/dev/bus/usb/{bus:03d}/{dev:03d}", iface, ep_in, ep_out
    raise RuntimeError(f"fastboot device {serial!r} not found")


def bulk_out(fd: int, ep: int, data: bytes, timeout_ms: int = 10000):
    import ctypes
    c_buf = (ctypes.c_char * len(data)).from_buffer_copy(data)
    req = struct.pack("IIIP", ep, len(data), timeout_ms, ctypes.addressof(c_buf))
    fcntl.ioctl(fd, USBDEVFS_BULK, req)


def bulk_in(fd: int, ep: int, size: int = 256, timeout_ms: int = 10000) -> bytes:
    import ctypes
    c_buf = ctypes.create_string_buffer(size)
    req = bytearray(struct.pack("IIIP", ep, size, timeout_ms, ctypes.addressof(c_buf)))
    n = fcntl.ioctl(fd, USBDEVFS_BULK, req, True)
    return c_buf.raw[:n]


def read_reply(fd: int, ep_in: int) -> str:
    while True:
        raw = bulk_in(fd, ep_in, 256, 30000)
        msg = raw.decode("ascii", errors="replace")
        if msg.startswith("INFO"):
            print(f"(bootloader) {msg[4:]}")
            continue
        if msg.startswith("TEXT"):
            print(f"(bootloader) {msg[4:]}", end="")
            continue
        return msg


def main():
    if len(sys.argv) < 2:
        print(f"usage: {sys.argv[0]} <image.itb> [serial]", file=sys.stderr)
        sys.exit(2)
    path = sys.argv[1]
    serial = sys.argv[2] if len(sys.argv) > 2 else os.environ.get("SERIAL", "1884945774")
    data = open(path, "rb").read()
    devnode, iface, ep_in, ep_out = find_device(serial)
    print(f"Found {serial} at {devnode} (if={iface}, in={ep_in:#x}, out={ep_out:#x})")

    fd = os.open(devnode, os.O_RDWR)
    try:
        fcntl.ioctl(fd, USBDEVFS_CLAIMINTERFACE, struct.pack("I", iface))
        try:
            cmd = f"download:{len(data):08x}".encode("ascii")
            bulk_out(fd, ep_out, cmd)
            rep = read_reply(fd, ep_in)
            print(f"download -> {rep}")
            if not rep.startswith("DATA"):
                sys.exit(1)

            chunk = 65536
            for off in range(0, len(data), chunk):
                bulk_out(fd, ep_out, data[off:off + chunk])
            rep = read_reply(fd, ep_in)
            print(f"data ({len(data)} bytes) -> {rep}")
            if not rep.startswith("OKAY"):
                sys.exit(1)

            bulk_out(fd, ep_out, b"boot")
            rep = read_reply(fd, ep_in)
            print(f"boot -> {rep}")
        finally:
            fcntl.ioctl(fd, USBDEVFS_RELEASEINTERFACE, struct.pack("I", iface))
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
