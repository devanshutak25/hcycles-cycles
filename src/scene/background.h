/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "graph/node.h"

#include "util/types.h"

CCL_NAMESPACE_BEGIN

class Device;
class DeviceScene;
class Scene;
class Shader;

class Background : public Node {
 public:
  NODE_DECLARE

  NODE_SOCKET_API(bool, use_shader)

  NODE_SOCKET_API(uint, visibility)
  NODE_SOCKET_API(bool, is_shadow_catcher)
  NODE_SOCKET_API(Shader *, shader)

  NODE_SOCKET_API(bool, transparent)
  NODE_SOCKET_API(bool, transparent_glass)
  NODE_SOCKET_API(float, transparent_roughness_threshold)

  NODE_SOCKET_API(ustring, lightgroup)

  /* Haze over distance from the air of the world's multiple scattering Sky Texture: a factor on
   * its density, 0 for none, and the kilometers per scene unit. */
  NODE_SOCKET_API(float, haze)
  NODE_SOCKET_API(float, haze_scale)

  Background();
  ~Background() override;

  void device_update(Device *device, DeviceScene *dscene, Scene *scene);
  void device_free(Device *device, DeviceScene *dscene, Scene *scene);

  void tag_update(Scene *scene);

  Shader *get_shader(const Scene *scene);

 private:
  void device_update_haze(DeviceScene *dscene, Scene *scene, const Shader *shader);

  size_t haze_table_offset;
};

CCL_NAMESPACE_END
