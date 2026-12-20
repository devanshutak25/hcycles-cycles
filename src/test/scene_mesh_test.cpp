/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "scene/mesh.h"

#include "subd/dice.h"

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

/* A cage that lost its motion must not keep the motion steps of the previous tessellation. */
TEST(SceneMesh, tessellate_removes_stale_motion)
{
  for (const Mesh::SubdivisionType type :
       {Mesh::SUBDIVISION_LINEAR, Mesh::SUBDIVISION_CATMULL_CLARK})
  {
    Mesh mesh;
    mesh.set_subdivision_type(type);
    mesh.resize_mesh(4, 0);
    mesh.resize_subd_faces(1, 4);
    mesh.get_subd_start_corner()[0] = 0;
    mesh.get_subd_num_corners()[0] = 4;
    mesh.get_subd_shader()[0] = 0;
    mesh.get_subd_smooth()[0] = true;
    mesh.get_subd_ptex_offset()[0] = 0;
    for (int i = 0; i < 4; i++) {
      mesh.get_subd_face_corners()[i] = i;
    }

    const packed_float3 corners[4] = {make_float3(0.0f, 0.0f, 0.0f),
                                      make_float3(1.0f, 0.0f, 0.0f),
                                      make_float3(1.0f, 1.0f, 0.0f),
                                      make_float3(0.0f, 1.0f, 0.0f)};
    Attribute *subd_P = mesh.subd_attributes.add(ATTR_STD_POSITION);
    subd_P->resize(4);
    mesh.set_motion_steps(3);
    subd_P->add_motion(&mesh);
    for (int step = 0; step < 3; step++) {
      std::copy_n(corners, 4, subd_P->data_for_write<packed_float3>(step));
    }

    SubdParams params(&mesh);
    params.dicing_rate = 0.1f;
    mesh.tessellate(params);
    EXPECT_EQ(mesh.attributes.find(ATTR_STD_POSITION)->num_motion_steps(), 3);

    mesh.set_motion_steps(0);
    subd_P->remove_motion();
    mesh.clear_tessellation();
    /* Already now: the object flags are written before the tessellation. */
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_POSITION)->has_motion());
    mesh.tessellate(params);
    EXPECT_GT(mesh.num_verts(), 4);
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_POSITION)->has_motion());
    EXPECT_FALSE(mesh.attributes.find(ATTR_STD_VERTEX_NORMAL)->has_motion());
  }
}

CCL_NAMESPACE_END
