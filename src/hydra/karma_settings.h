/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"

#include <pxr/imaging/hd/renderDelegate.h>

#include <functional>
#include <string>
#include <vector>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Karma's render settings and image filters as Cycles settings. Reads only its arguments, on any
 * thread. Karma settings without a Cycles counterpart are warned about once per process. */

/* A Cycles setting from Karma Render Settings LOP attributes, used while the Cycles setting is not
 * authored, so scenes set up for Karma render alike. Karma's LOP authors all its attributes, also
 * at its defaults. `value` gets the settings and the first Karma attribute's value, and returns
 * the Cycles value, empty for no opinion. */
struct KarmaFallback {
  PXR_NS::TfToken cycles;
  std::vector<PXR_NS::TfToken> karma;
  std::function<PXR_NS::VtValue(const PXR_NS::HdRenderSettingsMap &settings,
                                const PXR_NS::VtValue &first)>
      value;
};

/* In the order they are applied. */
const std::vector<KarmaFallback> &GetKarmaFallbacks();

/* Karma's Add Holdout Shadows To Beauty: a "background" image filter with "shadowcatcherenable"
 * on (husd/karmautils.py _make_imagefilters), which puts the holdout shadows into the beauty
 * alpha. */
bool HasHoldoutShadowFilter(const std::string &imageFilters);

/* The AOVs Karma's denoise image filter denoises: its "aovs" list, render var names
 * (husd/karmautils.py _make_denoiser, the Denoise AOVs parameter of the Karma LOP). */
std::vector<std::string> DenoiseFilterAovs(const std::string &imageFilters);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
