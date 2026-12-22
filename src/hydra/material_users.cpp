/* SPDX-FileCopyrightText: 2026 Devanshu Tak
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include "hydra/material_users.h"

HDCYCLES_NAMESPACE_OPEN_SCOPE

HdCyclesMaterialUsers::HdCyclesMaterialUsers(Wake wake) : _wake(std::move(wake)) {}

void HdCyclesMaterialUsers::Set(const SdfPath &user,
                                const TfToken &sprimType,
                                const SdfPath &material,
                                const Use use)
{
  if (use == MATERIAL_MISSING && _offered.count(material)) {
    _wake(user, sprimType);
    return;
  }
  _users[material][user] = {sprimType, use};
  _materials[user].insert(material);
}

void HdCyclesMaterialUsers::Remove(const SdfPath &user)
{
  const auto materials = _materials.find(user);
  if (materials == _materials.end()) {
    return;
  }
  for (const SdfPath &material : materials->second) {
    const auto users = _users.find(material);
    users->second.erase(user);
    if (users->second.empty()) {
      _users.erase(users);
    }
  }
  _materials.erase(materials);
}

void HdCyclesMaterialUsers::MaterialSynced(const SdfPath &material, const bool hasCyclesNetwork)
{
  _offered[material] = hasCyclesNetwork;
  const auto users = _users.find(material);
  if (users == _users.end()) {
    return;
  }
  const Use satisfied = hasCyclesNetwork ? MATERIAL_USED : MATERIAL_SKIPPED;
  for (auto it = users->second.begin(); it != users->second.end();) {
    const auto &[user, record] = *it;
    if (record.use == satisfied) {
      ++it;
      continue;
    }
    _wake(user, record.sprimType);
    const auto materials = _materials.find(user);
    materials->second.erase(material);
    if (materials->second.empty()) {
      _materials.erase(materials);
    }
    it = users->second.erase(it);
  }
  if (users->second.empty()) {
    _users.erase(users);
  }
}

void HdCyclesMaterialUsers::MaterialRemoved(const SdfPath &material)
{
  _offered.erase(material);
}

HDCYCLES_NAMESPACE_CLOSE_SCOPE
