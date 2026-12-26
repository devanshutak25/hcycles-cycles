/* SPDX-FileCopyrightText: 2022 NVIDIA Corporation
 * SPDX-FileCopyrightText: 2022 Blender Foundation
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/field.h"
#include "hydra/util.h"

#include "util/log.h"

#include <exception>
#include <string_view>

#ifdef WITH_OPENVDB
#  ifdef WITH_HOUDINI_VOLUMES
#    include "hydra/houdini_volume.h"
#  endif
#  include "hydra/session.h"
#  include "scene/image_vdb.h"
#  include "scene/scene.h"
#  include "util/openvdb.h"

#  include <openvdb/tools/GridTransformer.h>

#  include <algorithm>
#  include <cmath>
#  include <fstream>
#endif

#include <pxr/imaging/hd/sceneDelegate.h>
#include <pxr/imaging/hd/volumeFieldSchema.h>
#include <pxr/usd/sdf/assetPath.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

#ifdef WITH_OPENVDB
namespace {

/* Blender's Simplify Volume Resolution (BKE volume.cc create_grid_with_changed_resolution):
 * resample by a factor with a box filter, then keep the old index to object transform scaled by
 * the factor and moved by half a new voxel. */
struct ResampleGridOp {
  float factor;
  openvdb::GridBase::ConstPtr result;

  template<typename GridType, typename FloatDataType, const int channels>
  bool operator()(const typename GridType::ConstPtr &grid)
  {
    /* shortcut: RGBA grids keep full resolution (Houdini and OpenVDB files give float and vector
     * fields), resample them too if a client sends them. */
    if constexpr (channels == 4) {
      return false;
    }
    else {
      openvdb::Mat4R xform;
      xform.setToScale(openvdb::Vec3R(factor));
      const openvdb::tools::GridTransformer transformer{xform};
      typename GridType::Ptr newGrid = grid->copyWithNewTree();
      transformer.transformGrid<openvdb::tools::BoxSampler>(*grid, *newGrid);
      newGrid->transform() = grid->transform();
      newGrid->transform().preScale(1.0 / factor);
      newGrid->transform().postTranslate(-newGrid->voxelSize() / 2.0);
      result = newGrid;
      return true;
    }
  }
};

/* Cycles places a grid with one matrix, but the voxels of a tapered Houdini volume and of a
 * frustum VDB get narrower towards one end: resample those to boxes of one size, along the axes of
 * the frustum. Across they are as narrow as the narrowest voxels with a value, along the depth they
 * keep their length. */
struct StraightenGridOp {
  openvdb::GridBase::ConstPtr result;

  /* The transform to resample to, or null for a grid that has one matrix or no values. */
  template<typename GridType>
  static openvdb::math::Transform::Ptr Target(const GridType &grid, const int channels)
  {
    using openvdb::Vec3d;
    const openvdb::math::Transform &transform = grid.transform();
    const auto frustum = transform.template map<openvdb::math::NonlinearFrustumMap>();
    const openvdb::CoordBBox active = grid.evalActiveVoxelBoundingBox();
    if (!frustum || active.empty()) {
      return nullptr;
    }

    /* Number and volume in space of the voxels with a value. */
    double count = 0.0;
    double volume = 0.0;
    const auto add = [&](const openvdb::Index64 voxels, const openvdb::CoordBBox &bbox) {
      count += double(voxels);
      volume += double(voxels) * transform.voxelSize(bbox.getCenter()).product();
    };
    auto tile = grid.tree().cbeginValueOn();
    tile.setMaxDepth(tile.getLeafDepth() - 1);
    for (; tile; ++tile) {
      add(tile.getVoxelCount(), tile.getBoundingBox());
    }
    for (auto leaf = grid.tree().cbeginLeaf(); leaf; ++leaf) {
      add(leaf->onVoxelCount(), leaf->getNodeBoundingBox());
    }

    /* Points on the middle line of the frustum. */
    const openvdb::BBoxd &domain = frustum->getBBox();
    const Vec3d middle = domain.getCenter();
    const auto at = [&](const double z) { return Vec3d(middle.x(), middle.y(), z); };
    const auto narrowest = [&](const double z0, const double z1) {
      return openvdb::math::minComponent(transform.voxelSize(at(z0)), transform.voxelSize(at(z1)));
    };
    Vec3d size = narrowest(domain.min().z(), domain.max().z());
    const Vec3d wanted = narrowest(active.min().z(), active.max().z());
    if (!(size.x() > 0.0 && size.y() > 0.0 && size.z() > 0.0 && std::isfinite(volume))) {
      return nullptr;
    }

    /* Memory guard: up to 8 times the voxels, or 64 million values if that is more, but not above
     * 256 million unless the grid has more itself.
     * shortcut: a full frustum with a strong taper gets coarser at its narrow end by this. Split it
     * along its depth into several grids if someone needs more. */
    const double limit = std::min(std::max(8.0 * count, 64e6 / channels),
                                  std::max(count, 256e6 / channels));
    /* In powers of two, so that the fields of a volume mostly get the same voxels. */
    while (2.0 * size.x() <= wanted.x() || volume / size.product() > limit) {
      size.x() *= 2.0;
      size.y() *= 2.0;
    }

    const Vec3d origin = transform.indexToWorld(at(domain.min().z()));
    const auto axis = [&](const Vec3d &index, const double length) {
      return (transform.indexToWorld(index) - origin).unit() * length;
    };
    const Vec3d x = axis(at(domain.min().z()) + Vec3d(1.0, 0.0, 0.0), size.x());
    const Vec3d y = axis(at(domain.min().z()) + Vec3d(0.0, 1.0, 0.0), size.y());
    const Vec3d z = axis(at(domain.max().z()), size.z());
    /* OpenVDB multiplies row vectors: the axes are the rows. */
    return openvdb::math::Transform::createLinearTransform(openvdb::Mat4d(
        x[0], x[1], x[2], 0.0, y[0], y[1], y[2], 0.0, z[0], z[1], z[2], 0.0,
        origin[0], origin[1], origin[2], 1.0));
  }

  template<typename GridType, typename FloatDataType, const int channels>
  bool operator()(const typename GridType::ConstPtr &grid)
  {
    const openvdb::math::Transform::Ptr target = Target(*grid, channels);
    if (!target) {
      return false;
    }
    typename GridType::Ptr newGrid = grid->copyWithNewTree();
    newGrid->setTransform(target);
    openvdb::tools::resampleToMatch<openvdb::tools::BoxSampler>(*grid, *newGrid);
    result = newGrid;
    return true;
  }
};

/* Whether a VDB file ends before its last grid does. OpenVDB does not check its reads: past the
 * end of the file it takes the size of a name from uninitialized memory, up to 4 GB. */
class VDBFileCheck : private openvdb::io::Archive {
 public:
  bool IsTruncated(const std::string &filePath)
  {
    std::ifstream file(filePath, std::ios_base::in | std::ios_base::binary);
    if (!file) {
      return false; /* OpenVDB reports it. */
    }
    file.exceptions(std::ios_base::eofbit | std::ios_base::failbit | std::ios_base::badbit);
    try {
      file.seekg(0, std::ios_base::end);
      const int64_t size = file.tellg();
      file.seekg(0);

      /* Like openvdb::io::File::open(). */
      readHeader(file);
      setFormatVersion(file);
      setLibraryVersion(file);
      openvdb::MetaMap().readMeta(file);
      if (!inputHasGridOffsets()) {
        return false;
      }
      int64_t end = 0;
      for (int i = readGridCount(file); i > 0; --i) {
        openvdb::io::GridDescriptor descriptor;
        descriptor.read(file);
        descriptor.seekToEnd(file);
        end = std::max(end, descriptor.getEndPos());
      }
      return size < end;
    }
    catch (const std::ios_base::failure &) {
      return true;
    }
  }
};

}  // namespace

class HdCyclesVolumeLoader : public VDBImageLoader {
 public:
  HdCyclesVolumeLoader(const std::string &filePath,
                       const std::string &gridName,
                       const bool houdiniField,
                       const int fieldIndex,
                       const float clipping,
                       const int precision,
                       const float resolution)
      : VDBImageLoader(gridName, clipping),
        _filePath(filePath),
        _houdiniField(houdiniField),
        _fieldIndex(fieldIndex),
        _resolution(resolution)
  {
#  ifdef WITH_NANOVDB
    this->precision = precision;
#  else
    (void)precision;
#  endif
    LoadGrid();
    _found = grid != nullptr;
  }

  /* Loads the grid again if it was freed. True if it did. */
  bool ReloadGrid()
  {
    /* Not one that was never found: the error is already in the log. */
    if (grid || !_found) {
      return false;
    }
    LoadGrid();
    return grid != nullptr;
  }

  /* Unlike cleanup(), keeps a NanoVDB grid that is not on the device yet. */
  void FreeGrid()
  {
    grid.reset();
  }

  /* The same grid (Houdini's cached volumes) with another clipping or precision is another
   * image. */
  bool equals(const ImageLoader &other) const override
  {
    const HdCyclesVolumeLoader &loader = static_cast<const HdCyclesVolumeLoader &>(other);
    return VDBImageLoader::equals(other) && clipping == loader.clipping
#  ifdef WITH_NANOVDB
           && precision == loader.precision
#  endif
        ;
  }

 private:
  void LoadGrid()
  {
    Load(_filePath, grid_name, _houdiniField, _fieldIndex);
    if (grid && !grid->transform().isLinear()) {
      StraightenGridOp op;
      const openvdb::GridBase::ConstPtr known = openvdb_convert_to_known_type(grid);
      if (known && openvdb_grid_type_operation(known, op)) {
        grid = op.result;
      }
    }
    /* Blender's level: a power of two, 0.6 halves the resolution like 0.5 (BKE volume.cc
     * BKE_volume_simplify_level, 16 for 0). */
    const int level = _resolution > 0.0f ? int(std::ceil(-std::log2(_resolution))) : 16;
    if (grid && level > 0) {
      /* Grids of other types (masks, points) are left as they are; load_metadata rejects them. */
      const openvdb::GridBase::ConstPtr known = openvdb_convert_to_known_type(grid);
      ResampleGridOp op{1.0f / float(1 << std::min(level, 16)), nullptr};
      if (known && openvdb_grid_type_operation(known, op)) {
        grid = op.result;
      }
    }
  }

  void Load(const std::string &filePath,
            const std::string &gridName,
            const bool houdiniField,
            const int fieldIndex)
  {
    /* Disable delay loading and file copying, this has poor performance on network drives. */
#  ifdef WITH_HOUDINI_VOLUMES
    if (houdiniField) {
      grid = LoadHoudiniVolumeGrid(filePath, gridName, fieldIndex);
      if (!grid) {
        LOG_ERROR << "Error loading Houdini volume: field '" << gridName << "' not found in "
                  << filePath;
      }
      return;
    }
    if (IsHoudiniVolumePath(filePath)) {
      grid = LoadHoudiniVdbGrid(filePath, gridName, fieldIndex);
      if (!grid) {
        LOG_ERROR << "Error loading Houdini volume: grid '" << gridName << "' not found in "
                  << filePath;
      }
      return;
    }
#  endif
    try {
      openvdb::initialize();
      if (VDBFileCheck().IsTruncated(filePath)) {
        LOG_ERROR << "Error loading OpenVDB file '" << filePath << "', grid '" << gridName
                  << "': the file is truncated";
        return;
      }
      openvdb::io::File file(filePath);
#  ifdef OPENVDB_USE_DELAYED_LOADING
      file.setCopyMaxBytes(0);
#  endif
#  if OPENVDB_LIBRARY_MAJOR_VERSION_NUMBER >= 14
      const bool file_opened = file.open();
#  else
      const bool file_opened = file.open(false);
#  endif
      if (file_opened) {
        /* OpenVDB finds one of several grids with the same name by "name[index]". */
        const std::string indexedName = gridName + "[" + std::to_string(fieldIndex) + "]";
        grid = file.readGrid(fieldIndex > 0 && file.hasGrid(indexedName) ? indexedName : gridName);
      }
    }
    catch (const std::exception &e) {
      /* For a damaged file the message can hold gigabytes of padding. */
      LOG_ERROR << "Error loading OpenVDB file '" << filePath << "', grid '" << gridName
                << "': " << std::string_view(e.what()).substr(0, 1000);
    }
    catch (...) {
      LOG_ERROR << "Error loading OpenVDB file '" << filePath << "', grid '" << gridName
                << "': Unknown non-standard exception";
    }
  }

  const std::string _filePath;
  const bool _houdiniField;
  const int _fieldIndex;
  const float _resolution;
  bool _found = false;
};
#endif

HdCyclesField::HdCyclesField(const SdfPath &bprimId, const TfToken &typeId)
    : HdField(bprimId), _houdiniField(typeId == TfToken("houdiniFieldAsset"))
{
}

HdCyclesField::~HdCyclesField() = default;

HdDirtyBits HdCyclesField::GetInitialDirtyBitsMask() const
{
  return DirtyBits::DirtyParams;
}

void HdCyclesField::Sync(HdSceneDelegate *sceneDelegate,
                         HdRenderParam *renderParam,
                         HdDirtyBits *dirtyBits)
{
#ifdef WITH_OPENVDB
  const SdfPath &id = GetId();

  if (*dirtyBits & DirtyBits::DirtyParams) {
    const HdSceneIndexPrim prim = GetPrim(sceneDelegate, id);
    HdVolumeFieldSchema schema = HdVolumeFieldSchema::GetFromParent(prim.dataSource);

    SdfAssetPath assetPath;
    if (auto ds = schema.GetFilePath()) {
      assetPath = ds->GetTypedValue(0.0f);
    }

    std::string filename = assetPath.GetResolvedPath();
    if (filename.empty()) {
      filename = assetPath.GetAssetPath();
    }
    /* A VDB or Houdini volume file inside a USDZ package. */
    filename = ResolvePackagedFile(filename);

    TfToken fieldName;
    if (auto ds = schema.GetFieldName()) {
      fieldName = ds->GetTypedValue(0.0f);
    }

    int fieldIndex = -1;
    if (auto ds = schema.GetFieldIndex()) {
      fieldIndex = ds->GetTypedValue(0.0f);
    }

    /* The volumes reading the field load it again (GetImageHandle). */
    const SceneLock lock(renderParam);
    _handles.clear();
    _filename = fieldName.IsEmpty() ? std::string() : filename;
    _gridName = fieldName.GetString();
    _fieldIndex = fieldIndex;
  }
#else
  (void)sceneDelegate;
  (void)renderParam;
#endif

  *dirtyBits = DirtyBits::Clean;
}

ImageHandle HdCyclesField::GetImageHandle(Scene *scene,
                                          const float clipping,
                                          const int precision,
                                          const float resolution)
{
#ifdef WITH_OPENVDB
  if (_filename.empty()) {
    return ImageHandle();
  }
  /* Drop the images of other settings that only this cache still holds: volumes release their
   * old images before they ask for new ones (HdCyclesVolume::Populate), so each Clipping value
   * tried does not keep an image loaded. */
  const std::tuple<float, int, float> key(clipping, precision, resolution);
  for (auto it = _handles.begin(); it != _handles.end();) {
    it = (it->first != key && it->second.num_users() <= 1) ? _handles.erase(it) : std::next(it);
  }
  ImageHandle &handle = _handles[key];
  if (handle.empty()) {
    ImageParams params;
    params.frame = 0.0f;
    handle = scene->image_manager->add_image(
        make_unique<HdCyclesVolumeLoader>(
            _filename, _gridName, _houdiniField, _fieldIndex, clipping, precision, resolution),
        params,
        false);
  }
  return handle;
#else
  (void)scene;
  (void)clipping;
  (void)precision;
  (void)resolution;
  return ImageHandle();
#endif
}

bool HdCyclesField::ReloadGrid(const ImageHandle &handle)
{
#ifdef WITH_OPENVDB
  HdCyclesVolumeLoader *const loader = dynamic_cast<HdCyclesVolumeLoader *>(handle.vdb_loader());
  return loader && loader->ReloadGrid();
#else
  (void)handle;
  return false;
#endif
}

void HdCyclesField::FreeGrid(const ImageHandle &handle)
{
#ifdef WITH_OPENVDB
  if (auto *const loader = dynamic_cast<HdCyclesVolumeLoader *>(handle.vdb_loader())) {
    loader->FreeGrid();
  }
#else
  (void)handle;
#endif
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
