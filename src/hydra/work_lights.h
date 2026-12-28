/* SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include <string_view>

namespace HdCycles {

/* Houdini 22's imaging delegate publishes temporary lights directly below its instance
 * path. A partially replaced rig must never mix with the fallback or another instance. */
struct WorkLights {
  static bool IsDelegate(std::string_view name)
  {
    constexpr std::string_view prefix = "_UsdImaging_HdCyclesPlugin_";
    return name.size() == prefix.size() + 16 && name.substr(0, prefix.size()) == prefix &&
           name.find_first_not_of("0123456789abcdefABCDEF", prefix.size()) == name.npos;
  }

  void Add(std::string_view name, bool distant, bool dome)
  {
    if (name.size() != 6 || name.substr(0, 5) != "light" || name[5] < '0' || name[5] > '2' ||
        (!distant && !dome))
    {
      invalid = true;
      return;
    }
    const int bit = 1 << (name[5] - '0');
    invalid |= ((suns | domes) & bit) != 0;
    (distant ? suns : domes) |= bit;
  }

  bool Matches(int mode) const
  {
    return !invalid && ((mode == 1 && suns == 1 && domes == 0) ||
                        (mode == 2 && suns == 0 && domes == 1) ||
                        (mode == 3 && suns == 2 && domes == 1) ||
                        (mode == 4 && suns == 7 && domes == 0));
  }

  bool invalid = false;
  int suns = 0;
  int domes = 0;
};

}  // namespace HdCycles
