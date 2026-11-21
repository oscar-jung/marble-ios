#!/usr/bin/env python3
"""Extract partitions from an Android full-OTA zip over HTTP range requests.

  tools/payload_remote.py URL_OR_ZIP OUT_DIR [--list] [PART ...]

Reads the zip's central directory, finds payload.bin (stored, uncompressed),
parses the update_engine manifest and fetches only the data blobs of the
requested partitions. Full OTAs only (REPLACE / REPLACE_BZ / REPLACE_XZ /
ZSTD / ZERO / DISCARD operations); delta operations are rejected.
Writes OUT_DIR/PART.img. URL_OR_ZIP may also be a local file.
"""
import argparse
import bz2
import lzma
import os
import struct
import subprocess
import sys
import urllib.request


class Src:
    def __init__(self, loc):
        self.loc = loc
        self.local = not loc.startswith(("http://", "https://"))
        if self.local:
            self.f = open(loc, "rb")
            self.size = os.path.getsize(loc)
        else:
            req = urllib.request.Request(loc, method="HEAD")
            with urllib.request.urlopen(req, timeout=60) as r:
                self.size = int(r.headers["Content-Length"])

    def read(self, off, n):
        if self.local:
            self.f.seek(off)
            return self.f.read(n)
        for attempt in range(5):
            try:
                req = urllib.request.Request(self.loc, headers={"Range": f"bytes={off}-{off + n - 1}"})
                with urllib.request.urlopen(req, timeout=120) as r:
                    data = r.read()
                if len(data) == n:
                    return data
            except OSError as e:
                sys.stderr.write(f"\nretry {attempt + 1}: {e}\n")
        sys.exit(f"range {off}+{n} failed")


def find_payload(src):
    tail = src.read(max(0, src.size - 65536 - 22), min(src.size, 65536 + 22))
    i = tail.rfind(b"PK\x05\x06")
    if i < 0:
        sys.exit("no end of central directory")
    cd_size, cd_off = struct.unpack_from("<II", tail, i + 12)
    if cd_off == 0xFFFFFFFF:                       # zip64
        j = tail.rfind(b"PK\x06\x07")
        (z64_off,) = struct.unpack_from("<Q", tail, j + 8)
        z64 = src.read(z64_off, 56)
        cd_size, cd_off = struct.unpack_from("<QQ", z64, 40)
    cd = src.read(cd_off, cd_size)
    p = 0
    while p < len(cd):
        (method,) = struct.unpack_from("<H", cd, p + 10)
        csize, usize, nlen, xlen, clen = struct.unpack_from("<IIHHH", cd, p + 20)
        (lho,) = struct.unpack_from("<I", cd, p + 42)
        name = cd[p + 46:p + 46 + nlen].decode()
        extra = cd[p + 46 + nlen:p + 46 + nlen + xlen]
        if 0xFFFFFFFF in (csize, usize, lho):        # zip64 extra field
            q = 0
            while q < len(extra):
                tag, sz = struct.unpack_from("<HH", extra, q)
                if tag == 1:
                    vals = list(struct.unpack_from("<" + "Q" * (sz // 8), extra, q + 4))
                    if usize == 0xFFFFFFFF:
                        usize = vals.pop(0)
                    if csize == 0xFFFFFFFF:
                        csize = vals.pop(0)
                    if lho == 0xFFFFFFFF:
                        lho = vals.pop(0)
                q += 4 + sz
        if name == "payload.bin":
            if method != 0:
                sys.exit("payload.bin is compressed in the zip")
            lh = src.read(lho, 30)
            ln, lx = struct.unpack_from("<HH", lh, 26)
            return lho + 30 + ln + lx, usize
        p += 46 + nlen + xlen + clen
    sys.exit("payload.bin not in zip")


def pb(buf):
    """Minimal protobuf reader: yields (field, wiretype, value)."""
    p = 0

    def varint():
        nonlocal p
        v = s = 0
        while True:
            b = buf[p]
            p += 1
            v |= (b & 0x7F) << s
            s += 7
            if b < 0x80:
                return v
    while p < len(buf):
        key = varint()
        f, wt = key >> 3, key & 7
        if wt == 0:
            yield f, wt, varint()
        elif wt == 2:
            n = varint()
            yield f, wt, buf[p:p + n]
            p += n
        elif wt == 1:
            yield f, wt, buf[p:p + 8]
            p += 8
        elif wt == 5:
            yield f, wt, buf[p:p + 4]
            p += 4
        else:
            raise ValueError(f"wire type {wt}")


OPS = {0: "REPLACE", 1: "REPLACE_BZ", 6: "ZERO", 7: "DISCARD", 8: "REPLACE_XZ", 14: "ZSTD"}


def parse_manifest(m):
    block, parts = 4096, []
    for f, _, v in pb(m):
        if f == 3:
            block = v
        elif f == 13:
            part = {"name": None, "ops": [], "size": 0}
            for pf, _, pv in pb(v):
                if pf == 1:
                    part["name"] = pv.decode()
                elif pf == 7:                           # new_partition_info
                    for nf, _, nv in pb(pv):
                        if nf == 1:
                            part["size"] = nv
                elif pf == 8:
                    op = {"type": 0, "off": 0, "len": 0, "dst": []}
                    for of, _, ov in pb(pv):
                        if of == 1:
                            op["type"] = ov
                        elif of == 2:
                            op["off"] = ov
                        elif of == 3:
                            op["len"] = ov
                        elif of == 6:
                            e = {1: 0, 2: 0}
                            for ef, _, evv in pb(ov):
                                e[ef] = evv
                            op["dst"].append((e[1], e[2]))
                    part["ops"].append(op)
            parts.append(part)
    return block, parts


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("src")
    ap.add_argument("out")
    ap.add_argument("parts", nargs="*")
    ap.add_argument("--list", action="store_true")
    a = ap.parse_args()
    src = Src(a.src)
    base, psize = find_payload(src)
    hdr = src.read(base, 24)
    magic, ver, msize, ssize = struct.unpack(">4sQQI", hdr)
    if magic != b"CrAU" or ver != 2:
        sys.exit(f"bad payload header {magic} v{ver}")
    manifest = src.read(base + 24, msize)
    blob = base + 24 + msize + ssize
    block, parts = parse_manifest(manifest)
    if a.list or not a.parts:
        for p in parts:
            n = sum(o["len"] for o in p["ops"])
            print(f"{p['name']:24} {p['size'] >> 20:7} MiB image  {n >> 20:7} MiB data  {len(p['ops'])} ops")
        return
    os.makedirs(a.out, exist_ok=True)
    for want in a.parts:
        part = next((p for p in parts if p["name"] == want), None)
        if not part:
            sys.exit(f"{want}: not in payload")
        bad = {o["type"] for o in part["ops"]} - set(OPS)
        if bad:
            sys.exit(f"{want}: unsupported (delta?) op types {bad}")
        path = os.path.join(a.out, want + ".img")
        with open(path, "wb") as out:
            out.truncate(part["size"])
            total = sum(o["len"] for o in part["ops"])
            done = 0
            for op in part["ops"]:
                t = op["type"]
                need = sum(n for _, n in op["dst"]) * block
                if t in (6, 7):
                    data = b"\0" * need
                else:
                    raw = src.read(blob + op["off"], op["len"])
                    done += op["len"]
                    if t == 0:
                        data = raw
                    elif t == 1:
                        data = bz2.decompress(raw)
                    elif t == 8:
                        data = lzma.decompress(raw)
                    else:
                        data = subprocess.run(["zstd", "-dc"], input=raw, capture_output=True, check=True).stdout
                p = 0
                for start, n in op["dst"]:
                    out.seek(start * block)
                    out.write(data[p:p + n * block])
                    p += n * block
                sys.stderr.write(f"\r{want}: {done >> 20}/{total >> 20} MiB")
        sys.stderr.write("\n")
        print(f"{path}: {part['size']} bytes")


if __name__ == "__main__":
    main()
