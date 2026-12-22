/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#pragma once

#include "hydra/config.h"
#include "hydra/session.h"

#include <pxr/base/vt/value.h>

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* The render products husk leaves to the delegate. Each is off unless one of its kind is
 * authored, of several the first counts. */
struct DelegateRenderProducts {
  HdCyclesSession::Checkpoint checkpoint;
  HdCyclesSession::DeepOutput deep;
};

/* Reads husk's delegateRenderProducts setting. A missing or unusable property has Karma's default;
 * `karmaExcludeHoldouts` (Karma's render setting) stands in for the deep product's own. Reads only
 * its arguments, on any thread. Warns in the Cycles log about a value of an unknown type and,
 * once, about several products of a kind. */
DelegateRenderProducts ParseDelegateRenderProducts(const PXR_NS::VtValue &value,
                                                   bool karmaExcludeHoldouts);

HDCYCLES_NAMESPACE_CLOSE_SCOPE
