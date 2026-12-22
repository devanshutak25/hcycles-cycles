/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/resolved_settings.h"
#include "hydra/karma_settings.h"

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdRenderSettingsMap ResolveKarmaSettings(const HdRenderSettingsMap &authored)
{
  HdRenderSettingsMap values = authored;
  for (const KarmaFallback &fallback : GetKarmaFallbacks()) {
    if (authored.count(fallback.cycles)) {
      continue;
    }
    const auto first = authored.find(fallback.karma.front());
    const VtValue value = fallback.value(authored,
                                         first == authored.end() ? VtValue() : first->second);
    if (!value.IsEmpty()) {
      values[fallback.cycles] = value;
    }
  }
  return values;
}

ResolvedSettings ResolveRenderSettings(const HdRenderSettingsMap &authored)
{
  ResolvedSettings result;
  result.values = ResolveKarmaSettings(authored);
  return result;
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
