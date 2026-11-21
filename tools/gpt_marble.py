#!/usr/bin/env python3
"""Parse and verify marble's LUN0 GPT from the shim's dumps (shim.dump=gpt).

  tools/gpt_marble.py show [DIR]     DIR = build-local/backup/lun0-gpt
  tools/gpt_marble.py build [SRC] [OUT]
                                    SRC = build-local/backup/lun0-gpt,
                                    OUT = build-local/gpt-new: userdata ends
                                    at USERDATA_LAST, new "ios" after it
  tools/gpt_marble.py pack FROM TO OUT.bin
                                    MARBLGPT blob for the shim (shim.gptwrite=yes):
                                    the disk must hold FROM, the shim writes TO.
                                    Restore = pack with FROM and TO swapped.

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


# ---- new layout (docs/gpt-plan.md) ----
IOS_BLOCKS = 32 << 18                       # 32 GiB of 4 KiB blocks
ALIGN = 256                                 # 1 MiB
HFS_PLUS = uuid.UUID("48465300-0000-11AA-AA11-00306543ECAC")


def put_header(blk_hdr, ecrc, hsize):
    h = bytearray(blk_hdr)
    struct.pack_into("<I", h, 88, ecrc)
    struct.pack_into("<I", h, 16, 0)
    struct.pack_into("<I", h, 16, zlib.crc32(bytes(h[:hsize])))
    return bytes(h)


def build(src, out):
    pri, bak, hp, hb, ep, eb = load(src)
    assert hp["crc_ok"] and hb["crc_ok"] and ep == eb and zlib.crc32(ep) == hp["ecrc"], "source GPT invalid"
    parts = parse_entries(ep, hp["nent"], hp["esz"])
    assert len(parts) == 33, "unexpected partition count"
    ud = [p for p in parts if p["name"] == "userdata"]
    assert len(ud) == 1 and ud[0]["last"] == hp["last_usable"], "userdata is not the last partition"
    assert not [p for p in parts if p["name"] == "ios"], "ios already exists"
    lu = hp["last_usable"]
    ios_first = (lu + 1 - IOS_BLOCKS) // ALIGN * ALIGN
    ud_last = ios_first - 1
    assert ud_last > ud[0]["first"] + (64 << 18), "userdata would get too small"
    used = {p["index"] for p in parts}
    slot = min(i for i in range(hp["nent"]) if i not in used)

    esz = hp["esz"]
    ents = bytearray(ep)
    struct.pack_into("<Q", ents, ud[0]["index"] * esz + 40, ud_last)
    new = bytearray(esz)
    new[0:16] = HFS_PLUS.bytes_le
    # partition GUID derived from the disk GUID: rebuilding gives the same bytes
    new[16:32] = uuid.uuid5(hp["disk_guid"], "marble-ios/ios").bytes_le
    struct.pack_into("<QQQ", new, 32, ios_first, lu, 0)
    name = "ios".encode("utf-16-le")
    new[56:56 + len(name)] = name
    assert ents[slot * esz:(slot + 1) * esz] == bytes(esz), "slot not empty"
    ents[slot * esz:(slot + 1) * esz] = new
    ents = bytes(ents)
    ecrc = zlib.crc32(ents)

    npri = bytearray(pri)
    npri[BLOCK:2 * BLOCK] = put_header(pri[BLOCK:2 * BLOCK], ecrc, hp["hsize"])
    npri[hp["entries_lba"] * BLOCK:hp["entries_lba"] * BLOCK + len(ents)] = ents
    nbak = bytearray(bak)
    nbak[-BLOCK:] = put_header(bak[-BLOCK:], ecrc, hb["hsize"])
    off = (hb["entries_lba"] - (lu + 1)) * BLOCK
    nbak[off:off + len(ents)] = ents

    os.makedirs(out, exist_ok=True)
    for fn, data in (("gpt-primary.bin", npri), ("gpt-backup.bin", nbak)):
        open(os.path.join(out, fn), "wb").write(data)
    print(f"userdata: {ud[0]['first']}..{ud_last} ({(ud_last - ud[0]['first'] + 1) / 256:.0f} MiB), "
          f"ios: slot {slot}, {ios_first}..{lu} ({(lu - ios_first + 1) / 256:.0f} MiB)")

    # every changed byte must be one we meant to change
    expect = {
        "gpt-primary.bin": [(BLOCK + 16, 4), (BLOCK + 88, 4),
                            (hp["entries_lba"] * BLOCK + ud[0]["index"] * esz + 40, 8),
                            (hp["entries_lba"] * BLOCK + slot * esz, esz)],
        "gpt-backup.bin": [(len(bak) - BLOCK + 16, 4), (len(bak) - BLOCK + 88, 4),
                           (off + ud[0]["index"] * esz + 40, 8), (off + slot * esz, esz)],
    }
    for fn, old, data in (("gpt-primary.bin", pri, npri), ("gpt-backup.bin", bak, nbak)):
        assert len(old) == len(data)
        changed = [i for i in range(len(old)) if old[i] != data[i]]
        allowed = set()
        for o, n in expect[fn]:
            allowed.update(range(o, o + n))
        stray = [i for i in changed if i not in allowed]
        assert not stray, f"{fn}: unexpected changes at {stray[:8]}"
        print(f"{fn}: {len(changed)} bytes changed, all inside the expected fields "
              f"(header CRC, entry CRC, userdata last LBA, new entry)")
        for o, n in expect[fn]:
            print(f"  +{o:#07x} {n:3}: {bytes(old[o:o + n]).hex()[:32]} -> {bytes(data[o:o + n]).hex()[:32]}")


def pack(src, dst, out):
    """Blob layout: shim/ufs.c ufs_gpt_write()."""
    sp, sb, shp, shb, sep, seb = load(src)
    dp, db, dhp, dhb, dep, deb = load(dst)
    for name, (h1, h2, e1, e2) in (("FROM", (shp, shb, sep, seb)), ("TO", (dhp, dhb, dep, deb))):
        assert h1["crc_ok"] and h2["crc_ok"] and e1 == e2 and zlib.crc32(e1) == h1["ecrc"] == h2["ecrc"], \
            f"{name} GPT does not verify"
    assert len(sp) == len(dp) and len(sb) == len(db), "GPT areas differ in size"
    assert (shp["first_usable"], shp["last_usable"], shp["alt"]) == (dhp["first_usable"], dhp["last_usable"], dhp["alt"])
    assert sp[:BLOCK] == dp[:BLOCK], "LBA 0 (protective MBR) must not change"
    P, K = len(sp) // BLOCK, len(sb) // BLOCK
    assert P == shp["first_usable"] and shp["last_usable"] + K == shp["alt"]
    data = sp + sb + dp + db
    hdr = struct.pack("<8sIIIIII", b"MARBLGPT", 1, P, K, shp["last_usable"] + 1, zlib.crc32(data), 0)
    open(out, "wb").write(hdr + data)
    print(f"{out}: {len(hdr) + len(data)} bytes, P {P} K {K} backup LBA {shp['last_usable'] + 1}, "
          f"FROM {os.path.basename(os.path.normpath(src))} entry crc {shp['ecrc']:08x} -> "
          f"TO {os.path.basename(os.path.normpath(dst))} entry crc {dhp['ecrc']:08x}")


def main() -> None:
    backup = os.path.join(ROOT, "build-local", "backup", "lun0-gpt")
    if len(sys.argv) >= 2 and sys.argv[1] == "show":
        show(sys.argv[2] if len(sys.argv) > 2 else backup)
    elif len(sys.argv) >= 2 and sys.argv[1] == "build":
        build(sys.argv[2] if len(sys.argv) > 2 else backup,
              sys.argv[3] if len(sys.argv) > 3 else os.path.join(ROOT, "build-local", "gpt-new"))
    elif len(sys.argv) == 5 and sys.argv[1] == "pack":
        pack(sys.argv[2], sys.argv[3], sys.argv[4])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
