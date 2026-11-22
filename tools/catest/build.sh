#!/bin/sh
# Build catest in the marble-mesa container (see tools/air2ir3/build.sh).
set -e
M=/w/build-local/mesa
sh /w/tools/air2ir3/build.sh >/dev/null
ln -sfn /w/tools/catest $M/src/gallium/drivers/freedreno/catest
grep -q "subdir('catest')" $M/src/gallium/drivers/freedreno/meson.build || printf "if host_machine.system() == 'linux'\n  subdir('catest')\nendif\n" >> $M/src/gallium/drivers/freedreno/meson.build
export PATH=/opt/v/bin:$PATH
ninja -C /root/mb src/gallium/drivers/freedreno/catest/catest
