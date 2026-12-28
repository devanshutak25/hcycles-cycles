/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>

#include "device/device.h"
#include "device/queue.h"

#include "scene/image.h"
#include "scene/image_loader.h"
#include "scene/scene.h"

#include "util/colorspace.h"
#include "util/image_metadata.h"
#include "util/profiling.h"
#include "util/progress.h"
#include "util/stats.h"
#include "util/thread.h"

CCL_NAMESPACE_BEGIN

namespace {

/* A tiled image that counts the tiles loaded from it. */
class TiledLoader : public ImageLoader {
 public:
  explicit TiledLoader(std::atomic<int> &tiles) : tiles_(tiles) {}

  bool load_metadata(ImageMetaData &metadata,
                     const ImageLoaderParams & /*params*/,
                     Progress & /*progress*/) override
  {
    metadata.width = metadata.height = 256;
    metadata.channels = 4;
    metadata.type = IMAGE_DATA_TYPE_BYTE4;
    metadata.has_tiles_and_mipmaps = true;
    metadata.tile_size = 64;
    return true;
  }
  bool load_pixels(const ImageMetaData & /*metadata*/, void * /*pixels*/) override
  {
    return false;
  }
  bool load_pixels_tile(const ImageMetaData & /*metadata*/,
                        const int /*miplevel*/,
                        const int64_t /*x*/,
                        const int64_t /*y*/,
                        const int64_t /*w*/,
                        const int64_t /*h*/,
                        const int64_t /*x_stride*/,
                        const int64_t /*y_stride*/,
                        const int64_t /*padding*/,
                        const ExtensionType /*extension_s*/,
                        const ExtensionType /*extension_t*/,
                        uint8_t * /*pixels*/) override
  {
    tiles_++;
    return true;
  }
  string name() const override
  {
    return "tiled";
  }
  bool equals(const ImageLoader & /*other*/) const override
  {
    return false;
  }

 private:
  std::atomic<int> &tiles_;
};

/* The memory of the dummy device is that of the host. */
class HostQueue : public DeviceQueue {
 public:
  explicit HostQueue(Device *device) : DeviceQueue(device) {}
  void init_execution() override {}
  void load_image_info() override {}
  bool enqueue(DeviceKernel /*kernel*/,
               const int /*work_size*/,
               const DeviceKernelArguments & /*args*/) override
  {
    return true;
  }
  bool synchronize() override
  {
    return true;
  }
  void zero_to_device(device_memory & /*mem*/) override {}
  void copy_to_device(device_memory & /*mem*/) override {}
  void copy_from_device(device_memory & /*mem*/) override {}
  void *copy_from_device_synchronized(device_memory &mem, vector<uint8_t> & /*storage*/) override
  {
    return mem.host_pointer;
  }

 protected:
  ConcurrentStatesParams concurrent_states_params() const override
  {
    return {};
  }
  void get_memory_info(size_t &total, size_t &free) const override
  {
    total = free = 0;
  }
};

/* All tiles of a 256 pixel image with tiles of 64 pixels: 16 + 4 + 1. */
constexpr int NUM_TILES = 21;

struct ImageScene {
  Stats stats;
  Profiler profiler;
  Progress progress;
  unique_ptr<Device> device;
  unique_ptr<Scene> scene;
  unique_ptr<HostQueue> queue;

  ImageScene()
  {
    ColorSpaceManager::init_fallback_config();
    device = Device::create(Device::dummy_device(), stats, profiler, true);
    scene = make_unique<Scene>(SceneParams(), device.get());
    queue = make_unique<HostQueue>(device.get());
  }

  ImageHandle add(std::atomic<int> &tiles)
  {
    ImageParams params;
    params.colorspace = u_colorspace_scene_linear;
    return scene->image_manager->add_image(make_unique<TiledLoader>(tiles), params, false);
  }

  void update()
  {
    scene->image_manager->tag_update();
    scene->image_manager->device_update(device.get(), scene.get(), progress);
  }

  /* The render asks for every tile there is. */
  void load_requested()
  {
    device_vector<uint8_t> &access = scene->dscene.image_texture_tile_access_state;
    std::fill_n(access.data(), access.size(), uint8_t(KERNEL_TILE_ACCESS_REQUESTED));
    device->image_load_requested_gpu(*queue);
  }
};

}  // namespace

/* Scene sync adds images while the render of the last update still loads its tiles. */
TEST(SceneImage, load_requested_ignores_images_added_since_update)
{
  std::atomic<int> tiles = 0;
  std::atomic<int> tiles_added = 0;
  ImageScene test;
  vector<ImageHandle> handles;
  for (int i = 0; i < 4; i++) {
    handles.push_back(test.add(tiles));
  }
  test.update();
  for (int i = 0; i < 1000; i++) {
    handles.push_back(test.add(tiles_added));
  }
  test.load_requested();
  EXPECT_EQ(tiles, 4 * NUM_TILES);
  EXPECT_EQ(tiles_added, 0);

  test.update();
  test.load_requested();
  EXPECT_EQ(tiles_added, 1000 * NUM_TILES);
}

/* The slot of a freed image still has its texture until the next update. */
TEST(SceneImage, load_requested_ignores_image_in_freed_slot)
{
  std::atomic<int> tiles = 0;
  std::atomic<int> tiles_added = 0;
  ImageScene test;
  ImageHandle kept = test.add(tiles);
  ImageHandle freed = test.add(tiles);
  test.update();
  const int slot = freed.kernel_id();
  freed.clear();
  test.update();

  ImageHandle added = test.add(tiles_added);
  ASSERT_EQ(added.kernel_id(), slot);
  test.load_requested();
  EXPECT_EQ(tiles, NUM_TILES);
  EXPECT_EQ(tiles_added, 0);
}

TEST(SceneImage, load_requested_while_images_are_added)
{
  std::atomic<int> tiles = 0;
  std::atomic<int> tiles_added = 0;
  ImageScene test;
  vector<ImageHandle> handles;
  for (int i = 0; i < 64; i++) {
    handles.push_back(test.add(tiles));
  }
  test.update();

  std::atomic<bool> done = false;
  vector<ImageHandle> added;
  thread sync([&] {
    for (int i = 0; i < 4000; i++) {
      added.push_back(test.add(tiles_added));
    }
    done = true;
  });
  while (!done) {
    test.load_requested();
  }
  sync.join();
  EXPECT_EQ(tiles, 64 * NUM_TILES);
  EXPECT_EQ(tiles_added, 0);
}

CCL_NAMESPACE_END
