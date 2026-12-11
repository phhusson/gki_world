import os, select, sys, time, tty, glob

def is_phone(name):
    t = "/sys/class/tty/" + name
    d = os.path.realpath(os.path.join(t, "device"))
    while d != "/" and not os.path.exists(os.path.join(d, "idVendor")):
        d = os.path.dirname(d)
    try:
        return open(os.path.join(d, "idVendor")).read().strip() == "0525"
    except OSError:
        return False

def find_phone():
    for t in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        name = os.path.basename(t)
        if is_phone(name):
            return name
    return None

name = find_phone() or (sys.argv[1] if len(sys.argv) > 1 else None)
fd = None
end = time.time() + 40
while time.time() < end:
    cand = find_phone() or name
    if not cand or not is_phone(cand):
        time.sleep(0.2)
        continue
    try:
        fd = os.open("/dev/" + cand, os.O_RDWR | os.O_NOCTTY)
        break
    except OSError:
        time.sleep(0.2)
if fd is None:
    sys.stderr.write("could not open phone tty\n")
    sys.exit(1)
tty.setraw(fd)
out = sys.stdout.buffer


def drain(seconds):
    end = time.time() + seconds
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.1)
        if not r:
            continue
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        out.write(data)
        out.flush()


buf = b""
end = time.time() + 15
while time.time() < end:
    r, _, _ = select.select([fd], [], [], 0.2)
    if not r:
        continue
    try:
        data = os.read(fd, 4096)
    except OSError:
        break
    if not data:
        break
    out.write(data)
    out.flush()
    buf += data
    if b"gkiw> " in buf:
        break

def wr(b):
    global fd
    try:
        os.write(fd, b)
    except OSError:
        # Gadget may have re-enumerated (new ttyACM index): reopen once.
        cand = find_phone()
        if cand:
            try:
                nfd = os.open("/dev/" + cand, os.O_RDWR | os.O_NOCTTY)
                tty.setraw(nfd)
                fd = nfd
                os.write(fd, b)
            except OSError:
                pass

time.sleep(0.5)
wr(b"\x03")
time.sleep(0.2)
wr(b"\n")
time.sleep(0.2)
wr(b"mdk\n")
drain(120)
wr(b"\x03")
time.sleep(0.2)
wr(b"\n")
time.sleep(0.2)
wr(b"dmesg\n")
drain(20)
try:
    os.write(fd, b"reset\n")
except OSError:
    pass
drain(2)
os.close(fd)
