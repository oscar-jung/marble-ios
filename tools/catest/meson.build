# Built inside a Mesa tree: tools/catest/build.sh links this directory to
# src/gallium/drivers/freedreno/catest and adds subdir('catest') at the end
# of that meson.build (after driver_freedreno and gmemtool).
_llvm_config = find_program('llvm-config-18', 'llvm-config')
_llvm_cflags = run_command(_llvm_config, '--cflags', check : true).stdout().strip().split()
_llvm_libs = run_command(_llvm_config, '--link-shared', '--ldflags', '--libs', check : true).stdout().strip().split()

executable(
  'catest',
  [
    'catest.c',
    '/w/tools/air2ir3/air2nir.c',
    freedreno_tracepoints[1],
    freedreno_xml_header_files,
  ],
  c_args : _llvm_cflags + ['-Wno-declaration-after-statement'],
  link_args : _llvm_libs,
  include_directories : [freedreno_includes, include_directories('/w/tools/air2ir3'),
                         inc_gallium_winsys, include_directories('../../../winsys/freedreno/drm'),
                         include_directories('../../../auxiliary/pipe-loader'), include_directories('..')],
  dependencies : [idep_nir, idep_mesautil, idep_u_tracepoints, idep_xmlconfig, dep_libdrm],
  link_with : [
    libfreedrenowinsys,
    libfreedreno,
    libfreedreno_drm,
    libfreedreno_ir2,
    libfreedreno_ir3,
    libfreedreno_layout,
    libgallium,
    libglsl_standalone,
    libfreedreno_perfcntrs,
  ],
  build_by_default : true,
)
