/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "graph/node_enum.h"

CCL_NAMESPACE_BEGIN

/* hdCycles keeps the enum tokens its HDAs, USD files and shader_defaults.json use (wire tokens)
 * when upstream renames them. blender/blender PR 165533 renames the microfacet distributions:
 * "ggx" (single scattering) -> "single_ggx", "multi_ggx" -> "ggx". On the wire "ggx" stays single
 * scattering and "multi_ggx" multiscatter; "single_ggx" is accepted too. No-op before the rename.
 * Free of pxr, so the plugin's shaders_node_dump includes it too. */
inline ustring enum_token_from_wire(const NodeEnum &enm, const ustring token)
{
  static const ustring ggx("ggx"), multi("multi_ggx"), single("single_ggx");
  if (enm.exists(single)) {
    return token == ggx ? single : token == multi ? ggx : token;
  }
  /* Only the distribution enums have "ggx". */
  return (token == single && enm.exists(ggx)) ? ggx : token;
}

inline ustring enum_token_to_wire(const NodeEnum &enm, const ustring token)
{
  static const ustring ggx("ggx"), multi("multi_ggx"), single("single_ggx");
  if (enm.exists(single)) {
    return token == single ? ggx : token == ggx ? multi : token;
  }
  return token;
}

CCL_NAMESPACE_END
