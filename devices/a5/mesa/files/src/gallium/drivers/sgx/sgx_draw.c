/*
 * Copyright 2026 Project Cascadia
 * SPDX-License-Identifier: MIT
 *
 * Draws, for now (docs/research/p105-mesa.md, M13a).  The vertex shader
 * runs on the CPU, in Gallium's draw module (tgsi_exec, as i915 has it):
 * it also clips, culls and turns lines and points into triangles.  The
 * triangles are drawn on the GPU through the template frame, whose programs
 * give each pixel the colour interpolated between its triangle's vertices.
 * So the fragment shader is not run but read: one whose colour is, channel
 * by channel, a constant or a component of a varying or of a uniform is
 * drawn right, the colour worked out per vertex here; any other is drawn
 * in grey, with a warning once.  The vertices go to the GPU as the frame's
 * vertex side takes them (M13b): the position, then the colour as a
 * varying.  Only render targets the frame can fill
 * are drawn into (B8G8R8A8, up to 4096 x 4096: M10); depth, stencil, blending,
 * scissors and colour masks are not applied yet.  Each draw is a render.
 */
#include "sgx_draw.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "compiler/glsl_types.h"
#include "compiler/nir/nir.h"
#include "draw/draw_context.h"
#include "draw/draw_vbuf.h"
#include "draw/draw_vertex.h"
#include "tgsi/tgsi_from_mesa.h"
#include "util/format/u_format.h"
#include "util/format_srgb.h"
#include "util/half_float.h"
#include "util/log.h"
#include "util/os_time.h"
#include "util/u_blitter.h"
#include "util/u_debug.h"
#include "util/u_dump.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_prim.h"

#include "sgx_compiler.h"
#include "sgx_context.h"
#include "sgx_device.h"
#include "sgx_frame.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_usse.h"

/* ---- the fragment shader's colour --------------------------------------- */

static int
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* where one channel of the colour comes from; false if from anything else */
static bool
colour_source(nir_scalar s, struct sgx_fs_colour *c, unsigned i)
{
   nir_intrinsic_instr *in;
   nir_src *offset;

   s = nir_scalar_chase_movs(s);
   if (nir_scalar_is_const(s)) {
      c->ch[i].src = SGX_SRC_CONST;
      c->ch[i].value = s.def->bit_size == 32 ? nir_scalar_as_float(s) : 0;
      return s.def->bit_size == 32;
   }
   if (!(in = nir_scalar_as_intrinsic(s)))
      return false;
   switch (in->intrinsic) {
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
      offset = nir_get_io_offset_src(in);
      if (!offset || !nir_src_is_const(*offset))
         return false;
      c->ch[i].src = SGX_SRC_VARYING;
      c->ch[i].slot = nir_intrinsic_io_semantics(in).location + nir_src_as_uint(*offset);
      c->ch[i].comp = nir_intrinsic_component(in) + s.comp;
      return true;
   case nir_intrinsic_load_uniform:
      /* vec4 slots (the screen does not pack uniforms) */
      if (!nir_src_is_const(in->src[0]))
         return false;
      c->ch[i].src = SGX_SRC_UNIFORM;
      c->ch[i].slot = (nir_intrinsic_base(in) + nir_src_as_uint(in->src[0])) * 4 + s.comp;
      return true;
   case nir_intrinsic_load_ubo:
      /* bytes, buffer 0 */
      if (!nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) ||
          !nir_src_is_const(in->src[1]))
         return false;
      c->ch[i].src = SGX_SRC_UNIFORM;
      c->ch[i].slot = nir_src_as_uint(in->src[1]) / 4 + s.comp;
      return true;
   default:
      return false;
   }
}

void
sgx_fs_colour_analyse(const struct nir_shader *fs, struct sgx_fs_colour *out)
{
   nir_shader *nir = nir_shader_clone(NULL, fs);
   bool have[4] = { false };

   memset(out, 0, sizeof(*out));
   NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out | nir_var_uniform,
            type_size_vec4, 0);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_dce);

   out->ok = true;
   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            nir_intrinsic_instr *in;
            unsigned loc, mask, comp;

            if (instr->type != nir_instr_type_intrinsic)
               continue;
            in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic == nir_intrinsic_terminate ||
                in->intrinsic == nir_intrinsic_terminate_if ||
                in->intrinsic == nir_intrinsic_demote ||
                in->intrinsic == nir_intrinsic_demote_if) {
               out->ok = false;         /* discard */
               continue;
            }
            if (in->intrinsic != nir_intrinsic_store_output)
               continue;
            loc = nir_intrinsic_io_semantics(in).location;
            if (loc != FRAG_RESULT_COLOR && loc != FRAG_RESULT_DATA0)
               continue;
            if (block->cf_node.parent->type != nir_cf_node_function)
               out->ok = false;         /* inside control flow: not one value */
            mask = nir_intrinsic_write_mask(in);
            comp = nir_intrinsic_component(in);
            for (unsigned i = 0; i < in->src[0].ssa->num_components; i++) {
               if (!(mask & 1 << i) || comp + i >= 4)
                  continue;
               out->ok &= colour_source(nir_get_scalar(in->src[0].ssa, i), out, comp + i);
               have[comp + i] = true;
            }
         }
      }
   }
   for (unsigned i = 0; i < 4; i++) {
      if (!have[i]) {
         out->ch[i].src = SGX_SRC_CONST;
         out->ch[i].value = i == 3 ? 1.0f : 0.0f;
      }
   }
   ralloc_free(nir);
}

/* ---- the draw module's back end ----------------------------------------- */

/* what the draw module hands over for each vertex: the position (window
 * coordinates), then each varying the colour reads, four floats each */
struct sgx_render {
   struct vbuf_render base;
   struct sgx_context *ctx;
   struct vertex_info vinfo;
   unsigned varying[4];         /* the varyings, by gl_varying_slot */
   unsigned nvarying;
   enum mesa_prim prim;
   uint8_t *vertices;           /* the draw module's, vertex_size each */
   unsigned vertex_size, capacity;
};

static struct sgx_render *
sgx_render(struct vbuf_render *r)
{
   return (struct sgx_render *)r;
}

static const struct vertex_info *
render_vertex_info(struct vbuf_render *r)
{
   return &sgx_render(r)->vinfo;
}

static bool
render_allocate(struct vbuf_render *r, uint16_t vertex_size, uint16_t n)
{
   struct sgx_render *sr = sgx_render(r);
   unsigned need = (unsigned)vertex_size * n;

   if (need > sr->capacity) {
      uint8_t *p = REALLOC(sr->vertices, sr->capacity, need);

      if (!p)
         return false;
      sr->vertices = p;
      sr->capacity = need;
   }
   sr->vertex_size = vertex_size;
   return true;
}

static void *
render_map(struct vbuf_render *r)
{
   return sgx_render(r)->vertices;
}

static void
render_unmap(struct vbuf_render *r, uint16_t min_index, uint16_t max_index)
{
}

static void
render_set_primitive(struct vbuf_render *r, enum mesa_prim prim)
{
   sgx_render(r)->prim = prim;
}

static void
render_set_view_index(struct vbuf_render *r, unsigned view_index)
{
}

/* (M39) unit's texture's 1 / width, 1 / height: a rectangle texture's
 * coordinates scaled as the sampler takes them */
static void
fix_scale(struct sgx_context *ctx, unsigned unit, float *scale)
{
   struct pipe_sampler_view *view = unit < ARRAY_SIZE(ctx->fs_views) ? ctx->fs_views[unit] : NULL;

   /* (the view's first level: M46's copies of one, a rectangle's only) */
   if (view && view->texture) {
      scale[0] = 1.0f / u_minify(view->texture->width0, view->u.tex.first_level);
      scale[1] = 1.0f / u_minify(view->texture->height0, view->u.tex.first_level);
   } else {
      scale[0] = scale[1] = 1;
   }
}

/* What the vertex side does to the varyings the PDS's lookups alone read
 * (M39, sgx_fs.vary_fix): x and y scaled, the divisor where the PDS's
 * projective lookup divides.  v: the varyings, four floats each. */
static void
fix_varyings(struct sgx_context *ctx, const struct sgx_fs *fs, unsigned n, float *v)
{
   for (unsigned k = 0; k < n; k++, v += 4) {
      unsigned fix = fs->vary_fix[k];

      if (fix & SGX_FIX_SCALE) {
         float scale[2];

         fix_scale(ctx, fs->vary_unit[k], scale);
         v[0] *= scale[0];
         v[1] *= scale[1];
      }
      if (SGX_FIX_DIV(fix) && SGX_FIX_DIV(fix) != SGX_PROJ_DIV)
         v[SGX_PROJ_DIV] = v[SGX_FIX_DIV(fix)];
      /* (M46) a lookup's coordinates moved into x and y */
      if (SGX_FIX_SHIFT_OF(fix)) {
         v[0] = v[SGX_FIX_SHIFT_OF(fix)];
         v[1] = v[SGX_FIX_SHIFT_OF(fix) + 1];
      }
   }
}

/* one vertex, as the frame's vertex side takes it: x y over the target, z
 * 0, w 1, then the varyings -- the colour, and with SGX_DRAW_LAYOUT the
 * fillers around it */
static void
emit_vertex(struct sgx_render *sr, const float *in, float *out)
{
   struct sgx_context *ctx = sr->ctx;
   const struct sgx_fs_colour *c = ctx->fs ? &ctx->fs->colour : NULL;
   const float *cb = ctx->fs_constants;
   const struct sgx_frame_layout *l = &ctx->layout;

   /* clip coordinates, as a vertex shader would hand them to the TA (it
    * divides by w, and interpolates the varyings with it): the draw
    * module's window coordinates back to -1..1 -- z too, the frame's
    * viewport takes it to depth as z / 2 + 1 / 2 -- times w, which the
    * draw module keeps as 1 / w */
   float w = in[3] > 0 ? 1 / in[3] : 1;

   out[0] = (in[0] * 2 / ctx->fb.width - 1) * w;
   out[1] = (in[1] * 2 / ctx->fb.height - 1) * w;
   out[2] = (in[2] * 2 - 1) * w;
   out[3] = w;
   if (ctx->draw_fs) {
      /* the program's inputs, as the draw module has them */
      memcpy(out + 4, in + 4, 4 * l->nvaryings * sizeof(float));
      fix_varyings(ctx, ctx->draw_fs, l->nvaryings, out + 4);
      return;
   }
   for (unsigned k = 0; k < l->nvaryings; k++) {
      /* a filler: a colour the checks would notice */
      out[4 + 4 * k + 0] = 1;
      out[4 + 4 * k + 1] = 0;
      out[4 + 4 * k + 2] = 1;
      out[4 + 4 * k + 3] = (k + 1) / 16.0f;
   }
   out += 4 + 4 * l->colour;
   for (unsigned i = 0; i < 4; i++) {
      float v = 0.5f;

      if (c && c->ok) {
         switch (c->ch[i].src) {
         case SGX_SRC_CONST:
            v = c->ch[i].value;
            break;
         case SGX_SRC_UNIFORM:
            v = cb && c->ch[i].slot < ctx->fs_constants_size / 4 ? cb[c->ch[i].slot] : 0;
            break;
         case SGX_SRC_VARYING:
            v = 0;
            for (unsigned k = 0; k < sr->nvarying; k++)
               if (sr->varying[k] == c->ch[i].slot)
                  v = in[4 + 4 * k + c->ch[i].comp];
            break;
         }
      }
      out[i] = CLAMP(v, 0.0f, 1.0f);
   }
}

static void
render_vertex(struct sgx_render *sr, const float *in)
{
   struct sgx_context *ctx = sr->ctx;
   unsigned vf = sgx_frame_vertex_floats(&ctx->layout);

   if ((ctx->nverts + 1) * vf > ctx->maxfloats) {
      unsigned n = MAX2(ctx->maxfloats * 2, 3 * 256 * vf);
      float *p = REALLOC(ctx->verts, ctx->maxfloats * sizeof(float), n * sizeof(float));

      if (!p)
         return;
      ctx->verts = p;
      ctx->maxfloats = n;
   }
   /* the triangles as the draw module wound them: the TA culls nothing
    * (state word 18, M18), and gl_FrontFacing reads the winding */
   emit_vertex(sr, in, ctx->verts + ctx->nverts++ * vf);
}

/* (M43) ARB_depth_clamp: a triangle's depth clamped to the depth range,
 * the near and far planes clipping nothing (the draw module's z clipping
 * is off with them).  The ISP clamps no depth (gloffset --clamp, M38), so
 * the triangle is cut where its depth crosses an end of the range -- a
 * line across it on the screen, window z being linear there -- and the
 * parts past the ends drawn at the end's depth, a fan each: exactly the
 * clamped depths.  A new vertex's varyings are perspective-correct (1 / w
 * and v / w linear on the screen); with flat shading every vertex has the
 * provoking one's colours.  Without depth clamping the same keeps depth in
 * 0..1 (the draw module's polygon offset may take it past). */
#define CLAMP_FLOATS (4 + 4 * 16)
#define CLAMP_MAX_VERTS 6

struct clamp_poly {
   float v[CLAMP_MAX_VERTS][CLAMP_FLOATS];
   unsigned n;
};

/* the part of in on one side of window z = zc: below (z <= zc) or not */
static void
clamp_cut(const struct clamp_poly *in, unsigned nf, float zc, bool below, struct clamp_poly *out)
{
   out->n = 0;
   for (unsigned i = 0; i < in->n; i++) {
      const float *a = in->v[i], *b = in->v[(i + 1) % in->n];
      bool ain = below ? a[2] <= zc : a[2] >= zc, bin = below ? b[2] <= zc : b[2] >= zc;

      if (ain && out->n < CLAMP_MAX_VERTS)
         memcpy(out->v[out->n++], a, nf * sizeof(float));
      if (ain != bin && out->n < CLAMP_MAX_VERTS) {
         float t = (zc - a[2]) / (b[2] - a[2]), *o = out->v[out->n++];
         float q = a[3] + t * (b[3] - a[3]);

         o[0] = a[0] + t * (b[0] - a[0]);
         o[1] = a[1] + t * (b[1] - a[1]);
         o[2] = zc;
         o[3] = q;
         for (unsigned k = 4; k < nf; k++)
            o[k] = q != 0 ? (a[k] * a[3] + t * (b[k] * b[3] - a[k] * a[3])) / q : a[k];
      }
   }
}

static void
clamp_emit(struct sgx_render *sr, struct clamp_poly *p, unsigned nf, const float *flat,
           unsigned nflat, bool at, float z)
{
   for (unsigned i = 0; i < p->n; i++) {
      if (at)
         p->v[i][2] = z;
      if (flat)
         memcpy(p->v[i] + 4, flat + 4, nflat * sizeof(float));
   }
   for (unsigned i = 1; i + 1 < p->n; i++) {
      render_vertex(sr, p->v[0]);
      render_vertex(sr, p->v[i]);
      render_vertex(sr, p->v[i + 1]);
   }
}

static void
render_triangle(struct sgx_render *sr, unsigned i0, unsigned i1, unsigned i2)
{
   struct sgx_context *ctx = sr->ctx;
   const struct pipe_rasterizer_state *r = ctx->rast;
   const float *v[3] = {
      (const float *)(sr->vertices + i0 * sr->vertex_size),
      (const float *)(sr->vertices + i1 * sr->vertex_size),
      (const float *)(sr->vertices + i2 * sr->vertex_size),
   };
   unsigned nf = sr->vertex_size / sizeof(float);

   if (r && nf <= CLAMP_FLOATS) {
      float n = ctx->viewport.translate[2] - (r->clip_halfz ? 0 : ctx->viewport.scale[2]);
      float f = ctx->viewport.translate[2] + ctx->viewport.scale[2];
      float lo = ctx->depth_clamp ? CLAMP(MIN2(n, f), 0.0f, 1.0f) : 0;
      float hi = ctx->depth_clamp ? CLAMP(MAX2(n, f), 0.0f, 1.0f) : 1;

      if (v[0][2] < lo || v[1][2] < lo || v[2][2] < lo ||
          v[0][2] > hi || v[1][2] > hi || v[2][2] > hi) {
         struct clamp_poly t = { .n = 3 }, part, rest;
         /* (the TA's flat colours: the layout's first ncolours varyings,
          * from the triangle's last vertex) */
         const float *flat = r->flatshade && ctx->layout.ncolours ? v[2] : NULL;
         unsigned nflat = MIN2(4 * ctx->layout.ncolours, nf - 4);

         for (unsigned i = 0; i < 3; i++)
            memcpy(t.v[i], v[i], nf * sizeof(float));
         clamp_cut(&t, nf, lo, true, &part);
         clamp_emit(sr, &part, nf, flat, nflat, true, lo);
         clamp_cut(&t, nf, lo, false, &rest);
         clamp_cut(&rest, nf, hi, false, &part);
         clamp_emit(sr, &part, nf, flat, nflat, true, hi);
         clamp_cut(&rest, nf, hi, true, &part);
         clamp_emit(sr, &part, nf, flat, nflat, false, 0);
         return;
      }
   }
   for (unsigned i = 0; i < 3; i++)
      render_vertex(sr, v[i]);
}

static uint32_t isp_offset(const struct pipe_rasterizer_state *r);

/* (M37) flat colours from a triangle's first vertex (ARB_provoking_vertex):
 * the TSP takes its last one's whatever state word 18 says (gldesk), so
 * each triangle is turned round to end with it -- the winding the same */
static bool
flat_first(const struct sgx_context *ctx)
{
   return ctx->draw_fs && ctx->draw_fs->prog.ncolours && ctx->rast &&
          ctx->rast->flatshade_first;
}

/* the i-th vertex of a list of triangles, turned (b, c, a) or not */
static inline unsigned
turned(unsigned i, bool turn)
{
   return turn ? i - i % 3 + (i % 3 + 1) % 3 : i;
}

static void
render_draw_elements(struct vbuf_render *r, const uint16_t *indices, unsigned n)
{
   struct sgx_render *sr = sgx_render(r);
   bool turn = flat_first(sr->ctx);

   if (sr->prim != MESA_PRIM_TRIANGLES) {
      mesa_logw_once("sgx: %s left over by the draw module: dropped",
                     u_prim_name(sr->prim));
      return;
   }
   for (unsigned i = 0; i + 2 < n; i += 3)
      render_triangle(sr, indices[turned(i, turn)], indices[turned(i + 1, turn)],
                      indices[turned(i + 2, turn)]);
}

static void
render_draw_arrays(struct vbuf_render *r, unsigned start, unsigned n)
{
   struct sgx_render *sr = sgx_render(r);
   bool turn = flat_first(sr->ctx);

   if (sr->prim != MESA_PRIM_TRIANGLES) {
      mesa_logw_once("sgx: %s left over by the draw module: dropped",
                     u_prim_name(sr->prim));
      return;
   }
   for (unsigned i = 0; i + 2 < n; i += 3)
      render_triangle(sr, start + turned(i, turn), start + turned(i + 1, turn),
                      start + turned(i + 2, turn));
}

static void
render_release(struct vbuf_render *r)
{
}

static void
render_destroy(struct vbuf_render *r)
{
   FREE(sgx_render(r)->vertices);
   FREE(r);
}

static bool
render_need_pipeline(const struct vbuf_render *r, const struct pipe_rasterizer_state *rast,
                     unsigned prim)
{
   return true;         /* everything as triangles, one by one */
}

/* One varying of the draw module's output vertex, four floats, named as
 * nir_to_tgsi names the vertex shader's outputs: VARn is GENERIC n (no
 * shift here), the rest as TGSI has them */
static void
emit_varying(struct sgx_context *ctx, struct vertex_info *vinfo, unsigned slot)
{
   unsigned name, index;
   int out;

   if (slot >= VARYING_SLOT_VAR0 && slot < VARYING_SLOT_PATCH0) {
      name = TGSI_SEMANTIC_GENERIC;
      index = slot - VARYING_SLOT_VAR0;
   } else {
      tgsi_get_gl_varying_semantic(slot, true, &name, &index);
   }
   out = draw_find_shader_output(ctx->draw, name, index);
   draw_emit_vertex_attr(vinfo, EMIT_4F, out);
   if (ctx->debug_draw && out < 0)
      mesa_logi("sgx: the fragment shader reads varying slot %u (TGSI %u %u), which the "
                "vertex shader does not write", slot, name, index);
}

/* What goes to the GPU: the position and the colour, as a varying.
 * SGX_DRAW_LAYOUT=N[,K][,f32] (a test of the frame's vertex side) makes
 * that N varyings, the colour the K-th (the last by default), F32 or
 * not, the rest fillers. */
static struct sgx_frame_layout
draw_layout(void)
{
   static struct sgx_frame_layout l;
   static bool parsed;

   if (!parsed) {
      const char *env = getenv("SGX_DRAW_LAYOUT");
      char *e;

      l.nvaryings = 1;
      if (env && *env) {
         l.nvaryings = CLAMP(strtoul(env, &e, 0), 1, SGX_FRAME_MAX_VARYINGS);
         l.colour = l.nvaryings - 1;
         if (*e == ',' && e[1] >= '0' && e[1] <= '9')
            l.colour = MIN2(strtoul(e + 1, &e, 0), l.nvaryings - 1);
         if (strstr(env, "f32"))
            l.f32 = 1u << l.colour;
         mesa_logi("sgx: SGX_DRAW_LAYOUT: %u varyings, the colour the %u-th%s",
                   l.nvaryings, l.colour, l.f32 ? ", F32" : "");
      }
      parsed = true;
   }
   return l;
}

/* The vertex layout for the bound shaders: the position, then the varyings
 * the fragment colour reads (as the vertex shader's outputs are named) */
static void
update_vertex_info(struct sgx_context *ctx)
{
   struct sgx_render *sr = sgx_render(ctx->render);
   const struct sgx_fs_colour *c = ctx->fs ? &ctx->fs->colour : NULL;
   struct vertex_info *vinfo = &sr->vinfo;

   memset(vinfo, 0, sizeof(*vinfo));
   sr->nvarying = 0;
   draw_emit_vertex_attr(vinfo, EMIT_4F,
                         draw_find_shader_output(ctx->draw, TGSI_SEMANTIC_POSITION, 0));
   if (ctx->draw_fs) {
      /* a compiled fragment shader: its inputs, in its order, all F32 */
      const struct sgx_fs *fs = ctx->draw_fs;

      for (unsigned i = 0; i < fs->prog.nvaryings; i++)
         emit_varying(ctx, vinfo, fs->varying_slot[i]);
      draw_compute_vertex_size(vinfo);
      ctx->layout.nvaryings = fs->prog.nvaryings;
      ctx->layout.f32 = (1u << fs->prog.nvaryings) - 1;
      ctx->layout.colour = 0;
      ctx->layout.ncolours = fs->prog.ncolours;
      return;
   }
   for (unsigned i = 0; c && c->ok && i < 4; i++) {
      unsigned k;

      if (c->ch[i].src != SGX_SRC_VARYING)
         continue;
      for (k = 0; k < sr->nvarying && sr->varying[k] != c->ch[i].slot; k++)
         ;
      if (k < sr->nvarying)
         continue;
      sr->varying[sr->nvarying++] = c->ch[i].slot;
      emit_varying(ctx, vinfo, c->ch[i].slot);
   }
   draw_compute_vertex_size(vinfo);

   ctx->layout = draw_layout();
}

bool
sgx_draw_init(struct sgx_context *ctx)
{
   struct sgx_render *sr = CALLOC_STRUCT(sgx_render);

   if (!sr)
      return false;
   sr->ctx = ctx;
   sr->base.max_indices = 16 * 1024;
   sr->base.max_vertex_buffer_bytes = 1024 * 1024;
   sr->base.need_pipeline = render_need_pipeline;
   sr->base.get_vertex_info = render_vertex_info;
   sr->base.allocate_vertices = render_allocate;
   sr->base.map_vertices = render_map;
   sr->base.unmap_vertices = render_unmap;
   sr->base.set_primitive = render_set_primitive;
   sr->base.set_view_index = render_set_view_index;
   sr->base.draw_elements = render_draw_elements;
   sr->base.draw_arrays = render_draw_arrays;
   sr->base.release_vertices = render_release;
   sr->base.destroy = render_destroy;
   ctx->render = &sr->base;

   if (!(ctx->draw = draw_create_no_llvm(&ctx->base))) {
      render_destroy(&sr->base);
      ctx->render = NULL;
      return false;
   }
   ctx->vbuf = draw_vbuf_stage(ctx->draw, ctx->render);
   if (!ctx->vbuf)
      return false;
   draw_set_rasterize_stage(ctx->draw, ctx->vbuf);
   draw_set_render(ctx->draw, ctx->render);
   /* lines and points as triangles, whatever their width */
   draw_wide_line_threshold(ctx->draw, 0.0f);
   draw_wide_point_threshold(ctx->draw, 0.0f);
   draw_enable_line_stipple(ctx->draw, false);
   draw_enable_point_sprites(ctx->draw, false);
   /* polygon offset's unit: a 24-bit depth buffer's (times four, the
    * rasterizer state's copy) -- the tiles hold depth as F32 whatever the
    * depth buffer's format (M23), and the draw module's unit for that is
    * a bit of it, too fine to survive */
   draw_set_zs_format(ctx->draw, PIPE_FORMAT_Z24X8_UNORM);
   return true;
}

void
sgx_draw_fini(struct sgx_context *ctx)
{
   if (ctx->draw)
      draw_destroy(ctx->draw);
   else if (ctx->render)
      render_destroy(ctx->render);
   ctx->draw = NULL;
   ctx->render = NULL;
   sgx_batch_flush(ctx);

   /* A float-only clear uploads its own program, leaving colour_prog
    * without a GPU address. Retire each tile kind after the last draw. */
   bool programs = ctx->clear_prog.code_va || ctx->colour_prog.code_va;
   for (unsigned i = 0; i < ARRAY_SIZE(ctx->colour_float_prog); i++)
      programs |= ctx->colour_float_prog[i].code_va != 0;
   if (programs) {
      struct sgx_screen *screen = sgx_screen(ctx->base.screen);

      simple_mtx_lock(&screen->frame_lock);
      sgx_frame_retire(screen->frame, &ctx->clear_prog);
      sgx_frame_retire(screen->frame, &ctx->colour_prog);
      for (unsigned i = 0; i < ARRAY_SIZE(ctx->colour_float_prog); i++)
         sgx_frame_retire(screen->frame, &ctx->colour_float_prog[i]);
      simple_mtx_unlock(&screen->frame_lock);
   }
   free(ctx->batch.dead_vs);
   free(ctx->batch.dead_fs);
   free(ctx->batch.verts);
   free(ctx->batch.sa);
   free(ctx->batch.idx);
   ctx->batch.verts = NULL;
   ctx->batch.sa = NULL;
   ctx->batch.idx = NULL;
   /* (vertex chunks no draw used: the flush above had none to make) */
   for (unsigned i = 0; i < ctx->batch.nvchunks; i++)
      sgx_bo_destroy(ctx->batch.vchunk[i]);
   ctx->batch.nvchunks = ctx->batch.vat = 0;
   sgx_bo_destroy(ctx->vtx.vchunk);
   ctx->vtx.vchunk = NULL;
   FREE(ctx->verts);
   free(ctx->indices);
   ctx->verts = NULL;
   ctx->indices = NULL;
   ctx->nverts = ctx->maxfloats = ctx->maxindices = 0;
}

/* ---- draw_vbo ----------------------------------------------------------- */

static bool texclamp_does_nothing(struct sgx_context *ctx, const struct pipe_draw_info *info,
                                  const struct pipe_draw_start_count_bias *draws,
                                  unsigned num_draws);

/* The fragment shader as this draw runs it: compiled with the bound blend
 * state folded in (a variant made at the first draw that needs it), or
 * NULL for M13a's way. */
static struct sgx_fs *
fs_for_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
            const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_shader *sh = ctx->fs;
   const struct pipe_rt_blend_state *rt = ctx->blend ? &ctx->blend->rt[0] : NULL;
   struct sgx_blend_key key = { .colormask = 0xf };
   struct sgx_fs *fs;
   char why[128];

   if (!sh || !sh->compiled)
      return NULL;
   if (rt) {
      key.colormask = rt->colormask;
      if (rt->blend_enable) {
         key.enable = 1;
         key.rgb_func = rt->rgb_func;
         key.rgb_src = rt->rgb_src_factor;
         key.rgb_dst = rt->rgb_dst_factor;
         key.alpha_func = rt->alpha_func;
         key.alpha_src = rt->alpha_src_factor;
         key.alpha_dst = rt->alpha_dst_factor;
         /* a target without alpha (RG8, R8, BGRX8): its alpha is 1
          * (gallium's rule; M43 -- the background load of RG8 leaves 0) */
         if (ctx->fb.nr_cbufs && ctx->fb.cbufs[0].texture &&
             !util_format_has_alpha(ctx->fb.cbufs[0].format)) {
            uint8_t *f[4] = { &key.rgb_src, &key.rgb_dst, &key.alpha_src, &key.alpha_dst };

            for (unsigned i = 0; i < 4; i++) {
               if (*f[i] == PIPE_BLENDFACTOR_DST_ALPHA)
                  *f[i] = PIPE_BLENDFACTOR_ONE;
               else if (*f[i] == PIPE_BLENDFACTOR_INV_DST_ALPHA ||
                        *f[i] == PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE)
                  *f[i] = PIPE_BLENDFACTOR_ZERO;
            }
         }
      }
   }
   /* GL's logic ops: the program's too, on the colour and the tile's as
    * bytes (iOS's es1 e03..e10) */
   if (ctx->blend && ctx->blend->logicop_enable)
      key.logicop = ctx->blend->logicop_func + 1;
   /* (textures sampled linear in other orders than B G R A, M16: their
    * swizzle in the state words since M37, as a copy's) sRGB textures,
    * depth ones -- the shader's, not its compiled form's (a shadow lookup
    * compared ALWAYS is a constant there) */
   for (unsigned unit = 0; unit < 8; unit++) {
      struct pipe_sampler_view *view = ctx->fs_views[unit];

      if (!BITSET_TEST(sh->nir->info.textures_used, unit))
         continue;

      if (unit < 8 && view && util_format_is_srgb(view->format))
         key.tex_srgb |= 1u << unit;
      if (unit < 8 && view && sgx_resource_copy_f16(view->texture))
         key.tex_f16 |= 1u << unit;
      if (unit < 8 && view && util_format_is_depth_or_stencil(view->texture->format)) {
         const struct pipe_sampler_state *ss = unit < PIPE_MAX_SAMPLERS ?
                                               ctx->fs_samplers[unit] : NULL;

         key.tex_depth |= 1u << unit;
         key.depth_swizzle[unit][0] = view->swizzle_r;
         key.depth_swizzle[unit][1] = view->swizzle_g;
         key.depth_swizzle[unit][2] = view->swizzle_b;
         key.depth_swizzle[unit][3] = view->swizzle_a;
         if (ss && ss->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE) {
            key.tex_shadow |= 1u << unit;
            key.shadow_func[unit] = ss->compare_func;
         }
      } else if (unit < 8 && view) {
         /* a view's swizzle (M43): the program's, on the texel -- on the
          * format's own first (M45: R8's, RG8's, sgx_resource_swizzle) */
         const uint8_t v[4] = { view->swizzle_r, view->swizzle_g, view->swizzle_b,
                                view->swizzle_a };
         uint8_t f[4] = { PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W };
         bool own = sgx_resource_swizzle(view->texture, f);

         if (own || v[0] != PIPE_SWIZZLE_X || v[1] != PIPE_SWIZZLE_Y ||
             v[2] != PIPE_SWIZZLE_Z || v[3] != PIPE_SWIZZLE_W) {
            key.tex_swz |= 1u << unit;
            for (unsigned c = 0; c < 4; c++)
               key.tex_swizzle[unit][c] = v[c] <= PIPE_SWIZZLE_W ? f[v[c]] : v[c];
         }
      }
   }
   /* (M43) what the target's tile holds */
   if (ctx->fb.nr_cbufs && ctx->fb.cbufs[0].texture) {
      key.rt_kind = sgx_frame_rt_kind(ctx->fb.cbufs[0].format);
      key.rt_srgb = util_format_is_srgb(ctx->fb.cbufs[0].format);
      key.rt_intensity = util_format_is_intensity(ctx->fb.cbufs[0].format);
   }
   /* gl_FrontFacing: which winding is the front */
   if (ctx->rast && ctx->rast->front_ccw &&
       BITSET_TEST(sh->nir->info.system_values_read, SYSTEM_VALUE_FRONT_FACE))
      key.front_ccw = 1;
   /* (M46) a TClampST lookup whose clamp does nothing in this draw: the
    * PDS's, at the varying */
   if (sh->has_texclamp) {
      int64_t t0 = os_time_get_nano();
      static const char *off_file = (const char *)-1;
      static int64_t off_at;
      static bool off;

      /* SGX_TEXCLAMP_OFF_FILE=path: every clamp kept while that file is
       * there (looked for once a second) -- the two compared in one run */
      if (off_file == (const char *)-1)
         off_file = getenv("SGX_TEXCLAMP_OFF_FILE");
      if (off_file && t0 - off_at > 1000000000ll) {
         off_at = t0;
         off = access(off_file, F_OK) == 0;
      }
      if (!(off_file && off) && texclamp_does_nothing(ctx, info, draws, num_draws)) {
         key.texclamp_free = 1u << sh->texclamp.unit;
         ctx->stat_clamp_free++;
      } else {
         ctx->stat_clamp_kept++;
      }
      ctx->stat_clamp_ns += os_time_get_nano() - t0;
   }
   if (!key.enable && key.colormask == 0xf && !key.tex_swap && !key.tex_x8 && !key.tex_srgb &&
       !key.front_ccw && !key.logicop && !key.tex_depth && !key.tex_swz && !key.tex_f16 &&
       !key.rt_kind && !key.rt_srgb && !key.rt_intensity && !key.texclamp_free)
      return sh->compiled;
   /* (the key is bytes, no padding) */
   for (unsigned i = 0; i < sh->nvariants; i++)
      if (!memcmp(&sh->variant[i]->blend, &key, sizeof(key)))
         return sh->variant[i];
   if (!(fs = sgx_compile_fs(sh->nir, &key, why, sizeof(why)))) {
      mesa_logw_once("sgx: a variant of a fragment shader (blending, texture orders) "
                     "not compiled (%s): drawn without it", why);
      return sh->compiled;
   }
   if (debug_get_bool_option("SGX_DEBUG_SHADER", false)) {
      mesa_logi("sgx: a fragment shader's variant (blend %u %u/%u/%u %u/%u/%u, mask %x): "
                "%u instructions, %u temps", key.enable, key.rgb_func, key.rgb_src, key.rgb_dst,
                key.alpha_func, key.alpha_src, key.alpha_dst, key.colormask, fs->prog.ncode,
                fs->prog.ntemps);
      for (unsigned i = 0; i < fs->prog.ncode; i++)
         mesa_logi("sgx:   %016llx", (unsigned long long)fs->prog.code[i]);
   }
   if (sh->nvariants == ARRAY_SIZE(sh->variant)) {
      sgx_batch_bury_fs(ctx, sh->variant[0]);
      memmove(sh->variant, sh->variant + 1, (ARRAY_SIZE(sh->variant) - 1) * sizeof(fs));
      sh->nvariants--;
   }
   sh->variant[sh->nvariants++] = fs;
   return fs;
}

/* (M46: the CPU reads the bytes [lo, hi) of it, its CPU copy made those
 * of the GPU's first) */
static const void *
map_buffer_range(struct pipe_resource *prsc, size_t *size, uint32_t lo, uint32_t hi)
{
   struct sgx_resource *res = sgx_resource(prsc);
   uint8_t *map;

   if (!res)
      return NULL;
   sgx_buffer_fresh_range(res, lo, hi);
   if (!(map = res->data ? res->data : res->bo ? sgx_bo_map(res->bo) : NULL))
      return NULL;
   /* (a buffer's CPU copy: no render writes it, M26) */
   *size = prsc->width0;
   return map;
}

static const void *
map_buffer(struct pipe_resource *prsc, size_t *size)
{
   return map_buffer_range(prsc, size, 0, ~0u);
}

/* (M46) the bytes [lo, hi) of a vertex or index buffer as the CPU reads
 * them in place (sgx_buffer_read_in_place: PPSSPP's push buffers are the
 * GPU copy itself, write-combined) -- the pointer is byte 0's */
static const uint8_t *
read_in_place(const struct pipe_vertex_buffer *vb, struct pipe_resource *res, uint64_t lo,
              uint64_t hi)
{
   if (vb && vb->is_user_buffer)
      return vb->buffer.user;
   if (!res || hi > res->width0)
      return NULL;
   return sgx_buffer_read_in_place(sgx_resource(res), lo, hi);
}

/* (M46) the smallest and largest index of a draw (the restart index
 * aside), read 256 at a time out of the buffer: 1, or 0 if it has none, -1
 * if they cannot be read */
static int
index_bounds(const struct pipe_draw_info *info, const struct pipe_draw_start_count_bias *d,
             uint32_t *mn, uint32_t *mx)
{
   unsigned isz = info->index_size;
   const uint8_t *idx;

   if (info->index_bounds_valid) {
      *mn = info->min_index;
      *mx = info->max_index;
      return *mn <= *mx;
   }
   if (info->has_user_indices)
      idx = info->index.user;
   else if (!(idx = read_in_place(NULL, info->index.resource, (uint64_t)d->start * isz,
                                  (uint64_t)(d->start + d->count) * isz)))
      return -1;
   if (!idx)
      return -1;
   idx += (size_t)d->start * isz;
   *mn = ~0u;
   *mx = 0;
   for (unsigned k = 0; k < d->count; k += 256) {
      unsigned n = MIN2(256, d->count - k);
      uint32_t chunk[256];

      /* (a copy first: write-combined memory read in bursts) */
      memcpy(chunk, idx + (size_t)k * isz, n * isz);
      for (unsigned j = 0; j < n; j++) {
         uint32_t x = isz == 2 ? ((const uint16_t *)chunk)[j] :
                      isz == 1 ? ((const uint8_t *)chunk)[j] : chunk[j];

         if (info->primitive_restart && x == info->restart_index)
            continue;
         *mn = MIN2(*mn, x);
         *mx = MAX2(*mx, x);
      }
   }
   return *mn <= *mx;
}

/* (M46) the smallest and largest of the bound vertex shader's varyings
 * tc->slot[c], tc->comp[c] (the coordinates with need[c]) over the draws'
 * vertices: each a copy of an attribute's component (sgx_vs_varying_attr),
 * read where it is -- for an indexed draw over the vertices from its
 * smallest index to its largest.  What a pixel gets is a mix of its
 * triangle's vertices' values, inside these.  false if that cannot be told */
static bool
varying_ranges(struct sgx_context *ctx, const struct pipe_draw_info *info,
               const struct pipe_draw_start_count_bias *draws, unsigned num_draws,
               const struct sgx_texclamp *tc, const bool need[2], float lo[2], float hi[2])
{
   const struct sgx_vertex_elements *ve = ctx->velems;
   const struct pipe_vertex_element *e[2] = { NULL, NULL };
   unsigned attr[2] = { 0, 0 }, acomp[2] = { 0, 0 }, read = 0;
   bool f32[2] = { false, false };

   if (!ctx->vs || !ctx->vs->nir || !ve)
      return false;
   for (unsigned c = 0; c < 2; c++) {
      lo[c] = INFINITY;
      hi[c] = -INFINITY;
      if (!need[c])
         continue;
      if (!sgx_vs_varying_attr(ctx->vs->nir, tc->slot[c], tc->comp[c], &attr[c], &acomp[c]) ||
          attr[c] >= ve->count || acomp[c] > 3)
         return false;
      e[c] = &ve->e[attr[c]];
      if (e[c]->instance_divisor || !(ctx->vb_mask & 1u << e[c]->vertex_buffer_index))
         return false;
      f32[c] = (e[c]->src_format == PIPE_FORMAT_R32_FLOAT ||
                e[c]->src_format == PIPE_FORMAT_R32G32_FLOAT ||
                e[c]->src_format == PIPE_FORMAT_R32G32B32_FLOAT ||
                e[c]->src_format == PIPE_FORMAT_R32G32B32A32_FLOAT) &&
               acomp[c] < util_format_get_nr_components(e[c]->src_format);
   }
   for (unsigned i = 0; i < num_draws; i++) {
      const struct pipe_draw_start_count_bias *d = &draws[i];
      int64_t first, last;

      if (!d->count)
         continue;
      if (info->index_size) {
         uint32_t mn, mx;

         int got = index_bounds(info, d, &mn, &mx);

         if (got < 0)
            return false;
         if (!got)
            continue;
         first = (int64_t)mn + d->index_bias;
         last = (int64_t)mx + d->index_bias;
      } else {
         first = d->start;
         last = (int64_t)d->start + d->count - 1;
      }
      /* (a few thousand vertices at most: they are read through the CPU) */
      if (first < 0 || last < first || last - first >= 16384 || (read += last - first + 1) > 32768)
         return false;
      for (unsigned c = 0; c < 2; c++) {
         const struct pipe_vertex_buffer *vb;
         unsigned fsize, both;
         uint64_t at0, at1;
         const uint8_t *p;

         if (!e[c])
            continue;
         /* (both from one attribute: one pass) */
         if (c == 1 && e[0] && e[0] == e[1])
            continue;
         both = c == 0 && e[1] == e[0];
         vb = &ctx->vb[e[c]->vertex_buffer_index];
         fsize = util_format_get_blocksize(e[c]->src_format);
         at0 = vb->buffer_offset + e[c]->src_offset + (uint64_t)first * e[c]->src_stride;
         at1 = vb->buffer_offset + e[c]->src_offset + (uint64_t)last * e[c]->src_stride + fsize;
         if (!(p = read_in_place(vb, vb->is_user_buffer ? NULL : vb->buffer.resource, at0, at1)))
            return false;
         p += at0;
         for (int64_t v = 0; v <= last - first; v++) {
            const uint8_t *q = p + v * e[c]->src_stride;
            float x[2];

            if (f32[c] && (!both || f32[1])) {
               memcpy(&x[0], q + acomp[c] * 4, 4);
               if (both)
                  memcpy(&x[1], q + acomp[1] * 4, 4);
            } else {
               float t[4];

               util_format_unpack_rgba(e[c]->src_format, t, q, 1);
               x[0] = t[acomp[c]];
               x[1] = both ? t[acomp[1]] : 0.0f;
            }
            for (unsigned k = 0; k <= both; k++) {
               unsigned to = both ? k : c;

               if (!isfinite(x[k]))
                  return false;
               lo[to] = MIN2(lo[to], x[k]);
               hi[to] = MAX2(hi[to], x[k]);
            }
         }
      }
   }
   for (unsigned c = 0; c < 2; c++)
      if (need[c] && !(lo[c] <= hi[c]))
         return false;
   return true;
}

static bool
texclamp_says(bool free, const char *why, float a, float b)
{
   static int debug = -1;

   /* SGX_DEBUG_TEXCLAMP=1: each draw's answer, and why */
   if (debug < 0)
      debug = debug_get_bool_option("SGX_DEBUG_TEXCLAMP", false);
   if (debug)
      mesa_logi("sgx: texclamp: %s (%s %g %g)", free ? "left out" : "kept", why, a, b);
   return free;
}

static bool
texclamp_does_nothing(struct sgx_context *ctx, const struct pipe_draw_info *info,
                      const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   const struct sgx_texclamp *tc = &ctx->fs->texclamp;
   const struct pipe_sampler_view *view = ctx->fs_views[tc->unit];
   const struct pipe_sampler_state *ss = ctx->fs_samplers[tc->unit];
   const float *u = ctx->fs_constants;
   unsigned nw = ctx->fs_constants_size / 4, level;
   bool lo_edge[2], hi_edge[2];
   float lo[2], hi[2];

   if (!view || !ss || !view->texture || view->target != PIPE_TEXTURE_2D ||
       ss->unnormalized_coords || ss->max_anisotropy > 1 ||
       ss->min_img_filter != ss->mag_img_filter ||
       (ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
        view->u.tex.first_level != MIN2(view->u.tex.last_level, view->texture->last_level)))
      return texclamp_says(false, "the sampler", 0, 0);
   level = view->u.tex.first_level;
   for (unsigned c = 0; c < 2; c++) {
      unsigned n = c ? u_minify(view->texture->height0, level) :
                       u_minify(view->texture->width0, level);
      bool edge = (c ? ss->wrap_t : ss->wrap_s) == PIPE_TEX_WRAP_CLAMP_TO_EDGE;
      /* (a ten-thousandth of a texel: PPSSPP's half a texel is 1 / n * 0.5
       * in floats) */
      double half = 0.5 / n, tol = 1e-4 / n;

      lo[c] = sgx_uexpr_eval(&tc->lo[c], u, nw);
      hi[c] = sgx_uexpr_eval(&tc->hi[c], u, nw);
      if (sgx_uexpr_eval(&tc->off[c], u, nw) != 0.0f || !(lo[c] <= hi[c]) || !n)
         return texclamp_says(false, "an offset, or lo > hi", sgx_uexpr_eval(&tc->off[c], u, nw),
                              hi[c] - lo[c]);
      lo_edge[c] = edge && lo[c] <= half + tol;
      hi_edge[c] = edge && hi[c] >= 1.0 - half - tol;
   }
   {
      bool need[2] = { !(lo_edge[0] && hi_edge[0]), !(lo_edge[1] && hi_edge[1]) };
      float vlo[2], vhi[2];

      if ((need[0] || need[1]) &&
          !varying_ranges(ctx, info, draws, num_draws, tc, need, vlo, vhi))
         return texclamp_says(false, "the varying not read", need[0], need[1]);
      for (unsigned c = 0; c < 2; c++)
         if (need[c] && ((!lo_edge[c] && vlo[c] < lo[c]) || (!hi_edge[c] && vhi[c] > hi[c])))
            return texclamp_says(false, c ? "y outside" : "x outside", vlo[c], vhi[c]);
   }
   return texclamp_says(true, "x and y", lo_edge[0] * 2 + hi_edge[0], lo_edge[1] * 2 + hi_edge[1]);
}

/* ---- gathering draws into renders (M14) -------------------------------- */

bool
sgx_batch_uses(struct sgx_context *ctx, struct pipe_resource *p)
{
   struct sgx_batch *b = &ctx->batch;

   if (!b->ndraws || !p)
      return false;
   if (b->rt == p || b->zs == p)
      return true;
   for (unsigned i = 0; i < b->ntex; i++)
      if (b->tex[i] == p)
         return true;
   return false;
}

static bool zs_quad(struct sgx_context *ctx, const struct pipe_scissor_state *sc, float d,
                    const struct sgx_frame_state *st, bool flush);
static bool quad(struct sgx_context *ctx, const struct pipe_scissor_state *sc, float d,
                 const struct sgx_frame_state *st, struct sgx_pixel_program *prog,
                 const uint32_t *sa, unsigned nsa, bool flush);

/* the buried programs: retired from the frame (their places free once the
 * renders submitted so far are done), then freed */
static void
bury(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;

   if (!b->ndead_vs && !b->ndead_fs)
      return;
   simple_mtx_lock(&screen->frame_lock);
   for (unsigned i = 0; screen->frame && i < b->ndead_vs; i++)
      sgx_frame_retire_vs(screen->frame, b->dead_vs[i]);
   for (unsigned i = 0; screen->frame && i < b->ndead_fs; i++)
      sgx_frame_retire(screen->frame, &b->dead_fs[i]->prog);
   simple_mtx_unlock(&screen->frame_lock);
   for (unsigned i = 0; i < b->ndead_vs; i++)
      sgx_vs_destroy(b->dead_vs[i]);
   for (unsigned i = 0; i < b->ndead_fs; i++)
      sgx_fs_destroy(b->dead_fs[i]);
   b->ndead_vs = b->ndead_fs = 0;
}

void
sgx_batch_bury_fs(struct sgx_context *ctx, struct sgx_fs *fs)
{
   struct sgx_batch *b = &ctx->batch;
   struct sgx_fs **d;

   if (!fs)
      return;
   if (!(d = realloc(b->dead_fs, (b->ndead_fs + 1) * sizeof(*d)))) {
      sgx_batch_flush(ctx);
      sgx_fs_destroy(fs);       /* its places stay taken */
      return;
   }
   b->dead_fs = d;
   d[b->ndead_fs++] = fs;
   if (!b->ndraws)
      bury(ctx);
}

void
sgx_batch_bury_vs(struct sgx_context *ctx, struct sgx_vs *vs)
{
   struct sgx_batch *b = &ctx->batch;
   struct sgx_vs **d;

   if (!vs)
      return;
   if (!(d = realloc(b->dead_vs, (b->ndead_vs + 1) * sizeof(*d)))) {
      sgx_batch_flush(ctx);
      sgx_vs_destroy(vs);       /* its places stay taken */
      return;
   }
   b->dead_vs = d;
   d[b->ndead_vs++] = vs;
   if (!b->ndraws)
      bury(ctx);
}

static struct { const char *file; int line; unsigned n; } why[16];

/* what a draw found the render out of, when it was made for want of room
 * (SGX_DEBUG=fps: "renders from", M42) */
enum { ROOM_DRAWS, ROOM_HANDLES, ROOM_TEXTURES, ROOM_BYTES, ROOM_N };
static unsigned room_why[ROOM_N];

static bool
no_room(unsigned what)
{
   room_why[what]++;
   return true;
}

/* what kept a draw from being merged into the last one (SGX_DEBUG=fps:
 * "not merged", M42) */
enum { MERGE_PROGRAM, MERGE_TEXTURES, MERGE_FS_SA, MERGE_LAYOUT, MERGE_STATE, MERGE_VS_SA,
       MERGE_VERTICES, MERGE_PRIMS, MERGE_ROOM, MERGE_N };
static const char *const merge_names[MERGE_N] = {
   "programs", "textures", "pixel constants", "layout", "state", "vertex constants",
   "vertices", "primitives", "room",
};
static unsigned merge_why[MERGE_N];

static bool
no_merge(unsigned what)
{
   merge_why[what]++;
   return false;
}

/* SGX_TRACE=1: a thread waits for each render and says how long it took
 * from its kick, and how long since the last one ended (debugging speed) */
#include <pthread.h>
static struct { struct sgx_fence *f; int64_t kick; } trace_q[64];
static unsigned trace_head, trace_tail;
static pthread_mutex_t trace_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t trace_cond = PTHREAD_COND_INITIALIZER;

static void *
trace_thread(void *arg)
{
   int64_t last_done = 0;

   for (;;) {
      struct sgx_fence *f;
      int64_t kick, done;

      pthread_mutex_lock(&trace_lock);
      while (trace_head == trace_tail)
         pthread_cond_wait(&trace_cond, &trace_lock);
      f = trace_q[trace_tail % 64].f;
      kick = trace_q[trace_tail % 64].kick;
      trace_tail++;
      pthread_mutex_unlock(&trace_lock);
      sgx_fence_wait(f, OS_TIMEOUT_INFINITE);
      done = os_time_get_nano();
      sgx_trace_mark("(render done)");
      mesa_logi("sgx: trace: render done %.1f ms after its kick, %.1f ms after the last; "
                "kicked %.1f ms after the last ended", (done - kick) / 1e6,
                last_done ? (done - last_done) / 1e6 : 0, last_done ? (kick - last_done) / 1e6 : 0);
      last_done = done;
      sgx_fence_reference(&f, NULL);
   }
   return NULL;
}

static void
trace_kick(struct sgx_fence *fence)
{
   static int on = -1;
   static pthread_t thread;

   if (on < 0) {
      on = getenv("SGX_TRACE") && atoi(getenv("SGX_TRACE"));
      if (on)
         pthread_create(&thread, NULL, trace_thread, NULL);
   }
   if (!on)
      return;
   pthread_mutex_lock(&trace_lock);
   if (trace_head - trace_tail < 64) {
      trace_q[trace_head % 64].f = NULL;
      sgx_fence_reference(&trace_q[trace_head % 64].f, fence);
      trace_q[trace_head % 64].kick = os_time_get_nano();
      trace_head++;
      pthread_cond_signal(&trace_cond);
   }
   pthread_mutex_unlock(&trace_lock);
}

/* the renders since the last call, by where they were flushed from */
void
sgx_batch_why(struct sgx_context *ctx)
{
   char s[512];
   unsigned n = 0;

   s[0] = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(why) && why[i].file; i++) {
      n += snprintf(s + n, sizeof(s) - MIN2(n, sizeof(s)), " %s:%d %u",
                    strrchr(why[i].file, '/') ? strrchr(why[i].file, '/') + 1 : why[i].file,
                    why[i].line, why[i].n);
      why[i].n = 0;
   }
   if (room_why[ROOM_DRAWS] + room_why[ROOM_HANDLES] + room_why[ROOM_TEXTURES] + room_why[ROOM_BYTES])
      snprintf(s + n, sizeof(s) - MIN2(n, sizeof(s)),
               " (no room for: draws %u, buffers %u, textures %u, bytes %u)",
               room_why[ROOM_DRAWS], room_why[ROOM_HANDLES], room_why[ROOM_TEXTURES],
               room_why[ROOM_BYTES]);
   memset(room_why, 0, sizeof(room_why));
   mesa_logi("sgx:  renders from%s", s);
   n = 0;
   s[0] = 0;
   for (unsigned i = 0; i < MERGE_N; i++) {
      if (merge_why[i])
         n += snprintf(s + n, sizeof(s) - MIN2(n, sizeof(s)), "%s %s %u", n ? "," : "",
                       merge_names[i], merge_why[i]);
      merge_why[i] = 0;
   }
   if (n)
      mesa_logi("sgx:  draws not merged, for their:%s", s);
}

void
sgx_batch_flush_at(struct sgx_context *ctx, const char *file, int line)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   struct sgx_frame_draw *d = b->fdraw;
   struct sgx_resource *zs = b->zs ? sgx_resource(b->zs) : NULL;
   struct sgx_zls *zt = zs ? sgx_resource_zls(zs, b->zs_level, b->zs_layer) : NULL;
   struct sgx_frame_zls zls = { 0 };
   struct sgx_bo *vis = NULL;
   struct sgx_fence *fence;
   int ret = -ENOMEM;

   if (!b->ndraws) {
      /* a depth clear no draw came after: the depth buffer's own, noted
       * for the next render of it or a map (M43: a level cleared, then
       * the framebuffer changed to the next -- the clear was lost) */
      if (b->zs_cleared && ctx->fb.zsbuf.texture) {
         struct sgx_zls *z = sgx_resource_zls(sgx_resource(ctx->fb.zsbuf.texture),
                                              ctx->fb.zsbuf.level, ctx->fb.zsbuf.first_layer);

         if (z) {
            z->cleared = true;
            z->clear = b->depth_clear;
         }
         b->zs_cleared = false;
      }
      b->blit = false;
      bury(ctx);
      return;
   }
   /* the depth buffer's tiles in memory (M24): stored at the render's end
    * when a draw (or a clear's quad) writes depth, loaded at its start when
    * there is something there, no clear came first and a draw reads or
    * writes depth.  SGX_ZLS=0: never (depth lives in the tiles only) */
   if (zt && b->zs->width0 && debug_get_bool_option("SGX_ZLS", true)) {
      unsigned zw = u_minify(b->zs->width0, b->zs_level), zh = u_minify(b->zs->height0, b->zs_level);
      bool store, load;

      /* a clear no draw used is only noted: the next render starts from
       * it instead of loading */
      if (zt->cleared && !b->zs_cleared) {
         b->zs_cleared = true;
         b->depth_clear = zt->clear;
      }
      zt->cleared = false;
      store = b->zs_written;
      load = zt->valid && !b->zs_cleared && (store || b->zs_read);
      if (b->zs_cleared && !store) {
         zt->cleared = true;
         zt->clear = b->depth_clear;
      }

      /* (the level's own, M43) */
      if ((load || store) && !zt->bo) {
         zt->bo = sgx_bo_create(&screen->dev,
                                sgx_frame_zls_size(zw, zh, sgx_zls_format(b->zs->format)), 0, 0);
         zt->valid = false;
         load = false;
      }
      if ((load || store) && zt->bo) {
         zls.bo = zt->bo;
         zls.w = zw;
         zls.load = load;
         zls.store = store;
         zls.stencil = util_format_has_stencil(util_format_description(b->zs->format));
         zls.format = sgx_zls_format(b->zs->format);
      }
   }
   /* a render that starts from a clear stores only the tiles it draws in:
    * a quad that draws nothing (depth NEVER) over the target puts every
    * tile in it, all stored at the clear's depth */
   if (zls.store && !zls.load) {
      const struct sgx_frame_state never = { .depth_func = PIPE_FUNC_NEVER };

      zs_quad(ctx, NULL, 0.5f, &never, false);
   }
   for (unsigned i = 0; i < b->ndraws; i++) {
      const struct sgx_batch_draw *bd = &b->draw[i];

      d[i] = (struct sgx_frame_draw){
         .l = bd->l, .nverts = bd->nverts,
         .prog = bd->compiled ? &bd->prog : NULL, .sa = b->sa + bd->sa, .st = bd->st,
         .vs = bd->vs, .vs_sa = b->sa + bd->vs_sa,
         .base = bd->base, .stride = bd->stride, .count = bd->count,
         .indices = bd->nidx ? b->idx + bd->idx : NULL, .idx_va = bd->idx_va,
      };
      if (!bd->vs)
         d[i].verts = b->verts + bd->first;
      else if (bd->repacked)
         d[i].vdata_va = bd->vdata_va;
   }
   /* the buffers to list: the textures', the buffers', the vertex chunks'
    * (M42) */
   for (unsigned i = 0; i < b->nbos; i++)
      b->handles[b->ntex + i] = b->bos[i]->handle;
   for (unsigned i = 0; i < b->nvchunks; i++)
      b->handles[b->ntex + b->nbos + i] = b->vchunk[i]->handle;
   /* an occlusion query's draws among them (M37): a visibility buffer of
    * the render's, zeroed, for the query to read */
   if (b->counted && ctx->query && (vis = sgx_bo_cache_get(&screen->dev, SGX_VIS_SIZE)))
      memset(vis->map, 0, SGX_VIS_SIZE);
   if ((fence = sgx_fence_create(&screen->dev, false))) {
      simple_mtx_lock(&screen->frame_lock);
      const struct sgx_frame_target t = { sgx_resource(b->rt), b->rt_level, b->rt_layer,
                                          b->w, b->h };

      ret = sgx_frame_render(screen->frame, &t, d, b->ndraws, b->handles,
                             b->ntex + b->nbos + b->nvchunks, b->depth_clear,
                             zls.bo ? &zls : NULL, vis, fence);
      simple_mtx_unlock(&screen->frame_lock);
   }
   if (vis && !ret) {
      sgx_bo_set_busy(vis, fence);
      sgx_query_add(ctx->query, vis);
   } else {
      sgx_bo_destroy(vis);
   }
   b->counted = false;
   if (!ret && ctx->debug_fps) {
      unsigned i;

      for (i = 0; i < ARRAY_SIZE(why) - 1 && why[i].file &&
                  (why[i].line != line || strcmp(why[i].file, file)); i++)
         ;
      why[i].file = file;
      why[i].line = line;
      why[i].n++;
   }
   /* SGX_DEBUG=fps,sync: each render waited for, its time on the GPU said */
   if (!ret && ctx->debug_sync) {
      int64_t t0 = os_time_get_nano();

      sgx_fence_wait(fence, OS_TIMEOUT_INFINITE);
      ctx->stat_gpu += os_time_get_nano() - t0;
      /* (M46: what it drew into, and what made it) */
      if (!ctx->debug_fps)
         mesa_logi("sgx: a render of %u draws: %.2f ms on the GPU -- %ux%u %s%s%s%s, from %s:%d",
                   b->ndraws, (os_time_get_nano() - t0) / 1e6, b->w, b->h,
                   util_format_short_name(b->rt->format), zls.load ? ", depth loaded" : "",
                   zls.store ? ", depth stored" : "", b->blit ? ", u_blitter's" : "", file, line);
   }
   if (!ret) {
      sgx_trace_mark("kicked");
      trace_kick(fence);
   }
   if (!ret) {
      ctx->stat_renders++;
      sgx_fence_reference(&ctx->last, fence);
      sgx_resource(b->rt)->seq++;
      sgx_resource(b->rt)->gpu_written = true;
      /* (M45: a target's buffer from the cache goes back to it busy, as a
       * texture's does) */
      sgx_bo_set_busy(sgx_resource(b->rt)->bo, ctx->last);
      if (zls.store) {
         zt->valid = true;
         zs->seq++;           /* (a depth texture's copy made again, M37) */
      }
   } else {
      mesa_logw("sgx: a render of %u draws failed (%d)", b->ndraws, ret);
   }
   sgx_fence_reference(&fence, NULL);
   pipe_resource_reference(&b->rt, NULL);
   pipe_resource_reference(&b->zs, NULL);
   b->zs_cleared = b->zs_read = b->zs_written = false;
   b->blit = false;
   for (unsigned i = 0; i < b->ntex; i++) {
      pipe_resource_reference(&b->tex[i], NULL);
      if (!ret)
         sgx_bo_set_busy(b->tex_bo[i], ctx->last);
      sgx_bo_destroy(b->tex_bo[i]);
      b->tex_bo[i] = NULL;
   }
   /* (the kernel keeps the buffers for the render) */
   for (unsigned i = 0; i < b->nbos; i++) {
      if (!ret)
         sgx_bo_set_busy(b->bos[i], ctx->last);
      sgx_bo_destroy(b->bos[i]);
   }
   /* the vertex chunks back to the cache, busy with the render (a stream
    * written for a draw not added yet keeps its chunk: sgx_vtx.vchunk) */
   for (unsigned i = 0; i < b->nvchunks; i++) {
      if (!ret)
         sgx_bo_set_busy(b->vchunk[i], ctx->last);
      sgx_bo_destroy(b->vchunk[i]);
   }
   b->nvchunks = b->vat = 0;
   b->ndraws = b->ntex = b->nbos = b->nfloats = b->nbytes = b->nsa = b->nidx = 0;
   b->tex_bytes = 0;
   b->seq++;
   bury(ctx);
}

static bool
grow(void **p, unsigned *max, unsigned want, unsigned size)
{
   unsigned n;
   void *q;

   if (want <= *max)
      return true;
   n = MAX2(want, *max * 2);
   if (!(q = realloc(*p, (size_t)n * size)))
      return false;
   *p = q;
   *max = n;
   return true;
}

/* Where a draw's pixels may go: its viewport (a vertex shader's draw; the
 * draw module clips to it itself), the scissor, the target.  The TA clips
 * to a guard band 1.5 times its viewport -- exactly, found drawing past
 * the edges of viewports of all sizes -- so it gets that rectangle shrunk
 * 1.5 times, and the vertices x' = a x + b w (ab: a, b for x, then y) to
 * land where they did through the draw's viewport (t, s).  false when
 * nothing is left. */
static bool
clip_to(struct sgx_context *ctx, bool vs, struct sgx_frame_state *st, float ab[4])
{
   float lo[2] = { 0, 0 }, hi[2] = { ctx->fb.width, ctx->fb.height }, t[2], s[2];

   for (unsigned i = 0; i < 2; i++) {
      if (vs) {
         t[i] = ctx->viewport.translate[i];
         s[i] = ctx->viewport.scale[i];
         lo[i] = MAX2(lo[i], t[i] - fabsf(s[i]));
         hi[i] = MIN2(hi[i], t[i] + fabsf(s[i]));
      } else {
         /* the draw module's vertices: over the target's whole viewport */
         t[i] = s[i] = hi[i] / 2;
      }
   }
   if (ctx->rast && ctx->rast->scissor) {
      lo[0] = MAX2(lo[0], ctx->scissor.minx);
      hi[0] = MIN2(hi[0], ctx->scissor.maxx);
      lo[1] = MAX2(lo[1], ctx->scissor.miny);
      hi[1] = MIN2(hi[1], ctx->scissor.maxy);
   }
   /* SGX_CLIP_TINY=1 (M46, a measurement): every draw clipped to 8 x 8
    * pixels -- its vertices all shaded and clipped as before, next to no
    * pixels: what a render's vertex side and fixed cost are */
   {
      static int tiny = -1;

      if (tiny < 0)
         tiny = debug_get_bool_option("SGX_CLIP_TINY", false);
      if (tiny) {
         hi[0] = MIN2(hi[0], lo[0] + 8);
         hi[1] = MIN2(hi[1], lo[1] + 8);
      }
   }
   if (!(lo[0] < hi[0] && lo[1] < hi[1]))
      return false;
   for (unsigned i = 0; i < 2; i++) {
      float c = (lo[i] + hi[i]) / 2, h = (hi[i] - lo[i]) / 3;

      st->translate[i] = c;
      st->scale[i] = h;
      ab[2 * i] = s[i] / h;
      ab[2 * i + 1] = (t[i] - c) / h;
   }
   /* depth as the viewport has it; the draw module's z through 0.5 z + 0.5 */
   st->translate[2] = vs ? ctx->viewport.translate[2] : 0.5f;
   st->scale[2] = vs ? ctx->viewport.scale[2] : 0.5f;
   st->viewport = true;
   return true;
}

/* the framebuffer's colour target as the frame takes it: its level and
 * face (M29) */
static bool
fb_target(struct sgx_context *ctx, struct sgx_frame_target *t)
{
   struct pipe_surface *surf = &ctx->fb.cbufs[0];
   struct pipe_resource *zs = ctx->fb.zsbuf.texture;

   if (ctx->fb.nr_cbufs >= 1 && surf->texture) {
      *t = (struct sgx_frame_target){ sgx_resource(surf->texture), surf->level,
                                      surf->first_layer, ctx->fb.width, ctx->fb.height };
      return true;
   }
   /* depth and stencil alone (a shadow map, M35): the render still ends
    * its tiles' colour somewhere -- a target of the depth buffer's size
    * nobody reads */
   if (!zs)
      return false;
   if (!ctx->no_colour || ctx->no_colour->width0 != zs->width0 ||
       ctx->no_colour->height0 != zs->height0) {
      const struct pipe_resource templ = {
         .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM,
         .width0 = zs->width0, .height0 = zs->height0, .depth0 = 1, .array_size = 1,
         .bind = PIPE_BIND_RENDER_TARGET,
      };

      sgx_batch_flush(ctx);
      pipe_resource_reference(&ctx->no_colour, NULL);
      ctx->no_colour = ctx->base.screen->resource_create(ctx->base.screen, &templ);
      if (!ctx->no_colour)
         return false;
   }
   *t = (struct sgx_frame_target){ sgx_resource(ctx->no_colour), 0, 0, ctx->fb.width,
                                   ctx->fb.height };
   return true;
}

/* whether the gathered draws go elsewhere than t */
static bool
batch_elsewhere(const struct sgx_batch *b, const struct sgx_frame_target *t)
{
   return b->ndraws && (b->rt != &t->res->base || b->rt_level != t->level ||
                        b->rt_layer != t->layer || b->w != t->w || b->h != t->h);
}

/* the gathered render's target and depth buffer, at its first draw */
static void
batch_start(struct sgx_context *ctx, const struct sgx_frame_target *t)
{
   struct sgx_batch *b = &ctx->batch;

   pipe_resource_reference(&b->rt, &t->res->base);
   b->rt_level = t->level;
   b->rt_layer = t->layer;
   b->w = t->w;
   b->h = t->h;
   pipe_resource_reference(&b->zs, ctx->fb.zsbuf.texture);
   b->zs_level = ctx->fb.zsbuf.level;
   b->zs_layer = ctx->fb.zsbuf.first_layer;
}

/* the vertices and indices gathered, in bytes (SGX_FRAME_MAX_BYTES) */
static unsigned
batch_bytes(const struct sgx_batch *b)
{
   return b->nfloats * sizeof(float) + b->nbytes + 2 * b->nidx;
}

/* The memory a texture holds, its content and the sampler's copy.  A
 * render's textures stay referenced until it is made, so past
 * SGX_BATCH_TEX_BYTES of them it goes first: a program making, drawing
 * with and deleting textures (piglit's streaming-texture-leak: 5000 of 4
 * MiB) kept them all for one render, and the kernel's pages ran out (M35).
 * Only what the render alone keeps counts (M42): SuperTux 0.7.0's menu
 * samples ~100 MiB of textures it keeps a frame, three renders when they
 * all counted. */
#define SGX_BATCH_TEX_BYTES (48u << 20)

/* the render's entry for texture p as it is sampled now -- its copy then
 * -- or b->ntex */
static unsigned
tex_entry(const struct sgx_batch *b, struct pipe_resource *p)
{
   unsigned k;

   for (k = 0; k < b->ntex && (b->tex[k] != p || b->tex_bo[k] != sgx_resource(p)->sampled); k++)
      ;
   return k;
}

static uint64_t
tex_bytes(struct pipe_resource *p)
{
   struct sgx_resource *r = sgx_resource(p);

   return (r->bo ? r->bo->size : 0) + (r->tw ? r->tw->size : 0);
}

/* the memory of the render's textures that only the render keeps: those
 * deleted since (its reference the last) and copies an upload replaced */
static uint64_t
dead_tex_bytes(const struct sgx_batch *b)
{
   uint64_t n = 0;

   for (unsigned k = 0; k < b->ntex; k++) {
      if (p_atomic_read(&b->tex[k]->reference.count) == 1)
         n += tex_bytes(b->tex[k]);
      else if (b->tex_bo[k] != sgx_resource(b->tex[k])->sampled)
         n += b->tex_bo[k]->size;
   }
   return n;
}

/* whether these textures fit in the render with the ones it has (one
 * draw's alone always do, and a draw adding none) */
static bool
tex_room(struct sgx_context *ctx, struct pipe_resource **tex, unsigned ntex)
{
   struct sgx_batch *b = &ctx->batch;
   uint64_t n = b->tex_bytes;

   for (unsigned i = 0; i < ntex; i++)
      if (tex_entry(b, tex[i]) == b->ntex)
         n += tex_bytes(tex[i]);
   return !b->ndraws || n == b->tex_bytes || n <= SGX_BATCH_TEX_BYTES ||
          dead_tex_bytes(b) <= SGX_BATCH_TEX_BYTES;
}

/* how many more buffers the render would list for the kernel with these
 * textures and buffers' GPU copies (M26) besides its own */
static unsigned
more_handles(struct sgx_context *ctx, struct pipe_resource **tex, unsigned ntex,
             struct sgx_bo **bos, unsigned nbos)
{
   struct sgx_batch *b = &ctx->batch;
   unsigned n = 0;

   for (unsigned i = 0; i < ntex; i++)
      n += tex_entry(b, tex[i]) == b->ntex;
   for (unsigned i = 0; i < nbos; i++)
      n += bos[i]->batch_ctx != ctx || bos[i]->batch_seq != b->seq;
   return n;
}

/* the textures and buffers' GPU copies listed for the render, referenced
 * (more_handles() said there is room) */
static void
add_handles(struct sgx_context *ctx, struct pipe_resource **tex, unsigned ntex,
            struct sgx_bo **bos, unsigned nbos)
{
   struct sgx_batch *b = &ctx->batch;

   for (unsigned i = 0; i < ntex; i++) {
      struct sgx_bo *bo = sgx_resource(tex[i])->sampled;

      if (tex_entry(b, tex[i]) == b->ntex) {
         b->tex_bytes += tex_bytes(tex[i]);
         pipe_resource_reference(&b->tex[b->ntex], tex[i]);
         sgx_bo_ref(bo);
         /* (stamped: sgx_batch_reads() says the copy is the render's) */
         bo->batch_ctx = ctx;
         bo->batch_seq = b->seq;
         b->tex_bo[b->ntex] = bo;
         b->handles[b->ntex++] = bo->handle;
      }
   }
   for (unsigned i = 0; i < nbos; i++) {
      if (bos[i]->batch_ctx == ctx && bos[i]->batch_seq == b->seq)
         continue;
      sgx_bo_ref(bos[i]);
      bos[i]->batch_ctx = ctx;
      bos[i]->batch_seq = b->seq;
      b->bos[b->nbos++] = bos[i];
   }
}

/* what a draw does to the depth buffer's tiles, noted for the render */
static void
note_zs(struct sgx_context *ctx, const struct sgx_frame_state *st)
{
   struct sgx_batch *b = &ctx->batch;

   /* (and an occlusion query's draw: the render counts, M37) */
   b->counted |= st->count;
   if (!ctx->fb.zsbuf.texture)
      return;
   b->zs_written |= st->depth_write || (st->stencil_on && (st->stencil & 0xff));
   b->zs_read |= (st->depth_func != PIPE_FUNC_ALWAYS && st->depth_func != PIPE_FUNC_NEVER) ||
                 st->stencil_on;
}

/* ---- a vertex shader's stream straight into GPU memory (M42) -----------
 *
 * SDL's sprites are the CPU's stream: their vertices went into a buffer of
 * the context's, then the batch's, then the render's memory -- three copies
 * of every vertex, a sixth of SuperTux's CPU in its menu's heavy scene
 * (memcpy-who).  gpu_vs_draw now writes the stream once, into the batch's
 * vertex chunks (GPU memory from the buffer cache), and the render reads it
 * there. */

/* the batch's vertex chunks no render took (a flush of no draws) */
static void
drop_vchunks(struct sgx_batch *b)
{
   for (unsigned i = 0; i < b->nvchunks; i++)
      sgx_bo_destroy(b->vchunk[i]);
   b->nvchunks = b->vat = 0;
}

/* Room for n bytes of the stream after the batch's vertices (a new chunk
 * when the last has none): the CPU's address to write it at, noted in
 * ctx->vtx with its chunk referenced -- a flush before the draw is added
 * hands that chunk to the render, and vtx_commit() copies the stream on.
 * Right after them, dword aligned only: a draw merged into the last one
 * needs its vertices to follow the last one's (aligned to 16, SDL's 120
 * bytes a quad left a gap and nothing merged) */
static uint8_t *
vtx_reserve(struct sgx_context *ctx, unsigned n)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   struct sgx_vtx *v = &ctx->vtx;
   struct sgx_bo *bo = b->nvchunks ? b->vchunk[b->nvchunks - 1] : NULL;
   uint32_t at = align(b->vat, 4);

   if (!bo || at + n > bo->size) {
      if (b->nvchunks == SGX_BATCH_VCHUNKS ||
          b->ntex + b->nbos + b->nvchunks >= SGX_FRAME_MAX_HANDLES) {
         sgx_batch_flush(ctx);
         drop_vchunks(b);
      }
      if (!(bo = sgx_bo_cache_get(&screen->dev, MAX2(n, SGX_BATCH_VCHUNK))))
         return NULL;
      b->vchunk[b->nvchunks++] = bo;
      at = 0;
   }
   sgx_bo_ref(bo);
   sgx_bo_destroy(v->vchunk);
   v->vchunk = bo;
   v->vdata = bo->map + at;
   v->vdata_va = bo->va + at;
   v->vseq = b->seq;
   return v->vdata;
}

/* The n bytes written at ctx->vtx's room made the batch's: their address
 * for the GPU (0: no room).  Written for a batch flushed since, they are
 * copied into this one's chunks first (once a render, at most). */
static uint32_t
vtx_commit(struct sgx_context *ctx, unsigned n)
{
   struct sgx_batch *b = &ctx->batch;
   struct sgx_vtx *v = &ctx->vtx;

   if (!v->vchunk)
      return 0;
   if (v->vseq != b->seq || !b->nvchunks || b->vchunk[b->nvchunks - 1] != v->vchunk) {
      struct sgx_bo *old = v->vchunk;
      const uint8_t *src = v->vdata;
      uint8_t *dst;

      sgx_bo_ref(old);
      dst = vtx_reserve(ctx, n);
      if (dst)
         memcpy(dst, src, n);
      sgx_bo_destroy(old);
      if (!dst)
         return 0;
   }
   b->vat = v->vdata_va - v->vchunk->va + n;
   b->nbytes += n;
   return v->vdata_va;
}

/* A vertex shader's draw (ctx->vtx) added to the last one gathered when
 * that has the same state exactly -- the same programs, uniforms (its
 * constant attributes among them), textures, layout and ISP state: SDL
 * draws a tile a draw, a frame's thousand of them alike (M25) -- and its
 * vertices follow on from the last one's: true if it was. */
static bool
merge_vs_draw(struct sgx_context *ctx, struct sgx_vs *vs, const struct sgx_fs *fs,
              const uint32_t *sa, unsigned nsa, const struct sgx_frame_state *st)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   struct sgx_vtx *v = &ctx->vtx;
   unsigned nvsa = vs->nuniforms + vs->nubuf, at = 0;
   unsigned nbytes = v->repacked ? v->nverts * v->stride : 0, nidx = v->indexed ? v->count : 0;
   struct sgx_batch_draw *p;
   bool found = false;

   if (!b->ndraws)
      return false;
   p = &b->draw[b->ndraws - 1];
   if (p->vs != vs || p->compiled != (fs != NULL) || p->repacked != v->repacked ||
       p->stride != v->stride ||
       (fs && (p->prog.code_va != fs->prog.code_va || p->prog.pds_va != fs->prog.pds_va)))
      return no_merge(MERGE_PROGRAM);
   if (fs && !sgx_words_equal(b->sa + p->sa, sa, nsa)) {
      unsigned t0 = fs->sampler_sa, t1 = fs->sampler_sa + 4 * fs->nsamplers;

      /* (only the textures' words: another texture) */
      return no_merge(fs->nsamplers && t1 <= nsa && sgx_words_equal(b->sa + p->sa, sa, t0) &&
                      sgx_words_equal(b->sa + p->sa + t1, sa + t1, nsa - t1) ?
                      MERGE_TEXTURES : MERGE_FS_SA);
   }
   if (p->l.nvaryings != ctx->layout.nvaryings || p->l.f32 != ctx->layout.f32 ||
       p->l.colour != ctx->layout.colour || p->l.ncolours != ctx->layout.ncolours)
      return no_merge(MERGE_LAYOUT);
   if (!sgx_frame_state_equal(&p->st, st))
      return no_merge(MERGE_STATE);
   if (p->vs_sa + nvsa > b->nsa || !sgx_words_equal(b->sa + p->vs_sa, ctx->vs_sa, nvsa))
      return no_merge(MERGE_VS_SA);

   /* where its vertex 0 is among the last draw's vertices: right after
    * them (the CPU's stream), or where its attributes' addresses say --
    * the same number of vertices on for each */
   if (v->repacked) {
      if (v->vseq != b->seq || p->vdata_va + p->nverts * p->stride != v->vdata_va)
         return no_merge(MERGE_VERTICES);
      at = p->nverts;
   } else {
      for (unsigned a = 0; a < vs->nattrs; a++) {
         uint32_t d = v->base[a] - p->base[a];

         if (SGX_ATTR_KIND(vs->attr[a]) == SGX_ATTR_CONST)
            continue;
         if (!found) {
            if (!v->stride || d % v->stride)
               return no_merge(MERGE_VERTICES);
            at = d / v->stride;
            found = true;
         } else if (d != at * v->stride) {
            return no_merge(MERGE_VERTICES);
         }
      }
   }
   /* and its triangles: a list on from the last draw's, or indices after
    * its indices (not those in a buffer, M46) */
   if (v->idx_va || p->idx_va)
      return no_merge(MERGE_PRIMS);
   if (!v->indexed && !p->nidx) {
      if (at != p->count || p->count + v->count > sgx_frame_list_max(screen->frame))
         return no_merge(MERGE_PRIMS);
   } else if (v->indexed && p->nidx) {
      if (p->idx + p->nidx != b->nidx || at + v->max_index > 0xffff)
         return no_merge(MERGE_PRIMS);
   } else {
      return no_merge(MERGE_PRIMS);
   }
   if (batch_bytes(b) + nbytes + 2 * nidx > SGX_FRAME_MAX_BYTES ||
       b->ntex + b->nbos + b->nvchunks + more_handles(ctx, NULL, 0, v->bos, v->nbos) >
          SGX_FRAME_MAX_HANDLES ||
       !grow((void **)&b->idx, &b->maxidx, b->nidx + nidx, sizeof(uint16_t)))
      return no_merge(MERGE_ROOM);

   add_handles(ctx, NULL, 0, v->bos, v->nbos);
   for (unsigned i = 0; i < nidx; i++)
      b->idx[b->nidx + i] = ctx->indices[i] + at;
   p->nidx += nidx;
   b->nidx += nidx;
   p->max_index = MAX2(p->max_index, at + v->max_index);
   /* (right after the last draw's in its chunk: nothing to copy) */
   if (nbytes)
      vtx_commit(ctx, nbytes);
   p->nverts += v->repacked ? v->nverts : 0;
   p->count += v->count;
   return true;
}

/* A vertex shader's draw (ctx->vtx) into the gathered render: merged into
 * the last draw, or a draw of its own */
static void
add_vs_draw(struct sgx_context *ctx, struct sgx_vs *vs, const struct sgx_fs *fs,
            const uint32_t *sa, unsigned nsa, struct pipe_resource **tex,
            const struct sgx_frame_target *t, const struct sgx_frame_state *st)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   struct sgx_vtx *v = &ctx->vtx;
   unsigned nvsa = vs->nuniforms + vs->nubuf, nidx = v->indexed && !v->idx_va ? v->count : 0;
   unsigned nbytes = v->repacked ? v->nverts * v->stride : 0, ntex = fs ? fs->nsamplers : 0;
   uint32_t vdata_va = 0;
   struct sgx_batch_draw *bd;

   if (merge_vs_draw(ctx, vs, fs, sa, nsa, st)) {
      sgx_stat_merged++;
      return;
   }
   /* room in this render: a draw, its vertices, indices, textures and
    * buffers */
   if ((b->ndraws == sgx_frame_max_draws(screen->frame) && no_room(ROOM_DRAWS)) ||
       (b->ntex + b->nbos + b->nvchunks + 1 + more_handles(ctx, tex, ntex, v->bos, v->nbos) >
           SGX_FRAME_MAX_HANDLES && no_room(ROOM_HANDLES)) ||
       (!tex_room(ctx, tex, ntex) && no_room(ROOM_TEXTURES)) ||
       (batch_bytes(b) + nbytes + 2 * nidx > SGX_FRAME_MAX_BYTES && no_room(ROOM_BYTES))) {
      sgx_batch_flush(ctx);
      if (nbytes + 2 * nidx > SGX_FRAME_MAX_BYTES ||
          more_handles(ctx, tex, ntex, v->bos, v->nbos) > SGX_FRAME_MAX_HANDLES) {
         mesa_logw_once("sgx: a draw larger than a render takes: dropped");
         return;
      }
   }
   if (!grow((void **)&b->sa, &b->maxsa, b->nsa + nsa + nvsa, sizeof(uint32_t)) ||
       !grow((void **)&b->idx, &b->maxidx, b->nidx + nidx, sizeof(uint16_t)))
      return;
   /* the stream where gpu_vs_draw wrote it (copied on if a flush came
    * between: before the render's start below) */
   if (nbytes && !(vdata_va = vtx_commit(ctx, nbytes))) {
      mesa_logw_once("sgx: no memory for a draw's vertices: dropped");
      return;
   }
   if (!b->ndraws)
      batch_start(ctx, t);
   /* from now on sampled linear: decided before any draw samples it */
   t->res->gpu_written = true;
   add_handles(ctx, tex, ntex, v->bos, v->nbos);
   note_zs(ctx, st);

   bd = &b->draw[b->ndraws++];
   bd->l = ctx->layout;
   bd->vdata_va = vdata_va;
   bd->nverts = v->repacked ? v->nverts : 0;
   bd->compiled = fs != NULL;
   if (fs)
      bd->prog = fs->prog;
   bd->sa = b->nsa;
   bd->st = *st;
   bd->vs = vs;
   bd->vs_sa = b->nsa + nsa;
   bd->idx = b->nidx;
   bd->nidx = nidx;
   bd->idx_va = v->idx_va;
   memcpy(bd->base, v->base, sizeof(bd->base));
   bd->stride = v->stride;
   bd->count = v->count;
   bd->max_index = v->max_index;
   bd->repacked = v->repacked;
   memcpy(b->sa + b->nsa, sa, nsa * sizeof(uint32_t));
   memcpy(b->sa + b->nsa + nsa, ctx->vs_sa, nvsa * sizeof(uint32_t));
   memcpy(b->idx + b->nidx, ctx->indices, nidx * sizeof(uint16_t));
   b->nsa += nsa + nvsa;
   b->nidx += nidx;
}

/* One draw added to the gathered render: the draw module's triangles
 * (ctx->verts, ctx->nverts), in pieces when they are more than one draw of
 * a render takes -- or, with ctx->gpu_vs, a vertex shader's (ctx->vtx) */
/* (M43) A stage's uniform buffers (ARB_uniform_buffer_object): each one
 * the program reads made the GPU's (its copy, M26), its address less 4 in
 * the program's sa word for it, the buffer added to bos (once).  False if
 * one is not there: the draw goes without. */
static bool
ubo_words(struct sgx_context *ctx, unsigned stage, uint16_t mask, const uint8_t *ubo_sa,
          uint32_t *sa, struct sgx_bo **bos, unsigned *nbos)
{
   u_foreach_bit(k, mask) {
      const struct pipe_constant_buffer *u = &ctx->ubo[stage][k];
      struct sgx_bo *bo;
      unsigned i;

      if (!u->buffer || !(bo = sgx_buffer_bo(ctx, sgx_resource(u->buffer), u->buffer_offset,
                                             u->buffer_offset + u->buffer_size)))
         return false;
      sa[ubo_sa[k]] = bo->va + u->buffer_offset - 4;
      for (i = 0; i < *nbos && bos[i] != bo; i++)
         ;
      if (i == *nbos)
         bos[(*nbos)++] = bo;
   }
   return true;
}

/* (M46) Whether a draw is opaque to the ISP: a compiled pixel program
 * that reads nothing of what the tile holds -- not blended, every channel
 * written, no logic op, no discard (M19's keeps the tile's colour), no
 * framebuffer fetch.  The ISP then removes what is hidden and shades each
 * pixel once, where a translucent draw is shaded wherever it covers.
 * SGX_OPAQUE=0: every draw translucent, as before. */
static bool
opaque_draw(const struct sgx_context *ctx, const struct sgx_fs *fs)
{
   static int on = -1;
   const struct sgx_shader *sh = ctx->fs;

   if (on < 0)
      on = debug_get_bool_option("SGX_OPAQUE", true);
   if (!on || !fs || !sh || !sh->nir)
      return false;
   if (fs->blend.enable || fs->blend.colormask != 0xf || fs->blend.logicop ||
       fs->blend.rt_srgb || fs->blend.rt_intensity)
      return false;
   return !sh->nir->info.fs.uses_discard && !sh->nir->info.fs.uses_fbfetch_output;
}

static void
submit(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   struct pipe_surface *surf = &ctx->fb.cbufs[0];
   struct sgx_resource *rt = surf->texture ? sgx_resource(surf->texture) : NULL;
   struct sgx_fs *fs = ctx->draw_fs;
   /* (sa's 128 words, then those of the uniforms in memory, M32) */
   uint32_t sa[128 + SGX_UBUF_MAX];
   struct pipe_resource *tex[SGX_FS_MAX_SAMPLERS];
   struct sgx_vs *vs = ctx->gpu_vs;
   unsigned vf = sgx_frame_vertex_floats(&ctx->layout);
   unsigned nsa = fs ? fs->prog.nsa + fs->prog.nubuf : 0;
   unsigned max, done = 0, npass = 1;
   uint32_t face_stencil[2];
   struct sgx_bo *fs_bos[SGX_FRAME_MAX_UBOS];
   unsigned nfs_bos = 0;
   bool two_sided = false;
   struct sgx_frame_state pass[2];
   struct sgx_frame_target target;
   float ab[4];
   struct sgx_frame_state st = {
      .depth_func = ctx->dsa && ctx->dsa->depth_enabled ? ctx->dsa->depth_func : PIPE_FUNC_ALWAYS,
      .depth_write = ctx->dsa && ctx->dsa->depth_enabled && ctx->dsa->depth_writemask,
      /* an occlusion query's samples (M37) */
      .count = ctx->query && !ctx->queries_off,
   };

   /* the stencil test (M23): ISP state B -- compare in 27:25 (as the depth
    * compare, gallium's order), the ops on stencil fail, depth fail and
    * pass in 24:22, 21:19, 18:16, the compare mask in 15:8 and the write
    * mask in 7:0 -- the reference in ISP state A's low byte */
   if (ctx->dsa && ctx->dsa->stencil[0].enabled && ctx->fb.zsbuf.texture &&
       util_format_has_stencil(util_format_description(ctx->fb.zsbuf.texture->format))) {
      /* gallium's ops in the order of the hardware's: keep, zero, replace,
       * incr, decr, invert, incr wrap, decr wrap */
      static const uint8_t op[8] = {
         [PIPE_STENCIL_OP_KEEP] = 0, [PIPE_STENCIL_OP_ZERO] = 1,
         [PIPE_STENCIL_OP_REPLACE] = 2, [PIPE_STENCIL_OP_INCR] = 3,
         [PIPE_STENCIL_OP_DECR] = 4, [PIPE_STENCIL_OP_INVERT] = 5,
         [PIPE_STENCIL_OP_INCR_WRAP] = 6, [PIPE_STENCIL_OP_DECR_WRAP] = 7,
      };

      for (unsigned f = 0; f < 2; f++) {
         const struct pipe_stencil_state *s = &ctx->dsa->stencil[f && ctx->dsa->stencil[1].enabled];

         face_stencil[f] = (uint32_t)(s->func & 7) << 25 | (uint32_t)op[s->fail_op & 7] << 22 |
                           (uint32_t)op[s->zfail_op & 7] << 19 |
                           (uint32_t)op[s->zpass_op & 7] << 16 | (uint32_t)s->valuemask << 8 |
                           s->writemask;
      }
      st.stencil_on = true;
      st.stencil = face_stencil[0];
      st.stencil_ref = ctx->stencil_ref.ref_value[0];
      two_sided = face_stencil[1] != face_stencil[0] ||
                  (ctx->dsa->stencil[1].enabled &&
                   ctx->stencil_ref.ref_value[1] != ctx->stencil_ref.ref_value[0]);
   }

   if (vs ? !ctx->vtx.count : !ctx->nverts)
      return;
   if (!clip_to(ctx, vs, &st, ab)) {
      ctx->nverts = 0;
      return;
   }
   if (vs) {
      const struct pipe_rasterizer_state *r = ctx->rast;

      /* (M47: a_x, a_y, b_x, b_y -- pairs the program reads two at a
       * time, from an even word) */
      const float abp[4] = { ab[0], ab[2], ab[1], ab[3] };

      memcpy(ctx->vs_sa + vs->clip_sa, abp, sizeof(abp));
      /* gallium's anticlockwise is the target's, row 0 at the top: the
       * TA's; the back faces are what the front ones are not */
      if (r->cull_face == PIPE_FACE_BACK)
         st.cull = r->front_ccw ? SGX_CULL_CW : SGX_CULL_CCW;
      else if (r->cull_face == PIPE_FACE_FRONT)
         st.cull = r->front_ccw ? SGX_CULL_CCW : SGX_CULL_CW;
   }
   /* polygon offset (M37): the ISP's on the GPU's vertex path (the draw
    * module offsets its vertices itself) */
   if (vs && isp_offset(ctx->rast) != ~0u)
      st.offset = isp_offset(ctx->rast);
   /* flat shading (M37): iOS's word (the first vertex's colours by the
    * triangles turned round: flat_first()) */
   if (fs && fs->prog.ncolours)
      st.flat = SGX_FLAT_LAST;
   st.opaque = opaque_draw(ctx, fs);
   if (ctx->debug_draw && !vs) {
      mesa_logi("sgx: %u triangles; the first:", ctx->nverts / 3);
      for (unsigned i = 0; i < MIN2(ctx->nverts, 3); i++) {
         const float *v = ctx->verts + i * vf;
         const float *c = v + 4 + 4 * ctx->layout.colour;

         mesa_logi("sgx:   x %8.4f y %8.4f z %8.4f  colour %.3f %.3f %.3f %.3f",
                   v[0], v[1], v[2], c[0], c[1], c[2], c[3]);
      }
   }
   if (!screen->frame) {
      mesa_logw_once("sgx: no template frame (./cascadia a5 dev gpu installs it): draws are dropped");
      ctx->nverts = 0;
      return;
   }
   if (!fb_target(ctx, &target) || !sgx_frame_can_render(screen->frame, &target)) {
      mesa_logw_once("sgx: draws only go into the B8G8R8A8 targets the template frame "
                     "can fill (up to 4096 x 4096); others are dropped");
      ctx->nverts = 0;
      return;
   }
   if (batch_elsewhere(b, &target))
      sgx_batch_flush(ctx);

   /* SGX_FRAME=packvertex, packpixel: the pack's sides, a render a draw,
    * M13a's colour (debugging only) */
   if (!vs && (sgx_frame_options() & (SGX_FRAME_PACKVTX | SGX_FRAME_PACKPIX)) && rt &&
       !surf->level && !surf->first_layer) {
      sgx_batch_flush(ctx);
      max = sgx_frame_max_vertices(screen->frame, &ctx->layout);
      for (done = 0; done < ctx->nverts; done += max) {
         unsigned n = MIN2(ctx->nverts - done, max);
         struct sgx_fence *fence = sgx_fence_create(&screen->dev, false);

         if (!fence)
            break;
         simple_mtx_lock(&screen->frame_lock);
         if (!sgx_frame_draw(screen->frame, rt, &ctx->layout, ctx->verts + done * vf, n,
                             NULL, NULL, NULL, 0, &st, fence)) {
            sgx_fence_reference(&ctx->last, fence);
            rt->seq++;
            rt->gpu_written = true;
         }
         simple_mtx_unlock(&screen->frame_lock);
         sgx_fence_reference(&fence, NULL);
      }
      ctx->nverts = 0;
      return;
   }

   /* the draw module's vertices through the clip rectangle's x' = a x + b w */
   if (!vs)
      for (unsigned i = 0; i < ctx->nverts; i++) {
         float *v = ctx->verts + i * vf;

         v[0] = ab[0] * v[0] + ab[1] * v[3];
         v[1] = ab[2] * v[1] + ab[3] * v[3];
      }

   /* a compiled fragment shader's secondary attributes: its uniforms,
    * then the state words of each texture it samples, the blend colour */
   if (fs) {
      unsigned n = MIN2(fs->nuniforms, ctx->fs_constants_size / 4);

      memset(sa, 0, nsa * sizeof(uint32_t));
      if (ctx->fs_constants)
         memcpy(sa, ctx->fs_constants, n * sizeof(float));
      /* the uniforms past sa's, all of them in memory after it (M32) */
      if (fs->prog.nubuf && ctx->fs_constants)
         memcpy(sa + fs->prog.nsa, ctx->fs_constants,
                MIN2(fs->prog.nubuf, ctx->fs_constants_size / 4) * sizeof(float));
      /* (M43) its uniform buffers */
      if (fs->prog.ubo_mask &&
          !ubo_words(ctx, 1, fs->prog.ubo_mask, fs->prog.ubo_sa, sa, fs_bos, &nfs_bos)) {
         mesa_logw_once("sgx: a uniform buffer the fragment shader reads is not bound: the "
                        "draw dropped");
         ctx->nverts = 0;
         return;
      }
      for (unsigned i = 0; i < fs->nsamplers; i++) {
         unsigned unit = fs->sampler_unit[i];
         struct pipe_sampler_view *view = unit < ARRAY_SIZE(ctx->fs_views) ?
                                          ctx->fs_views[unit] : NULL;
         struct sgx_resource *t = view ? sgx_resource(view->texture) : NULL;
         const struct pipe_sampler_state *ss = unit < PIPE_MAX_SAMPLERS ?
                                               ctx->fs_samplers[unit] : NULL;

         /* the target itself: what was gathered goes first (a copy made
          * again while draws read the old one is a new buffer, M37) */
         if (t && &t->base == b->rt)
            sgx_batch_flush(ctx);
         if (!t || !sgx_resource_texture(ctx, t, view, ss, sa + fs->sampler_sa + 4 * i)) {
            mesa_logw_once("sgx: a draw samples a texture unit with nothing it can "
                           "sample bound: dropped");
            ctx->nverts = 0;
            return;
         }
         tex[i] = &t->base;
         /* (M46) sampled as F16 by the program itself: 0..1 */
         if (fs->smp_norm >> i & 1)
            sa[fs->sampler_sa + 4 * i + 3] |= 0x80000000u;
         if (fs->scale_sa >= 0) {
            float scale[2] = { 1.0f / u_minify(t->base.width0, view->u.tex.first_level),
                               1.0f / u_minify(t->base.height0, view->u.tex.first_level) };

            memcpy(sa + fs->scale_sa + 2 * i, scale, sizeof(scale));
         }
         if (fs->size_sa >= 0) {
            /* (M44) textureSize, texelFetch: the view's base level, the
             * sampler's level 0 (sgx_compiler.h, SGX_FS_SIZE_WORDS) */
            unsigned first = view->u.tex.first_level;
            unsigned w = u_minify(t->base.width0, first);
            unsigned h = t->base.target == PIPE_TEXTURE_1D ? 1 : u_minify(t->base.height0, first);
            uint32_t *z = sa + fs->size_sa + SGX_FS_SIZE_WORDS * i;
            float f[4] = { 1.0f / w, 1.0f / h, 0.5f / w, 0.5f / h };

            z[0] = w;
            z[1] = h;
            z[2] = view->u.tex.last_level - first + 1;
            z[3] = 0;
            memcpy(z + 4, f, sizeof(f));
         }
      }
      if (fs->blend_sa >= 0 && fs->blend_packed) {
         /* (M46) SOP2's: RGBA bytes, as the tile holds them */
         uint32_t w = 0;

         for (unsigned i = 0; i < 4; i++)
            w |= (uint32_t)lroundf(CLAMP(ctx->blend_color.color[i], 0.0f, 1.0f) * 255.0f)
                 << (8 * i);
         sa[fs->blend_sa] = w;
      } else if (fs->blend_sa >= 0) {
         memcpy(sa + fs->blend_sa, ctx->blend_color.color, 4 * sizeof(float));
      }
      /* (M46) its constants, and the pairs worked out from the uniforms
       * (sgx_fs_derived: in order, each from words before it) */
      for (unsigned k = 0; k < 2 * fs->nkconst; k++)
         sa[fs->kconst_sa + k] = fs->kconst[k];
      for (unsigned k = 0; k < fs->nderived; k++) {
         const struct sgx_fs_derived *d = &fs->derived[k];
         uint32_t *w = sa + fs->kconst_sa + 2 * d->pair;

         if (d->kind == SGX_DERIVED_F16) {
            w[0] = _mesa_float_to_half(uif(sa[d->a])) |
                   (uint32_t)_mesa_float_to_half(uif(sa[d->a + 1])) << 16;
            w[1] = _mesa_float_to_half(uif(sa[d->a + 2])) |
                   (uint32_t)_mesa_float_to_half(uif(sa[d->a + 3])) << 16;
         } else {
            float a = d->neg_a ? -uif(sa[d->a]) : uif(sa[d->a]);
            float bv = d->neg_b ? -uif(sa[d->b]) : uif(sa[d->b]);

            w[0] = fui(d->kind == SGX_DERIVED_ADD ? a + bv :
                       d->kind == SGX_DERIVED_MUL ? a * bv :
                       d->kind == SGX_DERIVED_MIN ? fminf(a, bv) : fmaxf(a, bv));
            w[1] = 0;
         }
      }
      simple_mtx_lock(&screen->frame_lock);
      if (sgx_frame_upload(screen->frame, &fs->prog) ||
          (vs && sgx_frame_upload_vs(screen->frame, vs))) {
         simple_mtx_unlock(&screen->frame_lock);
         ctx->nverts = 0;
         return;
      }
      simple_mtx_unlock(&screen->frame_lock);
   }

   /* two-sided stencil: the front faces with theirs, then the back ones
    * with theirs -- a pass each, the TA culling the other faces (the
    * draw module has culled what the rasterizer state does) */
   pass[0] = st;
   if (two_sided) {
      const struct pipe_rasterizer_state *r = ctx->rast;
      uint8_t back = r->front_ccw ? SGX_CULL_CW : SGX_CULL_CCW;
      uint8_t front = r->front_ccw ? SGX_CULL_CCW : SGX_CULL_CW;

      npass = 0;
      if (r->cull_face != PIPE_FACE_FRONT) {
         pass[npass] = st;
         pass[npass++].cull = back;
      }
      if (r->cull_face != PIPE_FACE_BACK) {
         pass[npass] = st;
         pass[npass].cull = front;
         pass[npass].stencil = face_stencil[1];
         pass[npass++].stencil_ref = ctx->stencil_ref.ref_value[1];
      }
   }

   {
      /* (M43) the fragment shader's uniform buffers with the draw's */
      struct sgx_vtx *v = &ctx->vtx;

      for (unsigned i = 0; vs && i < nfs_bos; i++) {
         unsigned j;

         for (j = 0; j < v->nbos && v->bos[j] != fs_bos[i]; j++)
            ;
         if (j == v->nbos && v->nbos < ARRAY_SIZE(v->bos))
            v->bos[v->nbos++] = fs_bos[i];
      }
   }
   for (unsigned k = 0; vs && k < npass; k++)
      add_vs_draw(ctx, vs, fs, sa, nsa, tex, &target, &pass[k]);

   max = sgx_frame_max_vertices(screen->frame, &ctx->layout);
   for (unsigned k = 0; !vs && k < npass; k++)
   for (done = 0, st = pass[k]; done < ctx->nverts;) {
      unsigned n = MIN2(ctx->nverts - done, max), ntex = fs ? fs->nsamplers : 0;
      struct sgx_batch_draw *bd;

      /* room in this render: a draw, its vertices, its textures */
      if ((b->ndraws == sgx_frame_max_draws(screen->frame) && no_room(ROOM_DRAWS)) ||
          (b->ntex + b->nbos + b->nvchunks + more_handles(ctx, tex, ntex, fs_bos, nfs_bos) >
              SGX_FRAME_MAX_HANDLES && no_room(ROOM_HANDLES)) ||
          (!tex_room(ctx, tex, ntex) && no_room(ROOM_TEXTURES)) ||
          (batch_bytes(b) + n * vf * sizeof(float) > SGX_FRAME_MAX_BYTES && no_room(ROOM_BYTES)))
         sgx_batch_flush(ctx);
      if (!grow((void **)&b->verts, &b->maxfloats, b->nfloats + n * vf, sizeof(float)) ||
          !grow((void **)&b->sa, &b->maxsa, b->nsa + nsa, sizeof(uint32_t)))
         break;
      if (!b->ndraws)
         batch_start(ctx, &target);
      /* from now on sampled linear: decided before any draw samples it */
      target.res->gpu_written = true;
      add_handles(ctx, tex, ntex, fs_bos, nfs_bos);
      note_zs(ctx, &st);
      bd = &b->draw[b->ndraws++];
      memset(bd, 0, sizeof(*bd));
      bd->l = ctx->layout;
      bd->first = b->nfloats;
      bd->nverts = n;
      bd->compiled = fs != NULL;
      if (fs)
         bd->prog = fs->prog;
      bd->sa = b->nsa;
      bd->st = st;
      bd->vs_sa = b->nsa + nsa;
      bd->idx = b->nidx;
      memcpy(b->verts + b->nfloats, ctx->verts + done * vf, n * vf * sizeof(float));
      memcpy(b->sa + b->nsa, sa, nsa * sizeof(uint32_t));
      b->nfloats += n * vf;
      b->nsa += nsa;
      done += n;
   }
   ctx->nverts = 0;
}

/* A quad over the rectangle sc (all of the target: NULL) at the depth d,
 * its pixel program prog with sa[0..nsa) in its secondary attributes, the
 * ISP doing what st says; false when there is no room in the render (and
 * room is not to be made: flush false) */
static bool
quad(struct sgx_context *ctx, const struct pipe_scissor_state *sc, float d,
     const struct sgx_frame_state *st, struct sgx_pixel_program *prog, const uint32_t *sa,
     unsigned nsa, bool flush)
{
   static const struct sgx_frame_layout l = { .nvaryings = 1, .f32 = 1, .colour = 0 };
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_batch *b = &ctx->batch;
   unsigned vf = sgx_frame_vertex_floats(&l);
   /* the rectangle in clip space, through the target's whole viewport (rows
    * from the first: gallium's framebuffer space), at the depth d */
   float x0 = sc ? 2.0f * sc->minx / ctx->fb.width - 1 : -1;
   float x1 = sc ? 2.0f * sc->maxx / ctx->fb.width - 1 : 1;
   float y0 = sc ? 2.0f * sc->miny / ctx->fb.height - 1 : -1;
   float y1 = sc ? 2.0f * sc->maxy / ctx->fb.height - 1 : 1;
   float z = 2 * d - 1;
   /* x y z w, then the varying nobody reads */
   const float quad[6][8] = {
      { x0, y0, z, 1 }, { x1, y0, z, 1 }, { x1, y1, z, 1 },
      { x0, y0, z, 1 }, { x1, y1, z, 1 }, { x0, y1, z, 1 },
   };
   struct sgx_frame_target target;
   struct sgx_batch_draw *bd;
   int ret;

   if (!ctx->fb.width || !ctx->fb.height || !fb_target(ctx, &target) ||
       !sgx_frame_can_render(screen->frame, &target))
      return false;
   if (batch_elsewhere(b, &target)) {
      if (!flush)
         return false;
      sgx_batch_flush(ctx);
   }
   simple_mtx_lock(&screen->frame_lock);
   ret = sgx_frame_upload(screen->frame, prog);
   simple_mtx_unlock(&screen->frame_lock);
   if (ret)
      return false;
   if (b->ndraws == sgx_frame_max_draws(screen->frame) ||
       batch_bytes(b) + sizeof(quad) > SGX_FRAME_MAX_BYTES) {
      if (!flush)
         return false;
      sgx_batch_flush(ctx);
   }
   if (!grow((void **)&b->verts, &b->maxfloats, b->nfloats + 6 * vf, sizeof(float)) ||
       !grow((void **)&b->sa, &b->maxsa, b->nsa + nsa, sizeof(uint32_t)))
      return false;
   if (!b->ndraws)
      batch_start(ctx, &target);
   target.res->gpu_written = true;
   bd = &b->draw[b->ndraws++];
   memset(bd, 0, sizeof(*bd));
   bd->l = l;
   bd->first = b->nfloats;
   bd->nverts = 6;
   bd->compiled = true;
   bd->prog = *prog;
   bd->sa = b->nsa;
   memcpy(b->sa + b->nsa, sa, nsa * sizeof(uint32_t));
   b->nsa += nsa;
   bd->vs_sa = b->nsa;
   bd->idx = b->nidx;
   bd->st = *st;
   b->zs_written |= st->depth_write || (st->stencil_on && (st->stencil & 0xff));
   memcpy(b->verts + b->nfloats, quad, sizeof(quad));
   b->nfloats += 6 * vf;
   return true;
}

/* a quad whose pixel program writes nothing (o0 keeps the tile's colour) */
static bool
zs_quad(struct sgx_context *ctx, const struct pipe_scissor_state *sc, float d,
        const struct sgx_frame_state *st, bool flush)
{
   static const uint64_t nothing[2] = { 0xfa44070000000000ull, 0xf804014000000000ull };

   if (!ctx->clear_prog.code) {
      ctx->clear_prog.code = (uint64_t *)nothing;
      ctx->clear_prog.ncode = 2;
      ctx->clear_prog.ninputs = 1;
      ctx->clear_prog.nvaryings = 1;
   }
   return quad(ctx, sc, d, st, &ctx->clear_prog, NULL, 0, flush);
}

/* A colour clear (all four channels) in the render, a quad over the
 * rectangle whose program puts the colour, packed, in o0 (`or o0, sa0,
 * #0`) -- not a render of its own, which waited for the last one to be
 * done and ended the gathered draws (M25) */
bool
sgx_colour_clear(struct sgx_context *ctx, const union pipe_color_union *color,
                 const struct pipe_scissor_state *sc)
{
   const struct sgx_frame_state st = { .depth_func = PIPE_FUNC_ALWAYS };
   uint32_t packed = 0;

   if (!ctx->colour_prog.code) {
      ctx->colour_code[0] = USSE_PHAS;
      ctx->colour_code[1] = usse_vbw_or(usse_reg(USSE_OUTPUT, 0), usse_reg(USSE_SA, 0), 0) |
                            USSE_END;
      ctx->colour_prog.code = ctx->colour_code;
      ctx->colour_prog.ncode = 2;
      ctx->colour_prog.ninputs = 1;
      ctx->colour_prog.nvaryings = 1;
      ctx->colour_prog.nsa = 1;
   }
   /* (M43) a target of floats: the colour's four F32 from sa, packed as
    * the tile holds it by one instruction (two moves of raw words, o0 then
    * o1, left o1 unwritten): a program for each kind of tile */
   if (ctx->fb.nr_cbufs && ctx->fb.cbufs[0].texture &&
       sgx_frame_rt_kind(ctx->fb.cbufs[0].format) != SGX_RT_UNORM8) {
      enum sgx_rt_kind k = sgx_frame_rt_kind(ctx->fb.cbufs[0].format);
      struct sgx_pixel_program *prog = &ctx->colour_float_prog[k];
      uint64_t *code = ctx->colour_float_code[k];
      struct usse_reg o0 = usse_reg(USSE_OUTPUT, 0), sa0 = usse_reg(USSE_SA, 0);

      if (!prog->code) {
         code[0] = USSE_PHAS;
         code[1] = (k == SGX_RT_F16X4 ? usse_pack_f16(o0, sa0, 0xf) :
                    k == SGX_RT_F16X2 ? usse_pack_f16(o0, sa0, 0x3) :
                    k == SGX_RT_F32X2 ? usse_pack_f32x2(o0, sa0) :
                                        usse_vbw_or(o0, sa0, 0)) | USSE_END;
         prog->code = code;
         prog->ncode = 2;
         prog->ninputs = 1;
         prog->nvaryings = 1;
         prog->nsa = 4;
      }
      return quad(ctx, sc, 0.5f, &st, prog, (const uint32_t *)color->f, 4, true);
   }
   /* (an sRGB target's colour encoded, M43: what GL's clear writes there) */
   for (unsigned i = 0; i < 4; i++)
      packed |= (uint32_t)(i < 3 && ctx->fb.nr_cbufs && ctx->fb.cbufs[0].texture &&
                                 util_format_is_srgb(ctx->fb.cbufs[0].format) ?
                           util_format_linear_float_to_srgb_8unorm(color->f[i]) :
                           float_to_ubyte(color->f[i])) << 8 * i;
   return quad(ctx, sc, 0.5f, &st, &ctx->colour_prog, &packed, 1, true);
}

/* A render starts at the last depth clear's value and stencil 0 (or from
 * memory, M24) -- no register for another stencil was found.  So a clear
 * inside a render, a scissored one, or one to another stencil, is a quad
 * over the cleared rectangle at the cleared depth: depth ALWAYS (written if
 * cleared), stencil ALWAYS, REPLACE by value through mask (if cleared). */
void
sgx_zs_clear(struct sgx_context *ctx, bool depth, float d, bool stencil, unsigned value,
             unsigned mask, const struct pipe_scissor_state *sc)
{
   const struct sgx_frame_state st = {
      .depth_func = PIPE_FUNC_ALWAYS,
      .depth_write = depth,
      .stencil_on = stencil,
      .stencil = 7u << 25 | 2u << 22 | 2u << 19 | 2u << 16 | 0xffu << 8 | (mask & 0xff),
      .stencil_ref = value,
   };

   zs_quad(ctx, sc, depth ? d : 0.5f, &st, true);
}

/* ---- the vertex shader on the GPU (M18) --------------------------------- */

uint8_t
sgx_attr_of_format(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R32_FLOAT:          return SGX_ATTR(SGX_ATTR_F32, 1);
   case PIPE_FORMAT_R32G32_FLOAT:       return SGX_ATTR(SGX_ATTR_F32, 2);
   case PIPE_FORMAT_R32G32B32_FLOAT:    return SGX_ATTR(SGX_ATTR_F32, 3);
   case PIPE_FORMAT_R32G32B32A32_FLOAT: return SGX_ATTR(SGX_ATTR_F32, 4);
   case PIPE_FORMAT_R8_UNORM:           return SGX_ATTR(SGX_ATTR_U8N, 1);
   case PIPE_FORMAT_R8G8_UNORM:         return SGX_ATTR(SGX_ATTR_U8N, 2);
   case PIPE_FORMAT_R8G8B8_UNORM:       return SGX_ATTR(SGX_ATTR_U8N, 3);
   case PIPE_FORMAT_R8G8B8A8_UNORM:     return SGX_ATTR(SGX_ATTR_U8N, 4);
   default:                             return 0;
   }
}

/* The vertex shader for the bound fragment shader's varyings and the
 * attributes' formats (attr): compiled once for each; NULL when it cannot
 * be (the draw module's way then) */
static struct sgx_vs *
vs_for_draw(struct sgx_context *ctx, const struct sgx_fs *fs, const uint8_t *attr)
{
   struct sgx_shader *sh = ctx->vs;
   unsigned slot[SGX_FRAME_MAX_VARYINGS], n = 0;
   union {
      uint8_t b[SGX_VS_MAX_ATTRIBS];
      uint32_t w[SGX_VS_MAX_ATTRIBS / 4];
   } key;
   struct sgx_vs *vs;
   char why[128];

   if (!sh || !sh->nir || sh->vs_failed)
      return NULL;
   for (unsigned i = 0; i < fs->prog.nvaryings; i++)
      slot[n++] = fs->varying_slot[i];
   /* (as sgx_compile_vs fills it in) */
   for (unsigned a = 0; a < SGX_VS_MAX_ATTRIBS; a++)
      key.b[a] = a < sh->vs_nattrs ? attr[a] : SGX_ATTR(SGX_ATTR_CONST, 4);
   /* (and what it does to the varyings the PDS's lookups alone read, M39) */
   for (unsigned i = 0; i < sh->nvs; i++)
      if (sh->vs_variant[i]->nvaryings == n &&
          sgx_words_equal(sh->vs_variant[i]->varying_slot, slot, n) &&
          sgx_words_equal(sh->vs_variant[i]->attr_words, key.w, ARRAY_SIZE(key.w)) &&
          !memcmp(sh->vs_variant[i]->vary_fix, fs->vary_fix, n))
         return sh->vs_variant[i];
   if (!(vs = sgx_compile_vs(sh->nir, slot, n, attr, fs->vary_fix, why, sizeof(why)))) {
      mesa_logw("sgx: a vertex shader not compiled (%s): run on the CPU", why);
      sh->vs_failed = true;
      return NULL;
   }
   if (debug_get_bool_option("SGX_DEBUG_SHADER", false)) {
      mesa_logi("sgx: a vertex shader: %u instructions, %u temps, %u attributes, %u "
                "uniform words", vs->ncode, vs->ntemps, vs->nattrs, vs->nuniforms);
      for (unsigned i = 0; i < vs->ncode; i++)
         mesa_logi("sgx:   %016llx", (unsigned long long)vs->code[i]);
   }
   if (sh->nvs == ARRAY_SIZE(sh->vs_variant)) {
      sgx_batch_bury_vs(ctx, sh->vs_variant[0]);
      memmove(sh->vs_variant, sh->vs_variant + 1, (ARRAY_SIZE(sh->vs_variant) - 1) * sizeof(vs));
      sh->nvs--;
   }
   sh->vs_variant[sh->nvs++] = vs;
   return vs;
}

static bool
index_at(const void *indices, unsigned size, unsigned i, unsigned *out)
{
   switch (size) {
   case 1: *out = ((const uint8_t *)indices)[i]; return true;
   case 2: *out = ((const uint16_t *)indices)[i]; return true;
   case 4: *out = ((const uint32_t *)indices)[i]; return true;
   default: return false;
   }
}

/* GL's polygon offset as the ISP's (state word 2, M37): whole factors and
 * units, -16..15 each (units GL's, the ISP's unit its r -- iOS's); 0 none,
 * ~0u one it does not do.  Not unless SGX_ISP_OFFSET=1: the ISP does not
 * clamp the depth it offsets to 0..1 (gloffset --clamp, every bit of the
 * state words near flipped), and dEQP's result_depth_clamp and
 * factor_1_slope cases want it -- the draw module's offset it is, its
 * vertices' depth clamped. */
static uint32_t
isp_offset(const struct pipe_rasterizer_state *r)
{
   float u = r ? r->offset_units / SGX_OFFSET_SCALE : 0, f = r ? r->offset_scale : 0;

   if (!r || !r->offset_tri || (u == 0.0f && f == 0.0f))
      return 0;
   if (SGX_OFFSET_SCALE != 16.0f || u != rintf(u) || f != rintf(f) || u < -16 || u > 15 || f < -16 || f > 15 ||
       r->offset_clamp != 0.0f)
      return ~0u;
   return ((uint32_t)(int)f & 0x1f) << 21 | ((uint32_t)(int)u & 0x1f) << 16;
}

/* What the GPU's vertex side does not do yet: then the draw module's way */
static bool
gpu_vs_can_draw(struct sgx_context *ctx, const struct pipe_draw_info *info)
{
   const struct pipe_rasterizer_state *r = ctx->rast;
   static int off = -1;

   if (off < 0)
      off = debug_get_bool_option("SGX_CPU_VS", false);
   if (off || !ctx->draw_fs || !r || !ctx->velems || !ctx->vs || !ctx->vs->nir)
      return false;
   if (info->mode != MESA_PRIM_TRIANGLES && info->mode != MESA_PRIM_TRIANGLE_STRIP &&
       info->mode != MESA_PRIM_TRIANGLE_FAN)
      return false;
   /* (instances, restarts and depth clamping: the draw module's, M43) */
   if (info->primitive_restart || info->instance_count != 1 || info->start_instance ||
       r->depth_clamp || !r->depth_clip_near || !r->depth_clip_far ||
       r->cull_face == PIPE_FACE_FRONT_AND_BACK ||
       r->fill_front != PIPE_POLYGON_MODE_FILL || r->fill_back != PIPE_POLYGON_MODE_FILL ||
       r->clip_plane_enable ||
       /* polygon offset the ISP has not: the draw module's */
       isp_offset(r) == ~0u)
      return false;
   return true;
}

/* One draw with the vertex shader on the GPU (M18, M26).  Its vertices
 * are fetched from the application's buffers as they are when every
 * attribute the shader reads from memory is in a format the fetch takes
 * (sgx_attr_of_format), in a buffer, 4-byte aligned, and all have one
 * stride (the PDS fetch has one for all, M26) -- else the CPU makes them
 * one stream, in the formats the fetch takes or F32.  Attributes with a
 * stride of 0 are constants, the shader's sa words.  The triangles go as
 * a list of vertices, or indices (strips and fans made lists).  False:
 * not done, the caller's way. */
static bool
gpu_vs_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
            const struct pipe_draw_start_count_bias *draw)
{
   const struct sgx_vertex_elements *ve = ctx->velems;
   struct sgx_shader *sh = ctx->vs;
   struct sgx_vtx *v = &ctx->vtx;
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const uint8_t *src[SGX_VS_MAX_ATTRIBS];
   uint8_t *vdata = NULL;
   struct sgx_resource *res[SGX_VS_MAX_ATTRIBS];
   uint32_t off[SGX_VS_MAX_ATTRIBS];
   uint8_t attr[SGX_VS_MAX_ATTRIBS];
   const void *indices = NULL;
   struct sgx_vs *vs;
   unsigned nattrs = sh->vs_nattrs, stride = 0, ntri, lo = ~0u, hi = 0, vtx0;
   int bias = info->index_size ? draw->index_bias : 0;
   static int repack = -1;
   bool direct, buffer_indices;
   struct sgx_bo *ibo = NULL;

   /* SGX_REPACK=1: every draw's vertices made one stream by the CPU */
   if (repack < 0)
      repack = debug_get_bool_option("SGX_REPACK", false);
   direct = !repack;

   ntri = info->mode == MESA_PRIM_TRIANGLES ? draw->count / 3 :
          draw->count >= 3 ? draw->count - 2 : 0;
   if (!ntri)
      return true;

   /* each attribute: where vertex 0 of the buffer has it, how it comes */
   for (unsigned a = nattrs; a < SGX_VS_MAX_ATTRIBS; a++) {
      src[a] = NULL;
      attr[a] = SGX_ATTR(SGX_ATTR_CONST, 4);
   }
   for (unsigned a = 0; a < nattrs; a++) {
      const struct pipe_vertex_element *e = a < ve->count ? &ve->e[a] : NULL;
      const struct pipe_vertex_buffer *vb =
         e && (ctx->vb_mask & 1u << e->vertex_buffer_index) ? &ctx->vb[e->vertex_buffer_index] :
                                                               NULL;

      src[a] = NULL;
      res[a] = NULL;
      if (vb && vb->is_user_buffer) {
         src[a] = vb->buffer.user;
      } else if (vb && vb->buffer.resource) {
         res[a] = sgx_resource(vb->buffer.resource);
         src[a] = res[a]->data;
      }
      if (src[a]) {
         off[a] = vb->buffer_offset + e->src_offset;
         src[a] += off[a];
      }
      /* (no instancing here: gpu_vs_can_draw) */
      if (!src[a] || !e->src_stride || e->instance_divisor) {
         attr[a] = SGX_ATTR(SGX_ATTR_CONST, 4);
         continue;
      }
      attr[a] = ve->attr[a];
      if (!attr[a] || !res[a] || !res[a]->data || (off[a] & 3) || (e->src_stride & 3) ||
          (stride && e->src_stride != stride))
         direct = false;
      stride = e->src_stride;
   }

   /* (M46) indices of 16 bits in a buffer, a list, every attribute fetched
    * where it is: the VDM reads them in the buffer's GPU copy as they are
    * -- no scan for their range (16 bits cannot pass 0xffff), no copy into
    * the render; at any even address (glbuffer's "indexed 26": an odd
    * first index, as PPSSPP's 2-byte aligned uploads have them).
    * SGX_INDEX_COPY=1: copied as before. */
   v->idx_va = 0;
   {
      static int copy = -1;

      if (copy < 0)
         copy = getenv("SGX_INDEX_COPY") && atoi(getenv("SGX_INDEX_COPY"));
      buffer_indices = !copy && direct && info->index_size == 2 && !info->has_user_indices &&
                       info->index.resource && info->mode == MESA_PRIM_TRIANGLES &&
                       !flat_first(ctx) && draw->count >= 3;
   }
   /* the vertices the draw reads */
   if (buffer_indices) {
      lo = 0;
      hi = 0xffff;
   } else if (info->index_size) {
      size_t size;

      indices = info->has_user_indices ? info->index.user :
                map_buffer_range(info->index.resource, &size, draw->start * info->index_size,
                                 (draw->start + draw->count) * info->index_size);
      if (!indices)
         return false;
      indices = (const uint8_t *)indices + draw->start * info->index_size;
      for (unsigned i = 0; i < draw->count; i++) {
         unsigned x;

         if (!index_at(indices, info->index_size, i, &x))
            return false;
         lo = MIN2(lo, x);
         hi = MAX2(hi, x);
      }
   } else {
      lo = draw->start;
      hi = draw->start + draw->count - 1;
   }
   /* indices go to the GPU as they are, or less the first vertex the
    * draw reads: 16 bits (a draw of more vertices, or more than the
    * render's room for a stream of them, is the draw module's, which
    * draws it in pieces) */
   if (direct && info->index_size && hi > 0xffff)
      direct = false;
   if (hi - lo > 0xffff)
      return false;
   if (!direct)
      for (unsigned a = 0; a < nattrs; a++)
         if (!attr[a])
            attr[a] = SGX_ATTR(SGX_ATTR_F32, 4);
   if (!(vs = vs_for_draw(ctx, ctx->draw_fs, attr)))
      return false;

   /* vertex 0: the draw's first (the list's start, or index 0 as it is),
    * or the first it reads (the CPU's stream) */
   vtx0 = direct ? (info->index_size ? 0 : draw->start) : lo;

   /* the triangles */
   v->count = 3 * ntri;
   v->max_index = hi - vtx0;
   v->indexed = info->index_size || info->mode != MESA_PRIM_TRIANGLES ||
                v->count > sgx_frame_list_max(screen->frame) || flat_first(ctx);
   if (buffer_indices) {
      if (!(ibo = sgx_buffer_bo(ctx, sgx_resource(info->index.resource), 2 * draw->start,
                                2 * (draw->start + draw->count))))
         return false;
      v->idx_va = ibo->va + 2 * draw->start;
   } else if (v->indexed) {
      if (v->count > ctx->maxindices) {
         uint16_t *p = realloc(ctx->indices, v->count * sizeof(uint16_t));

         if (!p)
            return false;
         ctx->indices = p;
         ctx->maxindices = v->count;
      }
      for (unsigned t = 0; t < ntri; t++) {
         unsigned k[3], x = 0;

         if (info->mode == MESA_PRIM_TRIANGLES) {
            k[0] = 3 * t, k[1] = 3 * t + 1, k[2] = 3 * t + 2;
         } else if (info->mode == MESA_PRIM_TRIANGLE_STRIP) {
            /* every other triangle the other way round, as GL turns them */
            k[0] = t + (t & 1), k[1] = t + 1 - (t & 1), k[2] = t + 2;
         } else {
            k[0] = 0, k[1] = t + 1, k[2] = t + 2;
         }
         /* the first vertex's colours (ARB_provoking_vertex's: a strip's
          * triangle t takes vertex t's, a fan's vertex t + 1's) last */
         if (flat_first(ctx)) {
            unsigned p = info->mode == MESA_PRIM_TRIANGLES ||
                         (info->mode == MESA_PRIM_TRIANGLE_STRIP && !(t & 1)) ? 0 : 1;
            unsigned a = k[(p + 1) % 3], b = k[(p + 2) % 3], c = k[p];

            k[0] = a, k[1] = b, k[2] = c;
         }
         for (unsigned i = 0; i < 3; i++) {
            if (indices)
               index_at(indices, info->index_size, k[i], &x);
            else
               x = draw->start + k[i];
            ctx->indices[3 * t + i] = x - vtx0;
         }
      }
   }

   /* the attributes: where the fetch finds them */
   v->nbos = 0;
   if (direct) {
      v->repacked = false;
      v->stride = stride;
      for (unsigned a = 0; a < vs->nattrs; a++) {
         struct sgx_bo *bo;
         unsigned i;

         if (SGX_ATTR_KIND(vs->attr[a]) == SGX_ATTR_CONST)
            continue;
         /* (the bytes it reads: vertices lo..hi) */
         if (!(bo = sgx_buffer_bo(ctx, res[a], off[a] + (lo + bias) * stride,
                                  off[a] + (hi + bias) * stride + 4 * sgx_attr_words(vs->attr[a]))))
            return false;
         v->base[a] = bo->va + off[a] + (vtx0 + bias) * stride;
         for (i = 0; i < v->nbos && v->bos[i] != bo; i++)
            ;
         if (i == v->nbos)
            v->bos[v->nbos++] = bo;
      }
      /* (M46) and the index buffer's, its indices read there */
      if (ibo) {
         unsigned i;

         for (i = 0; i < v->nbos && v->bos[i] != ibo; i++)
            ;
         if (i == v->nbos)
            v->bos[v->nbos++] = ibo;
      }
   } else {
      unsigned n = hi - lo + 1, at = 0;

      v->repacked = true;
      v->nverts = n;
      for (unsigned a = 0; a < vs->nattrs; a++)
         if (SGX_ATTR_KIND(vs->attr[a]) != SGX_ATTR_CONST) {
            v->base[a] = at;
            at += 4 * sgx_attr_words(vs->attr[a]);
         }
      v->stride = MAX2(at, 4);
      /* (M42: written once, into the batch's GPU memory) */
      if (n * v->stride > SGX_FRAME_MAX_BYTES || !(vdata = vtx_reserve(ctx, n * v->stride)))
         return false;
      /* (M46) the CPU reads the buffers' copies here */
      for (unsigned a = 0; a < nattrs; a++)
         if (res[a])
            sgx_buffer_fresh(res[a]);
      /* the attributes one array of the application's laid out as the
       * stream is -- SDL's x y, r g b a, u v at stride 32 (M34): the
       * vertices in one copy */
      {
         const uint8_t *first = NULL;
         bool whole = true;

         for (unsigned a = 0; a < vs->nattrs && whole; a++) {
            const struct pipe_vertex_element *e = &ve->e[a];

            if (SGX_ATTR_KIND(vs->attr[a]) == SGX_ATTR_CONST)
               continue;
            if (!first)
               first = src[a] - v->base[a];
            whole = vs->attr[a] == ve->attr[a] && e->src_stride == v->stride &&
                    src[a] == first + v->base[a] &&
                    util_format_get_blocksize(e->src_format) == 4 * sgx_attr_words(vs->attr[a]);
         }
         if (whole && first) {
            sgx_copy(vdata, first + (lo + bias) * v->stride, n * v->stride);
            goto copied;
         }
      }
      for (unsigned a = 0; a < vs->nattrs; a++) {
         const struct pipe_vertex_element *e = &ve->e[a];
         const uint8_t *in;
         uint8_t *out = vdata + v->base[a];
         unsigned size;

         if (SGX_ATTR_KIND(vs->attr[a]) == SGX_ATTR_CONST)
            continue;
         in = src[a] + (lo + bias) * e->src_stride;
         if (vs->attr[a] == ve->attr[a]) {
            /* as it is: its bytes (a word for RGB8, the fourth zero) */
            size = util_format_get_blocksize(e->src_format);
            for (unsigned i = 0; i < n; i++, in += e->src_stride, out += v->stride) {
               memset(out, 0, 4 * sgx_attr_words(vs->attr[a]));
               memcpy(out, in, size);
            }
         } else {
            for (unsigned i = 0; i < n; i++, in += e->src_stride, out += v->stride)
               util_format_unpack_rgba(e->src_format, (float *)out, in, 1);
         }
      }
   copied:;
   }

   /* its uniforms: constant buffer 0's words, then the constant
    * attributes' */
   if (vs->nuniforms) {
      const struct pipe_constant_buffer *cb = &ctx->cb[0];
      const uint8_t *p = cb->user_buffer;
      size_t size;

      if (!p && cb->buffer && (p = map_buffer(cb->buffer, &size)))
         p += cb->buffer_offset;
      unsigned n = p ? MIN2(vs->nuniforms * 4, cb->buffer_size) : 0;

      if (p)
         memcpy(ctx->vs_sa, p, n);
      memset((uint8_t *)ctx->vs_sa + n, 0, vs->nuniforms * 4 - n);
      /* those past sa's, all of them in memory after it (M32) */
      if (vs->nubuf) {
         unsigned m = p ? MIN2(vs->nubuf * 4, cb->buffer_size) : 0;

         if (p)
            memcpy(ctx->vs_sa + vs->nuniforms, p, m);
         memset((uint8_t *)(ctx->vs_sa + vs->nuniforms) + m, 0, vs->nubuf * 4 - m);
      }
   }
   /* (M43) its uniform buffers: their addresses, the buffers the draw's
    * (one not bound: the draw module's way, which reads them mapped) */
   if (vs->ubo_mask && !ubo_words(ctx, 0, vs->ubo_mask, vs->ubo_sa, ctx->vs_sa, v->bos, &v->nbos))
      return false;
   /* (M39) a rectangle texture's 1 / width, 1 / height for each varying
    * whose x and y the vertex side scales */
   for (unsigned k = 0, n = 0; k < vs->nvaryings; k++) {
      if (!(vs->vary_fix[k] & SGX_FIX_SCALE))
         continue;
      fix_scale(ctx, ctx->draw_fs->vary_unit[k], (float *)ctx->vs_sa + vs->fix_sa + 2 * n++);
   }
   for (unsigned a = 0; a < vs->nattrs; a++) {
      float *c = (float *)ctx->vs_sa + vs->attr_sa[a];

      if (SGX_ATTR_KIND(vs->attr[a]) != SGX_ATTR_CONST || vs->attr_sa[a] == 0xff)
         continue;
      if (src[a]) {
         if (res[a])
            sgx_buffer_fresh(res[a]);  /* (M46) */
         util_format_unpack_rgba(ve->e[a].src_format, c, src[a], 1);
      } else {
         c[0] = c[1] = c[2] = 0;
         c[3] = 1;
      }
   }

   if (ctx->debug_draw) {
      mesa_logi("sgx: a vertex shader's draw: %u vertices%s, %s, stride %u, %u buffers",
                v->count, v->indexed ? " indexed" : "", v->repacked ? "repacked" : "direct",
                v->stride, v->nbos);
      for (unsigned a = 0; a < vs->nattrs; a++)
         mesa_logi("sgx:   attribute %u: %02x at 0x%08x", a, vs->attr[a], v->base[a]);
   }
   ctx->layout.nvaryings = vs->nvaryings;
   ctx->layout.f32 = (1u << vs->nvaryings) - 1;
   ctx->layout.colour = 0;
   ctx->layout.ncolours = ctx->draw_fs ? ctx->draw_fs->prog.ncolours : 0;
   ctx->gpu_vs = vs;
   submit(ctx);
   ctx->gpu_vs = NULL;
   v->count = 0;
   return true;
}

/* SGX_DEBUG=each: on -- or, with SGX_EACH_FILE=path, while that file is
 * there (looked for once a second): a game taken to the scene at its own
 * speed first */
static bool
each_on(struct sgx_context *ctx)
{
   static const char *path;
   static int checked = -1;
   static int64_t at;
   static bool on;
   int64_t now;

   if (!ctx->debug_each)
      return false;
   if (checked < 0) {
      path = getenv("SGX_EACH_FILE");
      checked = 1;
   }
   if (!path)
      return true;
   now = os_time_get_nano();
   if (now - at > 1000000000ll) {
      at = now;
      on = access(path, F_OK) == 0;
   }
   return on;
}

/* (M46) whether the bound fragment shader's name (sgx_create_shader_state's:
 * GLSL41...) is one of LIST's, NAME[,NAME...] */
static bool
fs_named(const struct sgx_context *ctx, const char *list)
{
   const char *n, *p = list;
   size_t len;

   if (!list || !ctx->fs || !ctx->fs->nir || !ctx->fs->nir->info.name)
      return false;
   n = ctx->fs->nir->info.name;
   len = strlen(n);
   while ((p = strstr(p, n))) {
      if ((p == list || p[-1] == ',') && (p[len] == ',' || !p[len]))
         return true;
      p += len;
   }
   return false;
}

/* SGX_DEBUG=each with SGX_EACH_VERTS=N (M46): a triangle list of N indices
 * or vertices, its first attribute (PPSSPP's position) read back -- the
 * triangles' extent, their areas summed (against the extent's: how many
 * times they cover it) and the first few -- what a costly draw draws */
static void
each_verts(struct sgx_context *ctx, const struct pipe_draw_info *info,
           const struct pipe_draw_start_count_bias *draw)
{
   static int want = -1;
   const struct sgx_vertex_elements *ve = ctx->velems;
   const struct pipe_vertex_element *e;
   const struct pipe_vertex_buffer *vb;
   const uint8_t *base, *idx = NULL;
   float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f, area = 0, small = 0;
   unsigned ntri = 0;
   size_t size;

   static const char *want_fs = (const char *)-1;

   if (want < 0)
      want = getenv("SGX_EACH_VERTS") ? atoi(getenv("SGX_EACH_VERTS")) : 0;
   if (want_fs == (const char *)-1)
      want_fs = getenv("SGX_EACH_VERTS_FS");
   /* (or SGX_EACH_VERTS_FS=NAME[,NAME...]: every draw with those fragment
    * shaders, its attributes' extents and the shader's uniforms too) */
   if (want_fs ? !fs_named(ctx, want_fs) : !want || draw->count != (unsigned)want)
      return;
   if (info->mode != MESA_PRIM_TRIANGLES || !ve || !ve->count)
      return;
   e = &ve->e[0];
   if (!(ctx->vb_mask & 1u << e->vertex_buffer_index))
      return;
   vb = &ctx->vb[e->vertex_buffer_index];
   if (vb->is_user_buffer)
      base = vb->buffer.user;
   else if (!(base = map_buffer(vb->buffer.resource, &size)))
      return;
   base += vb->buffer_offset + e->src_offset;
   if (info->index_size) {
      if (info->has_user_indices)
         idx = info->index.user;
      else if (!(idx = map_buffer(info->index.resource, &size)))
         return;
      idx += draw->start * info->index_size;
   }
   for (unsigned t = 0; t + 2 < draw->count; t += 3, ntri++) {
      float p[3][4];
      float a;

      for (unsigned k = 0; k < 3; k++) {
         unsigned x = t + k;

         if (idx)
            x = info->index_size == 2 ? ((const uint16_t *)idx)[x] :
                info->index_size == 1 ? idx[x] : ((const uint32_t *)idx)[x];
         x += info->index_size ? draw->index_bias : draw->start;
         util_format_unpack_rgba(e->src_format, p[k], base + x * e->src_stride, 1);
         x0 = MIN2(x0, p[k][0]);
         x1 = MAX2(x1, p[k][0]);
         y0 = MIN2(y0, p[k][1]);
         y1 = MAX2(y1, p[k][1]);
      }
      a = fabsf((p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) -
                (p[2][0] - p[0][0]) * (p[1][1] - p[0][1])) / 2;
      area += a;
      small += a < 1.0f;
      if (ntri < 6)
         mesa_logi("sgx: each: verts: triangle %u: (%.2f %.2f %.3f %.2f) (%.2f %.2f %.3f %.2f) "
                   "(%.2f %.2f %.3f %.2f)", ntri, p[0][0], p[0][1], p[0][2], p[0][3], p[1][0],
                   p[1][1], p[1][2], p[1][3], p[2][0], p[2][1], p[2][2], p[2][3]);
   }
   mesa_logi("sgx: each: verts: %u triangles (%s, stride %u), x %.2f..%.2f, y %.2f..%.2f, "
             "their areas %.1f (%.2f times the extent's), %.0f under one unit",
             ntri, util_format_short_name(e->src_format), e->src_stride, x0, x1, y0, y1, area,
             (x1 - x0) * (y1 - y0) > 0 ? area / ((x1 - x0) * (y1 - y0)) : 0.0f, small);
   /* every attribute's extent over the draw's vertices, and the fragment
    * shader's uniforms (whether PPSSPP's TClampST clamp does anything) */
   for (unsigned a = 0; a < ve->count && a < 8; a++) {
      const struct pipe_vertex_element *ea = &ve->e[a];
      const struct pipe_vertex_buffer *vba;
      const uint8_t *ba;
      float lo[4] = { 1e30f, 1e30f, 1e30f, 1e30f }, hi[4] = { -1e30f, -1e30f, -1e30f, -1e30f };

      if (!(ctx->vb_mask & 1u << ea->vertex_buffer_index))
         continue;
      vba = &ctx->vb[ea->vertex_buffer_index];
      if (vba->is_user_buffer)
         ba = vba->buffer.user;
      else if (!(ba = map_buffer(vba->buffer.resource, &size)))
         continue;
      ba += vba->buffer_offset + ea->src_offset;
      for (unsigned t = 0; t < draw->count; t++) {
         unsigned x = t;
         float q[4];

         if (idx)
            x = info->index_size == 2 ? ((const uint16_t *)idx)[x] :
                info->index_size == 1 ? idx[x] : ((const uint32_t *)idx)[x];
         x += info->index_size ? draw->index_bias : draw->start;
         util_format_unpack_rgba(ea->src_format, q, ba + x * ea->src_stride, 1);
         for (unsigned k = 0; k < 4; k++) {
            lo[k] = MIN2(lo[k], q[k]);
            hi[k] = MAX2(hi[k], q[k]);
         }
      }
      mesa_logi("sgx: each: verts: attribute %u (%s): %.5f..%.5f %.5f..%.5f %.5f..%.5f "
                "%.5f..%.5f", a, util_format_short_name(ea->src_format), lo[0], hi[0], lo[1],
                hi[1], lo[2], hi[2], lo[3], hi[3]);
   }
   if (ctx->fs_constants) {
      char buf[800] = "";
      unsigned n = MIN2(40, ctx->fs_constants_size / 4), at = 0;

      for (unsigned i = 0; i < n && at < sizeof(buf) - 16; i++)
         at += snprintf(buf + at, sizeof(buf) - at, " %.6f", ctx->fs_constants[i]);
      mesa_logi("sgx: each: verts: uniforms%s", buf);
      if (ctx->fs && ctx->fs->nir) {
         nir_foreach_uniform_variable(var, ctx->fs->nir)
            mesa_logi("sgx: each: verts: uniform %s at %u", var->name,
                      var->data.driver_location);
      }
   }
}

/* SGX_DEBUG=each (M46): the draw just gathered, a render of its own -- what
 * it was (its fragment shader as sgx_create_shader_state named it, its
 * pixel program), and with sync the render's time on the GPU after it */
static void
each_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
          const struct pipe_draw_start_count_bias *draws, unsigned num_draws, bool gpu_vs)
{
   const struct sgx_fs *fs = ctx->draw_fs;
   const struct pipe_rt_blend_state *rt = ctx->blend ? &ctx->blend->rt[0] : NULL;
   unsigned n = 0;
   char eq[160] = "";

   for (unsigned i = 0; i < num_draws; i++) {
      n += draws[i].count;
      each_verts(ctx, info, &draws[i]);
   }
   /* (the equation, F32's or SOP2's) */
   if (rt && rt->blend_enable)
      snprintf(eq, sizeof(eq), " [%s %s %s | a %s %s %s]",
               util_str_blend_func(rt->rgb_func, true),
               util_str_blend_factor(rt->rgb_src_factor, true),
               util_str_blend_factor(rt->rgb_dst_factor, true),
               util_str_blend_func(rt->alpha_func, true),
               util_str_blend_factor(rt->alpha_src_factor, true),
               util_str_blend_factor(rt->alpha_dst_factor, true));
   mesa_logi("sgx: each: into %ux%u %p: %u %s, %s; fragment shader %p%s: %u instructions, "
             "mask %x, %u temps, %u inputs, %u textures (%u by the PDS), %u sa words%s%s%s; "
             "blend %s%s, depth %s%s",
             ctx->fb.width, ctx->fb.height,
             ctx->fb.nr_cbufs ? (void *)ctx->fb.cbufs[0].texture : NULL,
             n, info->index_size ? "indices" : "vertices",
             gpu_vs ? "the GPU's vertex side" : "the draw module", (void *)ctx->fs,
             ctx->fs && ctx->fs->nir && ctx->fs->nir->info.fs.uses_discard ? " (discards)" : "",
             fs ? fs->prog.ncode : 0, rt ? rt->colormask : 0xf, fs ? fs->prog.ntemps : 0,
             fs ? fs->prog.ninputs : 0,
             fs ? fs->nsamplers : 0, fs ? fs->prog.nfetch : 0, fs ? fs->prog.nsa : 0,
             fs && fs->prog.nubuf ? " (+ memory)" : "", fs && fs->prog.branches ? ", branches" : "",
             fs && fs->prog.f16 ? ", F16" : "",
             rt && rt->blend_enable ? (fs && fs->sop2 ? "on (SOP2)" : "on (F32)") :
             opaque_draw(ctx, fs) ? "off (opaque)" : fs && fs->sop2 ? "off (SOP2)" : "off", eq,
             ctx->dsa && ctx->dsa->depth_enabled ?
                (ctx->dsa->depth_writemask ? "tested, written" : "tested") : "off",
             ctx->dsa && ctx->dsa->stencil[0].enabled ? ", stencil" : "");
   /* (the vertex program, a GPU one's size) */
   if (gpu_vs && ctx->batch.ndraws && ctx->batch.draw[ctx->batch.ndraws - 1].vs)
      mesa_logi("sgx: each: vertex program %u instructions, %u temps",
                ctx->batch.draw[ctx->batch.ndraws - 1].vs->ncode,
                ctx->batch.draw[ctx->batch.ndraws - 1].vs->ntemps);
   sgx_batch_flush(ctx);
}

void
sgx_draw_vbo(struct pipe_context *pctx, const struct pipe_draw_info *info,
             unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
             const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct draw_context *draw = ctx->draw;
   const void *indices = NULL;
   unsigned i;

   if (indirect || !draw || !ctx->vs || !ctx->vs->draw)
      return;
   /* (M43) under a render condition that says no: nothing */
   if (!sgx_render_condition_ok(ctx))
      return;
   /* (M46) SGX_SKIP_FS=NAME[,NAME...]: draws with those fragment shaders
    * (sgx_create_shader_state's names, GLSL41...) left out -- what they cost
    * in a render of many draws, which a render a draw cannot say (each one
    * pays a render's own cost).  SGX_SKIP_FILE=path: the names in that file
    * (read again once a second; none while it is not there) */
   {
      static const char *skip = (const char *)-1, *path;
      static char names[256];
      static int64_t at;

      if (skip == (const char *)-1) {
         skip = getenv("SGX_SKIP_FS");
         path = getenv("SGX_SKIP_FILE");
      }
      if (path && os_time_get_nano() - at > 1000000000ll) {
         FILE *f = fopen(path, "r");
         size_t n = f ? fread(names, 1, sizeof(names) - 1, f) : 0;

         at = os_time_get_nano();
         if (f)
            fclose(f);
         while (n && (names[n - 1] == '\n' || names[n - 1] == ' '))
            n--;
         names[n] = 0;
         skip = n ? names : NULL;
      }
      if (fs_named(ctx, skip))
         return;
   }
   ctx->stat_draws += num_draws;
   if (ctx->blitter && ctx->blitter->running)
      ctx->batch.blit = true;
   if (ctx->stat_swap) {
      struct timespec ts;

      sgx_trace_mark("first draw");
      clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
      ctx->stat_between += os_time_get_nano() - ctx->stat_swap;
      ctx->stat_between_cpu += ts.tv_sec * 1000000000ll + ts.tv_nsec - ctx->stat_swap_cpu;
      ctx->stat_swap = 0;
   }
   /* the fragment shader's constants (the vertex shader's: gpu_vs_draw's,
    * or the draw module's below) -- before its variant is chosen, which
    * may read them (M46: texclamp_does_nothing) */
   {
      const struct pipe_constant_buffer *cb = &ctx->cb[1];
      const uint8_t *p = cb->user_buffer;

      if (!p && cb->buffer) {
         size_t whole;

         p = map_buffer(cb->buffer, &whole);
         if (p)
            p += cb->buffer_offset;
      }
      ctx->fs_constants = (const float *)p;
      ctx->fs_constants_size = p ? cb->buffer_size : 0;
   }
   ctx->draw_fs = fs_for_draw(ctx, info, draws, num_draws);
   if (ctx->fs && !ctx->fs->compiled && !ctx->fs->colour.ok && !ctx->warned_fs) {
      mesa_logw("sgx: a fragment shader whose colour is not a varying, a constant or a "
                "uniform per channel: drawn grey (M13a)");
      ctx->warned_fs = true;
   }


   /* the vertex shader on the GPU, where it can be (M18) */
   if (gpu_vs_can_draw(ctx, info)) {
      for (i = 0; i < num_draws; i++)
         if (!gpu_vs_draw(ctx, info, &draws[i]))
            break;
      if (i == num_draws) {
         if (each_on(ctx))
            each_draw(ctx, info, draws, num_draws, true);
         return;
      }
      draws += i;
      num_draws -= i;
   }

   /* (M46) the vertex shader the draw module runs, bound now */
   if (ctx->draw_vs != ctx->vs) {
      draw_bind_vertex_shader(draw, ctx->vs ? ctx->vs->draw : NULL);
      ctx->draw_vs = ctx->vs;
   }
   /* the draw module's way: its buffers mapped for it */
   for (i = 0; i < PIPE_MAX_ATTRIBS; i++) {
      const struct pipe_vertex_buffer *vb = &ctx->vb[i];
      const void *p = NULL;
      size_t size = ~(size_t)0;

      if (!(ctx->vb_mask & 1u << i))
         continue;
      if (vb->is_user_buffer)
         p = vb->buffer.user;
      else if (vb->buffer.resource)
         p = map_buffer(vb->buffer.resource, &size);
      draw_set_mapped_vertex_buffer(draw, i, p, size);
   }
   if (info->index_size) {
      size_t size = ~(size_t)0;

      indices = info->has_user_indices ? info->index.user :
                map_buffer(info->index.resource, &size);
      draw_set_indexes(draw, indices, info->index_size, size);
   }
   {
      const struct pipe_constant_buffer *cb = &ctx->cb[0];
      const uint8_t *p = cb->user_buffer;

      if (!p && cb->buffer) {
         size_t whole;

         p = map_buffer(cb->buffer, &whole);
         if (p)
            p += cb->buffer_offset;
      }
      draw_set_mapped_constant_buffer(draw, MESA_SHADER_VERTEX, 0, p, p ? cb->buffer_size : 0);
   }
   /* (M43) and its uniform buffers, mapped */
   for (unsigned k = 1; k < SGX_FRAME_MAX_UBOS; k++) {
      const struct pipe_constant_buffer *u = &ctx->ubo[0][k];
      const uint8_t *p = u->user_buffer;

      if (!p && u->buffer) {
         size_t whole;

         p = map_buffer(u->buffer, &whole);
         if (p)
            p += u->buffer_offset;
      }
      draw_set_mapped_constant_buffer(draw, MESA_SHADER_VERTEX, k, p, p ? u->buffer_size : 0);
   }

   update_vertex_info(ctx);
   draw_vbo(draw, info, drawid_offset, NULL, draws, num_draws, 0);
   draw_flush(draw);

   for (i = 0; i < PIPE_MAX_ATTRIBS; i++)
      if (ctx->vb_mask & 1u << i)
         draw_set_mapped_vertex_buffer(draw, i, NULL, 0);
   if (indices)
      draw_set_indexes(draw, NULL, 0, 0);

   submit(ctx);
   if (each_on(ctx))
      each_draw(ctx, info, draws, num_draws, false);
}
