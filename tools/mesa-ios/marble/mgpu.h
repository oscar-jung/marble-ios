/*
 * mgpu: the gallium side of MarbleMetal (docs/gpu-plan.md G5 R3), shared by
 * mgpu.c / mgdraw.c (C, inside Mesa) and MarbleGallium.m (Objective-C).
 * No Mesa types here: resources, shaders and CSOs are opaque pointers;
 * formats and enums are Metal's numbers.
 */
#ifndef MGPU_H
#define MGPU_H

#include <stddef.h>
#include <stdint.h>

#define MG_MAX_BUFFERS 31
#define MG_MAX_TEXTURES 32
#define MG_MAX_ATTRIBS 32
#define MG_MAX_RT 8
#define MG_MAX_CONSTEXPR 16

enum { MG_VS = 0, MG_FS = 1 };

int mg_open(void);
double mg_now_ms(void);
void *mg_shader(int fragment, const char *path);
unsigned mg_format(unsigned mtl);

/* resources */
void *mg_buffer_new(size_t size, void **map, uint64_t *iova);
void *mg_buffer_import(void *ptr, size_t size, uint64_t *iova);
void *mg_texture_new(unsigned mtl_format, unsigned type, unsigned w, unsigned h, unsigned d, unsigned layers,
                     unsigned levels, unsigned samples, int render_target);
/* surface_id: the IOSurface ptr is in (0: none): its caches are cleaned only when its write seed moves */
void *mg_texture_import(void *ptr, size_t size, unsigned mtl_format, unsigned w, unsigned h, unsigned stride,
                        unsigned surface_id);
int mg_texture_upload(void *tex, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned z, unsigned w,
                      unsigned h, unsigned d, const void *bytes, unsigned stride, unsigned layer_stride);
void mg_resource_free(void *res);
int mg_texture_dump(void *tex, unsigned level, unsigned slice, unsigned maxdim, uint8_t *out, unsigned *ow,
                    unsigned *oh, const char **fmt); /* debug: RGBA8 point samples */
void *mg_view(void *res);       /* sampler view of the whole resource */
void mg_view_free(void *view);
void *mg_sampler_new(unsigned min, unsigned mag, unsigned mip, unsigned s, unsigned t, unsigned r, float lod_min,
                     float lod_max, unsigned aniso, int normalized);

/* command buffers */
void *mg_flush(void);
int mg_fence_wait(void *fence, uint64_t timeout_ns);
void mg_fence_free(void *fence);

/* pipelines: MTLRenderPipelineDescriptor, in Metal's numbers */
struct mg_attr {
   unsigned format, offset, buffer; /* MTLVertexFormat; 0: unused */
};
struct mg_layout {
   unsigned stride, step_function, step_rate;
};
struct mg_rt {
   unsigned format; /* MTLPixelFormat; 0: no attachment */
   unsigned blending, src_rgb, dst_rgb, rgb_op, src_a, dst_a, a_op, write_mask;
};
struct mg_pipeline_desc {
   struct mg_attr attr[MG_MAX_ATTRIBS];
   struct mg_layout layout[MG_MAX_BUFFERS];
   struct mg_rt rt[MG_MAX_RT];
};
void *mg_pipeline_new(void *vs, void *fs, const struct mg_pipeline_desc *d);

/* render passes: MTLRenderPassDescriptor colour attachments */
struct mg_pass {
   void *color[MG_MAX_RT];  /* gallium resources; NULL: none */
   unsigned level[MG_MAX_RT], slice[MG_MAX_RT];
   unsigned load[MG_MAX_RT]; /* MTLLoadAction: 0 don't care, 1 load, 2 clear */
   float clear[MG_MAX_RT][4];
   unsigned width, height;  /* filled by mg_pass_begin */
};
int mg_pass_begin(struct mg_pass *p);

/* what a render encoder has set when it draws */
struct mg_binding {
   void *res;           /* gallium buffer, or NULL (CPU only / bytes) */
   uint64_t iova;
   unsigned offset;
   const void *bytes;   /* set*Bytes, or the CPU pointer of a buffer without res */
   unsigned size;
};
struct mg_state {
   struct mg_pass *pass;
   void *pipeline;
   uint32_t ubos[2], dev[2];           /* the shaders' Metal buffers: constant / device (bit n: buffer n) */
   const void *cnst[2];                /* module constants (UBO 15) */
   unsigned cnst_size[2];
   void *constexpr_smp[2][MG_MAX_CONSTEXPR];
   struct mg_binding buf[2][MG_MAX_BUFFERS];
   void *view[2][MG_MAX_TEXTURES];
   void *smp[2][MG_MAX_TEXTURES];
   double viewport[6];                 /* MTLViewport */
   unsigned scissor[4];                /* MTLScissorRect; w == 0: none */
   unsigned cull, winding, fill;       /* MTLCullMode, MTLWinding, MTLTriangleFillMode */
};
/* MTLPrimitiveType; index_size 0: not indexed; index_res NULL: index_ptr is CPU memory */
void mg_draw_prof(double out[7]); /* R3d: ms in lock, state, vertex buffers, bind_stage, draw_vbo; draws; temp vbs */
int mg_draw(const struct mg_state *s, unsigned prim, unsigned start, unsigned count, unsigned instances,
            unsigned base_instance, int base_vertex, unsigned index_size, void *index_res, const void *index_ptr,
            unsigned index_offset);

#endif
