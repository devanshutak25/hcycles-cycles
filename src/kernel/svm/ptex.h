/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/geom/primitive.h"

#include "kernel/svm/image.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

CCL_NAMESPACE_BEGIN

/* Sub-face `corner` of a subdivided triangle (the quad from that corner, u towards the next corner's
 * edge midpoint, v towards the previous one's, (1, 1) at the centre) mapped bilinearly to the Ptex
 * triangle (u, v): the weights of corners 1 and 2, corners at (0, 0) (1, 0) (0, 1). */
ccl_device_inline dual2 ptex_triangle_subface_uv(const int corner, const dual2 st)
{
  const float2 p = make_float2(float(corner == 1), float(corner == 2));
  const float2 a = make_float2(float(corner == 0), float(corner == 1)) - p;
  const float2 b = make_float2(float(corner == 2), float(corner == 0)) - p;
  const float2 c = (a + b) * (1.0f / 6.0f);
  const float s = st.val.x;
  const float t = st.val.y;
  const float2 ds = 0.5f * a - t * c;
  const float2 dt = 0.5f * b - s * c;
  return dual2(p + 0.5f * (s * a + t * b) - s * t * c,
               ds * st.dx.x + dt * st.dx.y,
               ds * st.dy.x + dt * st.dy.y);
}

/* Ptex texture lookup. The Ptex file is loaded as two images (scene/image_ptex.cpp): a face table
 * with each face's rectangle in the atlas, and the atlas itself. The face id and the face (u, v)
 * come from the ptex_face_id and ptex_uv attributes. */
ccl_device_noinline void svm_node_tex_ptex(KernelGlobals kg,
                                           ccl_private ShaderData *sd,
                                           ccl_private float *ccl_restrict stack,
                                           const ccl_global SVMNodeTexPtex &ccl_restrict node)
{
  float4 f = make_float4(stack_load(stack, node.missing), stack_load(stack, node.missing_alpha));

  dual2 uv;
  int face = -1;
  const bool found = primitive_ptex(kg, sd, &uv, &face);
  if (node.triangle) {
    if (face >= 0) {
      /* Diced sub-face 3 f + corner of a subdivided mesh, all triangles (Ptex offset 3 f). */
      uv = ptex_triangle_subface_uv(face % 3, uv);
      face /= 3;
    }
    else {
      /* Triangles of polygon meshes store -(face + 2); their quad and n-gon faces (-1) read the
       * Missing color. */
      face = -2 - face;
    }
  }
  if (found && face >= 0 && face < node.num_faces) {
    /* Bump: same offset as the attribute node. */
    if (node.bump_offset == NODE_BUMP_OFFSET_DX) {
      uv.val += uv.dx * node.bump_filter_width;
    }
    else if (node.bump_offset == NODE_BUMP_OFFSET_DY) {
      uv.val += uv.dy * node.bump_filter_width;
    }

    const int table_height = (node.num_faces + node.table_width - 1) / node.table_width;
    const float2 table_uv = make_float2(
        (float(face % node.table_width) + 0.5f) / float(node.table_width),
        (float(face / node.table_width) + 0.5f) / float(table_height));
    const float4 rect = kernel_image_interp(kg, sd, node.table_id, dual2(table_uv), zero_float4());

    const float2 atlas_uv = make_float2(rect.x + saturatef(uv.val.x) * rect.z,
                                        rect.y + saturatef(uv.val.y) * rect.w);
    f = svm_image_texture(kg, sd, node.atlas_id, dual2(atlas_uv), node.flags, f);
  }

  if (stack_valid(node.out_offset)) {
    stack_store_float3(stack, node.out_offset, make_float3(f));
  }
  if (stack_valid(node.alpha_offset)) {
    stack_store_float(stack, node.alpha_offset, f.w);
  }
}

CCL_NAMESPACE_END
