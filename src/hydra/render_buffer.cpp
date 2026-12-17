/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/render_buffer.h"
#include "hydra/session.h"
#include "util/half.h"
#include "util/math_base.h"
#include "util/tbb.h"
#include "util/time.h"

#include <pxr/base/gf/vec3i.h>
#include <pxr/base/tf/getenv.h>
#include <pxr/base/gf/vec4f.h>

#include <cmath>
#include <cstdio>

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesRenderBuffer::HdCyclesRenderBuffer(const SdfPath &bprimId) : HdRenderBuffer(bprimId) {}

HdCyclesRenderBuffer::~HdCyclesRenderBuffer() = default;

void HdCyclesRenderBuffer::Sync(HdSceneDelegate *sceneDelegate,
                                HdRenderParam *renderParam,
                                HdDirtyBits *dirtyBits)
{
  // husk writes integer render vars ("primid", ...) as zero, but reads float buffers. Outside the
  // viewport (which needs integer IDs for selection), IDs are floats: object pass index, 0 = none.
  _floatIds = !static_cast<const HdCyclesSession *>(renderParam)->IsViewport();

  HdRenderBuffer::Sync(sceneDelegate, renderParam, dirtyBits);
}

void HdCyclesRenderBuffer::Finalize(HdRenderParam *renderParam)
{
  // Remove this render buffer from AOV bindings
  // This ensures that 'OutputDriver' does not attempt to write to it anymore
  static_cast<HdCyclesSession *>(renderParam)->RemoveAovBinding(this);

  HdRenderBuffer::Finalize(renderParam);
}

bool HdCyclesRenderBuffer::Allocate(const GfVec3i &dimensions,
                                    HdFormat format,
                                    bool /*multiSampled*/)
{
  if (dimensions[2] != 1) {
    TF_RUNTIME_ERROR("HdCyclesRenderBuffer::Allocate called with dimensions that are not 2D.");
    return false;
  }

  if (format == HdFormatInt32 && _floatIds) {
    format = HdFormatFloat32;
  }

  const auto lock = LockData();
  if (unsigned(dimensions[0]) == _width && unsigned(dimensions[1]) == _height && format == _format)
  {
    return true;
  }

  if (IsMapped()) {
    TF_RUNTIME_ERROR("HdCyclesRenderBuffer::Allocate called while buffer is mapped.");
    return false;
  }

  _width = dimensions[0];
  _height = dimensions[1];
  _format = format;
  _dataSize = dimensions[0] * dimensions[1] * HdDataSizeOfFormat(format);
  _resourceUsed = false;

  return true;
}

void HdCyclesRenderBuffer::_Deallocate()
{
  const auto lock = LockData();
  _width = 0u;
  _height = 0u;
  _format = HdFormatInvalid;

  _data.clear();
  _data.shrink_to_fit();
  _dataSize = 0;

  _resource = VtValue();
}

void *HdCyclesRenderBuffer::Map()
{
  /* Resizing frees the data the session thread may be writing (the viewport maps the depth AOV
   * on every redraw, right after a resize allocated it again). */
  /* HD_CYCLES_TIMING_LOCK: waits for the output driver's write longer than 1 ms. */
  static const bool timeLock = TfGetenvBool("HD_CYCLES_TIMING_LOCK", false);
  const double start = timeLock ? time_dt() : 0.0;
  const auto lock = LockData();
  if (timeLock) {
    const double waitedMs = (time_dt() - start) * 1000.0;
    if (waitedMs > 1.0) {
      printf("hdCycles timing: render buffer %s Map waited %.3f ms (thread %lu)\n",
             GetId().GetText(),
             waitedMs,
             NativeThreadId());
    }
  }
  // With a resource set (display driver texture) the data holds the final image only
  if (_data.size() != _dataSize) {
    _data.resize(_dataSize);
  }

  ++_mapped;

  return _data.data();
}

void HdCyclesRenderBuffer::Unmap()
{
  --_mapped;
}

bool HdCyclesRenderBuffer::IsMapped() const
{
  return _mapped != 0;
}

void HdCyclesRenderBuffer::Resolve() {}

bool HdCyclesRenderBuffer::IsConverged() const
{
  return _converged;
}

void HdCyclesRenderBuffer::SetConverged(bool converged)
{
  _converged = converged;
}

bool HdCyclesRenderBuffer::IsResourceUsed() const
{
  return _resourceUsed;
}

VtValue HdCyclesRenderBuffer::GetResource(bool multiSampled) const
{
  TF_UNUSED(multiSampled);

  _resourceUsed = true;

  return _resource;
}

void HdCyclesRenderBuffer::SetResource(const VtValue &resource)
{
  _resource = resource;
  _hasResource = !resource.IsEmpty();
}

namespace {

struct SimpleConversion {
  static float convert(const float value)
  {
    return value;
  }
};
struct IdConversion {
  /* Rounded: the ID AOVs are averaged over the samples, which can leave them just below the
   * ID (large polygon indices, adaptive sampling). */
  static int32_t convert(const float value)
  {
    return static_cast<int32_t>(std::lround(value)) - 1;
  }
};
struct UInt8Conversion {
  static uint8_t convert(const float value)
  {
    return isnan_safe(value) ? 0 : float_to_byte(value);
  }
};
struct SInt8Conversion {
  static int8_t convert(const float value)
  {
    return isnan_safe(value) ? 0 :
                               static_cast<int8_t>(std::lround(clamp(value, -1.0f, 1.0f) * 127.f));
  }
};
struct UInt16Conversion {
  static uint16_t convert(const float value)
  {
    return isnan_safe(value) ?
               0 :
               static_cast<uint16_t>(std::lround(clamp(value, 0.0f, 1.0f) * 65535.0f));
  }
};
struct HalfConversion {
  static half convert(const float value)
  {
    return float_to_half_image(value);
  }
};

template<typename SrcT, typename DstT, typename Convertor = SimpleConversion>
void writePixels(const SrcT *srcPtr,
                 const GfVec2i &srcSize,
                 const int srcChannelCount,
                 DstT *dstPtr,
                 const GfVec2i &dstSize,
                 const int dstChannelCount,
                 const Convertor &convertor = {})
{
  const auto writeSize = GfVec2i(GfMin(srcSize[0], dstSize[0]), GfMin(srcSize[1], dstSize[1]));
  const auto writeChannelCount = GfMin(srcChannelCount, dstChannelCount);

  /* Rows in parallel: the viewport writes a 2K half float color AOV on every update. */
  parallel_for(0, writeSize[1], [&](const int y) {
    const SrcT *const srcRow = srcPtr + size_t(y) * srcSize[0] * srcChannelCount;
    DstT *const dstRow = dstPtr + size_t(y) * dstSize[0] * dstChannelCount;
    for (int x = 0; x < writeSize[0]; ++x) {
      for (int c = 0; c < writeChannelCount; ++c) {
        dstRow[x * dstChannelCount + c] = convertor.convert(srcRow[x * srcChannelCount + c]);
      }
      for (int c = writeChannelCount; c < dstChannelCount; ++c) {
        dstRow[x * dstChannelCount + c] = DstT(0);
      }
    }
  });
}

}  // namespace

void HdCyclesRenderBuffer::WritePixels(const float *srcPixels,
                                       const PXR_NS::GfVec2i &srcOffset,
                                       const GfVec2i &srcDims,
                                       const int srcChannels,
                                       bool isId)
{
  uint8_t *dstPixels = _data.data();

  const size_t formatSize = HdDataSizeOfFormat(_format);
  dstPixels += srcOffset[1] * (formatSize * _width) + srcOffset[0] * formatSize;

  switch (_format) {
    case HdFormatUNorm8:
    case HdFormatUNorm8Vec2:
    case HdFormatUNorm8Vec3:
    case HdFormatUNorm8Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  dstPixels,
                  GfVec2i(_width, _height),
                  1 + (_format - HdFormatUNorm8),
                  UInt8Conversion());
      break;

    case HdFormatSNorm8:
    case HdFormatSNorm8Vec2:
    case HdFormatSNorm8Vec3:
    case HdFormatSNorm8Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  dstPixels,
                  GfVec2i(_width, _height),
                  1 + (_format - HdFormatSNorm8),
                  SInt8Conversion());
      break;

    /* husk reads both as unsigned, and Karma writes them alike: 0 to 65535 for 0 to 1. */
    case HdFormatInt16:
    case HdFormatInt16Vec2:
    case HdFormatInt16Vec3:
    case HdFormatInt16Vec4:
    case HdFormatUInt16:
    case HdFormatUInt16Vec2:
    case HdFormatUInt16Vec3:
    case HdFormatUInt16Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  reinterpret_cast<uint16_t *>(dstPixels),
                  GfVec2i(_width, _height),
                  int(HdGetComponentCount(_format)),
                  UInt16Conversion());
      break;

    case HdFormatFloat16:
    case HdFormatFloat16Vec2:
    case HdFormatFloat16Vec3:
    case HdFormatFloat16Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  reinterpret_cast<half *>(dstPixels),
                  GfVec2i(_width, _height),
                  1 + (_format - HdFormatFloat16),
                  HalfConversion());
      break;

    case HdFormatFloat32:
    case HdFormatFloat32Vec2:
    case HdFormatFloat32Vec3:
    case HdFormatFloat32Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  reinterpret_cast<float *>(dstPixels),
                  GfVec2i(_width, _height),
                  1 + (_format - HdFormatFloat32));
      break;

    case HdFormatInt32:
      // Special case for ID AOVs (see 'HdCyclesMesh::Sync')
      if (isId) {
        writePixels(srcPixels,
                    srcDims,
                    srcChannels,
                    reinterpret_cast<int *>(dstPixels),
                    GfVec2i(_width, _height),
                    1,
                    IdConversion());
      }
      else {
        writePixels(srcPixels,
                    srcDims,
                    srcChannels,
                    reinterpret_cast<int *>(dstPixels),
                    GfVec2i(_width, _height),
                    1);
      }
      break;
    case HdFormatInt32Vec2:
    case HdFormatInt32Vec3:
    case HdFormatInt32Vec4:
      writePixels(srcPixels,
                  srcDims,
                  srcChannels,
                  reinterpret_cast<int *>(dstPixels),
                  GfVec2i(_width, _height),
                  1 + (_format - HdFormatInt32));
      break;

    default:
      TF_RUNTIME_ERROR("HdCyclesRenderBuffer::WritePixels called with unsupported format.");
      break;
  }
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
