#!/usr/bin/env python3
"""mmtldump.py LOG OUTDIR: render-pass dumps (MarbleMetal built with
-DMARBLE_DUMP=k, docs/gpu-plan.md R3c-5) from a USB log into PNGs.

Writes OUTDIR/<id>-p<pass>-<rt|in>-<fmt>.png (RGBA) plus OUTDIR/passes.txt,
the per-pass lines (target, size, load action, pipelines drawn).
"""
import base64
import os
import re
import struct
import sys
import zlib

HDR = re.compile(r"DUMPH (\d+) pass=(\d+) (\w+) res=(\S+) fmt=(\S+) (\d+)x(\d+) lvl=\d+ slice=\d+ parts=(\d+)")
PART = re.compile(r"DUMP (\d+) (\d+) ([0-9a-f]{8}) ([A-Za-z0-9+/=]+)")
PASS = re.compile(r"((?:PASSD?|DRAW[VT]?) \d+.*)")


def png(path, w, h, rgba):
    def chunk(t, d):
        c = t + d
        return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c) & 0xffffffff)
    raw = b"".join(b"\0" + rgba[y * w * 4:(y + 1) * w * 4] for y in range(h))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    log, out = sys.argv[1], sys.argv[2]
    os.makedirs(out, exist_ok=True)
    heads, parts, passes = {}, {}, []
    with open(log, "rb") as f:
        for line in f.read().decode("latin-1").splitlines():
            # usblog.py tags each ~256-byte piece of a process's stderr with
            # "|proc| ", also mid-line
            line = line[:1] + re.sub(r"\|[\w.-]+\| ?", "", line[1:])
            if m := HDR.search(line):
                heads[int(m[1])] = m
            elif m := PART.search(line):
                if zlib.crc32(m[4].encode()) == int(m[3], 16):
                    parts.setdefault(int(m[1]), {})[int(m[2])] = m[4]
            elif m := PASS.search(line):
                passes.append(m[1])
    with open(os.path.join(out, "passes.txt"), "w") as f:
        f.write("\n".join(passes) + "\n")
    ok = 0
    for i, m in sorted(heads.items()):
        n, w, h = int(m[8]), int(m[6]), int(m[7])
        p = parts.get(i, {})
        if len(p) != n:
            print(f"dump {i}: {len(p)}/{n} parts, skipped")
            continue
        try:
            rgba = zlib.decompress(base64.b64decode("".join(p[k] for k in range(n))))
        except Exception as e:  # noqa: BLE001
            print(f"dump {i}: {e}")
            continue
        name = f"{i:03d}-p{m[2]}-{m[3]}-{m[5]}.png"
        png(os.path.join(out, name), w, h, rgba)
        ok += 1
    print(f"{len(passes)} passes, {ok}/{len(heads)} dumps -> {out}")


if __name__ == "__main__":
    main()
