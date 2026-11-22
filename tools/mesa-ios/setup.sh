#!/bin/sh
# Configure Mesa (build-local/mesa) for iOS arm64: freedreno gallium driver,
# ir3, nir, util only, as static libraries for MarbleMetal (G5 R2).
# Needs the marble-mesa container for bison/flex (tools/mesa-ios/bin).
set -e
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
B=$ROOT/build-local/mesa-ios
mkdir -p $B/pkgconfig
sed "s|@SDK@|$SDK|g; s|@ROOT@|$ROOT|g" $ROOT/tools/mesa-ios/ios-arm64.ini.in > $B/ios-arm64.ini
cat > $B/pkgconfig/libdrm.pc <<PC
prefix=$B/libdrm
includedir=\${prefix}/include
Name: libdrm
Description: libdrm headers only (calls go to tools/mesa-ios/marbledrm.c)
Version: 2.4.124
Cflags: -I\${includedir} -I\${includedir}/libdrm
Libs:
PC
M=$ROOT/build-local/mesa
ln -sfn $ROOT/tools/mesa-ios/marble $M/src/gallium/drivers/freedreno/marble
grep -q "subdir('marble')" $M/src/gallium/drivers/freedreno/meson.build || \
  printf "if host_machine.system() == 'darwin'\n  subdir('marble')\nendif\n" >> $M/src/gallium/drivers/freedreno/meson.build
export PATH=$ROOT/tools/mesa-ios/bin:$ROOT/build-local/venv/bin:$PATH
meson setup --cross-file $B/ios-arm64.ini $B/build $ROOT/build-local/mesa \
  -Dplatforms= -Dgallium-drivers=freedreno -Dvulkan-drivers= -Dopengl=false \
  -Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dgbm=disabled \
  -Dllvm=disabled -Dshader-cache=disabled -Dxmlconfig=disabled -Dzstd=disabled \
  -Dvalgrind=disabled -Dlibunwind=disabled -Dtools= -Dbuild-tests=false \
  -Dgallium-va=disabled -Dgallium-mediafoundation=disabled -Dperfetto=false \
  -Dbuildtype=release -Ddefault_library=static "$@"
