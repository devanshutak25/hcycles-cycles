/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/session.h"

HDCYCLES_NAMESPACE_OPEN_SCOPE

/* Passes of the bound AOVs, part of HdCyclesSession. */

AovIdRead HdCyclesSession::AovSource::IdRead(const HdFormat format,
                                             const PassType type,
                                             const bool viewport) const
{
  AovIdRead::Format target = AovIdRead::Format::Other;
  if (format == HdFormatInt32) {
    target = AovIdRead::Format::ScalarInt;
  }
  else if (format >= HdFormatInt32Vec2 && format <= HdFormatInt32Vec4) {
    target = AovIdRead::Format::VectorInt;
  }
  return {id, target, viewport, type == PASS_OBJECT_ID || type == PASS_MATERIAL_ID};
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
