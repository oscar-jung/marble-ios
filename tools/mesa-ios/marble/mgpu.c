/*
 * mgpu: the gallium side of MarbleMetal (docs/gpu-plan.md G5 R3).
 *
 * One freedreno screen and context per process over marbledrm, and the
 * pieces the Objective-C MTLDevice calls into: shaders from the CA pipeline
 * pack (tools/capack.py: NIR serialized on the host, compiled by ir3 here).
 * Grows into buffers, textures, command buffers and encoders as R3 goes on.
 */
#include <pthread.h>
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
#include "freedreno_resource.h"
#include "drm/freedreno_priv.h"
#include "drm-uapi/drm_fourcc.h"
#include "util/blob.h"
#include "util/driconf.h"
#include "util/u_debug.h"
#include "util/box.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/xmlconfig.h"

extern void marbledrm_log(const char *fmt, ...);

struct pipe_screen *mg_screen;
struct pipe_context *mg_pipe;

#include "mgpu.h"

/* one gallium context per process: every call that touches it holds this */
pthread_mutex_t mg_mutex = PTHREAD_MUTEX_INITIALIZER;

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

static int mg_open_locked(void);

int
mg_open(void)
{
   pthread_mutex_lock(&mg_mutex);
   int r = mg_open_locked();
   pthread_mutex_unlock(&mg_mutex);
   return r;
}

static int
mg_open_locked(void)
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
   /* one kernel ring orders every submit, so imported (shared) BOs need no
    * implicit sync: without this, freedreno never merges submits that touch
    * them and every batch dependency was its own kernel submit (R3d) */
   /* R3d: merged submits hung the a7xx (fence wait timed out, pf7): opt-in
    * with MG_MERGE_SUBMITS=1 until that is understood */
   if (mg_pipe && getenv("MG_MERGE_SUBMITS"))
      fd_context(mg_pipe)->pipe->no_implicit_sync = true;
   if (!mg_pipe)
      return -1;
   static struct util_debug_callback cb = { .debug_message = debug_message };
   mg_pipe->set_debug_callback(mg_pipe, &cb);
   marbledrm_log("mgpu: %s ready\n", mg_screen->get_name(mg_screen));
   return 0;
}

struct mg_shader_obj {
   void *cso;
   unsigned ninputs;
   unsigned attr[32]; /* vertex shader: Metal attribute index of each input, in driver_location order */
   int fbfetch; /* fragment shader reads the render target */
};

/* like st/mesa (and air2nir.c): driver_location = declaration order */
static void
assign_io(nir_shader *s, struct mg_shader_obj *o)
{
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_shader_in | nir_var_shader_out, NULL);
   s->num_inputs = s->num_outputs = 0;
   nir_foreach_shader_in_variable(var, s) {
      if (s->info.stage == MESA_SHADER_VERTEX && s->num_inputs < 32)
         o->attr[s->num_inputs] = var->data.location - VERT_ATTRIB_GENERIC0;
      var->data.driver_location = s->num_inputs++;
   }
   o->ninputs = s->num_inputs;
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
   struct mg_shader_obj *o = calloc(1, sizeof(*o));
   assign_io(s, o);
   o->fbfetch = s->info.stage == MESA_SHADER_FRAGMENT && s->info.fs.uses_fbfetch_output;
   mg_screen->finalize_nir(mg_screen, s, true);
   struct pipe_shader_state ss = { .type = PIPE_SHADER_IR_NIR, .ir.nir = s };
   pthread_mutex_lock(&mg_mutex);
   o->cso = fragment ? mg_pipe->create_fs_state(mg_pipe, &ss) : mg_pipe->create_vs_state(mg_pipe, &ss);
   pthread_mutex_unlock(&mg_mutex);
   if (!o->cso) {
      free(o);
      return NULL;
   }
   return o;
}

/* ---- MTLPixelFormat -> pipe_format (0: not supported yet, the caller logs it) ---- */

unsigned
mg_format(unsigned mtl)
{
   switch (mtl) {
   case 1: return PIPE_FORMAT_A8_UNORM;
   case 10: return PIPE_FORMAT_R8_UNORM;
   case 11: return PIPE_FORMAT_R8_SRGB;
   case 12: return PIPE_FORMAT_R8_SNORM;
   case 13: return PIPE_FORMAT_R8_UINT;
   case 20: return PIPE_FORMAT_R16_UNORM;
   case 23: return PIPE_FORMAT_R16_UINT;
   case 25: return PIPE_FORMAT_R16_FLOAT;
   case 30: return PIPE_FORMAT_R8G8_UNORM;
   case 32: return PIPE_FORMAT_R8G8_SNORM;
   case 40: return PIPE_FORMAT_B5G6R5_UNORM;
   /* Metal packed names list components from the low bits, like gallium's
    * (40 B5G6R5 above); CA's L555 targets (home screen icons) */
   case 43: return PIPE_FORMAT_B5G5R5A1_UNORM;
   case 53: return PIPE_FORMAT_R32_UINT;
   case 55: return PIPE_FORMAT_R32_FLOAT;
   case 60: return PIPE_FORMAT_R16G16_UNORM;
   case 65: return PIPE_FORMAT_R16G16_FLOAT;
   case 70: return PIPE_FORMAT_R8G8B8A8_UNORM;
   case 71: return PIPE_FORMAT_R8G8B8A8_SRGB;
   case 72: return PIPE_FORMAT_R8G8B8A8_SNORM;
   case 73: return PIPE_FORMAT_R8G8B8A8_UINT;
   case 80: return PIPE_FORMAT_B8G8R8A8_UNORM;
   case 81: return PIPE_FORMAT_B8G8R8A8_SRGB;
   case 90: return PIPE_FORMAT_R10G10B10A2_UNORM;
   case 92: return PIPE_FORMAT_R11G11B10_FLOAT;
   case 93: return PIPE_FORMAT_R9G9B9E5_FLOAT;
   case 94: return PIPE_FORMAT_B10G10R10A2_UNORM;
   case 105: return PIPE_FORMAT_R32G32_FLOAT;
   case 110: return PIPE_FORMAT_R16G16B16A16_UNORM;
   case 115: return PIPE_FORMAT_R16G16B16A16_FLOAT;
   case 125: return PIPE_FORMAT_R32G32B32A32_FLOAT;
   case 250: return PIPE_FORMAT_Z16_UNORM;
   case 252: return PIPE_FORMAT_Z32_FLOAT;
   case 253: return PIPE_FORMAT_S8_UINT;
   case 255: return PIPE_FORMAT_Z24_UNORM_S8_UINT;
   case 260: return PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
   default: return PIPE_FORMAT_NONE;
   }
}

/* ---- resources ---- */

static uint64_t
iova_of(struct pipe_resource *r)
{
   return fd_bo_get_iova(fd_resource(r)->bo);
}

/* MTLBuffer: GPU memory mapped for the CPU for the buffer's lifetime (-contents) */
void *
mg_buffer_new(size_t size, void **map, uint64_t *iova)
{
   if (mg_open())
      return NULL;
   pthread_mutex_lock(&mg_mutex);
   struct pipe_resource *r = pipe_buffer_create(mg_screen, PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER |
                                                PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_SHADER_BUFFER,
                                                PIPE_USAGE_STAGING, size ? size : 1);
   struct pipe_transfer *xfer = NULL;
   void *p = r ? pipe_buffer_map(mg_pipe, r, PIPE_MAP_READ_WRITE | PIPE_MAP_PERSISTENT | PIPE_MAP_COHERENT |
                                 PIPE_MAP_UNSYNCHRONIZED, &xfer) : NULL;
   pthread_mutex_unlock(&mg_mutex);
   if (!p) {
      pipe_resource_reference(&r, NULL);
      return NULL;
   }
   /* the transfer stays: freedreno maps the bo itself, unmapping would not move data */
   *map = p;
   *iova = iova_of(r);
   return r;
}

static struct pipe_resource *
import(void *ptr, size_t size, const struct pipe_resource *tmpl, unsigned stride, unsigned usage, unsigned offset,
       unsigned surface_id)
{
   extern int marbledrm_import(void *ptr, size_t size);
   extern int marbledrm_tag_surface(int tok, uint32_t sid);
   if (mg_open())
      return NULL;
   int tok = marbledrm_import(ptr, size);
   if (tok < 0)
      return NULL;
   if (surface_id)
      marbledrm_tag_surface(tok, surface_id);
   struct winsys_handle wh = { .type = WINSYS_HANDLE_TYPE_FD, .handle = (unsigned)tok, .stride = stride,
                               .offset = offset, .modifier = DRM_FORMAT_MOD_LINEAR };
   pthread_mutex_lock(&mg_mutex);
   struct pipe_resource *r = mg_screen->resource_from_handle(mg_screen, tmpl, &wh, usage);
   pthread_mutex_unlock(&mg_mutex);
   return r;
}

/* MTLBuffer over the caller's pages (newBufferWithBytesNoCopy): page aligned */
void *
mg_buffer_import(void *ptr, size_t size, uint64_t *iova)
{
   struct pipe_resource t = { .target = PIPE_BUFFER, .format = PIPE_FORMAT_R8_UNORM, .width0 = size,
                              .height0 = 1, .depth0 = 1, .array_size = 1,
                              .bind = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_CONSTANT_BUFFER };
   struct pipe_resource *r = import(ptr, size, &t, size, PIPE_HANDLE_USAGE_SHADER_WRITE, 0, 0);
   if (r)
      *iova = iova_of(r);
   return r;
}

/* MTLTextureType: 0 1D, 1 1DArray, 2 2D, 3 2DArray, 4 2DMS, 5 Cube, 6 CubeArray, 7 3D, 9 TextureBuffer */
static enum pipe_texture_target
target_of(unsigned type)
{
   switch (type) {
   case 0: return PIPE_TEXTURE_1D;
   case 1: return PIPE_TEXTURE_1D_ARRAY;
   case 3: return PIPE_TEXTURE_2D_ARRAY;
   case 5: return PIPE_TEXTURE_CUBE;
   case 6: return PIPE_TEXTURE_CUBE_ARRAY;
   case 7: return PIPE_TEXTURE_3D;
   case 9: return PIPE_BUFFER;
   default: return PIPE_TEXTURE_2D;
   }
}

static unsigned
bind_of(enum pipe_format f, int render_target)
{
   unsigned b = PIPE_BIND_SAMPLER_VIEW;
   if (render_target)
      b |= util_format_is_depth_or_stencil(f) ? PIPE_BIND_DEPTH_STENCIL : PIPE_BIND_RENDER_TARGET;
   return b;
}

void *
mg_texture_new(unsigned mtl_format, unsigned type, unsigned w, unsigned h, unsigned d, unsigned layers,
               unsigned levels, unsigned samples, int render_target)
{
   enum pipe_format f = mg_format(mtl_format);
   if (!f || mg_open())
      return NULL;
   struct pipe_resource t = {
      .target = target_of(type), .format = f, .width0 = w ? w : 1, .height0 = h ? h : 1, .depth0 = d ? d : 1,
      .array_size = (layers ? layers : 1) * (type == 5 || type == 6 ? 6 : 1), .last_level = levels ? levels - 1 : 0,
      .nr_samples = samples > 1 ? samples : 0, .bind = bind_of(f, render_target), .usage = PIPE_USAGE_DEFAULT,
   };
   pthread_mutex_lock(&mg_mutex);
   struct pipe_resource *r = mg_screen->resource_create(mg_screen, &t);
   pthread_mutex_unlock(&mg_mutex);
   return r;
}

/* IOSurface plane (or any linear task memory) as a 2D texture */
void *
mg_texture_import(void *ptr, size_t size, unsigned mtl_format, unsigned w, unsigned h, unsigned stride,
                  unsigned surface_id)
{
   enum pipe_format f = mg_format(mtl_format);
   if (!f)
      return NULL;
   struct pipe_resource t = { .target = PIPE_TEXTURE_2D, .format = f, .width0 = w, .height0 = h, .depth0 = 1,
                              .array_size = 1, .bind = bind_of(f, 1) };
   /* the pages from the one ptr starts in; the texture at its offset there (CA's glyph atlases sit at +0x100) */
   uintptr_t base = (uintptr_t)ptr & ~(uintptr_t)16383;
   unsigned off = (unsigned)((uintptr_t)ptr - base);
   /* the import ends where the last row ends: mesa-ios.patch relaxes fd6's
    * check against the layout's 4 KiB-rounded size, which ran past CA's
    * tight label buffers (Settings, R3c-9) */
   size_t len = (off + size + 16383) & ~(size_t)16383;
   void *r = import((void *)base, len, &t, stride, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE, off, surface_id);
   if (!r)
      marbledrm_log("mgpu: texture import %p +%#x %ux%u stride %u (%zu bytes) failed\n", (void *)base, off, w, h,
                    stride, len);
   return r;
}

/* -replaceRegion:...: CPU bytes into one level/slice */
int
mg_texture_upload(void *tex, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned z, unsigned w,
                  unsigned h, unsigned d, const void *bytes, unsigned stride, unsigned layer_stride)
{
   struct pipe_resource *r = tex;
   struct pipe_box box;
   if (r->target == PIPE_TEXTURE_3D)
      u_box_3d(x, y, z, w, h, d, &box);
   else
      u_box_3d(x, y, slice, w, h, 1, &box);
   pthread_mutex_lock(&mg_mutex);
   mg_pipe->texture_subdata(mg_pipe, r, level, PIPE_MAP_WRITE, &box, bytes, stride, layer_stride);
   pthread_mutex_unlock(&mg_mutex);
   return 0;
}

void
mg_resource_free(void *res)
{
   struct pipe_resource *r = res;
   pthread_mutex_lock(&mg_mutex);
   pipe_resource_reference(&r, NULL);
   pthread_mutex_unlock(&mg_mutex);
}

/* debug readback: point-sample one level/slice down to at most maxdim on the
 * long side, as RGBA8. Mapping for read flushes the batches writing it. */
int
mg_texture_dump(void *tex, unsigned level, unsigned slice, unsigned maxdim, uint8_t *out, unsigned *ow,
                unsigned *oh, const char **fmt)
{
   struct pipe_resource *r = tex;
   unsigned w = u_minify(r->width0, level), h = u_minify(r->height0, level);
   const struct util_format_description *desc = util_format_description(r->format);
   *fmt = util_format_short_name(r->format);
   if (!desc || desc->block.width != 1 || desc->block.height != 1 || !w || !h)
      return -1;
   unsigned scale = (MAX2(w, h) + maxdim - 1) / maxdim;
   if (!scale)
      scale = 1;
   *ow = w / scale ? w / scale : 1;
   *oh = h / scale ? h / scale : 1;
   unsigned bpp = desc->block.bits / 8;
   struct pipe_box box;
   u_box_3d(0, 0, r->target == PIPE_TEXTURE_3D ? 0 : slice, w, h, 1, &box);
   struct pipe_transfer *t = NULL;
   pthread_mutex_lock(&mg_mutex);
   const uint8_t *map = mg_pipe->texture_map(mg_pipe, r, level, PIPE_MAP_READ, &box, &t);
   if (map) {
      for (unsigned y = 0; y < *oh; y++)
         for (unsigned x = 0; x < *ow; x++)
            util_format_unpack_rgba_8unorm_rect(r->format, out + (y * *ow + x) * 4, 4,
                                                map + (size_t)(y * scale) * t->stride + (size_t)(x * scale) * bpp,
                                                t->stride, 1, 1);
      mg_pipe->texture_unmap(mg_pipe, t);
   }
   pthread_mutex_unlock(&mg_mutex);
   return map ? 0 : -1;
}

/* ---- samplers: MTLSamplerDescriptor fields ---- */

static unsigned
wrap_of(unsigned m)
{
   switch (m) {
   case 1: return PIPE_TEX_WRAP_MIRROR_CLAMP_TO_EDGE;
   case 2: return PIPE_TEX_WRAP_REPEAT;
   case 3: return PIPE_TEX_WRAP_MIRROR_REPEAT;
   case 4: case 5: return PIPE_TEX_WRAP_CLAMP_TO_BORDER; /* ClampToZero: border 0 */
   default: return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   }
}

void *
mg_sampler_new(unsigned min, unsigned mag, unsigned mip, unsigned s, unsigned t, unsigned r, float lod_min,
               float lod_max, unsigned aniso, int normalized)
{
   if (mg_open())
      return NULL;
   struct pipe_sampler_state ss = {
      .wrap_s = wrap_of(s), .wrap_t = wrap_of(t), .wrap_r = wrap_of(r),
      .min_img_filter = min ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .mag_img_filter = mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST,
      .min_mip_filter = mip == 2 ? PIPE_TEX_MIPFILTER_LINEAR : mip == 1 ? PIPE_TEX_MIPFILTER_NEAREST
                                                                          : PIPE_TEX_MIPFILTER_NONE,
      .max_anisotropy = aniso > 1 ? (aniso > 16 ? 16 : aniso) : 0,
      .unnormalized_coords = !normalized,
      .min_lod = lod_min, .max_lod = mip ? lod_max : 0,
   };
   pthread_mutex_lock(&mg_mutex);
   void *cso = mg_pipe->create_sampler_state(mg_pipe, &ss);
   pthread_mutex_unlock(&mg_mutex);
   return cso;
}

/* ---- command buffers: flush everything recorded so far, wait off the lock ---- */

void *
mg_flush(void)
{
   struct pipe_fence_handle *fence = NULL;
   if (mg_open())
      return NULL;
   pthread_mutex_lock(&mg_mutex);
   mg_pipe->flush(mg_pipe, &fence, 0);
   /* a fence still naming a batch gets that batch flushed by whoever waits
    * on it: do it here, with the lock, not on the completion thread */
   if (fence)
      mg_screen->fence_finish(mg_screen, mg_pipe, fence, 0);
   pthread_mutex_unlock(&mg_mutex);
   return fence;
}

int
mg_fence_wait(void *fence, uint64_t timeout_ns)
{
   if (!fence)
      return 1;
   return mg_screen->fence_finish(mg_screen, NULL, fence, timeout_ns);
}

void
mg_fence_free(void *fence)
{
   struct pipe_fence_handle *f = fence;
   pthread_mutex_lock(&mg_mutex);
   mg_screen->fence_reference(mg_screen, &f, NULL);
   pthread_mutex_unlock(&mg_mutex);
}
