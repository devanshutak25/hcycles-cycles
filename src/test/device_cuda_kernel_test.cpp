/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#ifdef WITH_CUDA

#  include <gtest/gtest.h>

#  include "device/cuda/device_impl.h"

#  include "util/path.h"

#  include <filesystem>

CCL_NAMESPACE_BEGIN

/* The kernel that a GPU loads from an install with the kernels of the release builds. */
TEST(device_cuda_kernel, find_precompiled_kernel)
{
  const std::filesystem::path root = std::filesystem::temp_directory_path() /
                                     "cycles_device_cuda_kernel_test";
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root / "lib");
  path_init(root.string());

  const auto found = [](const int major, const int minor) {
    return path_filename(CUDADevice::find_precompiled_kernel("kernel", major, minor));
  };
  EXPECT_EQ(found(8, 9), "");

  for (const char *kernel :
       {"sm_75.cubin", "sm_86.cubin", "sm_89.cubin", "sm_120.cubin", "compute_75.ptx"})
  {
    string data = "kernel";
    EXPECT_TRUE(
        path_write_text((root / "lib" / (string("kernel_") + kernel + ".zst")).string(), data));
  }

  /* Maxwell, Pascal and Volta: the PTX is for newer GPUs. */
  EXPECT_EQ(found(5, 2), "");
  EXPECT_EQ(found(6, 1), "");
  EXPECT_EQ(found(7, 0), "");
  /* Exact cubin. */
  EXPECT_EQ(found(7, 5), "kernel_sm_75.cubin.zst");
  EXPECT_EQ(found(8, 6), "kernel_sm_86.cubin.zst");
  EXPECT_EQ(found(8, 9), "kernel_sm_89.cubin.zst");
  EXPECT_EQ(found(12, 0), "kernel_sm_120.cubin.zst");
  /* Cubin of a lower minor version. */
  EXPECT_EQ(found(8, 7), "kernel_sm_86.cubin.zst");
  EXPECT_EQ(found(12, 1), "kernel_sm_120.cubin.zst");
  /* No cubin of the major version, or only newer ones: PTX of an older generation. */
  EXPECT_EQ(found(8, 0), "kernel_compute_75.ptx.zst");
  EXPECT_EQ(found(9, 0), "kernel_compute_75.ptx.zst");
  EXPECT_EQ(found(13, 0), "kernel_compute_75.ptx.zst");

#  ifdef _WIN32
  /* Windows compiles no kernel next to precompiled ones. */
  EXPECT_FALSE(CUDADevice::has_kernel(6, 1));
#  endif
  EXPECT_TRUE(CUDADevice::has_kernel(12, 0));

  path_init();
  std::filesystem::remove_all(root);
}

CCL_NAMESPACE_END

#endif
