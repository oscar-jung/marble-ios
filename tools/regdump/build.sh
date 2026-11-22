#!/bin/sh
# Build regdump.ko for the marble Android kernel (5.10 GKI, android12-5.10) in the
# marble-mesa container: android common kernel at /root/k510 (depth-1 clone of
# android12-5.10), gki_defconfig + modules_prepare, LLVM=1.
set -e
K=/root/k510
cd $K
if [ ! -f .config ]; then
  make ARCH=arm64 LLVM=1 LLVM_IAS=1 gki_defconfig >/dev/null
  make ARCH=arm64 LLVM=1 LLVM_IAS=1 modules_prepare >/dev/null
fi
cp -r /w/tools/regdump /root/regdump-build
make ARCH=arm64 LLVM=1 LLVM_IAS=1 -C $K M=/root/regdump-build modules
cp /root/regdump-build/regdump.ko /w/build-local/regdump.ko
