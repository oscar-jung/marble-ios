#!/bin/sh
# Build air2ir3 in the marble-mesa container (ubuntu 24.04, llvm-18).
#   docker run -d --name marble-mesa -v $REPO:/w ubuntu:24.04 sleep infinity
#   (deps: build-essential ninja-build bison flex pkg-config llvm-18-dev
#    libzstd-dev zlib1g-dev libexpat1-dev python3-venv; meson>=1.7 mako
#    pyyaml packaging in /opt/v)
# Mesa source: build-local/mesa (git clone --depth 1 mesa).
set -e
M=/w/build-local/mesa
ln -sfn /w/tools/air2ir3 $M/src/freedreno/air2ir3
grep -q "subdir('air2ir3')" $M/src/freedreno/meson.build || printf "if host_machine.system() == 'linux'\n  subdir('air2ir3')\nendif\n" >> $M/src/freedreno/meson.build
export PATH=/opt/v/bin:$PATH
if [ ! -d /root/mb ]; then
  meson setup /root/mb $M -Dgallium-drivers= -Dvulkan-drivers= -Dplatforms= \
    -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled \
    -Dgles2=disabled -Dllvm=disabled -Dtools=freedreno -Dbuildtype=debugoptimized
fi
ninja -C /root/mb src/freedreno/air2ir3/air2ir3
