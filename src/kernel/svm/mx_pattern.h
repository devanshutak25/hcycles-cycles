/* SPDX-FileCopyrightText: 2009-2010 Sony Pictures Imageworks Inc., et al. All Rights Reserved.
 * SPDX-FileCopyrightText: Contributors to the MaterialX Project
 * SPDX-FileCopyrightText: 2022 mmikk
 * SPDX-FileCopyrightText: 2026 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 AND BSD-3-Clause AND MIT */

/* MaterialX pattern nodes with the integer hashes of MaterialX's reference implementation, so
 * the patterns match MaterialX (and Karma, whose VEX mx_perlin / mx_cellnoise are the same):
 *
 * - Noise: perlin and fractal noise with vector3 outputs, cell noise and worley noise. Ported
 *   from MaterialX's genglsl lib/mx_noise.glsl, itself a port of Open Shading Language's noise
 *   (oslnoise.h, BSD-3-Clause).
 * - Flake: MaterialX's flake2d / flake3d, from Houdini's VEX mxstd.h mx_flake (the same code as
 *   genglsl lib/mx_flake.glsl, with the normalized shading frame Karma uses).
 * - Hex tiling coordinates: MaterialX's mx_hextile_coord (VEX mxstd.h, Mikkelsen, "Practical
 *   Real-Time Hex-Tiling", JCGT 2022) and Karma's hex tiling (Houdini's glsl houlib
 *   hextiling.func, from https://github.com/mmikk/hextile-demo, MIT license). The texture lookups
 *   stay regular image nodes; this node outputs their coordinates and the blend weights. */

#pragma once

#include "kernel/svm/util.h"

#include "util/hash.h"

CCL_NAMESPACE_BEGIN

/* **** Hashes **** */

ccl_device_inline float mx_bits_to_01(const uint bits)
{
  return uint_to_float_incl(bits);
}

ccl_device_inline uint mx_rotl32(const uint x, const int k)
{
  return (x << k) | (x >> (32 - k));
}

/* MaterialX mx_hash_int with 5 arguments (Jenkins lookup3; util/hash.h has up to 4). */
ccl_device_inline uint mx_hash_uint5(const uint x, const uint y, const uint z, uint w, uint v)
{
  uint a = 0xdeadbeef + (5 << 2) + 13;
  uint b = a;
  uint c = a;
  a += x;
  b += y;
  c += z;
  a -= c;
  a ^= mx_rotl32(c, 4);
  c += b;
  b -= a;
  b ^= mx_rotl32(a, 6);
  a += c;
  c -= b;
  c ^= mx_rotl32(b, 8);
  b += a;
  a -= c;
  a ^= mx_rotl32(c, 16);
  c += b;
  b -= a;
  b ^= mx_rotl32(a, 19);
  a += c;
  c -= b;
  c ^= mx_rotl32(b, 4);
  b += a;
  a += w;
  b += v;
  c ^= b;
  c -= mx_rotl32(b, 14);
  a ^= c;
  a -= mx_rotl32(c, 11);
  b ^= a;
  b -= mx_rotl32(a, 25);
  c ^= b;
  c -= mx_rotl32(b, 16);
  a ^= c;
  a -= mx_rotl32(c, 4);
  b ^= a;
  b -= mx_rotl32(a, 14);
  c ^= b;
  c -= mx_rotl32(b, 24);
  return c;
}

/* mx_cell_noise_float / mx_cell_noise_vec3 of integer cells. The vec3 variant of 3 ints is
 * MaterialX's bjmix + bjfinal(a + k, b, c), which is hash_uint4(x, y, z, k). */
ccl_device_inline float mx_cell_float(const int x, const int y)
{
  return mx_bits_to_01(hash_uint2(x, y));
}

ccl_device_inline float mx_cell_float(const int x, const int y, const int z)
{
  return mx_bits_to_01(hash_uint3(x, y, z));
}

ccl_device_inline float mx_cell_float(const int x, const int y, const int z, const int w)
{
  return mx_bits_to_01(hash_uint4(x, y, z, w));
}

/* The first 2 components of mx_cell_vec3(x, y). */
ccl_device_inline float2 mx_cell_vec2(const int x, const int y)
{
  return make_float2(mx_bits_to_01(hash_uint3(x, y, 0)), mx_bits_to_01(hash_uint3(x, y, 1)));
}

ccl_device_inline float3 mx_cell_vec3(const int x, const int y)
{
  return make_float3(mx_bits_to_01(hash_uint3(x, y, 0)),
                     mx_bits_to_01(hash_uint3(x, y, 1)),
                     mx_bits_to_01(hash_uint3(x, y, 2)));
}

ccl_device_inline float3 mx_cell_vec3(const int x, const int y, const int z)
{
  return make_float3(mx_bits_to_01(hash_uint4(x, y, z, 0)),
                     mx_bits_to_01(hash_uint4(x, y, z, 1)),
                     mx_bits_to_01(hash_uint4(x, y, z, 2)));
}

ccl_device_inline float3 mx_cell_vec3(const int x, const int y, const int z, const int w)
{
  return make_float3(mx_bits_to_01(mx_hash_uint5(x, y, z, w, 0)),
                     mx_bits_to_01(mx_hash_uint5(x, y, z, w, 1)),
                     mx_bits_to_01(mx_hash_uint5(x, y, z, w, 2)));
}

ccl_device_inline int mx_floor(const float x)
{
  return (int)floorf(x);
}

/* **** Perlin and fractal noise **** */

ccl_device_inline float mx_fade(const float t)
{
  return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

ccl_device_inline float mx_gradient(uint h, const float x, const float y)
{
  h &= 7;
  const float u = h < 4 ? x : y;
  const float v = 2.0f * (h < 4 ? y : x);
  return ((h & 1) ? -u : u) + ((h & 2) ? -v : v);
}

ccl_device_inline float mx_gradient(uint h, const float x, const float y, const float z)
{
  h &= 15;
  const float u = h < 8 ? x : y;
  const float v = h < 4 ? y : ((h == 12) || (h == 14)) ? x : z;
  return ((h & 1) ? -u : u) + ((h & 2) ? -v : v);
}

/* Three gradients from the low 3 bytes of one hash (mx_hash_vec3). The float noise uses the low
 * bits only, so it is the x component. */
ccl_device_inline float3 mx_gradient_vec3(const uint h, const float x, const float y)
{
  return make_float3(mx_gradient(h, x, y),
                     mx_gradient((h >> 8) & 0xFF, x, y),
                     mx_gradient((h >> 16) & 0xFF, x, y));
}

ccl_device_inline float3 mx_gradient_vec3(const uint h, const float x, const float y, float z)
{
  return make_float3(mx_gradient(h, x, y, z),
                     mx_gradient((h >> 8) & 0xFF, x, y, z),
                     mx_gradient((h >> 16) & 0xFF, x, y, z));
}

ccl_device_noinline float3 mx_perlin_2d(const float3 p)
{
  int X;
  int Y;
  const float fx = floorfrac(p.x, &X);
  const float fy = floorfrac(p.y, &Y);
  const float s = mx_fade(fx);
  const float t = mx_fade(fy);
  const float3 v0 = mx_gradient_vec3(hash_uint2(X, Y), fx, fy);
  const float3 v1 = mx_gradient_vec3(hash_uint2(X + 1, Y), fx - 1.0f, fy);
  const float3 v2 = mx_gradient_vec3(hash_uint2(X, Y + 1), fx, fy - 1.0f);
  const float3 v3 = mx_gradient_vec3(hash_uint2(X + 1, Y + 1), fx - 1.0f, fy - 1.0f);
  const float s1 = 1.0f - s;
  return 0.6616f * ((1.0f - t) * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s));
}

ccl_device_noinline float3 mx_perlin_3d(const float3 p)
{
  int X;
  int Y;
  int Z;
  const float fx = floorfrac(p.x, &X);
  const float fy = floorfrac(p.y, &Y);
  const float fz = floorfrac(p.z, &Z);
  const float s = mx_fade(fx);
  const float t = mx_fade(fy);
  const float r = mx_fade(fz);
  const float3 v0 = mx_gradient_vec3(hash_uint3(X, Y, Z), fx, fy, fz);
  const float3 v1 = mx_gradient_vec3(hash_uint3(X + 1, Y, Z), fx - 1.0f, fy, fz);
  const float3 v2 = mx_gradient_vec3(hash_uint3(X, Y + 1, Z), fx, fy - 1.0f, fz);
  const float3 v3 = mx_gradient_vec3(hash_uint3(X + 1, Y + 1, Z), fx - 1.0f, fy - 1.0f, fz);
  const float3 v4 = mx_gradient_vec3(hash_uint3(X, Y, Z + 1), fx, fy, fz - 1.0f);
  const float3 v5 = mx_gradient_vec3(hash_uint3(X + 1, Y, Z + 1), fx - 1.0f, fy, fz - 1.0f);
  const float3 v6 = mx_gradient_vec3(hash_uint3(X, Y + 1, Z + 1), fx, fy - 1.0f, fz - 1.0f);
  const float3 v7 = mx_gradient_vec3(
      hash_uint3(X + 1, Y + 1, Z + 1), fx - 1.0f, fy - 1.0f, fz - 1.0f);
  const float s1 = 1.0f - s;
  const float t1 = 1.0f - t;
  const float r1 = 1.0f - r;
  return 0.9820f * (r1 * (t1 * (v0 * s1 + v1 * s) + t * (v2 * s1 + v3 * s)) +
                    r * (t1 * (v4 * s1 + v5 * s) + t * (v6 * s1 + v7 * s)));
}

ccl_device_inline float3 mx_perlin(const float3 p, const uint dimensions)
{
  return dimensions == 2 ? mx_perlin_2d(p) : mx_perlin_3d(p);
}

ccl_device_noinline float3 mx_fractal(float3 p,
                                      const uint dimensions,
                                      int octaves,
                                      const float lacunarity,
                                      const float diminish)
{
  /* MaterialX has no limit; the positions are meaningless in float long before 64 octaves. */
  octaves = min(octaves, 64);
  float3 result = zero_float3();
  float amplitude = 1.0f;
  for (int i = 0; i < octaves; i++) {
    result += amplitude * mx_perlin(p, dimensions);
    amplitude *= diminish;
    p *= lacunarity;
  }
  return result;
}

/* **** Worley noise (Euclidean distance) **** */

ccl_device_inline void mx_worley_sort(const float dist, ccl_private float3 &sqdist)
{
  if (dist < sqdist.x) {
    sqdist.z = sqdist.y;
    sqdist.y = sqdist.x;
    sqdist.x = dist;
  }
  else if (dist < sqdist.y) {
    sqdist.z = sqdist.y;
    sqdist.y = dist;
  }
  else if (dist < sqdist.z) {
    sqdist.z = dist;
  }
}

/* The squared distances to the 3 nearest cell points, and the nearest one relative to p. */
ccl_device_noinline float3 mx_worley_2d(const float3 p,
                                        const float jitter,
                                        ccl_private float3 &minpos)
{
  int X;
  int Y;
  const float lx = floorfrac(p.x, &X);
  const float ly = floorfrac(p.y, &Y);
  float3 sqdist = make_float3(1e6f);
  minpos = zero_float3();
  for (int x = -1; x <= 1; x++) {
    for (int y = -1; y <= 1; y++) {
      const float2 off = (mx_cell_vec2(X + x, Y + y) - 0.5f) * jitter + 0.5f;
      const float cx = (float(x) + off.x) - lx;
      const float cy = (float(y) + off.y) - ly;
      const float dist = cx * cx + cy * cy;
      if (dist < sqdist.x) {
        minpos = make_float3(cx, cy, 0.0f);
      }
      mx_worley_sort(dist, sqdist);
    }
  }
  return sqdist;
}

ccl_device_noinline float3 mx_worley_3d(const float3 p,
                                        const float jitter,
                                        ccl_private float3 &minpos)
{
  int X;
  int Y;
  int Z;
  const float3 local = make_float3(floorfrac(p.x, &X), floorfrac(p.y, &Y), floorfrac(p.z, &Z));
  float3 sqdist = make_float3(1e6f);
  minpos = zero_float3();
  for (int x = -1; x <= 1; x++) {
    for (int y = -1; y <= 1; y++) {
      for (int z = -1; z <= 1; z++) {
        const float3 off = (mx_cell_vec3(X + x, Y + y, Z + z) - 0.5f) * jitter + 0.5f;
        const float3 cellpos = (make_float3(float(x), float(y), float(z)) + off) - local;
        const float dist = dot(cellpos, cellpos);
        if (dist < sqdist.x) {
          minpos = cellpos;
        }
        mx_worley_sort(dist, sqdist);
      }
    }
  }
  return sqdist;
}

ccl_device_noinline void svm_node_mx_noise(ccl_private float *ccl_restrict stack,
                                           const ccl_global SVMNodeMxNoise &ccl_restrict node)
{
  const float3 p = stack_load(stack, node.position);
  const uint dims = node.dimensions;
  float value = 0.0f;
  float3 vec = zero_float3();
  switch (node.noise_type) {
    case NODE_MX_NOISE_PERLIN:
      vec = mx_perlin(p, dims);
      value = vec.x;
      break;
    case NODE_MX_NOISE_FRACTAL:
      vec = mx_fractal(p,
                       dims,
                       (int)stack_load(stack, node.octaves),
                       stack_load(stack, node.lacunarity),
                       stack_load(stack, node.diminish));
      value = vec.x;
      break;
    case NODE_MX_NOISE_CELL:
      if (dims == 2) {
        value = mx_cell_float(mx_floor(p.x), mx_floor(p.y));
        vec = mx_cell_vec3(mx_floor(p.x), mx_floor(p.y));
      }
      else {
        value = mx_cell_float(mx_floor(p.x), mx_floor(p.y), mx_floor(p.z));
        vec = mx_cell_vec3(mx_floor(p.x), mx_floor(p.y), mx_floor(p.z));
      }
      break;
    case NODE_MX_NOISE_WORLEY: {
      const float jitter = stack_load(stack, node.jitter);
      float3 minpos;
      const float3 sqdist = dims == 2 ? mx_worley_2d(p, jitter, minpos) :
                                        mx_worley_3d(p, jitter, minpos);
      if (node.style == 1) {
        /* Solid: the cell noise of the nearest cell. */
        const float3 q = minpos + p;
        if (dims == 2) {
          value = mx_cell_float(mx_floor(q.x), mx_floor(q.y));
          vec = mx_cell_vec3(mx_floor(q.x), mx_floor(q.y));
        }
        else {
          value = mx_cell_float(mx_floor(q.x), mx_floor(q.y), mx_floor(q.z));
          vec = mx_cell_vec3(mx_floor(q.x), mx_floor(q.y), mx_floor(q.z));
        }
      }
      else {
        vec = sqrt(sqdist);
        value = vec.x;
      }
      break;
    }
  }
  if (stack_valid(node.value_offset)) {
    stack_store_float(stack, node.value_offset, value);
  }
  if (stack_valid(node.vector_offset)) {
    stack_store_float3(stack, node.vector_offset, vec);
  }
}

/* **** Flake **** */

/* "Fast Random Rotation Matrices" by James Arvo, Graphics Gems3 P.117 */
ccl_device_inline float3 mx_rotate_flake(const float3 p, const float3 i)
{
  const float theta = M_2PI_F * i.x;
  const float phi = M_2PI_F * i.y;
  const float z = i.z * 2.0f;

  const float r = sqrtf(z);
  const float vx = sinf(phi) * r;
  const float vy = cosf(phi) * r;
  const float vz = sqrtf(2.0f - z);

  const float s_theta = sinf(theta);
  const float c_theta = cosf(theta);
  const float sx = vx * c_theta - vy * s_theta;
  const float sy = vx * s_theta + vy * c_theta;

  return make_float3((vx * sx - c_theta) * p.x + (vy * sx + s_theta) * p.y + (vz * sx) * p.z,
                     (vx * sy - s_theta) * p.x + (vy * sy - c_theta) * p.y + (vz * sy) * p.z,
                     (vx * vz) * p.x + (vy * vz) * p.y + (1.0f - z) * p.z);
}

ccl_device_inline float mx_flake_density_to_probability(const float x)
{
  /* Constants for a numerically fitted curve to the observed flake noise density. */
  const float a = -26.19771808f;
  const float b = 26.39663835f;
  const float c = 85.53857017f;
  const float d = -102.35069432f;
  const float e = -101.42634862f;
  const float f = 118.45082288f;
  const float xx = x * x;
  return (a * xx + b * x) / (c * xx * x + d * xx + e * x + f);
}

ccl_device_noinline void svm_node_mx_flake(ccl_private float *ccl_restrict stack,
                                           const ccl_global SVMNodeMxFlake &ccl_restrict node)
{
  const float size = stack_load(stack, node.size);
  const float roughness = stack_load(stack, node.roughness);
  const float probability = mx_flake_density_to_probability(
      clamp(stack_load(stack, node.coverage), 0.0f, 1.0f));
  const float3 N = safe_normalize(stack_load(stack, node.normal));
  const float flake_diameter = 1.5f / sqrtf(3.0f);

  const float3 fP = stack_load(stack, node.position) / size;
  const int bx = mx_floor(fP.x);
  const int by = mx_floor(fP.y);
  const int bz = mx_floor(fP.z);

  /* Flake priority in [0..1], 0: no flake; higher priority flakes shadow those below. */
  float flake_priority = 0.0f;
  int cx = 0;
  int cy = 0;
  int cz = 0;
  for (int i = -1; i < 2; i++) {
    for (int j = -1; j < 2; j++) {
      for (int k = -1; k < 2; k++) {
        const int x = bx + i;
        const int y = by + j;
        const int z = bz + k;
        float3 PP = fP - make_float3(float(x), float(y), float(z)) - 0.5f;
        if (dot(PP, PP) >= flake_diameter * flake_diameter * 3.0f) {
          continue;
        }
        if (mx_cell_float(x, y, z) > probability) {
          continue;
        }
        const float priority = mx_cell_float(x, y, z, 3);
        if (priority < flake_priority) {
          continue;
        }
        PP = mx_rotate_flake(PP, mx_cell_vec3(x, y, z));
        if (fabsf(PP.x) <= flake_diameter && fabsf(PP.y) <= flake_diameter &&
            fabsf(PP.z) <= flake_diameter)
        {
          flake_priority = priority;
          cx = x;
          cy = y;
          cz = z;
        }
      }
    }
  }

  float id = 0.0f;
  float rand = 0.0f;
  float3 flake_normal = N;
  if (flake_priority > 0.0f) {
    /* A flake normal importance sampled from a GGX distribution with the roughness. */
    const float3 flake_noise = mx_cell_vec3(cx, cy, cz, 2);
    const float xi0 = flake_noise.x;
    const float xi1 = flake_noise.y;
    rand = flake_noise.z;
    id = floorf(rand * 16777215.0f);

    const float phi = M_2PI_F * xi0;
    /* xi1 can be exactly 1. */
    const float tan_theta = roughness * roughness * sqrtf(xi1) / sqrtf(max(1.0f - xi1, 1e-7f));
    const float sin_theta = tan_theta / sqrtf(1.0f + tan_theta * tan_theta);
    const float cos_theta = sqrtf(1.0f - sin_theta * sin_theta);
    /* A zero tangent (no UVs, point clouds) must not give NaN. */
    const float3 T = safe_normalize(stack_load(stack, node.tangent));
    float3 B = stack_load(stack, node.bitangent);
    B = is_zero(B) ? cross(N, T) : safe_normalize(B);
    flake_normal = safe_normalize(T * cosf(phi) * sin_theta + B * sinf(phi) * sin_theta +
                                  N * cos_theta);
  }

  if (stack_valid(node.id_offset)) {
    stack_store_float(stack, node.id_offset, id);
  }
  if (stack_valid(node.rand_offset)) {
    stack_store_float(stack, node.rand_offset, rand);
  }
  if (stack_valid(node.presence_offset)) {
    stack_store_float(stack, node.presence_offset, flake_priority);
  }
  if (stack_valid(node.normal_offset)) {
    stack_store_float3(stack, node.normal_offset, flake_normal);
  }
}

/* **** Hex tiling coordinates **** */

ccl_device_inline float mx_fmod1(const float x)
{
  return x - truncf(x);
}

/* https://www.shadertoy.com/view/4djSRW, with VEX's truncating fmod. */
ccl_device_inline float2 mx_hextile_hash(const float px, const float py)
{
  float3 p3 = make_float3(mx_fmod1(px * 0.1031f), mx_fmod1(py * 0.1030f), mx_fmod1(px * 0.0973f));
  p3 += make_float3(dot(p3, make_float3(p3.y, p3.z, p3.x) + 33.33f));
  return make_float2(mx_fmod1((p3.x + p3.y) * p3.z), mx_fmod1((p3.x + p3.z) * p3.y));
}

/* Christophe Schlick, "Fast Alternatives to Perlin's Bias and Gain Functions", Graphics Gems IV. */
ccl_device_inline float mx_schlick_gain(const float x, const float r)
{
  const float rr = clamp(r, 0.001f, 0.999f);
  const float a = (1.0f / rr - 2.0f) * (1.0f - 2.0f * x);
  return (x < 0.5f) ? x / (a + 1.0f) : (a - x) / (a - 1.0f);
}

/* Karma's gain3: an S-curve on the weights, normalized. */
ccl_device_inline float mx_karma_gain(const float x, const float k)
{
  return x < 0.5f ? 0.5f * powf(max(0.0f, 2.0f * x), k) :
                    1.0f - 0.5f * powf(max(0.0f, 2.0f - 2.0f * x), k);
}

ccl_device_inline float3 mx_normalize_sum(const float3 w)
{
  const float sum = w.x + w.y + w.z;
  return sum > 0.0f ? w / sum : w;
}

/* The derivative of a tile coordinate: the 2D rotation by (cs, si) and the scale of the tile. */
ccl_device_inline float3 mx_hextile_derivative(const float3 d,
                                               const float cs,
                                               const float si,
                                               const float scale)
{
  return make_float3((d.x * cs - d.y * si) * scale, (d.x * si + d.y * cs) * scale, 0.0f);
}

template<typename Float3Type>
ccl_device_inline void mx_hextile_store(ccl_private float *ccl_restrict stack,
                                        const uint offset,
                                        const float3 value,
                                        const float3 dx = zero_float3(),
                                        const float3 dy = zero_float3())
{
  if (!stack_valid(offset)) {
    return;
  }
  if constexpr (is_dual_v<Float3Type>) {
    stack_store(stack, offset, dual3(value, dx, dy));
  }
  else {
    stack_store_float3(stack, offset, value);
  }
}

/* With dual3, the coordinates get the input's derivatives, so the image lookups filter. The
 * other outputs get zero derivatives. */
template<typename Float3Type>
ccl_device_noinline void svm_node_mx_hextile(ccl_private float *ccl_restrict stack,
                                             const ccl_global SVMNodeMxHextile &ccl_restrict node)
{
  const Float3Type vector = stack_load<Float3Type>(stack, node.vector);
  float3 coord;
  float3 dcoord_dx = zero_float3();
  float3 dcoord_dy = zero_float3();
  if constexpr (is_dual_v<Float3Type>) {
    coord = vector.val;
    dcoord_dx = vector.dx;
    dcoord_dy = vector.dy;
  }
  else {
    coord = vector;
  }
  const bool karma = node.mode == NODE_MX_HEXTILE_KARMA;
  const float rotation = stack_load(stack, node.rotation);
  const float scale = stack_load(stack, node.scale);

  /* Skew into the simplex triangle grid: MaterialX skews x by y, Karma y by x. */
  const float sx = coord.x * (karma ? 3.4641016151377544f : sqrtf(3.0f) * 2.0f);
  const float sy = coord.y * (karma ? 3.4641016151377544f : sqrtf(3.0f) * 2.0f);
  const float kx = karma ? sx : sx + sy * -0.57735027f;
  const float ky = karma ? -0.57735027f * sx + 1.15470054f * sy : sy * 1.15470054f;
  const float base_x = floorf(kx);
  const float base_y = floorf(ky);
  const float fx = kx - base_x;
  const float fy = ky - base_y;
  const float fz = 1.0f - fx - fy;
  const float s = (-fz < 0.0f) ? 0.0f : 1.0f;
  const float s2 = 2.0f * s - 1.0f;
  const float3 weights = make_float3(-fz * s2, s - fy * s2, s - fx * s2);
  const float ids_x[3] = {base_x + s, base_x + s, base_x + 1.0f - s};
  const float ids_y[3] = {base_y + s, base_y + 1.0f - s, base_y + s};

  float3 coords[3];
  float3 coords_dx[3];
  float3 coords_dy[3];
  float rotations[3];
  if (karma) {
    const float rand_rotation = stack_load(stack, node.rand_rotation);
    const float rand_scale = stack_load(stack, node.rand_scale);
    const int seed = (int)stack_load(stack, node.seed);
    const float angle_offset = rotation * (M_PI_F / 180.0f) +
                               stack_load(stack, node.direction_angle);
    const float glob_scale = 1.0f / max(0.0001f, scale);
    for (int i = 0; i < 3; i++) {
      const float vx = ids_x[i];
      const float vy = ids_y[i];
      const int ix = (int)vx;
      const int iy = (int)vy;
      float rand_angle = fabsf(vx * vy) + fabsf(vx + vy) + M_PI_F +
                         mx_cell_float(ix, iy, seed & 0x7FFFFF) * M_2PI_F;
      rand_angle = rand_angle - M_2PI_F * floorf(rand_angle / M_2PI_F);
      if (rand_angle < 0.0f) {
        rand_angle += M_2PI_F;
      }
      if (rand_angle > M_PI_F) {
        rand_angle -= M_2PI_F;
      }
      const float angle = angle_offset + rand_angle * rand_rotation;
      const float cen_x = vx * 0.2886751345948129f;
      const float cen_y = (0.5f * vx + 0.866025402569f * vy) * 0.2886751345948129f;
      const float tile_scale = (1.0f + mx_cell_float(ix, iy, (seed + 1) & 0x7FFFFF) * rand_scale) *
                               glob_scale;
      const float3 off = mx_cell_vec3(ix, iy, (seed + 2) & 0x7FFFFF);
      const float dx = coord.x - cen_x;
      const float dy = coord.y - cen_y;
      const float cs = cosf(angle);
      const float si = sinf(angle);
      /* GLSL mat2(cs, -si, si, cs) * d: a rotation of the coordinates by -angle. */
      coords[i] = make_float3((cs * dx + si * dy) * tile_scale + cen_x + off.x,
                              (-si * dx + cs * dy) * tile_scale + cen_y + off.y,
                              0.0f);
      coords_dx[i] = mx_hextile_derivative(dcoord_dx, cs, -si, tile_scale);
      coords_dy[i] = mx_hextile_derivative(dcoord_dy, cs, -si, tile_scale);
      rotations[i] = -angle;
    }
  }
  else {
    const float3 rotation_range = stack_load(stack, node.rotation_range);
    const float3 scale_range = stack_load(stack, node.scale_range);
    const float3 offset_range = stack_load(stack, node.offset_range);
    const float offset = stack_load(stack, node.offset);
    const float sqrt3_2 = sqrtf(3.0f) * 2.0f;
    const float rmin = rotation_range.x * (M_PI_F / 180.0f);
    const float rmax = rotation_range.y * (M_PI_F / 180.0f);
    for (int i = 0; i < 3; i++) {
      const float ctr_x = (ids_x[i] + ids_y[i] * 0.5f) / sqrt3_2;
      const float ctr_y = (ids_y[i] / 1.15470054f) / sqrt3_2;
      /* The seed offset avoids some zeros. */
      const float2 rnd = mx_hextile_hash(ids_x[i] + 0.12345f, ids_y[i] + 0.12345f);
      const float angle = mix(rmin, rmax, rnd.x * rotation);
      const float tile_scale = mix(1.0f, mix(scale_range.x, scale_range.y, rnd.y), scale);
      const float off_x = mix(offset_range.x, offset_range.y, rnd.x * offset);
      const float off_y = mix(offset_range.x, offset_range.y, rnd.y * offset);
      const float dx = coord.x - ctr_x;
      const float dy = coord.y - ctr_y;
      const float cs = cosf(angle);
      const float si = sinf(angle);
      coords[i] = make_float3((dx * cs - dy * si) / tile_scale + ctr_x + off_x,
                              (dx * si + dy * cs) / tile_scale + ctr_y + off_y,
                              0.0f);
      coords_dx[i] = mx_hextile_derivative(dcoord_dx, cs, si, 1.0f / tile_scale);
      coords_dy[i] = mx_hextile_derivative(dcoord_dy, cs, si, 1.0f / tile_scale);
      rotations[i] = angle;
    }
  }

  mx_hextile_store<Float3Type>(stack, node.coord1_offset, coords[0], coords_dx[0], coords_dy[0]);
  mx_hextile_store<Float3Type>(stack, node.coord2_offset, coords[1], coords_dx[1], coords_dy[1]);
  mx_hextile_store<Float3Type>(stack, node.coord3_offset, coords[2], coords_dx[2], coords_dy[2]);
  mx_hextile_store<Float3Type>(stack, node.weights_offset, weights);
  mx_hextile_store<Float3Type>(
      stack, node.rotations_offset, make_float3(rotations[0], rotations[1], rotations[2]));
  if (!stack_valid(node.blend_offset) && !stack_valid(node.hex_weights_offset)) {
    return;
  }

  /* Blend weights from the luminance weights of the 3 lookups. */
  const float3 lum = mix(one_float3(),
                         stack_load(stack, node.luminance),
                         stack_load(stack, node.falloff_contrast));
  const float falloff = stack_load(stack, node.falloff);
  /* A negative exponent or falloff (Karma's weightexp, contrast) would give inf / inf = NaN. */
  float3 w = mx_normalize_sum(lum * power(weights, max(stack_load(stack, node.exponent), 0.0f)));
  if (falloff != 0.5f) {
    if (karma) {
      const float k = max(-log2f(max(1.0f - falloff, 0.0001f)), 0.0f);
      w = mx_normalize_sum(
          make_float3(mx_karma_gain(w.x, k), mx_karma_gain(w.y, k), mx_karma_gain(w.z, k)));
    }
    else {
      w = mx_normalize_sum(make_float3(mx_schlick_gain(w.x, falloff),
                                       mx_schlick_gain(w.y, falloff),
                                       mx_schlick_gain(w.z, falloff)));
    }
  }
  mx_hextile_store<Float3Type>(stack, node.blend_offset, w);
  if (stack_valid(node.hex_weights_offset)) {
    float3 hex = w;
    if (karma) {
      /* Karma's weights output (produce_hexweigths): tile i writes channel ch[i], so each hex keeps
       * one channel. */
      float v1 = fmodf(ids_x[0] - ids_y[0], 3.0f);
      if (v1 < 0.0f) {
        v1 += 3.0f;
      }
      const float vh = v1 < 2.0f ? v1 + 1.0f : 0.0f;
      const float vl = v1 > 0.0f ? v1 - 1.0f : 2.0f;
      const float v2 = ids_x[0] < ids_x[2] ? vl : vh;
      const float v3 = ids_x[0] < ids_x[2] ? vh : vl;
      hex = make_float3(v3 == 0.0f ? w.z : (v2 == 0.0f ? w.y : w.x),
                        v3 == 1.0f ? w.z : (v2 == 1.0f ? w.y : w.x),
                        v3 == 2.0f ? w.z : (v2 == 2.0f ? w.y : w.x));
    }
    mx_hextile_store<Float3Type>(stack, node.hex_weights_offset, hex);
  }
}

CCL_NAMESPACE_END
