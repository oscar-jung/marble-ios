/*
 * air2nir: Apple AIR (Metal LLVM bitcode) -> NIR, see air2nir.c for the
 * resource model. Used by air2ir3 (offline ir3 compile) and catest (draws
 * through Mesa freedreno).
 */
#ifndef AIR2NIR_H
#define AIR2NIR_H

#include <stdint.h>
#include "nir.h"

#define CONST_UBO          15
#define CONSTEXPR_SAMPLER0 12 /* a6xx binds 16 samplers: CA uses <= 2 + 3 */
#define MAX_VARYINGS       32
/* fb read descriptor, as gallium freedreno: FS set 4, last image slots
 * (IR3_BINDLESS_IMAGE_OFFSET 32 + IR3_BINDLESS_IMAGE_COUNT 32 - 1 - 8 RTs) */
#define FB_READ_SET  4
#define FB_READ_SLOT 55

/* ---- values ---------------------------------------------------------- */

enum ptr_kind {
   PTR_NONE = 0,
   PTR_UBO,      /* index = UBO block, off = byte offset */
   PTR_GLOBAL,   /* addr = 64-bit base, off = byte offset */
   PTR_TEXTURE,  /* index = texture */
   PTR_SAMPLER,  /* index = sampler */
};

struct val {
   nir_def *def;          /* scalar/vector value */
   unsigned nelems;       /* aggregate (struct/array) value */
   struct val **elems;
   enum ptr_kind ptr;
   unsigned index;
   nir_def *addr;
   nir_def *off;          /* variable byte offset or NULL */
   uint32_t coff;         /* constant byte offset */
};

struct varying {
   char name[128];
   unsigned slot;
};

struct binding_info {
   uint32_t ubos;              /* bit n: Metal constant buffer n (UBO n+1) */
   uint32_t device_buffers;    /* bit n: Metal device buffer n (UBO0[n]) */
   uint32_t textures, samplers;
   unsigned nconstexpr;
   uint64_t constexpr_samplers[16];
   unsigned const_size;
   uint8_t const_data[65536];
};


nir_shader *air_translate(const char *path, mesa_shader_stage stage, const nir_shader_compiler_options *opts,
                          struct varying *vary, unsigned *nvary, struct binding_info *bind);
void air_assign_io_locations(nir_shader *s);

#endif
