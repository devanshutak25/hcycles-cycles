/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/mesh.h"

CCL_NAMESPACE_BEGIN

/* A host that fills the same mesh again for every update must not keep the creases of the previous
 * topology. */
TEST(SceneMesh, clear_removes_creases)
{
  Mesh mesh;
  mesh.add_edge_crease(0, 1, 1.0f);
  mesh.add_vertex_crease(5, 1.0f);

  mesh.clear(true);

  EXPECT_EQ(mesh.get_subd_creases_edge().size(), 0);
  EXPECT_EQ(mesh.get_subd_creases_weight().size(), 0);
  EXPECT_EQ(mesh.get_subd_vert_creases().size(), 0);
  EXPECT_EQ(mesh.get_subd_vert_creases_weight().size(), 0);

  /* The corner moved to another vertex. */
  mesh.add_vertex_crease(7, 0.5f);
  ASSERT_EQ(mesh.get_subd_vert_creases().size(), 1);
  EXPECT_EQ(mesh.get_subd_vert_creases()[0], 7);
  ASSERT_EQ(mesh.get_subd_vert_creases_weight().size(), 1);
  EXPECT_EQ(mesh.get_subd_vert_creases_weight()[0], 0.5f);
}

CCL_NAMESPACE_END
