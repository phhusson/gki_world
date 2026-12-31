#!/usr/bin/env python3
"""Read and plot live 2.16-2.75 GHz spectrum sweeps from CW1200 PAC Shared SRAM.

Works either directly on the device (reading /sys/kernel/debug/cw1200_dump)
or from a host over ADB (e.g. --adb "adb -P 5046 -s BX9030V0CX").
"""
import argparse
import shlex
import struct
import subprocess
import time

DBG = "/sys/kernel/debug/cw1200_dump"
# Midpoints for the 11-bin CW1200 hardware RPI histogram
# (thresholds at 0x0ABC804C..0x0ABC8070: -92,-89,-86,-83,-80,-75,-70,-65,-60,-55 dBm)
RPI_MIDS = [-94.0, -90.5, -87.5, -84.5, -81.5, -77.5, -72.5, -67.5, -62.5, -57.5, -50.0]


def run_shell(cmd: str, adb: str | None) -> bytes:
    if adb:
        argv = shlex.split(adb) + ["shell", cmd]
    else:
        argv = ["sh", "-c", cmd]
    return subprocess.check_output(argv)


def configure(start: int, step: int, nbins: int, dwell: int, flags: int, adb: str | None) -> None:
    cmds = [
        f"echo 0x09004004 > {DBG}/addr; echo {start} > {DBG}/apb_val",
        f"echo 0x09004008 > {DBG}/addr; echo {step} > {DBG}/apb_val",
        f"echo 0x0900400C > {DBG}/addr; echo {nbins} > {DBG}/apb_val",
        f"echo 0x09004010 > {DBG}/addr; echo {dwell} > {DBG}/apb_val",
        f"echo 0x09004014 > {DBG}/addr; echo {flags} > {DBG}/apb_val",
    ]
    run_shell("\n".join(cmds), adb)


def read_sweep(max_bins: int, adb: str | None) -> tuple[tuple, list[dict]]:
    words = 8 + min(max_bins, 140) * 6
    data = run_shell(
        f"echo 0x09004100 > {DBG}/addr; echo {words} > {DBG}/words; cat {DBG}/apb_block",
        adb,
    )
    hdr = struct.unpack_from("<8I", data, 0)
    magic, stage, seq, start, step, nbins, c8, e8 = hdr
    bins = []
    if magic == 0x53575031:
        for i in range(min(nbins, 140)):
            off = 32 + i * 24
            if off + 24 > len(data):
                break
            f, rmin, ravg, rmax, rhw, bbavg, bbmax, cap = struct.unpack_from("<HbbbbHHH", data, off)
            hist = list(data[off + 12:off + 23])
            hok = data[off + 23]
            tot = sum(hist) or 1
            mean_dbm = sum(c * m for c, m in zip(hist, RPI_MIDS)) / tot
            pk_dbm = -94.0
            for c, m in zip(hist, RPI_MIDS):
                if c >= 2:
                    pk_dbm = m
            hot_pct = 100.0 * sum(hist[8:]) / tot
            bins.append({
                "freq": f, "mean_dbm": mean_dbm, "pk_dbm": pk_dbm,
                "hot_pct": hot_pct, "bbavg": bbavg, "bbmax": bbmax,
                "cap": cap & 0xFF, "hok": hok, "hist": hist,
            })
    return hdr, bins


def render(hdr: tuple, bins: list[dict], show_peak: bool) -> None:
    magic, stage, seq, start, step, nbins, c8, e8 = hdr
    end = start + max(0, nbins - 1) * step
    print(f"=== CW1200 Sweep (magic={magic:#010x} stage={stage} seq={seq} {start}..{end} MHz step={step} MHz) ===")
    for b in bins:
        bar_avg = "#" * max(0, int((b["mean_dbm"] + 96.0) * 1.3))
        bar_pk = ":" * max(0, int((b["pk_dbm"] - b["mean_dbm"]) * 1.3)) if show_peak else ""
        print(f"{b['freq']:4d} MHz | avg={b['mean_dbm']:5.1f} pk={b['pk_dbm']:5.1f} dBm | "
              f">-65:{b['hot_pct']:4.1f}% | bb={b['bbavg']:3d}/{b['bbmax']:3d} | cap={b['cap']:3d} | {bar_avg}{bar_pk}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--adb", default=None, help='ADB command prefix, e.g. "adb -P 5046 -s SERIAL"')
    ap.add_argument("--start", type=int, default=None, help="Reconfigure start MHz (2160..2750)")
    ap.add_argument("--step", type=int, default=2, help="Step MHz (default 2)")
    ap.add_argument("--nbins", type=int, default=44, help="Number of bins (1..140, default 44)")
    ap.add_argument("--dwell", type=int, default=200, help="Instantaneous RSSI poll count")
    ap.add_argument("--stock-ch", action="store_true", help="Use stock set_channel(1..13)")
    ap.add_argument("--wait", type=float, default=0.0, help="Seconds to wait after reconfiguring")
    ap.add_argument("--watch", type=float, default=0.0, help="Poll continuously every N seconds")
    ap.add_argument("--no-peak", action="store_true", help="Hide peak ':' tail on bar plot")
    args = ap.parse_args()

    if args.start is not None or args.stock_ch:
        start = args.start if args.start is not None else 2412
        nbins = 13 if args.stock_ch else args.nbins
        flags = 7 if args.stock_ch else 3
        configure(start, args.step, nbins, args.dwell, flags, args.adb)
        if args.wait > 0:
            time.sleep(args.wait)

    while True:
        hdr, bins = read_sweep(args.nbins, args.adb)
        render(hdr, bins, not args.no_peak)
        if args.watch <= 0:
            break
        time.sleep(args.watch)


if __name__ == "__main__":
    main()
