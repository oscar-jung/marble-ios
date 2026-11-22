# iOS only (tools/mesa-ios/setup.sh links this directory to
# src/gallium/drivers/freedreno/marble): the on-device side of catest plus the
# libdrm/msm replacement over the 'marb' GPU service. MarbleMetal links
# libmarblegpu.a together with Mesa's static libraries.
libmarblegpu = static_library(
  'marblegpu',
  [
    'catest.c',
    'marbledrm.c',
    'mgpu.c',
    'mgdraw.c',
    freedreno_xml_header_files,
  ],
  c_args : ['-DCATEST_IOS', '-Wno-declaration-after-statement'],
  include_directories : [freedreno_includes, inc_gallium_winsys,
                         include_directories('../../../winsys/freedreno/drm'),
                         include_directories('../../../auxiliary/pipe-loader'),
                         include_directories('..')],
  dependencies : [idep_nir, idep_mesautil, idep_u_tracepoints],
)
