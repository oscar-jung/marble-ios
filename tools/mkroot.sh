#!/usr/bin/env bash
# Build the bring-up root: build-local/hfsroot/root.img, a 64 MiB HFS+ volume
# "SweetRoot" (no journal, no partition map) holding INIT as /sbin/launchd and
# an empty /dev for devfs. XNU mounts it from UFS with rd=ufsroot0
# ufsroot=cust after `fastboot flash cust root.img` (only the first 64 MiB of
# cust change; build-local/backup/cust-original.img restores it).
#
#   tools/mkroot.sh INIT        e.g. userland/out/msh
# No sudo: hdiutil attaches the image as the user, with owners on.
set -euo pipefail
INIT="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build-local/hfsroot"
mkdir -p "$OUT"
cd "$OUT"
rm -f root.dmg root.cdr root.img root.img.sha256
hdiutil create -size 64m -fs "HFS+" -volname SweetRoot -layout NONE -type UDIF -ov root.dmg | tail -1
M="$(mktemp -d "${TMPDIR:-/tmp}/sweetroot.XXXX")"
hdiutil attach -owners on -nobrowse -mountpoint "$M" root.dmg | tail -1
trap 'hdiutil detach "$M" -quiet 2>/dev/null || true' EXIT
mkdir -p "$M/sbin" "$M/dev"
cp "$INIT" "$M/sbin/launchd"
chmod 755 "$M/sbin/launchd"
ls -la "$M" "$M/sbin"
hdiutil detach "$M" -quiet
trap - EXIT
hdiutil convert root.dmg -format UDTO -o root -ov | tail -1
mv root.cdr root.img
shasum -a 256 root.img | tee root.img.sha256
