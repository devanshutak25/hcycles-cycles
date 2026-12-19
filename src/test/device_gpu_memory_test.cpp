/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "device/device.h"
#include "device/memory.h"

#include "util/aligned_malloc.h"
#include "util/profiling.h"
#include "util/stats.h"

CCL_NAMESPACE_BEGIN

static constexpr size_t MB = 1024 * 1024;

/* GPU with host memory as device memory, which reports and allocates as much as the test wants. */
class FakeGPUDevice : public GPUDevice {
 public:
  FakeGPUDevice(Stats &stats, Profiler &profiler, const bool map_host)
      : GPUDevice(DeviceInfo(), stats, profiler, true)
  {
    can_map_host = map_host;
    map_host_limit = 1024 * MB;
    device_image_headroom = 128 * MB;
    device_working_headroom = 32 * MB;
  }

  size_t free_memory = 0;
  bool alloc_succeeds = true;
  int num_moved_to_host = 0;

  BVHLayoutMask get_bvh_layout_mask(uint64_t /*kernel_features*/) const override
  {
    return 0;
  }
  void const_copy_to(const char * /*name*/, void * /*host*/, const size_t /*size*/) override {}

 protected:
  void get_device_memory_info(size_t &total, size_t &free) override
  {
    total = 1024 * MB;
    free = free_memory;
  }
  bool alloc_device(void *&device_pointer, const size_t size) override
  {
    device_pointer = alloc_succeeds ? util_aligned_malloc(size, 16) : nullptr;
    return alloc_succeeds;
  }
  void free_device(void *device_pointer) override
  {
    util_aligned_free(device_pointer, 0);
  }
  bool shared_alloc(void *&shared_pointer, const size_t size) override
  {
    shared_pointer = util_aligned_malloc(size, 16);
    return true;
  }
  void shared_free(void *shared_pointer, const size_t size) override
  {
    util_aligned_free(shared_pointer, size);
  }
  void *shared_to_device_pointer(const void *shared_pointer) override
  {
    return const_cast<void *>(shared_pointer);
  }
  void copy_host_to_device(void * /*device_pointer*/,
                           void * /*host_pointer*/,
                           const size_t /*size*/) override
  {
  }

  void mem_alloc(device_memory &mem) override
  {
    generic_alloc(mem);
  }
  void mem_copy_to(device_memory &mem) override
  {
    generic_alloc(mem);
  }
  void mem_move_to_host(device_memory & /*mem*/) override
  {
    num_moved_to_host++;
  }
  void mem_copy_from(device_memory & /*mem*/,
                     const size_t /*y*/,
                     size_t /*w*/,
                     const size_t /*h*/,
                     size_t /*elem*/) override
  {
  }
  void mem_zero(device_memory &mem) override
  {
    if (!mem.device_pointer) {
      mem_alloc(mem);
    }
  }
  void mem_free(device_memory &mem) override
  {
    generic_free(mem);
  }
};

/* A device without room for optional memory: no error, and the scene data stays where it is. */
static void test_optional_without_room(const bool map_host,
                                       const size_t free_memory,
                                       const bool alloc_succeeds)
{
  Stats stats;
  Profiler profiler;
  FakeGPUDevice device(stats, profiler, map_host);
  device.free_memory = 1024 * MB;
  device_vector<float> scene_data(&device, "scene data", MEM_GLOBAL);
  scene_data.alloc(MB);
  scene_data.copy_to_device();
  ASSERT_NE(scene_data.device_pointer, 0);
  const size_t mem_used = stats.mem_used;

  device.free_memory = free_memory;
  device.alloc_succeeds = alloc_succeeds;
  device_vector<float> buffer(&device, "buffer", MEM_READ_WRITE, MEM_FLAG_OPTIONAL);
  buffer.alloc(8 * MB);
  buffer.zero_to_device();
  EXPECT_EQ(buffer.device_pointer, 0);
  EXPECT_FALSE(device.have_error());
  EXPECT_EQ(device.num_moved_to_host, 0);
  EXPECT_EQ(stats.mem_used, mem_used);

  /* It is allocated once there is room. */
  device.free_memory = 1024 * MB;
  device.alloc_succeeds = true;
  buffer.zero_to_device();
  EXPECT_NE(buffer.device_pointer, 0);
  EXPECT_FALSE(device.have_error());
}

TEST(device_gpu_memory, optional_no_room)
{
  test_optional_without_room(true, 64 * MB, true);
  test_optional_without_room(false, 64 * MB, true);
}

TEST(device_gpu_memory, optional_allocation_fails)
{
  test_optional_without_room(true, 1024 * MB, false);
  test_optional_without_room(false, 1024 * MB, false);
}

/* Other memory still reports that it does not fit. */
TEST(device_gpu_memory, required_no_room)
{
  Stats stats;
  Profiler profiler;
  FakeGPUDevice device(stats, profiler, false);
  device_vector<float> buffer(&device, "buffer", MEM_READ_WRITE);
  buffer.alloc(8 * MB);
  buffer.zero_to_device();
  EXPECT_EQ(buffer.device_pointer, 0);
  EXPECT_TRUE(device.have_error());
}

CCL_NAMESPACE_END
