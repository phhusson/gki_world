#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fake-FunctionFS host test for global/harness/linux/adbd.c.

Runs the daemon with GKIW_ADBD_FDS pointing at three socketpairs
standing in for ep0/ep1/ep2, then speaks the ADB wire protocol as
the host side would: CNXN, OPEN exec:, OPEN shell (v2), OPEN sync:
(STAT/LIST/SEND/RECV), unknown-service refusal.

Usage: test-adbd.py [path-to-gkiw-adbd]
Exit status 0 = all checks passed.
"""

import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

PC_CNXN = 0x4E584E43
PC_AUTH = 0x48545541
PC_OPEN = 0x4E45504F
PC_OKAY = 0x59414B4F
PC_CLSE = 0x45534C43
PC_WRTE = 0x45545257

FFS_ENABLE = 2
FFS_DISABLE = 3


def cksum(data):
    return sum(data) & 0xFFFFFFFF


class PacketReader:
    """Buffered packet reader over the ep2 socket, auto-OKAYing WRTEs."""

    def __init__(self, sock, send_sock=None):
        self.sock = sock
        self.send_sock = send_sock if send_sock is not None else sock
        self.buf = b""

    def _fill(self, need):
        while len(self.buf) < need:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("daemon closed ep2")
            self.buf += chunk

    def read_packet(self, timeout=10.0):
        self.sock.settimeout(timeout)
        self._fill(24)
        cmd, a0, a1, ln, cks, magic = struct.unpack_from("<6I", self.buf)
        assert magic == (~cmd) & 0xFFFFFFFF, f"bad magic {magic:08x} cmd {cmd:08x}"
        self._fill(24 + ln)
        payload = self.buf[24:24 + ln]
        assert cksum(payload) == cks, "bad checksum"
        self.buf = self.buf[24 + ln:]
        return cmd, a0, a1, payload

    def read_until(self, want_cmd, timeout=10.0):
        """Read packets, OKAYing WRTEs, until want_cmd arrives.

        Returns (packet, collected_wrte_payloads) where the packet is
        (cmd, a0, a1, payload)."""
        collected = []
        deadline = time.time() + timeout
        while True:
            cmd, a0, a1, payload = self.read_packet(
                max(0.1, deadline - time.time()))
            if cmd == PC_WRTE:
                collected.append(payload)
                send_packet(self.send_sock, PC_OKAY, a1, a0, b"")
            elif cmd == want_cmd:
                return (cmd, a0, a1, payload), collected
            else:
                raise AssertionError(
                    f"unexpected cmd {cmd:08x} while waiting {want_cmd:08x}")


def send_packet(sock, cmd, a0, a1, payload):
    hdr = struct.pack("<6I", cmd, a0, a1, len(payload),
                      cksum(payload), (~cmd) & 0xFFFFFFFF)
    sock.sendall(hdr + payload)


def open_stream(reader, ep1, dest, host_id):
    send_packet(ep1, PC_OPEN, host_id, 0, dest.encode())
    deadline = time.time() + 10
    while time.time() < deadline:
        cmd, a0, a1, payload = reader.read_packet(
            max(0.1, deadline - time.time()))
        if cmd == PC_WRTE:
            send_packet(ep1, PC_OKAY, a1, a0, b"")
        elif cmd == PC_CLSE:
            # stale CLSE for an earlier stream we closed; answer it
            # and keep waiting for our OKAY
            send_packet(ep1, PC_CLSE, a1, a0, b"")
        elif cmd == PC_OKAY:
            assert a1 == host_id, f"OKAY remote mismatch {(a0, a1)}"
            return a0  # daemon local id
        else:
            raise AssertionError(f"unexpected cmd {cmd:08x} in OPEN reply")
    raise AssertionError("timeout waiting for OPEN reply")


def recv_stream(reader, ep1, local_id, host_id, timeout=10.0):
    """Collect WRTE payloads until the daemon's CLSE; reply CLSE."""
    data = []
    _, collected = reader.read_until(PC_CLSE, timeout)
    data = collected
    send_packet(ep1, PC_CLSE, host_id, local_id, b"")
    return b"".join(data)


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else "/tmp/opencode/gkiw-adbd"
    tmp = tempfile.mkdtemp(prefix="adbd-test-")

    # ep0, ep1, ep2 socketpairs: (daemon end, host end)
    pairs = [socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
             for _ in range(3)]
    (d0, h0), (d1, h1), (d2, h2) = pairs

    rfd, wfd = os.pipe()
    env = dict(os.environ)
    env["GKIW_ADBD_FDS"] = f"{d0.fileno()},{d1.fileno()},{d2.fileno()}"
    env["GKIW_ADBD_SHELL"] = "/bin/sh"
    env["GKIW_ADBD_SERIAL"] = "test0123"
    env["GKIW_ADBD_PRODUCT"] = "testboard"
    env["GKIW_ADBD_DEVICE"] = "testboard"
    env["GKIW_ADBD_MODEL"] = "Test Board"
    env["GKIW_ADBD_MANUFACTURER"] = "testvendor"
    proc = subprocess.Popen(
        [binary, str(wfd)],
        pass_fds=[d0.fileno(), d1.fileno(), d2.fileno(), wfd],
        env=env, cwd=tmp,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    os.close(wfd)
    os.close(d0.fileno()); os.close(d1.fileno()); os.close(d2.fileno())

    try:
        # ready byte?
        os.set_blocking(rfd, False)
        deadline = time.time() + 5
        ready = b""
        while time.time() < deadline and not ready:
            try:
                ready = os.read(rfd, 1)
            except BlockingIOError:
                time.sleep(0.05)
        assert ready == b"\x01", f"no ready byte (rc={proc.poll()})"

        # descriptors arrive on ep0 host end (magic V2, len, flags)
        h0.settimeout(5)
        data = b""
        while len(data) < 66:
            data += h0.recv(4096)
        magic, length, flags = struct.unpack_from("<3I", data)
        assert magic == 3 and flags & 1 and flags & 2, (magic, length, flags)

        reader = PacketReader(h2, send_sock=h1)

        # ENABLE, then CNXN handshake
        h0.sendall(b"\x00" * 8 + bytes([FFS_ENABLE]) + b"\x00" * 3)
        send_packet(h1, PC_CNXN, 0x01000000, 1048576,
                    b"host::features=shell_v2,cmd\x00")
        pkt, _ = reader.read_until(PC_CNXN)
        banner = pkt[3].rstrip(b"\x00").decode()
        assert banner.startswith("device::"), banner
        assert "shell_v2" in banner and "ro.serialno=test0123" in banner, banner
        assert "ro.product.name=testboard" in banner, banner
        assert "ro.product.device=testboard" in banner, banner
        assert "ro.product.model=Test Board" in banner, banner
        assert "ro.product.manufacturer=testvendor" in banner, banner
        print("ok CNXN:", banner[:60], "...")

        # exec:
        local = open_stream(reader, h1, "exec:echo hello-adbd", 10)
        out = recv_stream(reader, h1, local, 10)
        assert out == b"hello-adbd\n", out
        print("ok exec-out:", out)

        # shell v2, raw: framed stdout + EXIT frame
        local = open_stream(reader, h1, "shell,v2,raw:echo v2-works", 11)
        raw = recv_stream(reader, h1, local, 11)
        assert len(raw) >= 5 and raw[0] == 1, raw
        (ln,) = struct.unpack_from("<I", raw, 1)
        assert raw[5:5 + ln] == b"v2-works\n", raw
        rest = raw[5 + ln:]
        assert rest and rest[0] == 3, raw  # EXIT frame
        (code,) = struct.unpack_from("<I", rest, 1)
        # exit frame: [id][len=4][code] - id byte at 0, len at 1..5
        assert struct.unpack_from("<I", rest, 1)[0] == 4, rest
        assert struct.unpack_from("<I", rest, 5)[0] == 0, rest
        print("ok shell v2 raw + exit 0")

        # shell v1 interactive-ish via pty is exercised with a command
        local = open_stream(reader, h1, "shell:echo v1-works", 12)
        out = recv_stream(reader, h1, local, 12)
        assert b"v1-works" in out, out
        print("ok shell v1:", out)

        # shell v1 interactive over pty: stdin echo + command output
        local = open_stream(reader, h1, "shell:", 20)
        send_packet(h1, PC_WRTE, 20, local, b"echo pty-works\nexit\n")
        got = b""
        deadline = time.time() + 10
        while got.count(b"pty-works") < 2 and time.time() < deadline:
            cmd, a0, a1, payload = reader.read_packet(5)
            if cmd == PC_WRTE:
                got += payload
                send_packet(h1, PC_OKAY, a1, a0, b"")
            elif cmd == PC_CLSE:
                break
        assert got.count(b"pty-works") >= 2, got  # echo + output
        print("ok shell v1 pty interactive:", got[:60])
        # drain the daemon's CLSE for the pty stream ("exit" ended sh)
        deadline = time.time() + 10
        while time.time() < deadline:
            cmd, a0, a1, payload = reader.read_packet(5)
            if cmd == PC_WRTE:
                send_packet(h1, PC_OKAY, a1, a0, b"")
            elif cmd == PC_CLSE:
                send_packet(h1, PC_CLSE, 20, local, b"")
                break

        # shell v2 raw interactive: STDIN frame forwarded to sh
        local = open_stream(reader, h1, "shell,v2,raw:", 21)
        frame = bytes([0]) + struct.pack("<I", 16) + b"echo v2stdin-ok\n"
        send_packet(h1, PC_WRTE, 21, local, frame)
        got = b""
        deadline = time.time() + 10
        while b"v2stdin-ok" not in got and time.time() < deadline:
            cmd, a0, a1, payload = reader.read_packet(5)
            if cmd == PC_WRTE:
                got += payload
                send_packet(h1, PC_OKAY, a1, a0, b"")
            elif cmd == PC_CLSE:
                break
        # v2 stdout frames: [1][len][text]; text appears twice only
        # if the shell echoes (raw socketpair sh does not), so >=1.
        assert b"v2stdin-ok" in got and got[0] == 1, got
        send_packet(h1, PC_CLSE, 21, local, b"")
        print("ok shell v2 stdin forwarding")

        # sync: STAT
        local = open_stream(reader, h1, "sync:", 13)
        stat_path = os.path.join(tmp, "pullme.txt")
        with open(stat_path, "wb") as f:
            f.write(b"file-contents-1234")
        host_sync = local

        def sync_req(data):
            send_packet(h1, PC_WRTE, 13, host_sync, data)

        # Sync reader: collect WRTE payloads until predicate holds.
        def collect_until(pred, timeout=10.0):
            collected = []

            def got():
                return pred(b"".join(collected))

            deadline = time.time() + timeout
            while not got():
                assert time.time() < deadline, f"timeout, have {collected!r}"
                cmd, a0, a1, payload = reader.read_packet(
                    max(0.1, deadline - time.time()))
                if cmd == PC_WRTE:
                    collected.append(payload)
                    # OKAY goes back on ep1 (h1)
                    send_packet(h1, PC_OKAY, a1, a0, b"")
                elif cmd == PC_OKAY:
                    continue  # flow-control ack for our WRTE
                elif cmd == PC_CLSE:
                    raise AssertionError("daemon closed sync stream early")
                else:
                    raise AssertionError(f"unexpected {cmd:08x} in sync")
            return b"".join(collected)

        sync_req(struct.pack("<2I", 0x54415453, len(stat_path.encode())) +
                 stat_path.encode())  # STAT (note tmp path is daemon-cwd-relative abs)
        # daemon runs with cwd=tmp but STAT is given an absolute path: ok.
        reply = collect_until(lambda b: len(b) >= 16)
        sid, mode, size, mtime = struct.unpack_from("<4I", reply)
        assert sid == 0x54415453 and size == 18 and mode != 0, reply
        print(f"ok sync STAT mode={mode:o} size={size}")

        # sync: SEND (push): SEND -> DATA -> DONE -> OKAY
        dest = os.path.join(tmp, "pushed.bin")
        spec = f"{dest},33188".encode()
        sync_req(struct.pack("<2I", 0x444E4553, len(spec)) + spec)  # SEND
        body = b"push-payload-" * 100
        sync_req(struct.pack("<2I", 0x41544144, len(body)) + body)
        sync_req(struct.pack("<2I", 0x454E4F44, 1700000000))  # DONE ts
        reply = collect_until(lambda b: reply_done(b))
        assert reply[:4] == b"OKAY", reply
        with open(dest, "rb") as f:
            assert f.read() == body
        print("ok sync SEND (push), file verified on disk")

        # sync: RECV (pull)
        sync_req(struct.pack("<2I", 0x56434552, len(dest.encode())) +
                 dest.encode())
        reply = collect_until(lambda b: b.find(b"DONE") >= 0)
        got = b""
        off = 0
        while True:
            fid = reply[off:off + 4]
            (ln,) = struct.unpack_from("<I", reply, off + 4)
            if fid == b"DATA":
                got += reply[off + 8:off + 8 + ln]
                off += 8 + ln
            elif fid == b"DONE":
                break
            else:
                raise AssertionError(reply[off:off+4])
        assert got == body, (len(got), len(body))
        print("ok sync RECV (pull)")

        # sync: LIST
        sync_req(struct.pack("<2I", 0x5453494C, len(tmp.encode())) +
                 tmp.encode())
        reply = collect_until(lambda b: b"pushed.bin" in b and b"DONE" in b)
        assert b"pullme.txt" in reply, reply
        print("ok sync LIST")

        # QUIT + close: drain flow-control OKAY then CLSE
        sync_req(struct.pack("<2I", 0x54495551, 0))
        deadline = time.time() + 5
        while time.time() < deadline:
            cmd, _, _, _ = reader.read_packet(max(0.1, deadline - time.time()))
            if cmd == PC_CLSE:
                break
            assert cmd == PC_OKAY, f"unexpected {cmd:08x} after sync QUIT"
        print("ok sync QUIT")

        # bad-checksum packet (valid framing) -> transport reset ->
        # fresh CNXN -> exec works again (reset recovery path)
        bad_payload = b"exec:echo nope"
        bad_hdr = struct.pack("<6I", PC_OPEN, 77, 0, len(bad_payload),
                              0xdeadbeef, (~PC_OPEN) & 0xFFFFFFFF)
        h1.sendall(bad_hdr + bad_payload)
        time.sleep(0.5)  # let the daemon process it and reset
        send_packet(h1, PC_CNXN, 0x01000000, 1048576,
                    b"host::features=shell_v2,cmd\x00")
        pkt, _ = reader.read_until(PC_CNXN, timeout=10)
        assert pkt[3].startswith(b"device::"), pkt
        local = open_stream(reader, h1, "exec:echo after-reset", 30)
        out = recv_stream(reader, h1, local, 30)
        assert out == b"after-reset\n", out
        print("ok bad-checksum reset -> CNXN -> exec works")

        # unknown service refused
        send_packet(h1, PC_OPEN, 99, 0, b"foo:bar")
        try:
            pkt, _ = reader.read_until(PC_CLSE, timeout=5)
            assert pkt[1] == 0 and pkt[2] == 99, pkt
        except Exception as e:
            raise AssertionError(f"unknown service not refused: {e}")
        print("ok unknown service refused with CLSE")

        # ---- TCP transport mode ----
        probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        probe.bind(("127.0.0.1", 0))
        tcp_port = probe.getsockname()[1]
        probe.close()

        tcp_env = dict(env)
        tcp_env["GKIW_ADBD_TCP_CONTROL"] = os.path.join(tmp, "tcp.port")
        tcp_proc = subprocess.Popen(
            [binary, "--tcp", str(tcp_port)],
            env=tcp_env, cwd=tmp,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            deadline = time.time() + 5
            tsock = None
            while time.time() < deadline:
                try:
                    tsock = socket.create_connection(
                        ("127.0.0.1", tcp_port), timeout=1)
                    break
                except OSError:
                    time.sleep(0.05)
            assert tsock is not None, "TCP daemon did not listen"
            treader = PacketReader(tsock, send_sock=tsock)
            send_packet(tsock, PC_CNXN, 0x01000000, 1048576,
                        b"host::features=shell_v2,cmd\x00")
            pkt, _ = treader.read_until(PC_CNXN)
            assert pkt[3].startswith(b"device::"), pkt
            local = open_stream(treader, tsock,
                                "exec:echo hello-tcp", 40)
            out = recv_stream(treader, tsock, local, 40)
            assert out == b"hello-tcp\n", out
            print("ok TCP CNXN + exec")

            # Verify zero idle wakeups over 2 s once bound
            def read_vcs(pid):
                with open(f"/proc/{pid}/status") as sf:
                    for line in sf:
                        if line.startswith("voluntary_ctxt_switches:"):
                            return int(line.split()[1])
                return -1

            time.sleep(0.2)
            v1 = read_vcs(tcp_proc.pid)
            time.sleep(2.1)
            v2 = read_vcs(tcp_proc.pid)
            assert v1 >= 0 and v2 - v1 == 0, f"TCP idle wakeups: {v2 - v1}"
            print("ok TCP idle 0 wakeups in 2.1s")

            # tcpip: service switches the listener dynamically via SIGUSR2/inotify
            probe2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            probe2.bind(("127.0.0.1", 0))
            tcp_port2 = probe2.getsockname()[1]
            probe2.close()

            local = open_stream(treader, tsock, f"tcpip:{tcp_port2}", 41)
            out = recv_stream(treader, tsock, local, 41)
            assert b"restarting in TCP mode port" in out, out
            ctl = os.path.join(tmp, "tcp.port")
            with open(ctl) as f:
                assert f.read().strip() == str(tcp_port2)
            print("ok TCP tcpip service:", out.strip().decode())

            # client disconnect + reconnect on new port
            tsock.close()
            time.sleep(0.3)
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    tsock = socket.create_connection(
                        ("127.0.0.1", tcp_port2), timeout=1)
                    break
                except OSError:
                    time.sleep(0.05)
            assert tsock is not None, "TCP reconnect on new port failed"
            treader = PacketReader(tsock, send_sock=tsock)
            send_packet(tsock, PC_CNXN, 0x01000000, 1048576,
                        b"host::features=shell_v2,cmd\x00")
            pkt, _ = treader.read_until(PC_CNXN)
            local = open_stream(treader, tsock,
                                "exec:echo reconnect-tcp", 42)
            out = recv_stream(treader, tsock, local, 42)
            assert out == b"reconnect-tcp\n", out
            tsock.close()
            print("ok TCP reconnect")
        finally:
            tcp_proc.terminate()
            try:
                tcp_proc.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                tcp_proc.kill()
                tcp_proc.communicate()

        print("ALL TESTS PASSED")
        return 0
    finally:
        try:
            h0.sendall(b"\x00" * 8 + bytes([FFS_DISABLE]) + b"\x00" * 3)
        except OSError:
            pass
        proc.terminate()
        try:
            out, _ = proc.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
        if "-v" in sys.argv:
            print("--- daemon log ---\n", out[-4000:])


def reply_done(b):
    return len(b) >= 8 and b[:4] in (b"OKAY", b"FAIL")


if __name__ == "__main__":
    sys.exit(main())
