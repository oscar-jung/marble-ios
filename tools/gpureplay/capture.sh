#!/bin/sh
# Capture tri.c on Mesa freedreno (FD725 over drm-shim) and pack it for the
# kernel replay. Runs in the marble-mesa container (tools/air2ir3/build.sh),
# Mesa configured with -Dgallium-drivers=freedreno -Dtools=freedreno,drm-shim
# -Degl=enabled and mesa-drm-shim.patch applied (iovas below 4 GiB, A725
# entry, highest bank bit 16).
#   docker exec marble-mesa sh /w/tools/gpureplay/capture.sh
set -e
MB=/root/mb
OUT=/w/build-local/g4
gcc -O1 -o /root/tri /w/tools/gpureplay/tri.c -I/w/build-local/mesa/include \
  -L$MB/src/egl -L$MB/src/mesa/glapi/es2api -lEGL -lGLESv2
rm -rf /root/rd && mkdir -p /root/rd
cd /root
LD_LIBRARY_PATH=$MB/src/egl:$MB/src/mesa/glapi/es2api \
LD_PRELOAD=$MB/src/freedreno/drm-shim/libfreedreno_noop_drm_shim.so \
FD_GPU_ID=725 LIBGL_DRIVERS_PATH=$MB/src/gallium/targets/dri EGL_PLATFORM=surfaceless \
FD_MESA_DEBUG=sysmem,noubwc,nolrz FD_RD_DUMP=full FD_RD_DUMP_PATH=/root/rd ./tri
cp /root/rd/tri_submit00000.rd $OUT/tri.rd
$MB/src/freedreno/decode/cffdump --no-color $OUT/tri.rd > $OUT/tri.txt
RT=$(grep -m1 -o 'RB_MRT\[0\].BASE: 0x[0-9a-f]*' $OUT/tri.txt | awk '{print $2}')
python3 /w/tools/gpureplay/rd2adt.py $OUT/tri.rd $OUT/tri.mrpl $RT 0x4000
