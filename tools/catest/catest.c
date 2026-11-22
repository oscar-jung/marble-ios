/*
 * catest: draw with a CoreAnimation pipeline (AIR from QuartzCore's
 * default.pipelinelib, translated by air2nir) through Mesa's freedreno
 * gallium driver (docs/gpu-plan.md G5-1). Run over drm-shim with
 * FD_RD_DUMP=full to capture the a7xx command stream, which
 * tools/gpureplay replays on marble.
 *
 *   catest TEST VERT.bc FRAG.bc
 *
 * Tests (64x64 RGBA8 target, cleared to red first):
 *   blit   path_blit_vert_lph + attachment_clear_frag_lph: a quad from
 *          vertex_id/instance_id, UBO rect (-0.5..0.5) and an identity
 *          MVP; the fragment shader writes 0 -> a 32x32 zero square.
 *   green  path_blit_vert_lph + air/const_green_frag.ll (half4(0,1,0,1)):
 *          the same quad in green, checks a non-zero fragment output.
 *   tds4   downsample_blur_vert_lph + downsample_4_frag_lph: a full-screen
 *          quad sampling a 64x64 green texture with 4 taps weighted 0.25
 *          and edr_scale 1 -> green everywhere.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "air2nir.h"
#include "compiler/glsl_types.h"
#include "frontend/drm_driver.h"
#include "freedreno_drm_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/xmlconfig.h"
#include "util/driconf.h"

#define W 64
#define H 64

static void
fail(const char *msg)
{
   fprintf(stderr, "catest: %s\n", msg);
   exit(1);
}

/*
 * Constant buffers as user buffers: freedreno uploads them into its stream
 * BO, which every submit references. A separate PIPE_BUFFER resource read
 * through CP_LOAD_STATE was not in the submit's BO list, so FD_RD_DUMP left
 * it out and the replay read zeros (catest tds4, draw-3).
 */
static void
bind_ubo(struct pipe_context *pipe, mesa_shader_stage st, unsigned metal_index, const void *data, unsigned size)
{
   static uint8_t store[16][256];
   static unsigned n;
   uint8_t *copy = store[n++ % 16];
   memset(copy, 0, 256);
   memcpy(copy, data, size);
   struct pipe_constant_buffer cb = { .user_buffer = copy, .buffer_size = align(size, 16) };
   pipe->set_constant_buffer(pipe, st, metal_index + 1, &cb); /* air2nir: Metal buffer n -> UBO n+1 */
}

static void *
shader(struct pipe_context *pipe, nir_shader *s)
{
   air_assign_io_locations(s);
   pipe->screen->finalize_nir(pipe->screen, s, true);
   struct pipe_shader_state st = { .type = PIPE_SHADER_IR_NIR, .ir.nir = s };
   return s->info.stage == MESA_SHADER_VERTEX ? pipe->create_vs_state(pipe, &st) : pipe->create_fs_state(pipe, &st);
}

int
main(int argc, char **argv)
{
   if (argc != 4)
      fail("usage: catest blit|tds4 VERT.bc FRAG.bc");
   const char *test = argv[1];
   glsl_type_singleton_init_or_ref();     /* before the screen: it builds NIR too */
   int fd = open("/dev/dri/renderD128", O_RDWR);
   if (fd < 0)
      fail("no render node (run under drm-shim)");
   static const driOptionDescription fd_driconf[] = {
#include "driinfo_gallium.h"
#include "driinfo_freedreno.h"
   };
   static driOptionCache opt_info, opts;
   driParseOptionInfo(&opt_info, fd_driconf, ARRAY_SIZE(fd_driconf));
   driParseConfigFiles(&opts, &opt_info, &(driConfigFileParseParams){ .driverName = "msm" });
   struct pipe_screen_config cfg = { .options = &opts, .options_info = &opt_info };
   struct pipe_screen *screen = fd_drm_screen_create_renderonly(fd, NULL, &cfg);
   if (!screen)
      fail("no freedreno screen");
   struct pipe_context *pipe = screen->context_create(screen, NULL, 0);
   printf("catest: %s on %s\n", test, screen->get_name(screen));

   static struct varying vary[MAX_VARYINGS];
   unsigned nvary = 0;
   static struct binding_info vb, fb_info;
   nir_shader *vs = air_translate(argv[2], MESA_SHADER_VERTEX,
                                  screen->nir_options[MESA_SHADER_VERTEX], vary, &nvary, &vb);
   nir_shader *fs = air_translate(argv[3], MESA_SHADER_FRAGMENT,
                                  screen->nir_options[MESA_SHADER_FRAGMENT], vary, &nvary, &fb_info);
   void *vsh = shader(pipe, vs), *fsh = shader(pipe, fs);

   /* render target */
   struct pipe_resource rt_tmpl = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_R8G8B8A8_UNORM,
      .width0 = W,
      .height0 = H,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      .usage = PIPE_USAGE_DEFAULT,
   };
   struct pipe_resource *rt = screen->resource_create(screen, &rt_tmpl);
   struct pipe_framebuffer_state fbs = { .width = W, .height = H, .nr_cbufs = 1 };
   fbs.cbufs[0] = (struct pipe_surface){ .format = rt_tmpl.format, .texture = rt };
   pipe->set_framebuffer_state(pipe, &fbs);

   /* fixed function: no blend, no depth, full viewport */
   struct pipe_blend_state blend = { 0 };
   blend.rt[0].colormask = PIPE_MASK_RGBA;
   pipe->bind_blend_state(pipe, pipe->create_blend_state(pipe, &blend));
   struct pipe_rasterizer_state rast = { .half_pixel_center = 1, .bottom_edge_rule = 0, .depth_clip_near = 1,
                                         .depth_clip_far = 1, .cull_face = PIPE_FACE_NONE };
   pipe->bind_rasterizer_state(pipe, pipe->create_rasterizer_state(pipe, &rast));
   struct pipe_depth_stencil_alpha_state dsa = { 0 };
   pipe->bind_depth_stencil_alpha_state(pipe, pipe->create_depth_stencil_alpha_state(pipe, &dsa));
   struct pipe_viewport_state vp = { .scale = { W / 2.0f, H / 2.0f, 0.5f }, .translate = { W / 2.0f, H / 2.0f, 0.5f },
                                     .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X,
                                     .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                     .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                     .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W };
   pipe->set_viewport_states(pipe, 0, 1, &vp);
   pipe->bind_vs_state(pipe, vsh);
   pipe->bind_fs_state(pipe, fsh);

   union pipe_color_union red = { .f = { 1, 0, 0, 1 } };
   pipe->clear(pipe, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &red, 0, 0);

   struct pipe_draw_info info = { .mode = MESA_PRIM_TRIANGLE_STRIP, .instance_count = 1, .max_index = ~0u };
   struct pipe_draw_start_count_bias draw = { .start = 0, .count = 4 };

   if (!strcmp(test, "blit") || !strcmp(test, "green")) {
      /* identity float4x4 (4 columns) at Metal buffer 2, one rect at buffer 1 */
      static const float mvp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
      static const float rect[4] = { -0.5f, -0.5f, 0.5f, 0.5f };
      bind_ubo(pipe, MESA_SHADER_VERTEX, 2, mvp, sizeof(mvp));
      bind_ubo(pipe, MESA_SHADER_VERTEX, 1, rect, sizeof(rect));
      pipe->bind_vertex_elements_state(pipe, pipe->create_vertex_elements_state(pipe, 0, NULL));
      pipe->draw_vbo(pipe, &info, 0, NULL, &draw, 1);
   } else if (!strcmp(test, "tds4")) {
      /* vertex buffer: float4 position + float2 texcoord, a full-screen strip */
      static const float verts[4][6] = {
         { -1, -1, 0, 1, 0, 1 }, { 1, -1, 0, 1, 1, 1 }, { -1, 1, 0, 1, 0, 0 }, { 1, 1, 0, 1, 1, 0 },
      };
      struct pipe_resource *vbuf = pipe_buffer_create_with_data(pipe, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_DEFAULT,
                                                                sizeof(verts), verts);
      struct pipe_vertex_element ve[2] = {
         { .src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 24, .vertex_buffer_index = 0 },
         { .src_offset = 16, .src_format = PIPE_FORMAT_R32G32_FLOAT, .src_stride = 24, .vertex_buffer_index = 0 },
      };
      pipe->bind_vertex_elements_state(pipe, pipe->create_vertex_elements_state(pipe, 2, ve));
      struct pipe_vertex_buffer vb_bind = { .buffer.resource = vbuf };
      pipe->set_vertex_buffers(pipe, 1, &vb_bind);

      static const float mvp[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
      static const float tc_xform[4] = { 1, 1, 0, 0 };
      bind_ubo(pipe, MESA_SHADER_VERTEX, 2, mvp, sizeof(mvp));
      bind_ubo(pipe, MESA_SHADER_VERTEX, 3, tc_xform, sizeof(tc_xform));

      /* DownsampleBlurUniforms { float2 offset[8]; half4 weight[2]; }: 4 taps at 0, weight 0.25 */
      struct {
         float offset[8][2];
         uint16_t weight[2][4];
      } u = { 0 };
      for (int i = 0; i < 4; i++)
         u.weight[0][i] = _mesa_float_to_half(0.25f);
      uint16_t edr = _mesa_float_to_half(1.0f);
      bind_ubo(pipe, MESA_SHADER_FRAGMENT, 1, &u, sizeof(u));
      bind_ubo(pipe, MESA_SHADER_FRAGMENT, 6, &edr, sizeof(edr));

      /* 64x64 opaque green texture at Metal texture 3, nearest sampler at 0 */
      struct pipe_resource tex_tmpl = rt_tmpl;
      tex_tmpl.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR; /* CPU upload: one cmdstream to replay */
      struct pipe_resource *tex = screen->resource_create(screen, &tex_tmpl);
      static uint32_t green[W * H];
      for (int i = 0; i < W * H; i++)
         green[i] = 0xff00ff00;
      struct pipe_box box = { .width = W, .height = H, .depth = 1 };
      pipe->texture_subdata(pipe, tex, 0, PIPE_MAP_WRITE, &box, green, W * 4, W * H * 4);
      struct pipe_sampler_view sv_tmpl = { .format = tex_tmpl.format, .texture = tex, .target = PIPE_TEXTURE_2D,
                                           .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
                                           .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W };
      sv_tmpl.u.tex.last_level = 0;
      struct pipe_sampler_view *view = pipe->create_sampler_view(pipe, tex, &sv_tmpl);
      /* getenv CATEST_ALLSLOTS: the view in slots 0..3 (texture-slot experiment) */
      struct pipe_sampler_view *views[4] = { NULL, NULL, NULL, view };
      if (getenv("CATEST_ALLSLOTS"))
         views[0] = views[1] = views[2] = view;
      pipe->set_sampler_views(pipe, MESA_SHADER_FRAGMENT, 0, 4, 0, views);
      struct pipe_sampler_state ss = { .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .min_img_filter = PIPE_TEX_FILTER_NEAREST,
                                       .mag_img_filter = PIPE_TEX_FILTER_NEAREST };
      void *smp = pipe->create_sampler_state(pipe, &ss);
      pipe->bind_sampler_states(pipe, MESA_SHADER_FRAGMENT, 0, 1, &smp);
      pipe->draw_vbo(pipe, &info, 0, NULL, &draw, 1);
   } else {
      fail("unknown test");
   }

   struct pipe_fence_handle *fence = NULL;
   pipe->flush(pipe, &fence, 0);
   screen->fence_finish(screen, NULL, fence, OS_TIMEOUT_INFINITE);
   printf("catest: done, render target %p, ubos vs %#x fs %#x\n", (void *)rt, vb.ubos, fb_info.ubos);
   return 0;
}
