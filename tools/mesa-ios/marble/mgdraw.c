/*
 * mgdraw: render encoders on gallium (docs/gpu-plan.md G5 R3c).
 *
 * MarbleGallium.m keeps what a MTLRenderCommandEncoder sets in a struct
 * mg_state; every draw applies all of it to the one gallium context (under
 * mg_mutex) and draws. Resource model of the shaders (tools/air2ir3):
 *   Metal constant buffer n -> UBO n+1
 *   Metal device buffer n   -> address in UBO0[n] (u64)
 *   module constants        -> UBO 15
 *   texture/sampler n       -> slot n; constexpr sampler k -> sampler 12+k
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"

#include "mgpu.h"


extern struct pipe_screen *mg_screen;
extern struct pipe_context *mg_pipe;
extern pthread_mutex_t mg_mutex;
extern void marbledrm_log(const char *fmt, ...);

/* what mg_shader returns: the CSO and, for a vertex shader, its attribute indices in input order */
struct mg_shader_obj {
   void *cso;
   unsigned ninputs;
   unsigned attr[MG_MAX_ATTRIBS];
   int fbfetch; /* fragment shader reads the render target */
};

struct mg_pipeline {
   void *vs, *fs, *blend, *ve;
   unsigned nvb; /* vertex buffer slots used: Metal buffer index = slot */
   int fbfetch;
};

/* ---- Metal numbers -> gallium ---- */

static enum pipe_format
vertex_format(unsigned f)
{
   switch (f) {
   case 1: return PIPE_FORMAT_R8G8_UINT;
   case 3: return PIPE_FORMAT_R8G8B8A8_UINT;
   case 7: return PIPE_FORMAT_R8G8_UNORM;
   case 9: return PIPE_FORMAT_R8G8B8A8_UNORM;
   case 12: return PIPE_FORMAT_R8G8B8A8_SNORM;
   case 13: return PIPE_FORMAT_R16G16_UINT;
   case 15: return PIPE_FORMAT_R16G16B16A16_UINT;
   case 16: return PIPE_FORMAT_R16G16_SINT;
   case 19: return PIPE_FORMAT_R16G16_UNORM;
   case 21: return PIPE_FORMAT_R16G16B16A16_UNORM;
   case 22: return PIPE_FORMAT_R16G16_SNORM;
   case 24: return PIPE_FORMAT_R16G16B16A16_SNORM;
   case 25: return PIPE_FORMAT_R16G16_FLOAT;
   case 26: return PIPE_FORMAT_R16G16B16_FLOAT;
   case 27: return PIPE_FORMAT_R16G16B16A16_FLOAT;
   case 28: return PIPE_FORMAT_R32_FLOAT;
   case 29: return PIPE_FORMAT_R32G32_FLOAT;
   case 30: return PIPE_FORMAT_R32G32B32_FLOAT;
   case 31: return PIPE_FORMAT_R32G32B32A32_FLOAT;
   case 32: return PIPE_FORMAT_R32_SINT;
   case 33: return PIPE_FORMAT_R32G32_SINT;
   case 35: return PIPE_FORMAT_R32G32B32A32_SINT;
   case 36: return PIPE_FORMAT_R32_UINT;
   case 37: return PIPE_FORMAT_R32G32_UINT;
   case 39: return PIPE_FORMAT_R32G32B32A32_UINT;
   case 42: return PIPE_FORMAT_B8G8R8A8_UNORM;
   case 45: return PIPE_FORMAT_R8_UINT;
   case 47: return PIPE_FORMAT_R8_UNORM;
   case 49: return PIPE_FORMAT_R16_UINT;
   case 51: return PIPE_FORMAT_R16_UNORM;
   case 53: return PIPE_FORMAT_R16_FLOAT;
   default: return PIPE_FORMAT_NONE;
   }
}

static unsigned
blend_factor(unsigned f)
{
   static const unsigned map[] = {
      PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE, PIPE_BLENDFACTOR_SRC_COLOR, PIPE_BLENDFACTOR_INV_SRC_COLOR,
      PIPE_BLENDFACTOR_SRC_ALPHA, PIPE_BLENDFACTOR_INV_SRC_ALPHA, PIPE_BLENDFACTOR_DST_COLOR,
      PIPE_BLENDFACTOR_INV_DST_COLOR, PIPE_BLENDFACTOR_DST_ALPHA, PIPE_BLENDFACTOR_INV_DST_ALPHA,
      PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE, PIPE_BLENDFACTOR_CONST_COLOR, PIPE_BLENDFACTOR_INV_CONST_COLOR,
      PIPE_BLENDFACTOR_CONST_ALPHA, PIPE_BLENDFACTOR_INV_CONST_ALPHA, PIPE_BLENDFACTOR_SRC1_COLOR,
      PIPE_BLENDFACTOR_INV_SRC1_COLOR, PIPE_BLENDFACTOR_SRC1_ALPHA, PIPE_BLENDFACTOR_INV_SRC1_ALPHA,
   };
   return f < ARRAY_SIZE(map) ? map[f] : PIPE_BLENDFACTOR_ONE;
}

static unsigned
blend_op(unsigned o)
{
   static const unsigned map[] = { PIPE_BLEND_ADD, PIPE_BLEND_SUBTRACT, PIPE_BLEND_REVERSE_SUBTRACT, PIPE_BLEND_MIN,
                                   PIPE_BLEND_MAX };
   return o < ARRAY_SIZE(map) ? map[o] : PIPE_BLEND_ADD;
}

/* MTLColorWriteMask: red 8, green 4, blue 2, alpha 1 */
static unsigned
write_mask(unsigned m)
{
   return (m & 8 ? PIPE_MASK_R : 0) | (m & 4 ? PIPE_MASK_G : 0) | (m & 2 ? PIPE_MASK_B : 0) |
          (m & 1 ? PIPE_MASK_A : 0);
}

static enum mesa_prim
prim_of(unsigned p)
{
   static const enum mesa_prim map[] = { MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_STRIP,
                                         MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLE_STRIP };
   return p < ARRAY_SIZE(map) ? map[p] : MESA_PRIM_TRIANGLES;
}

/* ---- pipelines ---- */

void *
mg_pipeline_new(void *vs, void *fs, const struct mg_pipeline_desc *d)
{
   const struct mg_shader_obj *v = vs, *f = fs;
   if (!v || !f || mg_open())
      return NULL;
   struct mg_pipeline *p = calloc(1, sizeof(*p));
   p->vs = v->cso;
   p->fs = f->cso;
   p->fbfetch = f->fbfetch;

   struct pipe_blend_state b = { .independent_blend_enable = 1 };
   for (unsigned i = 0; i < MG_MAX_RT; i++) {
      const struct mg_rt *r = &d->rt[i];
      if (!r->format)
         continue;
      b.max_rt = i;
      b.rt[i].blend_enable = r->blending != 0;
      b.rt[i].rgb_func = blend_op(r->rgb_op);
      b.rt[i].rgb_src_factor = blend_factor(r->src_rgb);
      b.rt[i].rgb_dst_factor = blend_factor(r->dst_rgb);
      b.rt[i].alpha_func = blend_op(r->a_op);
      b.rt[i].alpha_src_factor = blend_factor(r->src_a);
      b.rt[i].alpha_dst_factor = blend_factor(r->dst_a);
      b.rt[i].colormask = write_mask(r->write_mask);
   }

   /* one element per vertex shader input, in input order (driver_location) */
   struct pipe_vertex_element ve[MG_MAX_ATTRIBS];
   unsigned n = v->ninputs < MG_MAX_ATTRIBS ? v->ninputs : MG_MAX_ATTRIBS;
   for (unsigned i = 0; i < n; i++) {
      const struct mg_attr *a = &d->attr[v->attr[i] < MG_MAX_ATTRIBS ? v->attr[i] : 0];
      enum pipe_format fmt = vertex_format(a->format);
      unsigned buf = a->buffer < MG_MAX_BUFFERS ? a->buffer : 0;
      if (!fmt) {
         marbledrm_log("mgpu: vertex attribute %u: MTLVertexFormat %u not supported\n", v->attr[i], a->format);
         fmt = PIPE_FORMAT_R32G32B32A32_FLOAT;
      }
      const struct mg_layout *l = &d->layout[buf];
      ve[i] = (struct pipe_vertex_element){
         .src_offset = a->offset, .vertex_buffer_index = buf, .src_format = fmt, .src_stride = l->stride,
         .instance_divisor = l->step_function == 2 ? (l->step_rate ? l->step_rate : 1) : 0,
      };
      if (buf + 1 > p->nvb)
         p->nvb = buf + 1;
   }
   pthread_mutex_lock(&mg_mutex);
   p->blend = mg_pipe->create_blend_state(mg_pipe, &b);
   p->ve = mg_pipe->create_vertex_elements_state(mg_pipe, n, ve);
   pthread_mutex_unlock(&mg_mutex);
   return p;
}

/* ---- sampler views ---- */

void *
mg_view(void *res)
{
   struct pipe_resource *r = res;
   if (!r || mg_open())
      return NULL;
   struct pipe_sampler_view t = {
      .format = r->format, .target = r->target, .swizzle_r = PIPE_SWIZZLE_X, .swizzle_g = PIPE_SWIZZLE_Y,
      .swizzle_b = PIPE_SWIZZLE_Z, .swizzle_a = PIPE_SWIZZLE_W,
   };
   if (r->target == PIPE_BUFFER) {
      t.u.buf.size = r->width0;
   } else {
      t.u.tex.last_level = r->last_level;
      t.u.tex.last_layer = (r->target == PIPE_TEXTURE_3D ? r->depth0 : r->array_size) - 1;
   }
   pthread_mutex_lock(&mg_mutex);
   void *v = mg_pipe->create_sampler_view(mg_pipe, r, &t);
   pthread_mutex_unlock(&mg_mutex);
   return v;
}

void
mg_view_free(void *view)
{
   struct pipe_sampler_view *v = view;
   pthread_mutex_lock(&mg_mutex);
   pipe_sampler_view_reference(&v, NULL);
   pthread_mutex_unlock(&mg_mutex);
}

/* ---- render passes ---- */

static struct mg_pass *cur_pass;

static void
bind_pass(struct mg_pass *p)
{
   struct pipe_framebuffer_state fb = { .width = p->width, .height = p->height, .layers = 1 };
   for (unsigned i = 0; i < MG_MAX_RT; i++) {
      struct pipe_resource *r = p->color[i];
      if (!r)
         continue;
      fb.nr_cbufs = i + 1;
      fb.cbufs[i] = (struct pipe_surface){ .format = r->format, .texture = r, .level = p->level[i],
                                           .first_layer = p->slice[i], .last_layer = p->slice[i] };
   }
   mg_pipe->set_framebuffer_state(mg_pipe, &fb);
   cur_pass = p;
}

int
mg_pass_begin(struct mg_pass *p)
{
   if (mg_open())
      return -1;
   p->width = p->height = 0;
   for (unsigned i = 0; i < MG_MAX_RT; i++) {
      struct pipe_resource *r = p->color[i];
      if (r && !p->width) {
         p->width = u_minify(r->width0, p->level[i]);
         p->height = u_minify(r->height0, p->level[i]);
      }
   }
   if (!p->width)
      return -1;
   pthread_mutex_lock(&mg_mutex);
   bind_pass(p);
   for (unsigned i = 0; i < MG_MAX_RT; i++) {
      if (p->color[i] && p->load[i] == 2) {
         union pipe_color_union c;
         memcpy(c.f, p->clear[i], sizeof(c.f));
         mg_pipe->clear(mg_pipe, PIPE_CLEAR_COLOR0 << i, 0xf, 0, NULL, &c, 0, 0);
      }
   }
   pthread_mutex_unlock(&mg_mutex);
   return 0;
}

/* ---- state that does not come from the encoder's own objects ---- */

static void *
rasterizer(unsigned cull, unsigned winding, unsigned fill, int scissor)
{
   static void *cache[3][2][2][2];
   cull = cull < 3 ? cull : 0;
   void **c = &cache[cull][winding & 1][fill & 1][scissor != 0];
   if (!*c) {
      struct pipe_rasterizer_state r = {
         .half_pixel_center = 1, .bottom_edge_rule = 0, .depth_clip_near = 1, .depth_clip_far = 1,
         .clip_halfz = 1,          /* Metal's depth is 0..1 */
         .scissor = scissor != 0,
         /* Metal's default winding is clockwise; the viewport flips y, which flips it again */
         .front_ccw = winding == 1 ? 0 : 1,
         .cull_face = cull == 1 ? PIPE_FACE_FRONT : cull == 2 ? PIPE_FACE_BACK : PIPE_FACE_NONE,
         .fill_front = fill ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL,
         .fill_back = fill ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL,
         .line_width = 1, .point_size = 1,
      };
      *c = mg_pipe->create_rasterizer_state(mg_pipe, &r);
   }
   return *c;
}

static void *
default_sampler(void)
{
   static void *s;
   if (!s) {
      struct pipe_sampler_state ss = { .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE, .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                                       .mag_img_filter = PIPE_TEX_FILTER_LINEAR };
      s = mg_pipe->create_sampler_state(mg_pipe, &ss);
   }
   return s;
}


/*
 * What is bound now (R3d): CA draws a few quads per pipeline and texture,
 * and rebinding everything per draw left all freedreno state dirty, so
 * every draw re-emitted it (0.35 ms per draw). Rebind only what changed.
 * The context holds references to bound views and buffers, so a pointer
 * that still matches is still the same object.
 */
static struct {
   void *vs, *fs, *blend, *ve, *dsa, *rast;
   struct pipe_viewport_state vp;
   struct pipe_scissor_state sc;
   uint64_t cb0[2][MG_MAX_BUFFERS];
   struct { void *res; unsigned off, size; } cb[2][16];
   const void *cnst[2];
   void *views[2][MG_MAX_TEXTURES];
   unsigned nviews[2];
   void *smp[2][16];
   int valid;
} bound;

#define BIND_IF(field, val, call) do { if (bound.field != (val)) { bound.field = (val); call; } } while (0)

static void
bind_stage(const struct mg_state *s, int st)
{
   mesa_shader_stage stage = st ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX;

   /* device buffers: their GPU addresses in UBO0 */
   uint64_t addr[MG_MAX_BUFFERS] = { 0 };
   for (unsigned n = 0; n < MG_MAX_BUFFERS; n++) {
      if (s->dev[st] & (1u << n))
         addr[n] = s->buf[st][n].iova ? s->buf[st][n].iova + s->buf[st][n].offset : 0;
   }
   if (memcmp(bound.cb0[st], addr, sizeof(addr))) {
      memcpy(bound.cb0[st], addr, sizeof(addr));
      struct pipe_constant_buffer cb0 = { .user_buffer = addr, .buffer_size = sizeof(addr) };
      mg_pipe->set_constant_buffer(mg_pipe, stage, 0, &cb0);
   }

   /* constant buffers */
   for (unsigned n = 0; n < 14; n++) {
      if (!(s->ubos[st] & (1u << n)))
         continue;
      const struct mg_binding *b = &s->buf[st][n];
      struct pipe_constant_buffer cb = { 0 };
      if (b->res) {
         cb.buffer = b->res;
         cb.buffer_offset = b->offset;
         cb.buffer_size = b->size ? b->size : ((struct pipe_resource *)b->res)->width0 - b->offset;
      } else if (b->bytes) {
         cb.user_buffer = (const uint8_t *)b->bytes + (b->res ? 0 : b->offset);
         cb.buffer_size = b->size;
      } else {
         continue;
      }
      if (cb.buffer_size > 65536)
         cb.buffer_size = 65536;
      if (cb.buffer) {
         /* a buffer: same buffer, offset and size bound already? */
         if (bound.cb[st][n + 1].res == cb.buffer && bound.cb[st][n + 1].off == cb.buffer_offset &&
             bound.cb[st][n + 1].size == cb.buffer_size)
            continue;
         bound.cb[st][n + 1].res = cb.buffer;
         bound.cb[st][n + 1].off = cb.buffer_offset;
         bound.cb[st][n + 1].size = cb.buffer_size;
      } else {
         bound.cb[st][n + 1].res = NULL; /* user bytes: always copied again */
      }
      mg_pipe->set_constant_buffer(mg_pipe, stage, n + 1, &cb);
   }

   /* module constants */
   if (s->cnst[st] && bound.cnst[st] != s->cnst[st]) {
      bound.cnst[st] = s->cnst[st];  /* the pipeline's constant data: fixed */
      struct pipe_constant_buffer cb = { .user_buffer = s->cnst[st], .buffer_size = s->cnst_size[st] };
      mg_pipe->set_constant_buffer(mg_pipe, stage, 15, &cb);
   }

   /* textures and samplers; constexpr samplers after the 16 argument slots */
   unsigned nv = 0;
   for (unsigned i = 0; i < MG_MAX_TEXTURES; i++) {
      if (s->view[st][i])
         nv = i + 1;
   }
   if (nv && (nv != bound.nviews[st] || memcmp(bound.views[st], s->view[st], nv * sizeof(void *)))) {
      bound.nviews[st] = nv;
      memcpy(bound.views[st], s->view[st], nv * sizeof(void *));
      mg_pipe->set_sampler_views(mg_pipe, stage, 0, nv, 0, (struct pipe_sampler_view **)s->view[st]);
   }
   /* a6xx: 16 samplers (fd6_texture_key); air2nir puts constexpr sampler k at 12 + k */
   void *smp[16];
   for (unsigned i = 0; i < 12; i++)
      smp[i] = s->smp[st][i] ? s->smp[st][i] : default_sampler();
   for (unsigned k = 0; k < 4; k++)
      smp[12 + k] = s->constexpr_smp[st][k] ? s->constexpr_smp[st][k] : default_sampler();
   if (memcmp(bound.smp[st], smp, sizeof(smp))) {
      memcpy(bound.smp[st], smp, sizeof(smp));
      mg_pipe->bind_sampler_states(mg_pipe, stage, 0, 16, smp);
   }
}

/* R3d: where mg_draw spends its time (lock, state, vertex buffers, bind_stage, draw_vbo, draws, temp vbs) */
static double draw_prof[7];

void
mg_draw_prof(double out[7])
{
   pthread_mutex_lock(&mg_mutex);
   memcpy(out, draw_prof, sizeof(draw_prof));
   memset(draw_prof, 0, sizeof(draw_prof));
   pthread_mutex_unlock(&mg_mutex);
}

int
mg_draw(const struct mg_state *s, unsigned prim, unsigned start, unsigned count, unsigned instances,
        unsigned base_instance, int base_vertex, unsigned index_size, void *index_res, const void *index_ptr,
        unsigned index_offset)
{
   const struct mg_pipeline *p = s->pipeline;
   if (!p || !s->pass || !s->pass->width || !count)
      return -1;
   double t0 = mg_now_ms();
   pthread_mutex_lock(&mg_mutex);
   double t1 = mg_now_ms();
   if (cur_pass != s->pass)
      bind_pass(s->pass);

   BIND_IF(vs, p->vs, mg_pipe->bind_vs_state(mg_pipe, p->vs));
   BIND_IF(fs, p->fs, mg_pipe->bind_fs_state(mg_pipe, p->fs));
   BIND_IF(blend, p->blend, mg_pipe->bind_blend_state(mg_pipe, p->blend));
   BIND_IF(ve, p->ve, mg_pipe->bind_vertex_elements_state(mg_pipe, p->ve));
   static void *dsa;
   if (!dsa) {
      struct pipe_depth_stencil_alpha_state z = { 0 };
      dsa = mg_pipe->create_depth_stencil_alpha_state(mg_pipe, &z);
   }
   BIND_IF(dsa, dsa, mg_pipe->bind_depth_stencil_alpha_state(mg_pipe, dsa));
   void *rast = rasterizer(s->cull, s->winding, s->fill, s->scissor[2] != 0);
   BIND_IF(rast, rast, mg_pipe->bind_rasterizer_state(mg_pipe, rast));

   /* MTLViewport {x, y, w, h, znear, zfar}: Metal's y points up in NDC, down in the framebuffer */
   const double *v = s->viewport;
   double vw = v[2] ? v[2] : s->pass->width, vh = v[3] ? v[3] : s->pass->height;
   struct pipe_viewport_state vp = {
      .scale = { vw / 2, -vh / 2, v[5] - v[4] }, .translate = { v[0] + vw / 2, v[1] + vh / 2, v[4] },
      .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X, .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z, .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W,
   };
   if (!v[2] && !v[5])
      vp.scale[2] = 1;
   if (memcmp(&bound.vp, &vp, sizeof(vp))) {
      bound.vp = vp;
      mg_pipe->set_viewport_states(mg_pipe, 0, 1, &vp);
   }
   if (s->scissor[2]) {
      unsigned x1 = s->scissor[0] + s->scissor[2], y1 = s->scissor[1] + s->scissor[3];
      struct pipe_scissor_state sc = { .minx = s->scissor[0], .miny = s->scissor[1],
                                       .maxx = x1 < s->pass->width ? x1 : s->pass->width,
                                       .maxy = y1 < s->pass->height ? y1 : s->pass->height };
      if (memcmp(&bound.sc, &sc, sizeof(sc))) {
         bound.sc = sc;
         mg_pipe->set_scissor_states(mg_pipe, 0, 1, &sc);
      }
   }

   double t2 = mg_now_ms();
   /* vertex buffers: Metal buffer index = slot; CPU-only memory goes through a temporary buffer */
   struct pipe_vertex_buffer vb[MG_MAX_BUFFERS] = { 0 };
   struct pipe_resource *tmp[MG_MAX_BUFFERS] = { 0 };
   for (unsigned i = 0; i < p->nvb; i++) {
      const struct mg_binding *b = &s->buf[MG_VS][i];
      if (b->res) {
         vb[i].buffer.resource = b->res;
         vb[i].buffer_offset = b->offset;
      } else if (b->bytes && b->size) {
         tmp[i] = pipe_buffer_create_with_data(mg_pipe, PIPE_BIND_VERTEX_BUFFER, PIPE_USAGE_STREAM, b->size,
                                               (const uint8_t *)b->bytes + b->offset);
         vb[i].buffer.resource = tmp[i];
      }
   }
   mg_pipe->set_vertex_buffers(mg_pipe, p->nvb, vb);
   double t3 = mg_now_ms();
   bind_stage(s, MG_VS);
   bind_stage(s, MG_FS);
   double t4 = mg_now_ms();

   struct pipe_draw_info info = { .mode = prim_of(prim), .instance_count = instances ? instances : 1,
                                  .start_instance = base_instance, .max_index = ~0u, .index_size = index_size };
   struct pipe_draw_start_count_bias d = { .start = start, .count = count, .index_bias = base_vertex };
   if (index_size) {
      if (index_res) {
         info.index.resource = index_res;
         d.start = index_offset / index_size + start;
      } else {
         info.has_user_indices = 1;
         info.index.user = (const uint8_t *)index_ptr + index_offset;
      }
   }
   /* framebuffer fetch reads the target through the texture cache: what
    * earlier draws left in the colour cache (CCU) is not there yet, so the
    * first triangle read stale memory (R3c-5) */
   if (p->fbfetch)
      mg_pipe->texture_barrier(mg_pipe, PIPE_TEXTURE_BARRIER_FRAMEBUFFER);
   mg_pipe->draw_vbo(mg_pipe, &info, 0, NULL, &d, 1);
   double t5 = mg_now_ms();
   draw_prof[0] += t1 - t0;
   draw_prof[1] += t2 - t1;
   draw_prof[2] += t3 - t2;
   draw_prof[3] += t4 - t3;
   draw_prof[4] += t5 - t4;
   draw_prof[5] += 1;
   for (unsigned i = 0; i < p->nvb; i++)
      draw_prof[6] += tmp[i] != NULL;
   for (unsigned i = 0; i < p->nvb; i++)
      pipe_resource_reference(&tmp[i], NULL);
   pthread_mutex_unlock(&mg_mutex);
   return 0;
}
