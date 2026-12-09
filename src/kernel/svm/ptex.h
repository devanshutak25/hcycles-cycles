/* SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "kernel/geom/primitive.h"

#include "kernel/svm/image.h"
#include "kernel/svm/node_types.h"
#include "kernel/svm/util.h"

CCL_NAMESPACE_BEGIN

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
    /* Triangles of polygon meshes store -(face + 2); quad faces and diced patches turn negative,
     * so they read the Missing color. */
    face = -2 - face;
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
