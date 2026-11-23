/*
 * air2nir: translate Apple AIR (Metal shader LLVM bitcode) to NIR
 * (docs/gpu-plan.md G4).
 *
 * Path: LLVM (inline everything, SROA) -> one NIR block per LLVM block
 * (unstructured, phis through locals) -> nir_lower_goto_ifs. The result is
 * NIR with shader_in/out variables, like a GLSL frontend's.
 *
 * Resource model (what the runtime has to bind):
 *   Metal constant buffer [[buffer(n)]]   -> UBO n+1
 *   Metal device buffer [[buffer(n)]]     -> global, address = UBO0[n] (u64)
 *   module constants (lookup tables)      -> UBO CONST_UBO
 *   Metal texture(n) / sampler(n)         -> texture n / sampler n
 *   constexpr sampler k                   -> sampler CONSTEXPR_SAMPLER0+k (12+k)
 *   [[color(n)]] input (framebuffer fetch) -> bindless set FB_READ_SET,
 *                                            slot FB_READ_SLOT + n
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <llvm-c/BitReader.h>
#include <llvm-c/Core.h>
#include <llvm-c/Target.h>
#include <llvm-c/Transforms/PassBuilder.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"
#include "util/hash_table.h"
#include "util/ralloc.h"

#include "common/freedreno_dev_info.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_nir.h"
#include "ir3/ir3_shader.h"

#include "air2nir.h"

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

static void
fail_value(const char *what, LLVMValueRef v)
{
   char *s = LLVMPrintValueToString(v);
   fail("%s: %s", what, s);
}

struct ctx {
   LLVMModuleRef mod;
   LLVMTargetDataRef td;
   LLVMValueRef fn;
   LLVMValueRef md;           /* !air.vertex / !air.fragment entry */
   mesa_shader_stage stage;
   nir_builder b;
   nir_shader *s;
   struct hash_table *vals;   /* LLVMValueRef -> struct val */
   struct hash_table *blocks; /* LLVMBasicBlockRef -> nir_block */
   struct hash_table *phis;   /* phi LLVMValueRef -> nir_variable */
   struct hash_table *globals;/* global LLVMValueRef -> struct val */
   /* outputs, in return value order */
   unsigned nout;
   nir_variable *out_var[16];
   const struct glsl_type *out_type[16];
   struct varying *vary;
   unsigned *nvary;
   struct binding_info *bind;
};

static struct val *
val_new(struct ctx *c)
{
   return rzalloc(c->s, struct val);
}

static struct val *
val_def(struct ctx *c, nir_def *d)
{
   struct val *v = val_new(c);
   v->def = d;
   return v;
}

static void
set_val(struct ctx *c, LLVMValueRef k, struct val *v)
{
   _mesa_hash_table_insert(c->vals, k, v);
}

/* ---- types ----------------------------------------------------------- */

static unsigned
type_comps(LLVMTypeRef t)
{
   return LLVMGetTypeKind(t) == LLVMVectorTypeKind ? LLVMGetVectorSize(t) : 1;
}

static LLVMTypeRef
type_scalar(LLVMTypeRef t)
{
   return LLVMGetTypeKind(t) == LLVMVectorTypeKind ? LLVMGetElementType(t) : t;
}

static unsigned
type_bits(LLVMTypeRef t)
{
   t = type_scalar(t);
   switch (LLVMGetTypeKind(t)) {
   case LLVMHalfTypeKind: return 16;
   case LLVMFloatTypeKind: return 32;
   case LLVMDoubleTypeKind: return 64;
   case LLVMIntegerTypeKind: return LLVMGetIntTypeWidth(t);
   case LLVMPointerTypeKind: return 64;
   default: fail("type kind %d", LLVMGetTypeKind(t));
   }
   return 0;
}

static bool
type_is_float(LLVMTypeRef t)
{
   LLVMTypeKind k = LLVMGetTypeKind(type_scalar(t));
   return k == LLVMHalfTypeKind || k == LLVMFloatTypeKind || k == LLVMDoubleTypeKind;
}

static const struct glsl_type *
glsl_of(LLVMTypeRef t)
{
   unsigned n = type_comps(t), bits = type_bits(t);
   enum glsl_base_type bt;
   if (type_is_float(t))
      bt = bits == 16 ? GLSL_TYPE_FLOAT16 : GLSL_TYPE_FLOAT;
   else if (bits == 1)
      bt = GLSL_TYPE_BOOL;
   else if (bits == 8)
      bt = GLSL_TYPE_UINT8;
   else if (bits == 16)
      bt = GLSL_TYPE_UINT16;
   else if (bits == 64)
      bt = GLSL_TYPE_UINT64;
   else
      bt = GLSL_TYPE_UINT;
   return glsl_vector_type(bt, n);
}

/* ---- metadata -------------------------------------------------------- */

static unsigned
md_count(LLVMValueRef n)
{
   return LLVMGetMDNodeNumOperands(n);
}

static LLVMValueRef
md_op(LLVMValueRef n, unsigned i)
{
   unsigned cnt = md_count(n);
   LLVMValueRef *ops = alloca(sizeof(*ops) * cnt);
   LLVMGetMDNodeOperands(n, ops);
   return ops[i];
}

static const char *
md_str(LLVMValueRef v)
{
   unsigned len;
   if (!v || !LLVMIsAMDString(v))
      return NULL;
   return LLVMGetMDString(v, &len);
}

static int64_t
md_int(LLVMValueRef v)
{
   return v && LLVMIsAConstantInt(v) ? LLVMConstIntGetSExtValue(v) : -1;
}

static bool fc_live(LLVMValueRef pred);
#define NULL_TEXTURE 0xffff /* air.get_null_texture_*: not bound */

/* index of string key in a metadata node, -1 if absent */
static int
md_find(LLVMValueRef n, const char *key)
{
   for (unsigned i = 0; i < md_count(n); i++) {
      const char *s = md_str(md_op(n, i));
      if (s && !strcmp(s, key))
         return i;
   }
   return -1;
}

/* ---- constants ------------------------------------------------------- */

static struct val *get(struct ctx *c, LLVMValueRef v);

static void
const_bytes(struct ctx *c, LLVMValueRef v, LLVMTypeRef t, uint8_t *out)
{
   LLVMTypeKind k = LLVMGetTypeKind(t);
   uint64_t size = LLVMABISizeOfType(c->td, t);
   if (LLVMIsAConstantAggregateZero(v) || LLVMIsUndef(v) || LLVMIsPoison(v)) {
      memset(out, 0, size);
   } else if (k == LLVMStructTypeKind) {
      for (unsigned i = 0; i < LLVMCountStructElementTypes(t); i++)
         const_bytes(c, LLVMGetAggregateElement(v, i), LLVMStructGetTypeAtIndex(t, i),
                     out + LLVMOffsetOfElement(c->td, t, i));
   } else if (k == LLVMArrayTypeKind || k == LLVMVectorTypeKind) {
      LLVMTypeRef et = LLVMGetElementType(t);
      unsigned n = k == LLVMArrayTypeKind ? LLVMGetArrayLength2(t) : LLVMGetVectorSize(t);
      uint64_t es = k == LLVMArrayTypeKind ? LLVMABISizeOfType(c->td, et) : LLVMStoreSizeOfType(c->td, et);
      for (unsigned i = 0; i < n; i++)
         const_bytes(c, LLVMGetAggregateElement(v, i), et, out + i * es);
   } else if (LLVMIsAConstantFP(v)) {
      LLVMBool loses;
      double d = LLVMConstRealGetDouble(v, &loses);
      if (k == LLVMFloatTypeKind) {
         float f = d;
         memcpy(out, &f, 4);
      } else if (k == LLVMHalfTypeKind) {
         uint16_t h = _mesa_float_to_half(d);
         memcpy(out, &h, 2);
      } else {
         memcpy(out, &d, 8);
      }
   } else if (LLVMIsAConstantInt(v)) {
      uint64_t x = LLVMConstIntGetZExtValue(v);
      memcpy(out, &x, LLVMStoreSizeOfType(c->td, t));
   } else {
      fail_value("constant initializer", v);
   }
}

static nir_def *
const_scalar(struct ctx *c, LLVMValueRef v, LLVMTypeRef t)
{
   unsigned bits = type_bits(t);
   if (!v || LLVMIsUndef(v) || LLVMIsPoison(v))
      return nir_undef(&c->b, 1, bits);
   if (LLVMIsAConstantFP(v)) {
      LLVMBool loses;
      return nir_imm_floatN_t(&c->b, LLVMConstRealGetDouble(v, &loses), bits);
   }
   if (LLVMIsAConstantInt(v)) {
      uint64_t x = LLVMConstIntGetZExtValue(v);
      return bits == 1 ? nir_imm_bool(&c->b, x & 1) : nir_imm_intN_t(&c->b, x, bits);
   }
   if (LLVMIsAConstantAggregateZero(v) || LLVMIsNull(v))
      return bits == 1 ? nir_imm_false(&c->b) : nir_imm_zero(&c->b, 1, bits);
   fail_value("scalar constant", v);
   return NULL;
}

static struct val *
global_val(struct ctx *c, LLVMValueRef g)
{
   struct hash_entry *he = _mesa_hash_table_search(c->globals, g);
   if (he)
      return he->data;
   struct val *v = rzalloc(c->s, struct val);
   const char *name = LLVMGetValueName2(g, &(size_t){0});
   LLVMValueRef init = LLVMGetInitializer(g);
   if (!strncmp(name, "__air_sampler_state", 19)) {
      struct binding_info *bi = c->bind;
      uint64_t st = LLVMConstIntGetZExtValue(init);
      unsigned k;
      for (k = 0; k < bi->nconstexpr; k++)
         if (bi->constexpr_samplers[k] == st)
            break;
      if (k == bi->nconstexpr)
         bi->constexpr_samplers[bi->nconstexpr++] = st;
      v->ptr = PTR_SAMPLER;
      v->index = CONSTEXPR_SAMPLER0 + k;
   } else if (init && LLVMIsGlobalConstant(g)) {
      struct binding_info *bi = c->bind;
      LLVMTypeRef t = LLVMGlobalGetValueType(g);
      unsigned size = LLVMABISizeOfType(c->td, t);
      unsigned off = align(bi->const_size, 16);
      if (off + size > sizeof(bi->const_data))
         fail("constant data too big");
      const_bytes(c, init, t, bi->const_data + off);
      bi->const_size = off + size;
      v->ptr = PTR_UBO;
      v->index = CONST_UBO;
      v->off = NULL; /* filled per use: constant */
      v->addr = (nir_def *)(uintptr_t)(off + 1); /* stash offset+1 */
   } else {
      fail_value("global", g);
   }
   _mesa_hash_table_insert(c->globals, g, v);
   return v;
}

static struct val *
const_val(struct ctx *c, LLVMValueRef v)
{
   LLVMTypeRef t = LLVMTypeOf(v);
   LLVMTypeKind k = LLVMGetTypeKind(t);

   if (LLVMIsAGlobalVariable(v)) {
      struct val *g = global_val(c, v);
      if (g->ptr == PTR_UBO && g->index == CONST_UBO) {
         struct val *r = val_new(c);
         *r = *g;
         r->addr = NULL;
         r->off = NULL;
         r->coff = (unsigned)(uintptr_t)g->addr - 1;
         return r;
      }
      return g;
   }
   if (LLVMIsAConstantExpr(v)) {
      LLVMOpcode op = LLVMGetConstOpcode(v);
      if (op == LLVMBitCast || op == LLVMAddrSpaceCast)
         return get(c, LLVMGetOperand(v, 0));
      fail_value("constant expression", v);
   }
   if (k == LLVMStructTypeKind || k == LLVMArrayTypeKind) {
      unsigned n = k == LLVMStructTypeKind ? LLVMCountStructElementTypes(t) : LLVMGetArrayLength2(t);
      struct val *r = val_new(c);
      r->nelems = n;
      r->elems = rzalloc_array(c->s, struct val *, n);
      for (unsigned i = 0; i < n; i++) {
         LLVMTypeRef et = k == LLVMStructTypeKind ? LLVMStructGetTypeAtIndex(t, i) : LLVMGetElementType(t);
         LLVMValueRef e = (LLVMIsUndef(v) || LLVMIsPoison(v)) ? LLVMGetUndef(et)
                        : LLVMIsAConstantAggregateZero(v) ? LLVMConstNull(et)
                        : LLVMGetAggregateElement(v, i);
         r->elems[i] = get(c, e);
      }
      return r;
   }
   if (k == LLVMVectorTypeKind) {
      unsigned n = LLVMGetVectorSize(t);
      nir_def *comp[NIR_MAX_VEC_COMPONENTS];
      bool undef = LLVMIsUndef(v) || LLVMIsPoison(v);
      bool zero = LLVMIsAConstantAggregateZero(v) || LLVMIsNull(v);
      for (unsigned i = 0; i < n; i++)
         comp[i] = const_scalar(c, undef ? NULL : zero ? LLVMConstNull(type_scalar(t)) : LLVMGetAggregateElement(v, i), t);
      return val_def(c, nir_vec(&c->b, comp, n));
   }
   return val_def(c, const_scalar(c, v, t));
}

static struct val *
get(struct ctx *c, LLVMValueRef v)
{
   struct hash_entry *he = _mesa_hash_table_search(c->vals, v);
   if (he)
      return he->data;
   if (LLVMIsConstant(v)) {
      /* constants are emitted where used; cheap and dominance-safe */
      return const_val(c, v);
   }
   fail_value("value used before definition", v);
   return NULL;
}

static nir_def *
get_def(struct ctx *c, LLVMValueRef v)
{
   struct val *x = get(c, v);
   if (!x->def)
      fail_value("not a scalar/vector value", v);
   return x->def;
}

/* ---- memory ---------------------------------------------------------- */

static nir_def *
ptr_off(struct ctx *c, struct val *p)
{
   return p->off ? nir_iadd_imm(&c->b, p->off, p->coff) : nir_imm_int(&c->b, p->coff);
}

static nir_def *
add_off(nir_builder *b, nir_def *off, nir_def *x)
{
   return off ? nir_iadd(b, off, x) : x;
}

static struct val *
gep(struct ctx *c, LLVMValueRef inst)
{
   struct val *base = get(c, LLVMGetOperand(inst, 0));
   if (base->ptr != PTR_UBO && base->ptr != PTR_GLOBAL)
      fail_value("GEP on non-buffer pointer", inst);
   LLVMTypeRef t = LLVMGetGEPSourceElementType(inst);
   nir_def *off = base->off;
   int64_t coff = base->coff;
   unsigned n = LLVMGetNumOperands(inst);
   for (unsigned i = 1; i < n; i++) {
      LLVMValueRef idx = LLVMGetOperand(inst, i);
      uint64_t sz;
      if (i == 1) {
         sz = LLVMABISizeOfType(c->td, t);
      } else {
         LLVMTypeKind k = LLVMGetTypeKind(t);
         if (k == LLVMStructTypeKind) {
            unsigned f = LLVMConstIntGetZExtValue(idx);
            coff += LLVMOffsetOfElement(c->td, t, f);
            t = LLVMStructGetTypeAtIndex(t, f);
            continue;
         } else if (k == LLVMArrayTypeKind || k == LLVMVectorTypeKind) {
            LLVMTypeRef et = LLVMGetElementType(t);
            sz = k == LLVMArrayTypeKind ? LLVMABISizeOfType(c->td, et) : LLVMStoreSizeOfType(c->td, et);
            t = et;
         } else {
            fail_value("GEP index into scalar", inst);
         }
      }
      if (LLVMIsAConstantInt(idx))
         coff += LLVMConstIntGetSExtValue(idx) * (int64_t)sz;
      else
         off = add_off(&c->b, off, nir_imul_imm(&c->b, nir_u2u32(&c->b, get_def(c, idx)), sz));
   }
   struct val *r = val_new(c);
   *r = *base;
   r->off = off;
   r->coff = coff;
   return r;
}

/* Load a scalar/vector of type t from a buffer pointer. Buffers are read
 * as 32-bit words and narrowed; offsets of 8/16-bit values must not cross
 * a word (true for the AIR seen so far: they are naturally aligned).
 */
static nir_def *
load_words(struct ctx *c, struct val *p, nir_def *dw_off, unsigned ndw)
{
   nir_builder *b = &c->b;
   nir_def *byte = nir_ishl_imm(b, dw_off, 2);
   if (p->ptr == PTR_UBO)
      return nir_load_ubo(b, ndw, 32, nir_imm_int(b, p->index), byte,
                          .align_mul = 4, .align_offset = 0, .range_base = 0, .range = ~0);
   nir_def *addr = nir_iadd(b, p->addr, nir_u2u64(b, byte));
   return nir_load_global(b, ndw, 32, addr, .align_mul = 4, .align_offset = 0);
}

static nir_def *
load(struct ctx *c, struct val *p, LLVMTypeRef t)
{
   nir_builder *b = &c->b;
   unsigned n = type_comps(t), bits = type_bits(t);
   nir_def *off = ptr_off(c, p);
   nir_def *dw = nir_ushr_imm(b, off, 2);
   nir_def *r;
   if (bits == 32 || bits == 64) {
      unsigned ndw = n * bits / 32;
      nir_def *w;
      if (ndw <= 4) {
         w = load_words(c, p, dw, ndw);
      } else {
         nir_def *parts[16];
         for (unsigned i = 0; i < ndw; i += 4) {
            nir_def *x = load_words(c, p, nir_iadd_imm(b, dw, i), MIN2(4, ndw - i));
            for (unsigned j = 0; j < x->num_components; j++)
               parts[i + j] = nir_channel(b, x, j);
         }
         w = nir_vec(b, parts, ndw);
      }
      r = bits == 64 ? nir_pack_64_2x32(b, w) : w; /* only scalar u64 seen */
   } else if (bits == 16 || bits == 8) {
      unsigned per = 32 / bits;
      nir_def *sub = nir_iand_imm(b, nir_ushr_imm(b, off, bits == 16 ? 1 : 0), per - 1);
      unsigned ndw = (n + per - 1) / per + 1;
      nir_def *w = load_words(c, p, dw, MIN2(ndw, 4));
      nir_def *comp[4];
      if (!p->off) {
         /* constant offset: pick lanes without variable shifts */
         unsigned s0 = (p->coff % 4) / (bits / 8);
         for (unsigned i = 0; i < n; i++) {
            unsigned lane = s0 + i;
            nir_def *word = nir_channel(b, w, lane / per);
            comp[i] = bits == 16 ? nir_unpack_32_2x16_split_x(b, lane % per ? nir_ushr_imm(b, word, 16) : word)
                                 : nir_u2u8(b, nir_extract_u8_imm(b, word, lane % per));
         }
         r = nir_vec(b, comp, n);
         return r;
      }
      for (unsigned i = 0; i < n; i++) {
         nir_def *lane = nir_iadd_imm(b, sub, i);
         nir_def *word = nir_vector_extract(b, w, nir_udiv_imm(b, lane, per));
         nir_def *sh = nir_imul_imm(b, nir_umod_imm(b, lane, per), bits);
         comp[i] = nir_u2uN(b, nir_ushr(b, word, sh), bits);
      }
      r = nir_vec(b, comp, n);
   } else {
      fail("load of %u-bit values", bits);
   }
   return r; /* integer bits; caller bitcasts float types (same bits) */
}

/* ---- ALU helpers ----------------------------------------------------- */

static nir_def *
splat(nir_builder *b, nir_def *x, unsigned n)
{
   if (x->num_components == n)
      return x;
   nir_def *comp[NIR_MAX_VEC_COMPONENTS];
   for (unsigned i = 0; i < n; i++)
      comp[i] = nir_channel(b, x, 0);
   return nir_vec(b, comp, n);
}

static nir_def *
convert(nir_builder *b, nir_def *x, bool dst_float, bool dst_signed, unsigned dst_bits,
        bool src_float, bool src_signed)
{
   if (x->bit_size == 1) {
      return dst_float ? nir_b2fN(b, x, dst_bits) : nir_b2iN(b, x, dst_bits);
   }
   if (dst_float && src_float)
      return nir_f2fN(b, x, dst_bits);
   if (dst_float)
      return src_signed ? nir_i2fN(b, x, dst_bits) : nir_u2fN(b, x, dst_bits);
   if (src_float) {
      if (dst_bits == 1)
         return nir_fneu_imm(b, x, 0.0);
      return dst_signed ? nir_f2iN(b, x, dst_bits) : nir_f2uN(b, x, dst_bits);
   }
   if (dst_bits == 1)
      return nir_ine_imm(b, x, 0);
   return src_signed ? nir_i2iN(b, x, dst_bits) : nir_u2uN(b, x, dst_bits);
}

/* parse one AIR type token ("f", "v3f16", "u", "s", "i8", ...) */
static void
air_type(const char *s, bool *is_float, bool *is_signed)
{
   *is_float = s[0] == 'f';
   *is_signed = s[0] == 's';
}

/* ---- textures -------------------------------------------------------- */

static nir_def *
sample(struct ctx *c, LLVMValueRef call, unsigned dim, LLVMTypeRef ret_vec)
{
   nir_builder *b = &c->b;
   struct val *tex = get(c, LLVMGetOperand(call, 0));
   struct val *smp = get(c, LLVMGetOperand(call, 1));
   if (tex->ptr != PTR_TEXTURE || smp->ptr != PTR_SAMPLER)
      fail_value("sample: texture/sampler not resolved", call);
   if (tex->index == NULL_TEXTURE)
      return nir_imm_zero(b, type_comps(ret_vec), type_bits(LLVMGetElementType(ret_vec)));
   nir_def *coord = get_def(c, LLVMGetOperand(call, 2));
   /* (tex, smp, coord, i1, offset, i1, float, float, i32) */
   LLVMValueRef offset = LLVMGetOperand(call, 4);
   LLVMValueRef lodv = LLVMGetOperand(call, 6);
   LLVMValueRef mode = LLVMGetOperand(call, 8);
   bool has_offset = !(LLVMIsAConstantAggregateZero(offset) || LLVMIsNull(offset));
   int64_t m = md_int(mode);
   bool explicit_lod = m != 0 || c->stage != MESA_SHADER_FRAGMENT;
   if (m != 0 && m != 1)
      fail_value("sample: unknown lod mode", call);

   nir_tex_instr *t = nir_tex_instr_create(c->s, 1 + (explicit_lod ? 1 : 0) + (has_offset ? 1 : 0));
   t->op = explicit_lod ? nir_texop_txl : nir_texop_tex;
   t->sampler_dim = dim == 3 ? GLSL_SAMPLER_DIM_3D : GLSL_SAMPLER_DIM_2D;
   t->coord_components = dim;
   t->texture_index = tex->index;
   t->sampler_index = smp->index;
   unsigned bits = type_bits(ret_vec);
   t->dest_type = type_is_float(ret_vec) ? (bits == 16 ? nir_type_float16 : nir_type_float32)
                                         : (bits == 16 ? nir_type_int16 : nir_type_int32);
   unsigned s = 0;
   t->src[s++] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_f2f32(b, coord));
   if (explicit_lod)
      t->src[s++] = nir_tex_src_for_ssa(nir_tex_src_lod, m == 1 ? nir_f2f32(b, get_def(c, lodv)) : nir_imm_float(b, 0));
   if (has_offset)
      t->src[s++] = nir_tex_src_for_ssa(nir_tex_src_offset, get_def(c, offset));
   nir_def_init(&t->instr, &t->def, 4, bits);
   nir_builder_instr_insert(b, &t->instr);
   c->bind->textures |= 1u << tex->index;
   if (smp->index < CONSTEXPR_SAMPLER0)
      c->bind->samplers |= 1u << smp->index;
   return &t->def;
}

/* ---- calls ----------------------------------------------------------- */

static nir_def *
fexp_e(nir_builder *b, nir_def *x)
{
   return nir_fexp2(b, nir_fmul_imm(b, x, M_LOG2E));
}

static nir_def *
flog_e(nir_builder *b, nir_def *x)
{
   return nir_fmul_imm(b, nir_flog2(b, x), M_LN2);
}

static struct val *
call(struct ctx *c, LLVMValueRef inst)
{
   nir_builder *b = &c->b;
   LLVMValueRef callee = LLVMGetCalledValue(inst);
   size_t len;
   const char *name = LLVMGetValueName2(callee, &len);
   unsigned nargs = LLVMGetNumArgOperands(inst);
   LLVMTypeRef rt = LLVMTypeOf(inst);
   nir_def *a[4] = {0};
   for (unsigned i = 0; i < nargs && i < 4; i++) {
      LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(LLVMGetOperand(inst, i)));
      if (k != LLVMPointerTypeKind && k != LLVMMetadataTypeKind)
         a[i] = get_def(c, LLVMGetOperand(inst, i));
   }

   if (!strncmp(name, "llvm.", 5)) {
      const char *n = name + 5;
#define IS(x) (!strncmp(n, x ".", strlen(x) + 1))
      if (IS("lifetime.start") || IS("lifetime.end") || !strcmp(n, "assume") ||
          IS("experimental.noalias.scope.decl") || IS("dbg"))
         return NULL;
      if (IS("fabs")) return val_def(c, nir_fabs(b, a[0]));
      if (IS("maxnum") || IS("maximum")) return val_def(c, nir_fmax(b, a[0], a[1]));
      if (IS("minnum") || IS("minimum")) return val_def(c, nir_fmin(b, a[0], a[1]));
      if (IS("fma") || IS("fmuladd")) return val_def(c, nir_fadd(b, nir_fmul(b, a[0], a[1]), a[2]));
      if (IS("floor")) return val_def(c, nir_ffloor(b, a[0]));
      if (IS("ceil")) return val_def(c, nir_fceil(b, a[0]));
      if (IS("trunc")) return val_def(c, nir_ftrunc(b, a[0]));
      if (IS("rint") || IS("roundeven") || IS("nearbyint")) return val_def(c, nir_fround_even(b, a[0]));
      if (IS("sqrt")) return val_def(c, nir_fsqrt(b, a[0]));
      if (IS("exp2")) return val_def(c, nir_fexp2(b, a[0]));
      if (IS("log2")) return val_def(c, nir_flog2(b, a[0]));
      if (IS("copysign")) {
         nir_def *s = nir_fsign(b, a[1]);
         return val_def(c, nir_bcsel(b, nir_flt_imm(b, a[1], 0.0), nir_fneg(b, nir_fabs(b, a[0])), nir_fabs(b, a[0])));
         (void)s;
      }
      if (IS("umin")) return val_def(c, nir_umin(b, a[0], a[1]));
      if (IS("umax")) return val_def(c, nir_umax(b, a[0], a[1]));
      if (IS("smin")) return val_def(c, nir_imin(b, a[0], a[1]));
      if (IS("smax")) return val_def(c, nir_imax(b, a[0], a[1]));
      if (IS("abs")) return val_def(c, nir_iabs(b, a[0]));
      if (IS("vector.reduce.or")) return val_def(c, nir_bany(b, a[0]));
      if (IS("vector.reduce.and")) return val_def(c, nir_ball(b, a[0]));
#undef IS
      fail_value("unhandled llvm intrinsic", inst);
   }
   if (strncmp(name, "air.", 4))
      fail_value("call to non-intrinsic (not inlined?)", inst);

   /* base name: drop "air." and the "fast_" prefix; split off type tokens */
   char base[128];
   snprintf(base, sizeof(base), "%s", name + 4);
   bool fast = !strncmp(base, "fast_", 5);
   char *op = fast ? base + 5 : base;
   char *dot = strchr(op, '.');
   char *types = NULL;
   if (dot) {
      *dot = 0;
      types = dot + 1;
   }
   (void)fast;

#define OP(x) (!strcmp(op, x))
   if (OP("sample_texture_2d")) {
      LLVMTypeRef vt = LLVMStructGetTypeAtIndex(rt, 0);
      struct val *r = val_new(c);
      r->nelems = 2;
      r->elems = rzalloc_array(c->s, struct val *, 2);
      r->elems[0] = val_def(c, sample(c, inst, 2, vt));
      r->elems[1] = val_def(c, nir_imm_intN_t(b, 0, type_bits(LLVMStructGetTypeAtIndex(rt, 1))));
      return r;
   }
   if (OP("sample_texture_3d")) {
      LLVMTypeRef vt = LLVMStructGetTypeAtIndex(rt, 0);
      struct val *r = val_new(c);
      r->nelems = 2;
      r->elems = rzalloc_array(c->s, struct val *, 2);
      r->elems[0] = val_def(c, sample(c, inst, 3, vt));
      r->elems[1] = val_def(c, nir_imm_intN_t(b, 0, type_bits(LLVMStructGetTypeAtIndex(rt, 1))));
      return r;
   }
   if (OP("convert")) {
      /* convert.<d>.<dtype>.<s>.<stype> */
      char *tok[4] = {0};
      unsigned nt = 0;
      for (char *p = strtok(types, "."); p && nt < 4; p = strtok(NULL, "."))
         tok[nt++] = p;
      if (nt < 3)
         fail_value("convert type", inst);
      bool df, ds, sf, ss;
      air_type(tok[0], &df, &ds);
      air_type(tok[2], &sf, &ss);
      return val_def(c, convert(b, a[0], df, ds, type_bits(rt), sf, ss));
   }
   if (!strncmp(op, "get_null_texture", 16)) {
      /* a texture argument this specialization does not have: reads give 0 */
      struct val *v = val_new(c);
      v->ptr = PTR_TEXTURE;
      v->index = NULL_TEXTURE;
      return v;
   }
   if (OP("min") || OP("max")) {
      bool sgn = types && types[0] == 's';
      if (OP("min"))
         return val_def(c, sgn ? nir_imin(b, a[0], a[1]) : nir_umin(b, a[0], a[1]));
      return val_def(c, sgn ? nir_imax(b, a[0], a[1]) : nir_umax(b, a[0], a[1]));
   }
   if (OP("get_width_texture_2d") || OP("get_height_texture_2d")) {
      struct val *tex = get(c, LLVMGetOperand(inst, 0));
      if (tex->ptr != PTR_TEXTURE)
         fail_value("texture size: texture not resolved", inst);
      nir_tex_instr *t = nir_tex_instr_create(c->s, 1);
      t->op = nir_texop_txs;
      t->sampler_dim = GLSL_SAMPLER_DIM_2D;
      t->texture_index = tex->index;
      t->dest_type = nir_type_uint32;
      t->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_u2u32(b, a[1]));
      nir_def_init(&t->instr, &t->def, 2, 32);
      nir_builder_instr_insert(b, &t->instr);
      c->bind->textures |= 1u << tex->index;
      return val_def(c, nir_u2uN(b, nir_channel(b, &t->def, op[4] == 'w' ? 0 : 1), type_bits(rt)));
   }
   if (OP("fmax")) return val_def(c, nir_fmax(b, a[0], a[1]));
   if (OP("fmin")) return val_def(c, nir_fmin(b, a[0], a[1]));
   if (OP("fabs")) return val_def(c, nir_fabs(b, a[0]));
   if (OP("saturate")) return val_def(c, nir_fsat(b, a[0]));
   if (OP("clamp")) return val_def(c, nir_fmin(b, nir_fmax(b, a[0], a[1]), a[2]));
   if (OP("mix")) return val_def(c, nir_flrp(b, a[0], a[1], a[2]));
   if (OP("fma")) return val_def(c, nir_fadd(b, nir_fmul(b, a[0], a[1]), a[2]));
   if (OP("dot")) return val_def(c, nir_fdot(b, a[0], a[1]));
   if (OP("sqrt")) return val_def(c, nir_fsqrt(b, a[0]));
   if (OP("rsqrt")) return val_def(c, nir_frsq(b, a[0]));
   if (OP("fract")) return val_def(c, nir_ffract(b, a[0]));
   if (OP("floor")) return val_def(c, nir_ffloor(b, a[0]));
   if (OP("ceil")) return val_def(c, nir_fceil(b, a[0]));
   if (OP("trunc")) return val_def(c, nir_ftrunc(b, a[0]));
   if (OP("rint")) return val_def(c, nir_fround_even(b, a[0]));
   if (OP("sign")) return val_def(c, nir_fsign(b, a[0]));
   if (OP("powr") || OP("pow")) return val_def(c, nir_fpow(b, a[0], a[1]));
   if (OP("exp")) return val_def(c, fexp_e(b, a[0]));
   if (OP("exp2")) return val_def(c, nir_fexp2(b, a[0]));
   if (OP("log")) return val_def(c, flog_e(b, a[0]));
   if (OP("log2")) return val_def(c, nir_flog2(b, a[0]));
   if (OP("atan2")) return val_def(c, nir_atan2(b, a[0], a[1]));
   if (OP("dfdx")) return val_def(c, nir_ddx(b, a[0]));
   if (OP("dfdy")) return val_def(c, nir_ddy(b, a[0]));
   if (OP("fwidth")) return val_def(c, nir_fadd(b, nir_fabs(b, nir_ddx(b, a[0])), nir_fabs(b, nir_ddy(b, a[0]))));
   if (OP("any")) return val_def(c, a[0]->num_components > 1 ? nir_bany(b, a[0]) : a[0]);
   if (OP("all")) return val_def(c, a[0]->num_components > 1 ? nir_ball(b, a[0]) : a[0]);
   if (OP("unpack")) {
      nir_def *f = nir_unpack_unorm_4x8(b, a[0]);
      return val_def(c, nir_f2fN(b, f, type_bits(rt)));
   }
   if (OP("discard_fragment")) {
      nir_discard(b);
      return NULL;
   }
#undef OP
   fail_value("unhandled AIR intrinsic", inst);
   return NULL;
}

/* ---- instructions ---------------------------------------------------- */

static nir_def *
as_type(nir_builder *b, nir_def *x, LLVMTypeRef t)
{
   (void)b;
   (void)t;
   return x; /* NIR is typeless: same bits */
}

static struct val *
emit_inst(struct ctx *c, LLVMValueRef inst)
{
   nir_builder *b = &c->b;
   LLVMOpcode op = LLVMGetInstructionOpcode(inst);
   LLVMTypeRef t = LLVMTypeOf(inst);
   nir_def *x = NULL, *y = NULL;

   switch (op) {
   case LLVMFAdd: case LLVMFSub: case LLVMFMul: case LLVMFDiv: case LLVMFRem:
   case LLVMAdd: case LLVMSub: case LLVMMul: case LLVMUDiv: case LLVMSDiv:
   case LLVMURem: case LLVMSRem: case LLVMShl: case LLVMLShr: case LLVMAShr:
   case LLVMAnd: case LLVMOr: case LLVMXor:
      x = get_def(c, LLVMGetOperand(inst, 0));
      y = get_def(c, LLVMGetOperand(inst, 1));
      break;
   default:
      break;
   }

   switch (op) {
   case LLVMFAdd: return val_def(c, nir_fadd(b, x, y));
   case LLVMFSub: return val_def(c, nir_fsub(b, x, y));
   case LLVMFMul: return val_def(c, nir_fmul(b, x, y));
   case LLVMFDiv: return val_def(c, nir_fdiv(b, x, y));
   case LLVMFRem: return val_def(c, nir_fmod(b, x, y));
   case LLVMAdd: return val_def(c, nir_iadd(b, x, y));
   case LLVMSub: return val_def(c, nir_isub(b, x, y));
   case LLVMMul: return val_def(c, nir_imul(b, x, y));
   case LLVMUDiv: return val_def(c, nir_udiv(b, x, y));
   case LLVMSDiv: return val_def(c, nir_idiv(b, x, y));
   case LLVMURem: return val_def(c, nir_umod(b, x, y));
   case LLVMSRem: return val_def(c, nir_irem(b, x, y));
   case LLVMShl: return val_def(c, nir_ishl(b, x, nir_u2u32(b, y)));
   case LLVMLShr: return val_def(c, nir_ushr(b, x, nir_u2u32(b, y)));
   case LLVMAShr: return val_def(c, nir_ishr(b, x, nir_u2u32(b, y)));
   case LLVMAnd: return val_def(c, nir_iand(b, x, y));
   case LLVMOr: return val_def(c, nir_ior(b, x, y));
   case LLVMXor: return val_def(c, nir_ixor(b, x, y));
   case LLVMFNeg: return val_def(c, nir_fneg(b, get_def(c, LLVMGetOperand(inst, 0))));
   case LLVMFreeze: return get(c, LLVMGetOperand(inst, 0));

   case LLVMICmp: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      y = get_def(c, LLVMGetOperand(inst, 1));
      switch (LLVMGetICmpPredicate(inst)) {
      case LLVMIntEQ: return val_def(c, nir_ieq(b, x, y));
      case LLVMIntNE: return val_def(c, nir_ine(b, x, y));
      case LLVMIntUGT: return val_def(c, nir_ult(b, y, x));
      case LLVMIntUGE: return val_def(c, nir_uge(b, x, y));
      case LLVMIntULT: return val_def(c, nir_ult(b, x, y));
      case LLVMIntULE: return val_def(c, nir_uge(b, y, x));
      case LLVMIntSGT: return val_def(c, nir_ilt(b, y, x));
      case LLVMIntSGE: return val_def(c, nir_ige(b, x, y));
      case LLVMIntSLT: return val_def(c, nir_ilt(b, x, y));
      case LLVMIntSLE: return val_def(c, nir_ige(b, y, x));
      }
      break;
   }
   case LLVMFCmp: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      y = get_def(c, LLVMGetOperand(inst, 1));
      unsigned n = x->num_components;
      switch (LLVMGetFCmpPredicate(inst)) {
      case LLVMRealOEQ: case LLVMRealUEQ: return val_def(c, nir_feq(b, x, y));
      case LLVMRealONE: return val_def(c, nir_iand(b, nir_fneu(b, x, y), nir_feq(b, nir_feq(b, x, x), nir_feq(b, y, y))));
      case LLVMRealUNE: return val_def(c, nir_fneu(b, x, y));
      case LLVMRealOGT: case LLVMRealUGT: return val_def(c, nir_flt(b, y, x));
      case LLVMRealOGE: case LLVMRealUGE: return val_def(c, nir_fge(b, x, y));
      case LLVMRealOLT: case LLVMRealULT: return val_def(c, nir_flt(b, x, y));
      case LLVMRealOLE: case LLVMRealULE: return val_def(c, nir_fge(b, y, x));
      case LLVMRealORD: return val_def(c, nir_iand(b, nir_feq(b, x, x), nir_feq(b, y, y)));
      case LLVMRealUNO: return val_def(c, nir_ior(b, nir_fneu(b, x, x), nir_fneu(b, y, y)));
      case LLVMRealPredicateTrue: return val_def(c, splat(b, nir_imm_true(b), n));
      case LLVMRealPredicateFalse: return val_def(c, splat(b, nir_imm_false(b), n));
      }
      break;
   }
   case LLVMSelect: {
      LLVMValueRef cv = LLVMGetOperand(inst, 0);
      struct val *tv = get(c, LLVMGetOperand(inst, 1));
      struct val *fv = get(c, LLVMGetOperand(inst, 2));
      if (!tv->def || !fv->def)
         fail_value("select of non-value", inst);
      nir_def *cd = get_def(c, cv);
      return val_def(c, nir_bcsel(b, splat(b, cd, tv->def->num_components), tv->def, fv->def));
   }

   case LLVMTrunc: case LLVMZExt: case LLVMSExt: case LLVMFPTrunc: case LLVMFPExt:
   case LLVMFPToUI: case LLVMFPToSI: case LLVMUIToFP: case LLVMSIToFP: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      unsigned bits = type_bits(t);
      switch (op) {
      case LLVMTrunc:
         return val_def(c, bits == 1 ? nir_ine_imm(b, nir_iand_imm(b, x, 1), 0) : nir_u2uN(b, x, bits));
      case LLVMZExt: return val_def(c, x->bit_size == 1 ? nir_b2iN(b, x, bits) : nir_u2uN(b, x, bits));
      case LLVMSExt: return val_def(c, x->bit_size == 1 ? nir_ineg(b, nir_b2iN(b, x, bits)) : nir_i2iN(b, x, bits));
      case LLVMFPTrunc: case LLVMFPExt: return val_def(c, nir_f2fN(b, x, bits));
      case LLVMFPToUI: return val_def(c, nir_f2uN(b, x, bits));
      case LLVMFPToSI: return val_def(c, nir_f2iN(b, x, bits));
      case LLVMUIToFP: return val_def(c, x->bit_size == 1 ? nir_b2fN(b, x, bits) : nir_u2fN(b, x, bits));
      case LLVMSIToFP: return val_def(c, x->bit_size == 1 ? nir_fneg(b, nir_b2fN(b, x, bits)) : nir_i2fN(b, x, bits));
      default: break;
      }
      break;
   }
   case LLVMBitCast: {
      struct val *s = get(c, LLVMGetOperand(inst, 0));
      if (s->ptr || !s->def)
         return s;
      unsigned bits = type_bits(t);
      if (s->def->bit_size == bits && s->def->num_components == type_comps(t))
         return s;
      return val_def(c, nir_bitcast_vector(b, s->def, bits));
   }
   case LLVMAddrSpaceCast:
      return get(c, LLVMGetOperand(inst, 0));

   case LLVMExtractElement: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      LLVMValueRef iv = LLVMGetOperand(inst, 1);
      if (LLVMIsAConstantInt(iv))
         return val_def(c, nir_channel(b, x, LLVMConstIntGetZExtValue(iv)));
      return val_def(c, nir_vector_extract(b, x, nir_u2u32(b, get_def(c, iv))));
   }
   case LLVMInsertElement: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      y = get_def(c, LLVMGetOperand(inst, 1));
      LLVMValueRef iv = LLVMGetOperand(inst, 2);
      if (LLVMIsAConstantInt(iv))
         return val_def(c, nir_vector_insert_imm(b, x, y, LLVMConstIntGetZExtValue(iv)));
      return val_def(c, nir_vector_insert(b, x, y, nir_u2u32(b, get_def(c, iv))));
   }
   case LLVMShuffleVector: {
      x = get_def(c, LLVMGetOperand(inst, 0));
      y = get_def(c, LLVMGetOperand(inst, 1));
      unsigned n = LLVMGetNumMaskElements(inst), nx = x->num_components;
      nir_def *comp[NIR_MAX_VEC_COMPONENTS];
      for (unsigned i = 0; i < n; i++) {
         int m = LLVMGetMaskValue(inst, i);
         if (m == LLVMGetUndefMaskElem())
            comp[i] = nir_undef(b, 1, x->bit_size);
         else
            comp[i] = (unsigned)m < nx ? nir_channel(b, x, m) : nir_channel(b, y, m - nx);
      }
      return val_def(c, nir_vec(b, comp, n));
   }
   case LLVMExtractValue: {
      struct val *a = get(c, LLVMGetOperand(inst, 0));
      unsigned n = LLVMGetNumIndices(inst);
      const unsigned *idx = LLVMGetIndices(inst);
      for (unsigned i = 0; i < n; i++)
         a = a->elems[idx[i]];
      return a;
   }
   case LLVMInsertValue: {
      struct val *a = get(c, LLVMGetOperand(inst, 0));
      struct val *e = get(c, LLVMGetOperand(inst, 1));
      unsigned n = LLVMGetNumIndices(inst);
      const unsigned *idx = LLVMGetIndices(inst);
      /* copy the path down to the inserted element */
      struct val *root = val_new(c);
      *root = *a;
      struct val *cur = root;
      for (unsigned i = 0; i < n; i++) {
         struct val **el = rzalloc_array(c->s, struct val *, cur->nelems);
         memcpy(el, cur->elems, sizeof(*el) * cur->nelems);
         cur->elems = el;
         if (i + 1 == n) {
            el[idx[i]] = e;
         } else {
            struct val *nx = val_new(c);
            *nx = *el[idx[i]];
            el[idx[i]] = nx;
            cur = nx;
         }
      }
      return root;
   }

   case LLVMGetElementPtr:
      return gep(c, inst);
   case LLVMLoad: {
      struct val *p = get(c, LLVMGetOperand(inst, 0));
      if (p->ptr != PTR_UBO && p->ptr != PTR_GLOBAL)
         fail_value("load from non-buffer pointer", inst);
      return val_def(c, as_type(b, load(c, p, t), t));
   }
   case LLVMCall:
      return call(c, inst);

   case LLVMPHI: {
      struct hash_entry *he = _mesa_hash_table_search(c->phis, inst);
      return val_def(c, nir_load_var(b, he->data));
   }
   default:
      break;
   }
   fail_value("unhandled instruction", inst);
   return NULL;
}

/* ---- interface ------------------------------------------------------- */

static unsigned
varying_slot(struct ctx *c, const char *name, bool create)
{
   for (unsigned i = 0; i < *c->nvary; i++)
      if (!strcmp(c->vary[i].name, name))
         return c->vary[i].slot;
   if (!create)
      fail("fragment input %s has no vertex output", name);
   if (*c->nvary >= MAX_VARYINGS)
      fail("too many varyings");
   struct varying *v = &c->vary[(*c->nvary)++];
   snprintf(v->name, sizeof(v->name), "%s", name);
   v->slot = VARYING_SLOT_VAR0 + (*c->nvary - 1);
   return v->slot;
}

static nir_def *
load_input(struct ctx *c, const char *name, unsigned location, LLVMTypeRef t, enum glsl_interp_mode interp)
{
   nir_builder *b = &c->b;
   unsigned n = type_comps(t), bits = type_bits(t);
   const struct glsl_type *gt = glsl_vector_type(type_is_float(t) ? GLSL_TYPE_FLOAT : GLSL_TYPE_UINT, n);
   nir_variable *v = nir_variable_create(c->s, nir_var_shader_in, gt, name);
   v->data.location = location;
   v->data.interpolation = interp;
   nir_def *d = nir_load_var(b, v);
   if (bits != 32)
      d = type_is_float(t) ? nir_f2fN(b, d, bits) : nir_u2uN(b, d, bits);
   return d;
}

static void
setup_args(struct ctx *c)
{
   nir_builder *b = &c->b;
   LLVMValueRef args_md = md_op(c->md, 2);
   unsigned nparams = LLVMCountParams(c->fn);
   for (unsigned i = 0; i < md_count(args_md); i++) {
      LLVMValueRef a = md_op(args_md, i);
      unsigned argno = md_int(md_op(a, 0));
      const char *kind = md_str(md_op(a, 1));
      unsigned k = 0; /* function-constant predicated: {argno, "air.function_constant", !pred, kind, ...} */
      if (kind && !strcmp(kind, "air.function_constant")) {
         if (!fc_live(md_op(a, 2)))
            continue;
         k = 2;
         kind = md_str(md_op(a, 3));
      }
      if (argno >= nparams)
         fail("bad arg index");
      LLVMValueRef p = LLVMGetParam(c->fn, argno);
      LLVMTypeRef t = LLVMTypeOf(p);
      int li = md_find(a, "air.location_index");
      unsigned loc = li >= 0 ? md_int(md_op(a, li + 1)) : 0;
      struct val *v = val_new(c);

      if (!strcmp(kind, "air.buffer")) {
         int as = md_find(a, "air.address_space");
         int space = as >= 0 ? md_int(md_op(a, as + 1)) : 1;
         if (space == 2) {
            v->ptr = PTR_UBO;
            v->index = loc + 1;
            c->bind->ubos |= 1u << loc;
         } else {
            v->ptr = PTR_GLOBAL;
            nir_def *w = nir_load_ubo(b, 2, 32, nir_imm_int(b, 0), nir_imm_int(b, loc * 8),
                                      .align_mul = 8, .align_offset = 0, .range_base = 0, .range = ~0);
            v->addr = nir_pack_64_2x32(b, w);
            c->bind->device_buffers |= 1u << loc;
         }
      } else if (!strcmp(kind, "air.texture")) {
         v->ptr = PTR_TEXTURE;
         v->index = loc;
      } else if (!strcmp(kind, "air.sampler")) {
         v->ptr = PTR_SAMPLER;
         v->index = loc;
      } else if (!strcmp(kind, "air.vertex_input")) {
         v->def = load_input(c, "attr", VERT_ATTRIB_GENERIC0 + loc, t, INTERP_MODE_NONE);
      } else if (!strcmp(kind, "air.vertex_id") || !strcmp(kind, "air.instance_id")) {
         nir_def *d = kind[4] == 'v' ? nir_load_vertex_id(b) : nir_load_instance_id(b);
         v->def = nir_u2uN(b, d, type_bits(t));
      } else if (!strcmp(kind, "air.position")) {
         nir_def *d = nir_load_frag_coord(b);
         v->def = nir_f2fN(b, d, type_bits(t));
      } else if (!strcmp(kind, "air.point_coord")) {
         v->def = load_input(c, "pntc", VARYING_SLOT_PNTC, t, INTERP_MODE_NONE);
      } else if (!strcmp(kind, "air.fragment_input")) {
         const char *name = md_str(md_op(a, 2 + k));
         enum glsl_interp_mode im = INTERP_MODE_SMOOTH;
         if (md_find(a, "air.no_perspective") >= 0)
            im = INTERP_MODE_NOPERSPECTIVE;
         if (md_find(a, "air.flat") >= 0)
            im = INTERP_MODE_FLAT;
         v->def = load_input(c, name, varying_slot(c, name, false), t, im);
      } else if (!strcmp(kind, "air.front_facing")) {
         v->def = nir_load_front_face(b, 1);
      } else if (!strcmp(kind, "air.render_target")) {
         /* framebuffer fetch: read the output variable at entry; ir3 turns
          * the load_output into a bindless read of the render target
          * (descriptor set FB_READ_SET, slot FB_READ_SLOT + rt). */
         unsigned rt = md_int(md_op(a, 2 + k));
         nir_variable *ov = NULL;
         nir_foreach_shader_out_variable(o, c->s)
            if (o->data.location == FRAG_RESULT_DATA0 + rt)
               ov = o;
         if (!ov) {
            ov = nir_variable_create(c->s, nir_var_shader_out, glsl_vec4_type(), "color");
            ov->data.location = FRAG_RESULT_DATA0 + rt;
         }
         ov->data.fb_fetch_output = true;
         c->s->info.fs.uses_fbfetch_output = true;
         nir_def *d = nir_load_var(b, ov);
         v->def = type_is_float(t) ? nir_f2fN(b, d, type_bits(t)) : nir_u2uN(b, d, type_bits(t));
      } else {
         fail("unhandled argument kind %s", kind);
      }
      set_val(c, p, v);
   }
}

static void
setup_outputs(struct ctx *c)
{
   LLVMValueRef outs = md_op(c->md, 1);
   LLVMTypeRef rt = LLVMGetReturnType(LLVMGlobalGetValueType(c->fn));
   bool is_struct = LLVMGetTypeKind(rt) == LLVMStructTypeKind;
   c->nout = md_count(outs);
   for (unsigned i = 0; i < c->nout; i++) {
      LLVMValueRef o = md_op(outs, i);
      const char *kind = md_str(md_op(o, 0));
      unsigned k = 0;
      if (kind && !strcmp(kind, "air.function_constant")) {
         if (!fc_live(md_op(o, 1))) {
            c->out_var[i] = NULL; /* not an output of this specialization */
            continue;
         }
         k = 2;
         kind = md_str(md_op(o, 2));
      }
      LLVMTypeRef t = is_struct ? LLVMStructGetTypeAtIndex(rt, i) : rt;
      unsigned n = type_comps(t);
      const struct glsl_type *gt = glsl_vector_type(type_is_float(t) ? GLSL_TYPE_FLOAT : GLSL_TYPE_UINT, n);
      nir_variable *v = NULL;
      if (!strcmp(kind, "air.position")) {
         v = nir_variable_create(c->s, nir_var_shader_out, gt, "pos");
         v->data.location = VARYING_SLOT_POS;
      } else if (!strcmp(kind, "air.point_size")) {
         v = nir_variable_create(c->s, nir_var_shader_out, gt, "psiz");
         v->data.location = VARYING_SLOT_PSIZ;
      } else if (!strcmp(kind, "air.vertex_output")) {
         const char *name = md_str(md_op(o, 1 + k));
         v = nir_variable_create(c->s, nir_var_shader_out, gt, name);
         v->data.location = varying_slot(c, name, true);
      } else if (!strcmp(kind, "air.render_target")) {
         v = nir_variable_create(c->s, nir_var_shader_out, gt, "color");
         v->data.location = FRAG_RESULT_DATA0 + md_int(md_op(o, 1 + k));
      } else {
         fail("unhandled output kind %s", kind);
      }
      c->out_var[i] = v;
      c->out_type[i] = gt;
   }
}

static void
emit_return(struct ctx *c, LLVMValueRef inst)
{
   nir_builder *b = &c->b;
   if (LLVMGetNumOperands(inst) == 0)
      return;
   struct val *r = get(c, LLVMGetOperand(inst, 0));
   for (unsigned i = 0; i < c->nout; i++) {
      if (!c->out_var[i])
         continue;
      struct val *e = r->nelems ? r->elems[i] : r;
      nir_def *d = e->def;
      if (!d)
         fail_value("output value", inst);
      if (glsl_get_base_type(c->out_type[i]) == GLSL_TYPE_FLOAT)
         d = nir_f2f32(b, d);
      else
         d = d->bit_size == 1 ? nir_b2i32(b, d) : nir_u2u32(b, d);
      nir_store_var(b, c->out_var[i], d, BITFIELD_MASK(d->num_components));
   }
}

/* ---- control flow ---------------------------------------------------- */

static nir_block *
block_for(struct ctx *c, LLVMBasicBlockRef bb)
{
   struct hash_entry *he = _mesa_hash_table_search(c->blocks, bb);
   return he->data;
}

/* store the incoming values of every phi in `to` for the edge from `from` */
static void
phi_stores(struct ctx *c, LLVMBasicBlockRef from, LLVMBasicBlockRef to)
{
   for (LLVMValueRef i = LLVMGetFirstInstruction(to); i && LLVMGetInstructionOpcode(i) == LLVMPHI;
        i = LLVMGetNextInstruction(i)) {
      unsigned n = LLVMCountIncoming(i);
      for (unsigned k = 0; k < n; k++) {
         if (LLVMGetIncomingBlock(i, k) != from)
            continue;
         struct hash_entry *he = _mesa_hash_table_search(c->phis, i);
         nir_def *d = get_def(c, LLVMGetIncomingValue(i, k));
         nir_store_var(&c->b, he->data, d, BITFIELD_MASK(d->num_components));
         break;
      }
   }
}

static void
emit_terminator(struct ctx *c, LLVMBasicBlockRef bb, LLVMValueRef term)
{
   nir_builder *b = &c->b;
   nir_function_impl *impl = b->impl;
   switch (LLVMGetInstructionOpcode(term)) {
   case LLVMRet:
      emit_return(c, term);
      nir_goto(b, impl->end_block);
      break;
   case LLVMUnreachable:
      nir_goto(b, impl->end_block);
      break;
   case LLVMBr:
      if (!LLVMIsConditional(term)) {
         LLVMBasicBlockRef s = LLVMGetSuccessor(term, 0);
         phi_stores(c, bb, s);
         nir_goto(b, block_for(c, s));
      } else {
         LLVMBasicBlockRef st = LLVMGetSuccessor(term, 0), sf = LLVMGetSuccessor(term, 1);
         nir_def *cond = get_def(c, LLVMGetCondition(term));
         phi_stores(c, bb, st);
         if (sf != st)
            phi_stores(c, bb, sf);
         if (st == sf)
            nir_goto(b, block_for(c, st));
         else
            nir_goto_if(b, block_for(c, st), cond, block_for(c, sf));
      }
      break;
   case LLVMSwitch: {
      nir_def *sel = get_def(c, LLVMGetOperand(term, 0));
      unsigned ns = LLVMGetNumSuccessors(term);
      for (unsigned i = 0; i < ns; i++)
         phi_stores(c, bb, LLVMGetSuccessor(term, i));
      for (unsigned i = 1; i < ns; i++) {
         LLVMValueRef cv = LLVMGetOperand(term, 2 * i);
         nir_def *cond = nir_ieq_imm(b, sel, LLVMConstIntGetZExtValue(cv));
         nir_block *next = nir_block_create(c->b.impl);
         exec_list_push_tail(&impl->body, &next->cf_node.node);
         next->cf_node.parent = &impl->cf_node;
         nir_goto_if(b, block_for(c, LLVMGetSuccessor(term, i)), cond, next);
         b->cursor = nir_after_block(next);
      }
      nir_goto(b, block_for(c, LLVMGetSuccessor(term, 0)));
      break;
   }
   default:
      fail_value("unhandled terminator", term);
   }
}

/* reverse post order of the LLVM CFG: definitions come before uses */
static void
rpo_visit(struct ctx *c, LLVMBasicBlockRef bb, struct set *seen, LLVMBasicBlockRef *out, unsigned *n)
{
   if (_mesa_set_search(seen, bb))
      return;
   _mesa_set_add(seen, bb);
   LLVMValueRef term = LLVMGetBasicBlockTerminator(bb);
   unsigned ns = LLVMGetNumSuccessors(term);
   for (int i = ns - 1; i >= 0; i--)
      rpo_visit(c, LLVMGetSuccessor(term, i), seen, out, n);
   out[(*n)++] = bb;
}

static void
emit_function(struct ctx *c)
{
   nir_function_impl *impl = c->b.impl;
   impl->structured = false;

   unsigned nbb = LLVMCountBasicBlocks(c->fn);
   LLVMBasicBlockRef *order = ralloc_array(c->s, LLVMBasicBlockRef, nbb);
   unsigned n = 0;
   struct set *seen = _mesa_pointer_set_create(c->s);
   rpo_visit(c, LLVMGetEntryBasicBlock(c->fn), seen, order, &n);
   for (unsigned i = 0; i < n / 2; i++) {
      LLVMBasicBlockRef t = order[i];
      order[i] = order[n - 1 - i];
      order[n - 1 - i] = t;
   }

   for (unsigned i = 0; i < n; i++) {
      nir_block *blk;
      if (i == 0) {
         blk = nir_start_block(impl);
      } else {
         blk = nir_block_create(c->b.impl);
         exec_list_push_tail(&impl->body, &blk->cf_node.node);
         blk->cf_node.parent = &impl->cf_node;
      }
      _mesa_hash_table_insert(c->blocks, order[i], blk);
      for (LLVMValueRef in = LLVMGetFirstInstruction(order[i]); in && LLVMGetInstructionOpcode(in) == LLVMPHI;
           in = LLVMGetNextInstruction(in)) {
         nir_variable *v = nir_local_variable_create(impl, glsl_of(LLVMTypeOf(in)), "phi");
         _mesa_hash_table_insert(c->phis, in, v);
      }
   }

   /* the entry block already holds the argument loads */
   for (unsigned i = 0; i < n; i++) {
      nir_block *blk = block_for(c, order[i]);
      c->b.cursor = nir_after_block(blk);
      LLVMValueRef term = LLVMGetBasicBlockTerminator(order[i]);
      for (LLVMValueRef in = LLVMGetFirstInstruction(order[i]); in != term; in = LLVMGetNextInstruction(in)) {
         struct val *v = emit_inst(c, in);
         if (v)
            set_val(c, in, v);
      }
      emit_terminator(c, order[i], term);
   }
}

/* ---- LLVM side ------------------------------------------------------- */

static LLVMModuleRef
read_module(const char *path)
{
   LLVMMemoryBufferRef buf;
   char *msg = NULL;
   if (LLVMCreateMemoryBufferWithContentsOfFile(path, &buf, &msg))
      fail("%s: %s", path, msg);
   LLVMModuleRef m;
   if (LLVMParseBitcodeInContext2(LLVMContextCreate(), buf, &m))
      fail("%s: not LLVM bitcode", path);
   return m;
}

/* find the stage entry in !air.vertex / !air.fragment */
static LLVMValueRef
entry_md(LLVMModuleRef m, const char *kind)
{
   unsigned n = LLVMGetNamedMetadataNumOperands(m, kind);
   if (!n)
      return NULL;
   LLVMValueRef *ops = malloc(sizeof(*ops) * n);
   LLVMGetNamedMetadataOperands(m, kind, ops);
   for (unsigned i = 0; i < n; i++) {
      if (md_count(ops[i]) >= 3 && LLVMIsAFunction(md_op(ops[i], 0))) {
         LLVMValueRef r = ops[i];
         free(ops);
         return r;
      }
   }
   free(ops);
   return NULL;
}

/* ---- function constants (R3c-6) -------------------------------------
 * CA's uber shaders (fixed_*_lph_*) are specialized at run time with
 * MTLFunctionConstantValues. $AIR2NIR_FC names a file of "name v0 [v1 ..]"
 * lines (what the device logged); each @_Z<n><name>.MTL_FC_INIT_<i>_<t>
 * global gets that value, air.is_function_constant_defined folds, and
 * globalopt runs the static initializer that computes the
 * __metal_implicit_fc_pred_N globals gating arguments and outputs.
 */
struct fc_value {
   char name[64];
   unsigned n;
   int64_t v[4];
};
static struct fc_value fc_values[128];
static unsigned fc_count;
static bool fc_loaded;

static const struct fc_value *
fc_lookup(const char *name)
{
   for (unsigned i = 0; i < fc_count; i++)
      if (!strcmp(fc_values[i].name, name))
         return &fc_values[i];
   return NULL;
}

static void
fc_load(void)
{
   const char *path = getenv("AIR2NIR_FC");
   fc_loaded = path != NULL;
   if (!path)
      return;
   FILE *f = fopen(path, "r");
   if (!f)
      fail("%s: cannot open", path);
   char line[256];
   while (fgets(line, sizeof(line), f) && fc_count < ARRAY_SIZE(fc_values)) {
      struct fc_value *fv = &fc_values[fc_count];
      char *tok = strtok(line, " \t\n");
      if (!tok || tok[0] == '#')
         continue;
      snprintf(fv->name, sizeof(fv->name), "%s", tok);
      while ((tok = strtok(NULL, " \t\n")) && fv->n < 4)
         fv->v[fv->n++] = strtoll(tok, NULL, 0);
      fc_count++;
   }
   fclose(f);
}

/* "_Z17fc_blend_function.MTL_FC_INIT_30_h" -> "fc_blend_function" */
static bool
fc_global_name(const char *g, char *out, size_t size)
{
   if (strncmp(g, "_Z", 2) || !strstr(g, ".MTL_FC_INIT_"))
      return false;
   char *end;
   unsigned long len = strtoul(g + 2, &end, 10);
   if (!len || len >= size)
      return false;
   memcpy(out, end, len);
   out[len] = 0;
   return true;
}

static LLVMValueRef
fc_constant(LLVMTypeRef t, const struct fc_value *fv)
{
   if (LLVMGetTypeKind(t) == LLVMVectorTypeKind) {
      unsigned n = LLVMGetVectorSize(t);
      LLVMValueRef e[8];
      for (unsigned i = 0; i < n && i < 8; i++)
         e[i] = LLVMConstInt(LLVMGetElementType(t), i < fv->n ? fv->v[i] : 0, false);
      return LLVMConstVector(e, n);
   }
   return LLVMConstInt(t, fv->n ? fv->v[0] : 0, false);
}

static void
specialize_module(LLVMModuleRef m)
{
   fc_load();
   if (!fc_loaded)
      return;
   LLVMContextRef ctx = LLVMGetModuleContext(m);
   for (LLVMValueRef g = LLVMGetFirstGlobal(m); g; g = LLVMGetNextGlobal(g)) {
      size_t len;
      char name[64];
      if (!fc_global_name(LLVMGetValueName2(g, &len), name, sizeof(name)))
         continue;
      /* a constant CA did not set reads as 0 (and is_function_constant_defined
       * says false): leaving it undef stops globalopt evaluating the static
       * initializer, and the derived globals stay at 0 */
      static const struct fc_value zero;
      const struct fc_value *fv = fc_lookup(name);
      LLVMSetInitializer(g, fc_constant(LLVMGlobalGetValueType(g), fv ? fv : &zero));
      LLVMSetExternallyInitialized(g, false);
      LLVMSetGlobalConstant(g, true);
   }
   LLVMValueRef def = LLVMGetNamedFunction(m, "air.is_function_constant_defined");
   while (def && LLVMGetFirstUse(def)) {
      LLVMValueRef call = LLVMGetUser(LLVMGetFirstUse(def));
      LLVMValueRef g = LLVMGetOperand(call, 0);
      size_t len;
      char name[64];
      bool defined = fc_global_name(LLVMGetValueName2(LLVMIsAConstantExpr(g) ? LLVMGetOperand(g, 0) : g, &len), name,
                                    sizeof(name)) && fc_lookup(name);
      LLVMReplaceAllUsesWith(call, LLVMConstInt(LLVMInt1TypeInContext(ctx), defined, false));
      LLVMInstructionEraseFromParent(call);
   }
   /* air.normalize_function_constant_predicate(x) = (x != 0): globalopt does
    * not evaluate a constructor that calls an unknown function */
   LLVMBuilderRef bld = LLVMCreateBuilderInContext(ctx);
   for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
      size_t len;
      if (strncmp(LLVMGetValueName2(f, &len), "air.normalize_function_constant_predicate", 41))
         continue;
      while (LLVMGetFirstUse(f)) {
         LLVMValueRef call = LLVMGetUser(LLVMGetFirstUse(f));
         LLVMValueRef x = LLVMGetOperand(call, 0);
         LLVMPositionBuilderBefore(bld, call);
         LLVMValueRef ne = LLVMBuildICmp(bld, LLVMIntNE, x, LLVMConstNull(LLVMTypeOf(x)), "");
         LLVMReplaceAllUsesWith(call, LLVMBuildZExt(bld, ne, LLVMTypeOf(call), ""));
         LLVMInstructionEraseFromParent(call);
      }
   }
   LLVMDisposeBuilder(bld);
   LLVMPassBuilderOptionsRef o = LLVMCreatePassBuilderOptions();
   LLVMErrorRef e = LLVMRunPasses(m, "function(instcombine),globalopt,ipsccp,function(instcombine,simplifycfg,dce)", NULL, o);
   if (e)
      fail("LLVM specialization passes: %s", LLVMGetErrorMessage(e));
   LLVMDisposePassBuilderOptions(o);
   const char *dump = getenv("AIR2NIR_FC_DUMP");
   if (dump) {
      static unsigned n;
      char path[512], *err = NULL;
      snprintf(path, sizeof(path), "%s.%u.ll", dump, n++);
      if (LLVMPrintModuleToFile(m, path, &err))
         fprintf(stderr, "air2nir: %s: %s\n", path, err);
   }
}

/* {ptr @__metal_implicit_fc_pred_N, !"bool", !"name"}: false only when the
 * specialization made the predicate a constant 0 */
static bool
fc_live(LLVMValueRef pred)
{
   LLVMValueRef g = pred ? md_op(pred, 0) : NULL;
   if (!g || !LLVMIsAGlobalVariable(g))
      return true;
   LLVMValueRef init = LLVMGetInitializer(g);
   if (!fc_loaded || !init || !LLVMIsAConstantInt(init))
      return true;
   return LLVMConstIntGetZExtValue(init) != 0;
}

static void
optimize_module(LLVMModuleRef m, LLVMValueRef entry)
{
   unsigned ai = LLVMGetEnumAttributeKindForName("alwaysinline", 12);
   unsigned ni = LLVMGetEnumAttributeKindForName("noinline", 8);
   LLVMContextRef ctx = LLVMGetModuleContext(m);
   for (LLVMValueRef f = LLVMGetFirstFunction(m); f; f = LLVMGetNextFunction(f)) {
      if (f == entry || LLVMIsDeclaration(f))
         continue;
      LLVMRemoveEnumAttributeAtIndex(f, LLVMAttributeFunctionIndex, ni);
      LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, LLVMCreateEnumAttribute(ctx, ai, 0));
   }
   LLVMPassBuilderOptionsRef o = LLVMCreatePassBuilderOptions();
   LLVMErrorRef e = LLVMRunPasses(m, "always-inline,globaldce,function(sroa,early-cse,instcombine,simplifycfg,dce)", NULL, o);
   if (e)
      fail("LLVM passes: %s", LLVMGetErrorMessage(e));
   LLVMDisposePassBuilderOptions(o);
}

/* ---- driver ---------------------------------------------------------- */

nir_shader *
air_translate(const char *path, mesa_shader_stage stage, const nir_shader_compiler_options *opts,
              struct varying *vary, unsigned *nvary, struct binding_info *bind)
{
   struct ctx c = {0};
   c.mod = read_module(path);
   c.stage = stage;
   c.md = entry_md(c.mod, stage == MESA_SHADER_VERTEX ? "air.vertex" : "air.fragment");
   if (!c.md)
      fail("%s: no %s function", path, stage == MESA_SHADER_VERTEX ? "vertex" : "fragment");
   c.fn = md_op(c.md, 0);
   specialize_module(c.mod);
   optimize_module(c.mod, c.fn);
   c.td = LLVMGetModuleDataLayout(c.mod);
   c.vary = vary;
   c.nvary = nvary;
   c.bind = bind;

   size_t len;
   const char *fname = LLVMGetValueName2(c.fn, &len);
   c.b = nir_builder_init_simple_shader(stage, opts, "%s", fname);
   c.s = c.b.shader;
   c.vals = _mesa_pointer_hash_table_create(c.s);
   c.blocks = _mesa_pointer_hash_table_create(c.s);
   c.phis = _mesa_pointer_hash_table_create(c.s);
   c.globals = _mesa_pointer_hash_table_create(c.s);

   setup_outputs(&c);
   c.b.cursor = nir_after_block(nir_start_block(c.b.impl));
   setup_args(&c);
   emit_function(&c);

   nir_shader *s = c.s;
   nir_index_blocks(c.b.impl);
   nir_lower_goto_ifs(s);
   nir_validate_shader(s, "after structurizing");
   NIR_PASS(_, s, nir_lower_vars_to_ssa);
   NIR_PASS(_, s, nir_opt_dce);
   NIR_PASS(_, s, nir_opt_cse);
   NIR_PASS(_, s, nir_opt_algebraic);
   NIR_PASS(_, s, nir_opt_constant_folding);
   NIR_PASS(_, s, nir_opt_dead_cf);
   NIR_PASS(_, s, nir_opt_dce);
   nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
   s->info.num_ubos = CONST_UBO + 1; /* UBO0 addresses, 1..14 Metal, 15 constants */
   /* Frontends fill these by hand (gather_info does not); ir3 sizes the
    * texture/sampler state (SP_PS_CONFIG NTEX/NSAMP) from them: left empty,
    * every sample returned 0 on the GPU (catest tex, draw-9..12). */
   for (unsigned i = 0; i < 32; i++) {
      if (bind->textures & (1u << i))
         BITSET_SET(s->info.textures_used, i);
      if (bind->samplers & (1u << i))
         BITSET_SET(s->info.samplers_used, i);
   }
   for (unsigned k = 0; k < bind->nconstexpr; k++)
      BITSET_SET(s->info.samplers_used, CONSTEXPR_SAMPLER0 + k);
   s->info.num_textures = 32;
   LLVMDisposeModule(c.mod);
   return s;
}


/* like st/mesa: driver_location = declaration order, num_inputs/outputs = count */
void
air_assign_io_locations(nir_shader *s)
{
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_shader_in | nir_var_shader_out, NULL);
   s->num_inputs = s->num_outputs = 0;
   nir_foreach_shader_in_variable(var, s)
      var->data.driver_location = s->num_inputs++;
   nir_foreach_shader_out_variable(var, s)
      var->data.driver_location = s->num_outputs++;
}
