# Built inside a Mesa tree: tools/air2ir3/build.sh links this directory to
# src/freedreno/air2ir3 and adds subdir('air2ir3') to src/freedreno/meson.build.
_llvm_config = find_program('llvm-config-18', 'llvm-config')
_llvm_cflags = run_command(_llvm_config, '--cflags', check : true).stdout().strip().split()
_llvm_libs = run_command(_llvm_config, '--link-shared', '--ldflags', '--libs', check : true).stdout().strip().split()

executable(
  'air2ir3',
  'air2ir3.c', 'air2nir.c',
  c_args : _llvm_cflags + ['-Wno-declaration-after-statement'],
  link_args : _llvm_libs + [ld_args_build_id],
  link_with : [libfreedreno_ir3, libfreedreno_common],
  dependencies : [idep_libir3decode, idep_mesautil, idep_nir, dep_dl],
  include_directories : [inc_freedreno, inc_include, inc_src],
  build_by_default : true,
)
