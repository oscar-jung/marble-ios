#!/usr/bin/env python3
"""Android sparse image holding only the blocks where NEW differs from OLD.

  tools/simgdiff.py OLD.img NEW.img OUT.simg [--block 4096]

Unchanged blocks become DONT_CARE chunks: the bootloader leaves them as they
are, so flashing OUT onto a partition that holds OLD leaves it holding NEW.
Only valid when the partition really holds OLD (check before flashing).
For small edits to a big image (e.g. one file in the 32 GiB iOS root).
"""
import argparse
import os
import struct
import sys

MAGIC = 0xED26FF3A
RAW, DONT_CARE = 0xCAC1, 0xCAC3


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("old")
    ap.add_argument("new")
    ap.add_argument("out")
    ap.add_argument("--block", type=int, default=4096)
    a = ap.parse_args()
    bs = a.block
    size = os.path.getsize(a.new)
    if size != os.path.getsize(a.old) or size % bs:
        sys.exit("images differ in size or are not block multiples")
    total = size // bs
    fo, fn = open(a.old, "rb"), open(a.new, "rb")
    out = open(a.out, "wb")
    out.write(b"\0" * 28)
    chunks = changed = 0
    run_kind, run = None, []           # ("raw", [blocks]) or ("skip", count)

    def flush():
        nonlocal chunks, run_kind, run
        if run_kind == "raw":
            data = b"".join(run)
            out.write(struct.pack("<HHII", RAW, 0, len(run), 12 + len(data)))
            out.write(data)
            chunks += 1
        elif run_kind == "skip":
            out.write(struct.pack("<HHII", DONT_CARE, 0, run, 12))
            chunks += 1
        run_kind, run = None, []

    done = 0
    step = 256
    while done < total:
        n = min(step, total - done)
        bo, bn = fo.read(n * bs), fn.read(n * bs)
        for i in range(n):
            x, y = bo[i * bs:(i + 1) * bs], bn[i * bs:(i + 1) * bs]
            if x == y:
                if run_kind != "skip":
                    flush()
                    run_kind, run = "skip", 0
                run += 1
            else:
                changed += 1
                if run_kind != "raw" or len(run) >= 4096:
                    flush()
                    run_kind, run = "raw", []
                run.append(y)
        done += n
        if done % (256 * 1024) == 0:
            sys.stderr.write(f"\r{done * bs >> 30}/{size >> 30} GiB, {changed} changed blocks")
    flush()
    out.seek(0)
    out.write(struct.pack("<IHHHHIIII", MAGIC, 1, 0, 28, 12, bs, total, chunks, 0))
    out.close()
    sys.stderr.write("\n")
    print(f"{a.out}: {changed} changed blocks ({changed * bs >> 10} KiB) in {chunks} chunks")


if __name__ == "__main__":
    main()
