/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "session/output_driver.h"

#include <string>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Names of the deep slot passes, prefix of "Deep00", "Deep01", ..., and of the sample count pass
 * they are divided by when no AOV binds one (HdCyclesSession::SyncAovBindings). */
extern const char *const kDeepPassPrefix;
extern const char *const kDeepSampleCountPass;

/* Write the deep slots of a final render tile to a deep OpenEXR at `path`: channels R G B A Z
 * ZBack, premultiplied, samples sorted front to back, whose flattened sum is the beauty without
 * the background. `exposure` scales the color like the beauty's. False on errors (logged). */
bool WriteDeepOutput(const CCL_NS::OutputDriver::Tile &tile,
                     int slots,
                     const std::string &sampleCountPass,
                     float exposure,
                     const std::string &path);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
