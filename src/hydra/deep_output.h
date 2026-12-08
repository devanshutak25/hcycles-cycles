/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "session/output_driver.h"

#include <string>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Names of the deep slot passes, prefix of "Deep00", "Deep01", ..., of the sample count pass
 * they are divided by and of the beauty pass when no AOV binds one
 * (HdCyclesSession::SyncAovBindings). */
extern const char *const kDeepPassPrefix;
extern const char *const kDeepSampleCountPass;
extern const char *const kDeepBeautyPass;

/* Write the deep slots of a final render tile to a deep OpenEXR at `path`: channels R G B A
 * (RA GA BA with `colorOpacity`) Z ZBack id, premultiplied, samples sorted front to back, whose
 * flattened sum is the beauty without the background. The tile lies at `origin` (Cycles raster,
 * y up) in a display window of `displaySize`. `exposure` scales the color like the beauty's.
 * The alpha of `beautyPass` gives shadow catchers their coverage. The colors go from scene linear
 * (or `sourceColorSpace`) to `outputColorSpace`, else to the OCIO file rule's space of `path`, as
 * husk converts the beauty. False on errors (logged). */
bool WriteDeepOutput(const CCL_NS::OutputDriver::Tile &tile,
                     int slots,
                     const std::string &sampleCountPass,
                     const std::string &beautyPass,
                     float exposure,
                     CCL_NS::int2 origin,
                     CCL_NS::int2 displaySize,
                     bool colorOpacity,
                     const std::string &sourceColorSpace,
                     const std::string &outputColorSpace,
                     const std::string &path);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
