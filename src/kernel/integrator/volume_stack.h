/* SPDX-FileCopyrightText: 2011-2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

CCL_NAMESPACE_BEGIN

#ifdef __VOLUME__

/* Volume Stack
 *
 * This is an array of object/shared ID's that the current segment of the path
 * is inside of. */

template<const bool shadow, typename IntegratorGenericState>
ccl_device_forceinline VolumeStack volume_stack_read(const IntegratorGenericState state,
                                                     const int i)
{
  if constexpr (shadow) {
    return integrator_state_read_shadow_volume_stack(state, i);
  }
  else {
    return integrator_state_read_volume_stack(state, i);
  }

#  ifdef __KERNEL_GPU__
  /* Silence false positive warning with some GPU compilers. */
  VolumeStack stack = {};
  return stack;
#  endif
}

template<const bool shadow, typename IntegratorGenericState>
ccl_device_forceinline void volume_stack_write(IntegratorGenericState state,
                                               const int i,
                                               const VolumeStack entry)
{
  if constexpr (shadow) {
    integrator_state_write_shadow_volume_stack(state, i, entry);
  }
  else {
    integrator_state_write_volume_stack(state, i, entry);
  }
}

template<const bool shadow, typename IntegratorGenericState>
ccl_device_inline void volume_stack_exit(IntegratorGenericState state, const int exit_i)
{
  /* Get size of the volume stack. */
  /* TODO(weizhen): instead looping until SHADER_NONE, can we store the size in the first entry? */
  int i = exit_i;
  for (;; i++) {
    if (volume_stack_read<shadow>(state, i + 1).shader == SHADER_NONE) {
      break;
    }
  }

  if (exit_i != i) {
    /* Swap the last entry and the exit entry. */
    volume_stack_write<shadow>(state, exit_i, volume_stack_read<shadow>(state, i));
  }

  /* Write sentinel value. */
  volume_stack_write<shadow>(state, i, {OBJECT_NONE, SHADER_NONE});
}

template<const bool shadow, typename IntegratorGenericState>
ccl_device void volume_stack_enter_exit(KernelGlobals kg,
                                        IntegratorGenericState state,
                                        const ccl_private ShaderData *sd)
{
#  ifdef __KERNEL_USE_DATA_CONSTANTS__
  /* If we're using data constants, this fetch disappears.
   * On Apple GPUs, scenes without volumetric features can render 1 or 2% faster by dead-stripping
   * this function. */
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_VOLUME)) {
    return;
  }
#  endif

  /* todo: we should have some way for objects to indicate if they want the
   * world shader to work inside them. excluding it by default is problematic
   * because non-volume objects can't be assumed to be closed manifolds */
  if (!(sd->shader_flag & SD_HAS_VOLUME)) {
    return;
  }
  /* Objects that are not volumes, such as instance arrays with a volume shader, have no octree
   * root and step size. */
  if (!(sd->object_flag & SD_OBJECT_HAS_VOLUME)) {
    return;
  }

  if (sd->runtime_flag & SR_BACKFACING) {
    /* Exit volume object: remove from stack. */
    for (int i = 0;; i++) {
      const VolumeStack entry = volume_stack_read<shadow>(state, i);
      if (entry.shader == SHADER_NONE) {
        break;
      }

      if (entry.object == sd->object && entry.shader == sd->shader) {
        volume_stack_exit<shadow>(state, i);
        return;
      }
    }
  }
  else {
    /* Enter volume object: add to stack. */
    uint i;
    for (i = 0;; i++) {
      const VolumeStack entry = volume_stack_read<shadow>(state, i);
      if (entry.shader == SHADER_NONE) {
        break;
      }

      /* Already in the stack? then we have nothing to do. */
      if (entry.object == sd->object && entry.shader == sd->shader) {
        return;
      }
    }

    /* If we exceed the stack limit, ignore. */
    if (i >= kernel_data.volume_stack_size - 1) {
      return;
    }

    /* Add to the end of the stack. */
    const VolumeStack new_entry = {sd->object, sd->shader};
    const VolumeStack empty_entry = {OBJECT_NONE, SHADER_NONE};
    volume_stack_write<shadow>(state, i, new_entry);
    volume_stack_write<shadow>(state, i + 1, empty_entry);
  }
}

/* Clean stack after the last bounce.
 *
 * It is expected that all volumes are closed manifolds, so at the time when ray
 * hits nothing (for example, it is a last bounce which goes to environment) the
 * only expected volume in the stack is the world's one. All the rest volume
 * entries should have been exited already.
 *
 * This isn't always true because of ray intersection precision issues, which
 * could lead us to an infinite non-world volume in the stack, causing render
 * artifacts.
 *
 * Use this function after the last bounce to get rid of all volumes apart from
 * the world's one after the last bounce to avoid render artifacts.
 */
ccl_device_inline void volume_stack_clean(KernelGlobals kg, IntegratorState state)
{
  if (kernel_data.background.volume_shader != SHADER_NONE) {
    /* Keep the world's volume in stack. */
    INTEGRATOR_STATE_ARRAY_WRITE(state, volume_stack, 1, shader) = SHADER_NONE;
  }
  else {
    INTEGRATOR_STATE_ARRAY_WRITE(state, volume_stack, 0, shader) = SHADER_NONE;
  }
}

/* Check if the volume is homogeneous by checking if the shader flag is set or if volume attributes
 * are needed. */
ccl_device_inline bool volume_is_homogeneous(KernelGlobals kg,
                                             const ccl_private VolumeStack &entry)
{
  const int shader_flag = kernel_data_fetch(shaders, (entry.shader & SHADER_MASK)).flags;

  if (shader_flag & SD_HETEROGENEOUS_VOLUME) {
    return false;
  }

  if (shader_flag & SD_NEED_VOLUME_ATTRIBUTES) {
    const int object = entry.object;
    if (object == kernel_data.background.object_index) {
      /* Volume attributes for world is not supported. */
      return true;
    }

    const uint object_flag = kernel_data_fetch(object_flag, object);
    if (object_flag & SD_OBJECT_HAS_VOLUME_ATTRIBUTES) {
      /* If both the shader and the object needs volume attributes, the volume is heterogeneous. */
      return false;
    }
  }

  return true;
}

template<const bool shadow, typename IntegratorGenericState>
ccl_device_inline bool volume_is_homogeneous(KernelGlobals kg, const IntegratorGenericState state)
{
  for (int i = 0;; i++) {
    const VolumeStack entry = volume_stack_read<shadow>(state, i);

    if (entry.shader == SHADER_NONE) {
      return true;
    }

    if (!volume_is_homogeneous(kg, entry)) {
      return false;
    }
  }

  kernel_assert(false);
  return false;
}

template<const bool shadow, typename IntegratorGenericState>
ccl_device float volume_stack_step_size(KernelGlobals kg, const IntegratorGenericState state)
{
  kernel_assert(kernel_data.integrator.volume_ray_marching);

  float step_size = FLT_MAX;

  for (int i = 0;; i++) {
    const VolumeStack entry = volume_stack_read<shadow>(state, i);
    if (entry.shader == SHADER_NONE) {
      break;
    }

    if (!volume_is_homogeneous(kg, entry)) {
      const float object_step_size = kernel_data_fetch(volume_step_size, entry.object);
      step_size = fminf(object_step_size, step_size);
    }
  }

  return step_size;
}

enum VolumeSampleMethod {
  VOLUME_SAMPLE_NONE = 0,
  VOLUME_SAMPLE_DISTANCE = (1 << 0),
  VOLUME_SAMPLE_EQUIANGULAR = (1 << 1),
  VOLUME_SAMPLE_MIS = (VOLUME_SAMPLE_DISTANCE | VOLUME_SAMPLE_EQUIANGULAR),
};

ccl_device VolumeSampleMethod volume_stack_sample_method(KernelGlobals kg, IntegratorState state)
{
  VolumeSampleMethod method = VOLUME_SAMPLE_NONE;

  for (int i = 0;; i++) {
    VolumeStack entry = integrator_state_read_volume_stack(state, i);
    if (entry.shader == SHADER_NONE) {
      break;
    }

    int shader_flag = kernel_data_fetch(shaders, (entry.shader & SHADER_MASK)).flags;

    if (shader_flag & SD_VOLUME_MIS) {
      /* Multiple importance sampling. */
      return VOLUME_SAMPLE_MIS;
    }
    else if (shader_flag & SD_VOLUME_EQUIANGULAR) {
      /* Distance + equiangular sampling -> multiple importance sampling. */
      if (method == VOLUME_SAMPLE_DISTANCE) {
        return VOLUME_SAMPLE_MIS;
      }

      /* Only equiangular sampling. */
      method = VOLUME_SAMPLE_EQUIANGULAR;
    }
    else {
      /* Distance + equiangular sampling -> multiple importance sampling. */
      if (method == VOLUME_SAMPLE_EQUIANGULAR) {
        return VOLUME_SAMPLE_MIS;
      }

      /* Distance sampling only. */
      method = VOLUME_SAMPLE_DISTANCE;
    }
  }

  return method;
}

#endif /* __VOLUME__ */

/* Dielectric Priority Stack
 *
 * Nested dielectrics like glass, water and ice, modeled with overlapping surfaces: the media a
 * path entered through surfaces of shaders with a volume stack priority, with their IOR. Inside
 * a medium of higher priority, the dielectric closures of lower priority surfaces become
 * transparent, and the other surfaces refract with the IOR relative to the medium on the other
 * side. Priority 0 (the default) disables this for a shader. This follows Blender PR #118478,
 * but uses its own small stack instead of the volume stack, which it only updates so that masked
 * media have no volume.
 *
 * An object priority of 0 or more overrides the one of its shaders (as in Karma, where geometry
 * properties beat material properties). Surfaces with neither take the scene default priority.
 * Without a shader priority, a surface only enters the stack when a dielectric closure recorded
 * an IOR and the path did not just pass through its transparency (cutouts, alpha), so fog,
 * volume boundaries and cutout cards never mask the media they are in.
 *
 * Media of equal priority nest (Schmidt and Budge): a surface inside a medium of its own priority
 * refracts against that medium, so overlapping glass of one priority merges. With a scene default
 * priority (Karma priorities in the scene) they do not, as in Karma, where overlapping glass
 * objects of any equal priority refract at each surface. */

/* Priority of the object, else of the shader, else -1. */
ccl_device_inline int dielectric_priority_authored(KernelGlobals kg,
                                                   const int object,
                                                   const int shader)
{
  const int object_priority = kernel_object(object).dielectric_priority;
  if (object_priority >= 0) {
    return object_priority;
  }
  const int priority = kernel_data_fetch(shaders, (shader & SHADER_MASK)).volume_stack_priority;
  return (priority > 0) ? priority : -1;
}

ccl_device_inline int dielectric_priority(KernelGlobals kg, const int object, const int shader)
{
  const int priority = dielectric_priority_authored(kg, object, shader);
  return (priority >= 0) ? priority : kernel_data.integrator.dielectric_default_priority;
}

/* Mask the surface or set the IOR of the medium on its other side, before shader evaluation. */
ccl_device_inline void dielectric_stack_setup_surface(KernelGlobals kg,
                                                      ConstIntegratorState state,
                                                      ccl_private ShaderData *sd)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_DIELECTRIC_PRIORITY)) {
    return;
  }
  const int priority = dielectric_priority(kg, sd->object, sd->shader);
  if (priority == 0) {
    return;
  }

  /* The highest priority medium other than this surface's own is on its other side: the one the
   * path is in when entering, the one it gets into when leaving. */
  const bool skip_ties = kernel_data.integrator.dielectric_default_priority > 0;
  int active_priority = 0;
  float active_ior = 1.0f;
  for (int i = 0; i < MAX_DIELECTRIC_STACK_SIZE; i++) {
    const int shader = INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, shader);
    if (shader == SHADER_NONE) {
      break;
    }
    if (shader == sd->shader &&
        INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, object) == sd->object)
    {
      continue;
    }
    const int entry_priority = dielectric_priority(
        kg, INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, object), shader);
    if (entry_priority > active_priority && !(skip_ties && entry_priority == priority)) {
      active_priority = entry_priority;
      active_ior = INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, ior);
    }
  }

  if (priority < active_priority) {
    sd->runtime_flag |= SR_PRIORITY_MASKED;
  }
  else {
    sd->opposite_ior = active_ior;
  }
}

/* Start a camera path in the media the camera is in (Camera::device_update_media). */
ccl_device_inline void dielectric_stack_init_from_camera(KernelGlobals kg, IntegratorState state)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_DIELECTRIC_PRIORITY)) {
    return;
  }
  for (int i = 0; i < MAX_DIELECTRIC_STACK_SIZE; i++) {
    const KernelCameraMedium medium = kernel_data_fetch(camera_media, i);
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, i, shader) = medium.shader;
    if (medium.shader == SHADER_NONE) {
      break;
    }
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, i, object) = medium.object;
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, i, ior) = medium.ior;
  }
}

#ifdef __VOLUME__
/* Whether crossing the front of the surface enters a medium. Object and default priorities only
 * apply to dielectrics, see above. Thin-walled surfaces set a medium IOR of 0: a sheet has no
 * inside to enter, whatever its priority. */
ccl_device_inline bool dielectric_surface_has_medium(KernelGlobals kg,
                                                     const ccl_private ShaderData *sd)
{
  return sd->medium_ior != 0.0f &&
         (sd->medium_ior != 1.0f ||
          kernel_data_fetch(shaders, (sd->shader & SHADER_MASK)).volume_stack_priority > 0);
}

/* Where media overlap only the one of the highest priority is there, so take the volumes of the
 * others off the volume stack, and put them back when the path leaves that medium. Volumes that
 * are not on the dielectric stack, like fog, stay.
 *
 * `volume_state` holds the volume stack, of the path or of a shadow ray. The dielectric stack is
 * the one of the path. A shadow ray has none, so for one that starts through the surface `sd` the
 * medium of that surface is entered or left here. */
template<const bool shadow, typename IntegratorGenericState>
ccl_device void dielectric_stack_update_volumes(KernelGlobals kg,
                                                ConstIntegratorState state,
                                                IntegratorGenericState volume_state,
                                                const ccl_private ShaderData *sd)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_VOLUME)) {
    return;
  }

  int left_object = OBJECT_NONE;
  int left_shader = SHADER_NONE;
  int active_priority = 0;
  if (sd != nullptr) {
    if (sd->runtime_flag & SR_BACKFACING) {
      left_object = sd->object;
      left_shader = sd->shader;
    }
    else if (dielectric_surface_has_medium(kg, sd)) {
      active_priority = dielectric_priority(kg, sd->object, sd->shader);
    }
  }

  for (int i = 0; i < MAX_DIELECTRIC_STACK_SIZE; i++) {
    const int object = INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, object);
    const int shader = INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, shader);
    if (shader == SHADER_NONE) {
      break;
    }
    if (!(object == left_object && shader == left_shader)) {
      active_priority = max(active_priority, dielectric_priority(kg, object, shader));
    }
  }

  for (int i = 0; i < MAX_DIELECTRIC_STACK_SIZE; i++) {
    const VolumeStack medium = {INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, object),
                                INTEGRATOR_STATE_ARRAY(state, dielectric_stack, i, shader)};
    if (medium.shader == SHADER_NONE) {
      break;
    }
    if (medium.object == left_object && medium.shader == left_shader) {
      continue;
    }
    /* As in volume_stack_enter_exit(). */
    if (!(kernel_data_fetch(shaders, (medium.shader & SHADER_MASK)).flags & SD_HAS_VOLUME) ||
        !(kernel_data_fetch(object_flag, medium.object) & SD_OBJECT_HAS_VOLUME))
    {
      continue;
    }

    const bool masked = dielectric_priority(kg, medium.object, medium.shader) < active_priority;
    uint slot = 0;
    VolumeStack entry = volume_stack_read<shadow>(volume_state, slot);
    while (entry.shader != SHADER_NONE &&
           !(entry.object == medium.object && entry.shader == medium.shader))
    {
      entry = volume_stack_read<shadow>(volume_state, ++slot);
    }

    if (masked && entry.shader != SHADER_NONE) {
      volume_stack_exit<shadow>(volume_state, slot);
    }
    else if (!masked && entry.shader == SHADER_NONE && slot < kernel_data.volume_stack_size - 1) {
      volume_stack_write<shadow>(volume_state, slot, medium);
      volume_stack_write<shadow>(volume_state, slot + 1, {OBJECT_NONE, SHADER_NONE});
    }
  }
}
#endif

/* Enter or leave the medium of the surface after a transmission bounce. */
ccl_device void dielectric_stack_enter_exit(KernelGlobals kg,
                                            IntegratorState state,
                                            const ccl_private ShaderData *sd,
                                            const int label)
{
  if (!(kernel_data.kernel_features & KERNEL_FEATURE_DIELECTRIC_PRIORITY)) {
    return;
  }
  if (dielectric_priority(kg, sd->object, sd->shader) == 0) {
    return;
  }
  /* Object and default priorities do not count when the path passes through transparency. Entering
   * through the transparency of a masked surface still enters, to leave it again on the other
   * side. Only entries are gated: an exit without an entry is ignored, and an entry whose
   * dielectric has no weight at the exit (a mix driven by a texture or the ray type) must still
   * leave. */
  if (!(sd->runtime_flag & SR_BACKFACING) &&
      (!dielectric_surface_has_medium(kg, sd) ||
       (kernel_data_fetch(shaders, (sd->shader & SHADER_MASK)).volume_stack_priority <= 0 &&
        (label & LABEL_TRANSPARENT) && !(sd->runtime_flag & SR_PRIORITY_MASKED))))
  {
    return;
  }

  int found = -1;
  int size = 0;
  for (; size < MAX_DIELECTRIC_STACK_SIZE; size++) {
    const int shader = INTEGRATOR_STATE_ARRAY(state, dielectric_stack, size, shader);
    if (shader == SHADER_NONE) {
      break;
    }
    if (shader == sd->shader &&
        INTEGRATOR_STATE_ARRAY(state, dielectric_stack, size, object) == sd->object)
    {
      found = size;
    }
  }

  if (sd->runtime_flag & SR_BACKFACING) {
    /* Leave: move the last entry into the found one. Leaving a medium that was never entered
     * (stack full) is ignored. */
    if (found != -1) {
      const int last = size - 1;
      INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, found, object) =
          INTEGRATOR_STATE_ARRAY(state, dielectric_stack, last, object);
      INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, found, shader) =
          INTEGRATOR_STATE_ARRAY(state, dielectric_stack, last, shader);
      INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, found, ior) =
          INTEGRATOR_STATE_ARRAY(state, dielectric_stack, last, ior);
      INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, last, shader) = SHADER_NONE;
    }
  }
  else if (found == -1 && size < MAX_DIELECTRIC_STACK_SIZE - 1) {
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, size, object) = sd->object;
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, size, shader) = sd->shader;
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, size, ior) = sd->medium_ior;
    INTEGRATOR_STATE_ARRAY_WRITE(state, dielectric_stack, size + 1, shader) = SHADER_NONE;
  }

#ifdef __VOLUME__
  dielectric_stack_update_volumes<false>(kg, state, state, nullptr);
#endif
}

CCL_NAMESPACE_END
