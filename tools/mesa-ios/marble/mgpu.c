/*
 * mgpu: the gallium side of MarbleMetal (docs/gpu-plan.md G5 R3).
 *
 * One freedreno screen and context per process over marbledrm, and the
 * pieces the Objective-C MTLDevice calls into: shaders from the CA pipeline
 * pack (tools/capack.py: NIR serialized on the host, compiled by ir3 here).
 * Grows into buffers, textures, command buffers and encoders as R3 goes on.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <xf86drm.h>

#include "compiler/glsl_types.h"
#include "nir.h"
#include "nir_serialize.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "frontend/drm_driver.h"
#include "freedreno_drm_public.h"
#include "util/blob.h"
#include "util/driconf.h"
#include "util/u_debug.h"
#include "util/xmlconfig.h"

extern void marbledrm_log(const char *fmt, ...);

struct pipe_screen *mg_screen;
struct pipe_context *mg_pipe;

int mg_open(void);
void *mg_shader(int fragment, const char *path);
double mg_now_ms(void);

double
mg_now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* compile statistics (FD_MESA_DEBUG=shaderdb) and driver warnings */
static void
debug_message(void *data, unsigned *id, enum util_debug_type type, const char *fmt, va_list args)
{
   (void)data;
   (void)id;
   (void)type;
   char buf[240];
   vsnprintf(buf, sizeof(buf), fmt, args);
   marbledrm_log("mgpu: %s\n", buf);
}

int
mg_open(void)
{
   if (mg_pipe)
      return 0;
   glsl_type_singleton_init_or_ref();
   int fd = drmOpenWithType("msm", NULL, DRM_NODE_RENDER);
   if (fd < 0)
      return -1;
   static const driOptionDescription fd_driconf[] = {
#include "driinfo_gallium.h"
#include "driinfo_freedreno.h"
   };
   static driOptionCache opt_info, opts;
   driParseOptionInfo(&opt_info, fd_driconf, ARRAY_SIZE(fd_driconf));
   driParseConfigFiles(&opts, &opt_info, &(driConfigFileParseParams){ .driverName = "msm" });
   struct pipe_screen_config cfg = { .options = &opts, .options_info = &opt_info };
   mg_screen = fd_drm_screen_create_renderonly(fd, NULL, &cfg);
   if (!mg_screen)
      return -1;
   mg_pipe = mg_screen->context_create(mg_screen, NULL, 0);
   if (!mg_pipe)
      return -1;
   static struct util_debug_callback cb = { .debug_message = debug_message };
   mg_pipe->set_debug_callback(mg_pipe, &cb);
   marbledrm_log("mgpu: %s ready\n", mg_screen->get_name(mg_screen));
   return 0;
}

/* like st/mesa (and air2nir.c): driver_location = declaration order */
static void
assign_io(nir_shader *s)
{
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_shader_in | nir_var_shader_out, NULL);
   s->num_inputs = s->num_outputs = 0;
   nir_foreach_shader_in_variable(var, s)
      var->data.driver_location = s->num_inputs++;
   nir_foreach_shader_out_variable(var, s)
      var->data.driver_location = s->num_outputs++;
}

/* NIR blob from the pack -> gallium shader state (ir3 compiles it) */
void *
mg_shader(int fragment, const char *path)
{
   if (mg_open())
      return NULL;
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long n = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *buf = malloc(n);
   size_t got = fread(buf, 1, n, f);
   fclose(f);
   if (got != (size_t)n) {
      free(buf);
      return NULL;
   }
   struct blob_reader r;
   blob_reader_init(&r, buf, n);
   mesa_shader_stage st = fragment ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX;
   nir_shader *s = nir_deserialize(NULL, mg_screen->nir_options[st], &r);
   free(buf);
   if (!s || s->info.stage != st)
      return NULL;
   assign_io(s);
   mg_screen->finalize_nir(mg_screen, s, true);
   struct pipe_shader_state ss = { .type = PIPE_SHADER_IR_NIR, .ir.nir = s };
   return fragment ? mg_pipe->create_fs_state(mg_pipe, &ss) : mg_pipe->create_vs_state(mg_pipe, &ss);
}
