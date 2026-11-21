#!/usr/bin/env python3
"""Build marble's iOS root on macOS without root: 32 GiB case-sensitive HFS+.

  tools/mkiosroot_mac.py IPSW_DIR/x OUT_DIR [--init userland/out/msh] [--size 32g]

IPSW_DIR/x holds the IPSW's OS, Cryptex1 SystemOS and Cryptex1 AppOS DMGs
(names from BuildManifest; iOS 16.7.16 20H392 for iPhone10,3 below). Writes
OUT_DIR/ios-root.dmg (raw HFSX, flashable after tools/img2simg.py) and
OUT_DIR/manifest.tsv.

Like ios-sweet's Linux tools/mkiosroot.sh (MIT), adapted to a Mac without
sudo:
  - ownership: the DMGs are attached with owners on to record every
    path's uid/gid/mode (manifest.tsv), then with owners off to copy them
    (all readable). The copies belong to the builder; msh's `apply` puts
    the recorded owners back on the phone (/marble/manifest.tsv)
  - compression: ditto keeps the IPSW's APFS compression, which the SWEET
    kernel cannot decompress, so afscexpand expands every file in place
  - /.file (mode 000, unreadable) is recreated empty
  - shared cache hard-linked to /System/Library/Caches/com.apple.dyld,
    cryptex-only files linked into the root, logd stores, system keybag
    (as in mkiosroot.sh)
  - INIT goes to /usr/appleinternal/sbin/launchd.development, which a
    DEVELOPMENT kernel runs before /sbin/launchd; /sbin/launchd is untouched

Boot with ufsrw=1 sweetlog=0 (sweetlog writes to the partition's last 4 MiB,
which this volume uses), then in msh: mountrw, apply /marble/manifest.tsv.
"""
import argparse
import os
import shutil
import stat
import subprocess
import sys

OS_DMG, SYSOS_DMG, APPOS_DMG = "087-86698-044.dmg", "087-86593-047.dmg", "087-86715-047.dmg"
CRYPTEXES = (("sysos", SYSOS_DMG, "/private/preboot/Cryptexes/OS"),
             ("appos", APPOS_DMG, "/private/preboot/Cryptexes/App"))
KEYBAG = ('<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" '
          '"http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0"><dict><key>KeyBagKeys</key>'
          '<data>U1dFRVQ=</data></dict></plist>\n')


def run(*cmd, **kw):
    print("+", " ".join(cmd), file=sys.stderr)
    return subprocess.run(cmd, check=True, **kw)


def attach(dmg, mnt, owners, rw=False):
    os.makedirs(mnt, exist_ok=True)
    args = ["hdiutil", "attach", "-nobrowse", "-noverify", "-owners", owners, "-mountpoint", mnt, dmg]
    if not rw:
        args.insert(2, "-readonly")
    run(*args, stdout=subprocess.DEVNULL)


def detach(mnt):
    run("hdiutil", "detach", mnt, "-quiet")


def record(f, mnt, prefix):
    def line(st, rel):
        kind = "d" if stat.S_ISDIR(st.st_mode) else "l" if stat.S_ISLNK(st.st_mode) else "f"
        f.write(f"{st.st_uid}\t{st.st_gid}\t{stat.S_IMODE(st.st_mode):o}\t{kind}\t{rel}\n")
    line(os.lstat(mnt), prefix or "/")
    stack = [mnt]
    while stack:
        d = stack.pop()
        try:
            names = sorted(os.listdir(d))
        except PermissionError:
            continue                     # 0700 root dirs under /private/var (empty in the IPSW)
        for n in names:
            p = os.path.join(d, n)
            st = os.lstat(p)
            line(st, prefix + p[len(mnt):])
            if stat.S_ISDIR(st.st_mode):
                stack.append(p)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dmgdir")
    ap.add_argument("out")
    ap.add_argument("--init", default=os.path.join(os.path.dirname(__file__), "..", "userland", "out", "msh"))
    ap.add_argument("--size", default="32g")
    a = ap.parse_args()
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    img = os.path.join(out, "ios-root.dmg")
    if os.path.exists(img):
        sys.exit(f"refusing to overwrite {img}")
    src = {"os": os.path.join(a.dmgdir, OS_DMG)}
    src.update({n: os.path.join(a.dmgdir, d) for n, d, _ in CRYPTEXES})
    mnt = {n: os.path.join(out, "mnt-" + n) for n in ("os", "sysos", "appos", "root")}

    # 1. owners/modes as the IPSW has them
    manifest = os.path.join(out, "manifest.tsv")
    with open(manifest, "w") as f:
        for n, prefix in (("os", ""),) + tuple((c[0], c[2]) for c in CRYPTEXES):
            attach(src[n], mnt[n], "on")
            try:
                record(f, mnt[n], prefix)
            finally:
                detach(mnt[n])

    # 2. copy (owners off: everything readable), uncompressed
    for n in src:
        attach(src[n], mnt[n], "off")
    run("hdiutil", "create", "-size", a.size, "-fs", "Case-sensitive Journaled HFS+", "-volname", "iOSRoot",
        "-layout", "NONE", "-type", "UDIF", img, stdout=subprocess.DEVNULL)
    attach(img, mnt["root"], "on", rw=True)
    R = mnt["root"]
    try:
        for e in sorted(os.listdir(mnt["os"])):
            if e == ".file":
                continue
            run("ditto", "--noqtn", os.path.join(mnt["os"], e), os.path.join(R, e))
        open(os.path.join(R, ".file"), "w").close()
        os.chmod(os.path.join(R, ".file"), 0)
        for n, _, dst in CRYPTEXES:
            run("ditto", "--noqtn", mnt[n], R + dst)
        run("afscexpand", R, stdout=subprocess.DEVNULL)
        left = subprocess.run(["find", R, "-flags", "+compressed"], capture_output=True, text=True).stdout.split()
        if left:
            sys.exit(f"{len(left)} files still compressed, e.g. {left[0]}")

        # 3. ios-sweet's additions; owners go into the manifest
        own = {}
        for ln in open(manifest):
            u, g, m, t, p = ln.rstrip("\n").split("\t")
            own[p] = (int(u), int(g), int(m, 8), t)
        extra = []

        def ent(u, g, m, t, p):
            extra.append(f"{u}\t{g}\t{m:o}\t{t}\t{p}\n")
            own[p] = (u, g, m, t)

        cache, dst = "/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld", \
            "/System/Library/Caches/com.apple.dyld"
        os.makedirs(R + dst, exist_ok=True)
        ent(0, 0, 0o755, "d", dst)
        for f in sorted(os.listdir(R + cache)):
            if not os.path.lexists(R + dst + "/" + f):
                os.link(R + cache + "/" + f, R + dst + "/" + f)
        for _, _, cbase in CRYPTEXES:
            for d, dirs, files in os.walk(R + cbase):
                for f in files + [x for x in dirs if os.path.islink(os.path.join(d, x))]:
                    full = os.path.join(d, f)
                    rel = full[len(R + cbase):]
                    if rel.startswith(dst + "/") or os.path.lexists(R + rel):
                        continue
                    parent = os.path.dirname(rel)
                    if not os.path.isdir(R + parent):
                        os.makedirs(R + parent)
                        q = parent
                        while q not in ("", "/") and q not in own:
                            ent(0, 0, 0o755, "d", q)
                            q = os.path.dirname(q)
                    if os.path.islink(full):
                        os.symlink(os.readlink(full), R + rel)
                    else:
                        os.link(full, R + rel)
                    u, g, m, _ = own.get(cbase + rel, (0, 0, 0o755, "f"))
                    ent(u, g, m, "l" if os.path.islink(full) else "f", rel)
        db = "/private/var/db"
        for d, m in (("diagnostics", 0o751), ("uuidtext", 0o755), ("diagnostics/timesync", 0o755)):
            os.makedirs(R + db + "/" + d, exist_ok=True)
            ent(272, 272, m, "d", db + "/" + d)
        for d in ("diagnostics", "uuidtext", "diagnostics/timesync"):
            open(R + db + "/" + d + "/.migrated", "w").close()
            ent(272, 272, 0o644, "f", db + "/" + d + "/.migrated")
        os.makedirs(R + "/private/var/keybags", exist_ok=True)
        ent(0, 0, 0o700, "d", "/private/var/keybags")
        open(R + "/private/var/keybags/systembag.kb", "w").write(KEYBAG)
        ent(0, 0, 0o600, "f", "/private/var/keybags/systembag.kb")
        init = "/usr/appleinternal/sbin/launchd.development"
        os.makedirs(R + os.path.dirname(init), exist_ok=True)
        shutil.copy(a.init, R + init)
        os.chmod(R + init, 0o755)
        for q in ("/usr/appleinternal", "/usr/appleinternal/sbin"):
            ent(0, 0, 0o755, "d", q)
        ent(0, 0, 0o755, "f", init)
        os.makedirs(R + "/marble", exist_ok=True)
        with open(R + "/marble/manifest.tsv", "w") as o:
            o.write(open(manifest).read())
            o.writelines(extra)
        run("df", "-h", R)
    finally:
        detach(mnt["root"])
        for n in src:
            detach(mnt[n])
    print(f"{img}: done. Next: tools/img2simg.py {img} {out}/ios-root.simg; fastboot flash ios ...")


if __name__ == "__main__":
    main()
