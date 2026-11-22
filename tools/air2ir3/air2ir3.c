/*
 * air2ir3: compile Apple AIR to Adreno a7xx machine code with Mesa ir3
 * (docs/gpu-plan.md G4).
 *
 *   air2ir3 [-c CHIPID] OUTDIR VERT.bc FRAG.bc
 *
 * Translates both functions of a render pipeline (air2nir.c), links vertex
 * outputs to fragment inputs by their AIR names, and writes
 * OUTDIR/{vs,fs}.{bin,txt}. Also OUTDIR/{vs,fs}.nir (nir_serialize of the
 * translated NIR, before any driver lowering: what MarbleMetal compiles on
 * the device) and OUTDIR/bind.json (what each stage binds).
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "air2nir.h"
#include "nir_serialize.h"
#include "util/blob.h"
#include "nir_builder.h"
#include "common/freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"

static void fail(const char *fmt, ...);

static void
save_nir(const char *dir, const char *name, nir_shader *s)
{
   struct blob b;
   blob_init(&b);
   nir_serialize(&b, s, false);
   char p[1024];
   snprintf(p, sizeof(p), "%s/%s", dir, name);
   FILE *f = fopen(p, "wb");
   if (!f)
      fail("%s", p);
   fwrite(b.data, 1, b.size, f);
   fclose(f);
   blob_finish(&b);
}

static void
bind_json(FILE *f, const char *stage, const struct binding_info *b)
{
   fprintf(f, "  \"%s\": {\"ubos\": %u, \"device_buffers\": %u, \"textures\": %u, \"samplers\": %u, "
           "\"const_size\": %u, \"constexpr_samplers\": [", stage, b->ubos, b->device_buffers, b->textures,
           b->samplers, b->const_size);
   for (unsigned k = 0; k < b->nconstexpr; k++)
      fprintf(f, "%s\"%#llx\"", k ? ", " : "", (unsigned long long)b->constexpr_samplers[k]);
   fprintf(f, "]}");
}

static void
fail(const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   fprintf(stderr, "air2ir3: ");
   vfprintf(stderr, fmt, ap);
   fprintf(stderr, "\n");
   va_end(ap);
   exit(1);
}

static struct ir3_compiler *compiler;

static FILE *
open_out(const char *dir, const char *name, const char *mode)
{
   char p[1024];
   snprintf(p, sizeof(p), "%s/%s", dir, name);
   FILE *f = fopen(p, mode);
   if (!f)
      fail("%s: %s", p, strerror(errno));
   return f;
}

static void
compile(nir_shader *s, const char *dir, const char *stage, struct binding_info *bi)
{
   char name[64];
   snprintf(name, sizeof(name), "%s.txt", stage);
   FILE *txt = open_out(dir, name, "w");
   fprintf(txt, "# NIR (translated)\n");
   nir_print_shader(s, txt);

   const struct ir3_shader_nir_options nopts = {0};
   air_assign_io_locations(s);
   ir3_nir_lower_io_vars_to_temporaries(s);
   ir3_nir_lower_io(s);
   ir3_finalize_nir(compiler, &nopts, s);

   struct ir3_shader *sh = ir3_shader_from_nir(compiler, s, &(struct ir3_shader_options){
      .api_wavesize = IR3_SINGLE_OR_DOUBLE,
      .real_wavesize = IR3_SINGLE_OR_DOUBLE,
   });
   struct ir3_shader_key key = {0};
   struct ir3_shader_variant *v = ir3_shader_get_variant(sh, &key, false, true, NULL, NULL);
   if (!v)
      fail("%s: ir3 compile failed", stage);

   fprintf(txt, "\n# bindings: ubos(metal) %#x device_buffers %#x textures %#x samplers %#x constexpr %u const_data %u\n",
           bi->ubos, bi->device_buffers, bi->textures, bi->samplers, bi->nconstexpr, bi->const_size);
   for (unsigned k = 0; k < bi->nconstexpr; k++)
      fprintf(txt, "# constexpr sampler %u = %#018llx\n", CONSTEXPR_SAMPLER0 + k,
              (unsigned long long)bi->constexpr_samplers[k]);
   fprintf(txt, "\n# ir3: instrlen %u constlen %u fullregs %d halfregs %d\n",
           v->instrlen, v->constlen, v->info.max_reg + 1, v->info.max_half_reg + 1);
   fputs(v->disasm_info.disasm ? v->disasm_info.disasm : "(no disasm)\n", txt);
   fclose(txt);

   snprintf(name, sizeof(name), "%s.bin", stage);
   FILE *bin = open_out(dir, name, "wb");
   fwrite(v->bin, 4, v->info.size / 4, bin);
   fclose(bin);
   printf("%s: %u bytes, %u instrs, constlen %u\n", stage, v->info.size, v->info.instrs_count, v->constlen);
}

int
main(int argc, char **argv)
{
   uint64_t chip = 0x07030002; /* Adreno 725 (marble) */
   int ai = 1;
   if (argc > 2 && !strcmp(argv[1], "-c")) {
      chip = strtoull(argv[2], NULL, 0);
      ai = 3;
   }
   if (argc - ai != 3)
      fail("usage: air2ir3 [-c CHIPID] OUTDIR VERT.bc FRAG.bc");
   const char *dir = argv[ai];
   char cmd[1100];
   snprintf(cmd, sizeof(cmd), "mkdir -p %s", dir);
   if (system(cmd))
      fail("mkdir %s", dir);

   static struct fd_dev_id id;
   id.chip_id = chip;
   const struct fd_dev_info *info = fd_dev_info_raw(&id);
   if (!info)
      fail("unknown chip %#llx", (unsigned long long)chip);
   struct ir3_compiler_options opts = {
      .bindless_fb_read_descriptor = FB_READ_SET,
      .bindless_fb_read_slot = FB_READ_SLOT,
      .push_ubo_with_preamble = true,
      .lower_base_vertex = true,
      .disable_cache = true,
   };
   compiler = ir3_compiler_create(NULL, &id, info, &opts);

   static struct varying vary[MAX_VARYINGS];
   unsigned nvary = 0;
   static struct binding_info vb, fb;
   nir_shader *vs = air_translate(argv[ai + 1], MESA_SHADER_VERTEX, ir3_get_compiler_options(compiler), vary, &nvary, &vb);
   nir_shader *fs = air_translate(argv[ai + 2], MESA_SHADER_FRAGMENT, ir3_get_compiler_options(compiler), vary, &nvary, &fb);
   save_nir(dir, "vs.nir", vs);
   save_nir(dir, "fs.nir", fs);
   {
      FILE *jf = open_out(dir, "bind.json", "w");
      fprintf(jf, "{\n");
      bind_json(jf, "vs", &vb);
      fprintf(jf, ",\n");
      bind_json(jf, "fs", &fb);
      fprintf(jf, ",\n  \"varyings\": [");
      for (unsigned i = 0; i < nvary; i++)
         fprintf(jf, "%s\"%s\"", i ? ", " : "", vary[i].name);
      fprintf(jf, "]\n}\n");
      fclose(jf);
   }
   compile(vs, dir, "vs", &vb);
   compile(fs, dir, "fs", &fb);

   FILE *f = open_out(dir, "varyings.txt", "w");
   for (unsigned i = 0; i < nvary; i++)
      fprintf(f, "%u %s\n", vary[i].slot - VARYING_SLOT_VAR0, vary[i].name);
   fclose(f);
   for (int s = 0; s < 2; s++) {
      struct binding_info *bi = s ? &fb : &vb;
      if (bi->const_size) {
         f = open_out(dir, s ? "fs.const" : "vs.const", "wb");
         fwrite(bi->const_data, 1, bi->const_size, f);
         fclose(f);
      }
   }
   return 0;
}
