/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "device/device.h"

#include "util/profiling.h"
#include "util/stats.h"

CCL_NAMESPACE_BEGIN

/* An error set on the multi device itself, such as PathTrace's tile file error, is kept. */
TEST(device_multi, own_error_is_kept)
{
  Stats stats;
  Profiler profiler;
  DeviceInfo info;
  info.multi_devices.resize(2);
  const unique_ptr<Device> device = Device::create(info, stats, profiler, true);
  EXPECT_FALSE(device->have_error());

  device->set_error("Error writing tile to file");
  EXPECT_TRUE(device->have_error());
  EXPECT_EQ(device->error_message(), "Error writing tile to file");
}

CCL_NAMESPACE_END
