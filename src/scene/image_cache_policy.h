/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

CCL_NAMESPACE_BEGIN

inline size_t image_idle_budget(const char *value, const size_t fallback)
{
  if (!value) {
    return fallback;
  }
  const std::string_view text(value);
  size_t mb = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), mb);
  constexpr size_t mib = 1024 * 1024;
  return result.ec == std::errc{} && result.ptr == text.data() + text.size() &&
                 mb <= std::numeric_limits<size_t>::max() / mib ?
             mb * mib :
             fallback;
}

/* Count bytes by idle age, then trim the oldest buckets and only the necessary
 * prefix of the boundary bucket. Equal ages retain the legacy traversal order. */
class ImageIdlePolicy {
  std::array<size_t, 256> bytes_by_age_{};
  int boundary_ = 256;
  size_t excess_ = 0;

 public:
  void count(uint8_t &age, const size_t bytes)
  {
    if (age < UINT8_MAX) {
      age++;
    }
    bytes_by_age_[age] += bytes;
  }

  void trim_to(size_t budget)
  {
    for (int age = 0; age < 256; age++) {
      if (bytes_by_age_[age] > budget) {
        boundary_ = age;
        excess_ = bytes_by_age_[age] - budget;
        return;
      }
      budget -= bytes_by_age_[age];
    }
  }

  bool evict(const uint8_t age, const size_t bytes)
  {
    if (age == boundary_ && excess_ != 0) {
      excess_ = bytes >= excess_ ? 0 : excess_ - bytes;
      return true;
    }
    return age > boundary_;
  }
};

CCL_NAMESPACE_END
