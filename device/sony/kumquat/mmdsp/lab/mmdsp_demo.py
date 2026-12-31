#!/usr/bin/env python3
"""
Bare-metal ST MMDSP+ (DB8500 SIA @ 0xA0200000) 64-bit VLIW mini-assembler
and live silicon demo suite.

Requires mmdsp_lab.ko loaded on the target device exposing
/sys/kernel/debug/mmdsp_lab/{status,code,xram,ctrl}.

Usage:
  python3 mmdsp_demo.py [--adb "adb -P 5046 -s BX9030V0CX"]
"""
import argparse
import os
import re
import shlex
import struct
import subprocess
import tempfile

# --- ST MMDSP+ 64-bit VLIW Mini-Assembler ---

NOP = (0x15540088, 0x00F00000)

ALU_ADD = 0x1
ALU_SUB = 0x2
ALU_MIN = 0x3
ALU_MAX = 0x6
ALU_RSUB = 0x7
ALU_AND = 0x8
ALU_SUBB = 0x9
ALU_NOT = 0xD
ALU_NEG = 0xE

REG_ZERO = 0x0F
REG_MEM = 0x14
REG_NONE = 0x15
REG_LC = 0x1A
REG_SP = 0x20
REG_AR0 = 0x22
REG_AR1 = 0x23
REG_AR2 = 0x24


def mv_reg(src, dst):
    return ((src << 24) | (dst << 18) | 0x0088, 0x00F00000)


def ld_abs(dst_reg, addr16):
    return ((REG_MEM << 24) | (dst_reg << 18) | 0x0088, 0x15000000 | ((addr16 & 0xFFFF) << 8))


def st_abs(src_reg, addr16):
    return ((src_reg << 24) | (REG_MEM << 18) | 0x0088, 0x15000000 | ((addr16 & 0xFFFF) << 8))


def ld_ind(dst_reg, agu):
    return ((REG_MEM << 24) | (dst_reg << 18) | 0x0088, (agu << 24) | 0x00F00000)


def movi(reg, imm16):
    assert 0 <= reg <= 7
    return (0x1557C878 + reg, (imm16 & 0xFFFF) << 8)


def alu3(op, a, b, d):
    return (0x15540000 | (op << 12) | (a << 8) | (b << 4) | d, 0x00F00000)


def vliw_ld_alu(dst_mem_reg, agu, op, a, b, d):
    """Single-cycle VLIW parallel XRAM load + 3-operand 24-bit ALU op."""
    hi = (REG_MEM << 24) | (dst_mem_reg << 18) | (op << 12) | (a << 8) | (b << 4) | d
    lo = (agu << 24) | 0x00F00000
    return (hi, lo)


def do_reg(cnt_reg, body_insns):
    assert 1 <= body_insns <= 64
    return ((cnt_reg << 24) | (REG_LC << 18) | 0x0088, ((body_insns - 1) << 18) | 0x08)


def jmp(pc):
    return (0x203C0088 | (((pc >> 16) & 0xF) << 24), ((pc & 0xFFFF) << 8) | 0x03)


class MmdspRunner:
    def __init__(self, adb_cmd):
        self.adb = shlex.split(adb_cmd)

    def run(self, insns, xram_init=None, run_us=200):
        code = b"".join(struct.pack("<Q", (hi << 32) | lo) for hi, lo in insns)
        nop_bytes = struct.pack("<Q", (NOP[0] << 32) | NOP[1])
        code += nop_bytes * max(0, 128 - len(insns))

        xram = bytearray(256 * 4)
        for i in range(256):
            struct.pack_into("<I", xram, i * 4, 0x777777)
        if xram_init:
            for idx, val in xram_init.items():
                struct.pack_into("<I", xram, idx * 4, val & 0xFFFFFF)

        with tempfile.NamedTemporaryFile(delete=False) as fc, tempfile.NamedTemporaryFile(delete=False) as fx:
            fc.write(code)
            fc_name = fc.name
            fx.write(xram)
            fx_name = fx.name
        try:
            subprocess.run(self.adb + ["push", fc_name, "/tmp/mmdsp_code.bin"], check=True, stdout=subprocess.DEVNULL)
            subprocess.run(self.adb + ["push", fx_name, "/tmp/mmdsp_xram.bin"], check=True, stdout=subprocess.DEVNULL)
            shell_cmd = (
                "echo hardreset > /sys/kernel/debug/mmdsp_lab/ctrl && "
                "cat /tmp/mmdsp_xram.bin > /sys/kernel/debug/mmdsp_lab/xram && "
                "cat /tmp/mmdsp_code.bin > /sys/kernel/debug/mmdsp_lab/code && "
                f"echo 'run_us {run_us}' > /sys/kernel/debug/mmdsp_lab/ctrl && "
                "cat /sys/kernel/debug/mmdsp_lab/status && echo '---XRAM---' && "
                "dd if=/sys/kernel/debug/mmdsp_lab/xram bs=1024 count=1 2>/dev/null"
            )
            raw = subprocess.check_output(self.adb + ["exec-out", shell_cmd])
        finally:
            os.unlink(fc_name)
            os.unlink(fx_name)

        hdr_b, xbin = raw.split(b"---XRAM---\n", 1)
        hdr = hdr_b.decode("latin1")
        m_ns = re.search(r"last_run_ns=(\d+)", hdr)
        ns = int(m_ns.group(1)) if m_ns else 0
        return struct.unpack("<256I", xbin[:1024]), ns, hdr


def demo_clock_and_ipc(r):
    print("=== 1. Clock Speed & Zero-Overhead DO-Loop IPC ===")
    for mode, inner_n in [("DO_1000", 1000), ("UNROLL_100", 100)]:
        prog = [NOP, movi(1, 1), movi(2, 0), movi(3, inner_n)]
        loop_pc = len(prog)
        if mode.startswith("DO_"):
            prog += [do_reg(3, 1), alu3(ALU_ADD, 2, 1, 2), st_abs(2, 0), jmp(loop_pc), NOP]
            overhead = 5
        else:
            prog += [alu3(ALU_ADD, 2, 1, 2)] * inner_n + [st_abs(2, 0), jmp(loop_pc), NOP]
            overhead = 3
        o5, ns5, _ = r.run(prog, run_us=5000)
        o2, ns2, _ = r.run(prog, run_us=2000)
        dcnt = (o5[0] & 0xFFFFFF) - (o2[0] & 0xFFFFFF)
        dns = ns5 - ns2
        mhz = (dcnt * (inner_n + overhead) / inner_n) / (dns / 1e9) / 1e6
        print(f"  {mode:10s}: delta={dcnt:7d} in {dns/1e6:.3f} ms => {mhz:.2f} MHz")


def demo_fibonacci(r):
    print("=== 2. Fibonacci (30 iters in Hardware DO Loop) ===")
    prog = [
        NOP,
        movi(0, 0),
        movi(1, 1),
        movi(3, 30),
        do_reg(3, 3),
        alu3(ALU_ADD, 0, 1, 2),
        mv_reg(1, 0),
        mv_reg(2, 1),
        NOP,
        st_abs(0, 0),
        st_abs(1, 1),
        jmp(11),
        NOP,
    ]
    o, _, _ = r.run(prog)
    print(f"  F(30)={o[0]} (exp 832040), F(31)={o[1]} (exp 1346269)")
    assert o[0] == 832040 and o[1] == 1346269


def demo_vliw_parallel(r):
    print("=== 3. 1-Cycle 64-bit VLIW Parallel (LD *ar0++ || ADD r02, r02, r00) ===")
    arr = [100 * (i + 1) for i in range(16)]
    xinit = {0x90: 0x40}
    for i, v in enumerate(arr):
        xinit[0x40 + i] = v
    prog = [
        NOP,
        ld_abs(REG_AR0, 0x90),
        movi(2, 0),
        ld_ind(0, 0x26),  # preload r00 = *ar0++
        movi(3, 15),
        do_reg(3, 1),
        vliw_ld_alu(0, 0x26, ALU_ADD, 2, 0, 2),  # 1-cycle: r00=*ar0++ || r02+=r00
        alu3(ALU_ADD, 2, 0, 2),
        NOP,
        st_abs(2, 0),
        st_abs(REG_AR0, 1),
        jmp(11),
        NOP,
    ]
    o, _, _ = r.run(prog, xinit)
    print(f"  Sum={o[0]} (exp {sum(arr)}), final ar0=0x{o[1]:04x}")
    assert o[0] == sum(arr)


def demo_q23_fir(r):
    print("=== 4. 16-Tap 48-bit Q23 FIR Dot-Product (MPY->P + MAC in DO Loop) ===")
    xs = [0x100000 * (1 + (i % 4)) for i in range(16)]
    hs = [0x040000 * (1 + (i % 3)) for i in range(16)]
    exp = sum(((x * h) >> 23) for x, h in zip(xs, hs))
    xinit = {0x90: 0x40, 0x91: 0x50}
    for i in range(16):
        xinit[0x40 + i] = xs[i]
        xinit[0x50 + i] = hs[i]
    prog = [
        NOP,
        ld_abs(REG_AR0, 0x90),
        ld_abs(REG_AR1, 0x91),
        movi(3, 16),
        mv_reg(REG_ZERO, 0x0B),
        NOP,
        do_reg(3, 5),
        ld_ind(0, 0x26),         # r00 = *ar0++
        ld_ind(9, 0x46),         # r09 = *ar1++
        (0x1557F487, 0x80F00000),  # P = (r00 * r09) << 1
        (0x155567BC, 0x00F00000),  # r04 = r0b + P
        mv_reg(4, 0x0B),
        NOP,
        st_abs(0x0B, 0),
        jmp(14),
        NOP,
    ]
    o, _, _ = r.run(prog, xinit)
    print(f"  FIR=0x{o[0]:06x} ({o[0]/0x800000:.6f}), exp=0x{exp:06x} ({exp/0x800000:.6f})")
    assert (o[0] & 0xFFFFFF) == exp


def demo_div24u(r):
    print("=== 5. Hardware 24-Cycle DIVSTEP (<__div24u> core) ===")
    div_core = [
        (0x15556CCC, 0x00F00000),
        (0x15556BBB, 0x00F00000),
        (0x1557BA03, 0x80F00000),
        (0x0A125AAA, 0x00001809),  # DO #24, 1-insn body
        (0x1556A4BC, 0x00F00000),  # 1-cycle DIVSTEP
        (0x1557BA02, 0x80F00000),
    ]
    for num, den in [(1000000, 7), (1234567, 137), (0xABCDEF, 0x123)]:
        prog = [NOP, ld_abs(0x0A, 0x80), ld_abs(0x02, 0x81), NOP] + div_core + [NOP, st_abs(2, 0), st_abs(0x0C, 1)]
        prog += [jmp(len(prog)), NOP]
        o, _, _ = r.run(prog, {0x80: num, 0x81: den})
        q, rem = o[0] & 0xFFFFFF, o[1] & 0xFFFFFF
        eq, er = divmod(num, den)
        print(f"  {num} / {den} = {q} rem {rem} (exp {eq} rem {er})")
        assert (q, rem) == (eq, er)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--adb", default="adb", help="ADB command prefix (e.g. 'adb -P 5046 -s BX9030V0CX')")
    args = ap.parse_args()
    runner = MmdspRunner(args.adb)
    demo_clock_and_ipc(runner)
    demo_fibonacci(runner)
    demo_vliw_parallel(runner)
    demo_q23_fir(runner)
    demo_div24u(runner)
    print("All SIA MMDSP+ silicon demos PASSED!")


if __name__ == "__main__":
    main()
