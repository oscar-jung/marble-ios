#!/usr/bin/env python3
"""Symbolize an XNU panic report received over USB (tools/usblog.py log).

Finds "Kernel text base:" in the log and runs atos (Xcode) on every kernel
address in the panic report: "panic(... caller 0x...)", "PC=/LR=" of each
core and the "lr:" backtrace lines. Return addresses (caller, LR, lr) are
looked up at address - 4, the call instruction, so a call to a noreturn
function (panic) is not attributed to the next function. Prints the log with
"  <- function (file:line)" appended.

  tools/symbolize.py LOG [--kernel build-local/out-marble/kernel.development.sweet]

The kernel must be the exact build that panicked (check "Kernel UUID").
"""
import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
ADDR = r"0x(fffffe[0-9a-f]{10})"
# (pattern, is_return_address)
PATTERNS = [
    (re.compile(r"caller " + ADDR), True),
    (re.compile(r"PC=" + ADDR), False),
    (re.compile(r"LR=" + ADDR), True),
    (re.compile(r"lr: " + ADDR), True),
]


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("log")
    ap.add_argument("--kernel", default=os.path.join(ROOT, "build-local", "out-marble", "kernel.development.sweet"))
    a = ap.parse_args()

    lines = open(a.log, encoding="utf-8", errors="replace").read().splitlines()
    base = None
    for ln in lines:
        m = re.search(r"Kernel text base:\s+0x([0-9a-f]+)", ln)
        if m:
            base = int(m.group(1), 16)  # last report in the log wins
    if base is None:
        sys.exit("no 'Kernel text base:' in the log (no panic report?)")

    wanted = {}  # line index -> [lookup address, ...]
    for i, ln in enumerate(lines):
        for pat, ret in PATTERNS:
            for m in pat.finditer(ln):
                addr = int(m.group(1), 16) - (4 if ret else 0)
                wanted.setdefault(i, []).append(addr)
    addrs = sorted({x for v in wanted.values() for x in v})
    if not addrs:
        sys.exit("no kernel addresses found")
    out = subprocess.run(["xcrun", "atos", "-o", a.kernel, "-arch", "arm64", "-l", hex(base)] + [hex(x) for x in addrs],
                         capture_output=True, text=True, check=True).stdout.splitlines()
    if len(out) != len(addrs):
        sys.exit(f"atos returned {len(out)} lines for {len(addrs)} addresses")
    sym = dict(zip(addrs, (s.replace(" (in kernel.development.sweet)", "") for s in out)))
    for i, ln in enumerate(lines):
        if i in wanted:
            ln += "  <- " + " | ".join(sym[x] for x in wanted[i])
        print(ln)


if __name__ == "__main__":
    main()
