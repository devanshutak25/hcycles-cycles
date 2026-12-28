/* SPDX-FileCopyrightText: 2026 hdCycles contributors
 *
 * SPDX-License-Identifier: Apache-2.0 */

#include <gtest/gtest.h>

#include "hydra/resync_queue.h"

#include <thread>

namespace HdCycles {

TEST(hydra_resync, first_sync_and_file_reader)
{
  ResyncQueue<int> queue;
  EXPECT_FALSE(queue.Request(true, true));
  EXPECT_FALSE(queue.RequestMaterial("/world"));
  EXPECT_FALSE(queue.CanDefer());
  EXPECT_FALSE(queue.IsPending());

  queue.RequestRebind("/shape");
  EXPECT_TRUE(queue.Defer(1));
  EXPECT_FALSE(queue.Defer(2));
  EXPECT_EQ(queue.TakeDeferredForFileReader(), (std::vector<int>{1, 2}));
  EXPECT_TRUE(queue.IsPending());
  EXPECT_EQ(queue.TakeBatch().rebinds.count("/shape"), 1);
  EXPECT_TRUE(queue.BeginSync());
}

TEST(hydra_resync, lights_and_deferrals_do_not_reset)
{
  ResyncQueue<int> queue;
  queue.Enable();
  EXPECT_FALSE(queue.CanDefer());
  queue.RequestLights();
  EXPECT_TRUE(queue.LightsQueued());
  EXPECT_TRUE(queue.IsPending());
  EXPECT_TRUE(queue.TakeLights());
  EXPECT_FALSE(queue.TakeLights());
  queue.Defer(3);
  queue.SetSceneIndexFound(true);
  EXPECT_TRUE(queue.CanDefer());
  EXPECT_EQ(queue.TakeBatch().deferred, (std::vector<int>{3}));
  EXPECT_TRUE(queue.IsPending());
  EXPECT_FALSE(queue.BeginSync());
  EXPECT_FALSE(queue.IsPending());
}

TEST(hydra_resync, all_geometry_covers_requests_until_commit)
{
  ResyncQueue<int> queue;
  queue.Enable();
  queue.Request(true, true);
  const auto batch = queue.TakeBatch();
  EXPECT_TRUE(batch.materials);
  EXPECT_TRUE(batch.rprims);
  EXPECT_TRUE(queue.SyncingMaterials());
  EXPECT_TRUE(queue.BeginSync());
  queue.Request(false, true);
  EXPECT_FALSE(queue.IsPending());
  EXPECT_TRUE(queue.SyncingMaterials());
  queue.EndSync();
  EXPECT_FALSE(queue.SyncingMaterials());
  queue.Request(false, true);
  EXPECT_TRUE(queue.TakeBatch().rprims);
}

TEST(hydra_resync, requests_during_dispatch)
{
  ResyncQueue<int> queue;
  queue.Enable();
  EXPECT_FALSE(queue.RequestMaterial(""));
  queue.RequestMaterial("/world");
  queue.RequestMaterial("/world");
  EXPECT_EQ(queue.TakeBatch().materialIds.size(), 1);
  queue.Defer(7);
  EXPECT_EQ(queue.TakeBatch().deferred, (std::vector<int>{7}));
  queue.RequestMaterial("/next");
  EXPECT_TRUE(queue.BeginSync());
  EXPECT_TRUE(queue.IsPending());
  queue.EndSync();
  EXPECT_EQ(queue.TakeBatch().materialIds.count("/next"), 1);
  EXPECT_TRUE(queue.BeginSync());
  EXPECT_FALSE(queue.IsPending());
  EXPECT_TRUE(queue.TakeBatch().Empty());
  EXPECT_FALSE(queue.BeginSync());
}

TEST(hydra_resync, parallel_requests_survive_batch_transfer)
{
  ResyncQueue<int> queue;
  queue.Enable();
  std::thread worker([&]() {
    for (int i = 0; i < 1000; ++i) {
      queue.Defer(i);
    }
  });
  auto ids = queue.TakeBatch().deferred;
  worker.join();
  const auto next = queue.TakeBatch();
  ids.insert(ids.end(), next.deferred.begin(), next.deferred.end());
  ASSERT_EQ(ids.size(), 1000);
  for (int i = 0; i < 1000; ++i) {
    EXPECT_EQ(ids[i], i);
  }
  EXPECT_FALSE(queue.BeginSync());
  EXPECT_FALSE(queue.IsPending());
}

}  // namespace HdCycles
