#!/usr/bin/env python3
"""Parse and verify marble's LUN0 GPT from the shim's dumps (shim.dump=gpt).

  tools/gpt_marble.py show [DIR]     DIR = build-local/backup/lun0-gpt

DIR holds gpt-primary.bin (LBA 0 .. first usable - 1) and gpt-backup.bin
(last usable + 1 .. backup header). Blocks are 4,096 bytes. Checks both
headers (signature, CRC32, cross-references) and entry arrays (CRC32, the
two copies identical), then lists every partition and the free space.
Read only: nothing here writes to the phone (docs/gpt-plan.md).
"""
import os
import struct
import sys
import uuid
import zlib

BLOCK = 4096
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
HDR = struct.Struct("<8sIIIIQQQQ16sQIII")


def parse_header(blk):
    (sig, rev, hsize, hcrc, _res, my, alt, fu, lu, guid, elba, nent, esz, ecrc) = HDR.unpack_from(blk)
    raw = bytearray(blk[:hsize])
    raw[16:20] = b"\0\0\0\0"
    return dict(sig=sig, rev=rev, hsize=hsize, hcrc=hcrc, crc_ok=zlib.crc32(raw) == hcrc, my=my, alt=alt,
                first_usable=fu, last_usable=lu, disk_guid=uuid.UUID(bytes_le=guid), entries_lba=elba,
                nent=nent, esz=esz, ecrc=ecrc)


def parse_entries(raw, nent, esz):
    out = []
    for i in range(nent):
        e = raw[i * esz:(i + 1) * esz]
        tguid, pguid, first, last, attrs = struct.unpack_from("<16s16sQQQ", e)
        if first == 0 and last == 0 and tguid == bytes(16):
            continue
        name = e[56:128].decode("utf-16-le").split("\0")[0]
        out.append(dict(index=i, name=name, type=uuid.UUID(bytes_le=tguid), uuid=uuid.UUID(bytes_le=pguid),
                        first=first, last=last, attrs=attrs))
    return out


def load(d):
    pri = open(os.path.join(d, "gpt-primary.bin"), "rb").read()
    bak = open(os.path.join(d, "gpt-backup.bin"), "rb").read()
    hp = parse_header(pri[BLOCK:2 * BLOCK])
    ebytes = hp["nent"] * hp["esz"]
    ep = pri[hp["entries_lba"] * BLOCK:hp["entries_lba"] * BLOCK + ebytes]
    hb = parse_header(bak[-BLOCK:])
    bak_base = hp["last_usable"] + 1            # LBA of gpt-backup.bin's first block
    off = (hb["entries_lba"] - bak_base) * BLOCK
    eb = bak[off:off + ebytes]
    return pri, bak, hp, hb, ep, eb


def show(d):
    pri, bak, hp, hb, ep, eb = load(d)
    problems = []

    def check(cond, msg):
        if not cond:
            problems.append(msg)

    for name, h, ents in (("primary", hp, ep), ("backup", hb, eb)):
        print(f"{name:8} header: sig {h['sig']!r} rev {h['rev']:#x} size {h['hsize']} crc {h['hcrc']:08x} "
              f"({'ok' if h['crc_ok'] else 'BAD'}) my {h['my']} alt {h['alt']} usable {h['first_usable']}.."
              f"{h['last_usable']} entries@{h['entries_lba']} {h['nent']}x{h['esz']} ecrc {h['ecrc']:08x} "
              f"({'ok' if zlib.crc32(ents) == h['ecrc'] else 'BAD'})")
        check(h["sig"] == b"EFI PART", f"{name}: signature")
        check(h["crc_ok"], f"{name}: header CRC")
        check(zlib.crc32(ents) == h["ecrc"], f"{name}: entry array CRC")
    print(f"disk guid {hp['disk_guid']}")
    check(hp["my"] == 1 and hp["alt"] == hb["my"] and hb["alt"] == 1, "header my/alt cross-reference")
    check((hp["first_usable"], hp["last_usable"]) == (hb["first_usable"], hb["last_usable"]), "usable range differs")
    check(ep == eb, "primary and backup entry arrays differ")
    check(pri[510:512] == b"\x55\xaa" and pri[450] == 0xEE, "protective MBR")

    parts = sorted(parse_entries(ep, hp["nent"], hp["esz"]), key=lambda p: p["first"])
    print(f"\n{len(parts)} partitions of {hp['nent']} entries (4 KiB blocks):")
    print(f"{'idx':>3} {'name':20} {'first':>10} {'last':>10} {'MiB':>8}  type / attrs")
    prev = hp["first_usable"] - 1
    for p in parts:
        if p["first"] > prev + 1:
            print(f"{'':3} {'(free)':20} {prev + 1:>10} {p['first'] - 1:>10} {(p['first'] - prev - 1) / 256:>8.1f}")
        check(p["first"] > prev, f"overlap before {p['name']}")
        mib = (p["last"] - p["first"] + 1) / 256
        print(f"{p['index']:>3} {p['name']:20} {p['first']:>10} {p['last']:>10} {mib:>8.1f}  {p['type']} {p['attrs']:#x}")
        prev = p["last"]
    tail = hp["last_usable"] - prev
    print(f"{'':3} {'(free at end)':20} {prev + 1:>10} {hp['last_usable']:>10} {tail / 256:>8.1f}")
    free_slots = hp["nent"] - len(parts)
    print(f"\nfree entry slots: {free_slots}")
    if problems:
        print("\nPROBLEMS:\n  " + "\n  ".join(problems))
        sys.exit(1)
    print("all checks passed")


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1] != "show":
        sys.exit(__doc__)
    show(sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, "build-local", "backup", "lun0-gpt"))


if __name__ == "__main__":
    main()
