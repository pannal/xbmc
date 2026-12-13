/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/VideoPlayer/DVDCodecs/Video/AMLReturnOrder.h"

#include <algorithm>
#include <functional>
#include <vector>

#include <gtest/gtest.h>

using namespace AML_RETURN_ORDER;

namespace
{
// Distinct objects of one array can't be merged by constant folding.
const int codecs[2] = {};
const Group A{&codecs[0], 1};
const Group A2{&codecs[0], 2}; // same codec, next operation epoch
const Group B{&codecs[1], 1};

// The pool drain loop: select, drop, block the group on failure. A direct
// drop candidate is never dropped here; selecting it blocks its group.
std::vector<uint32_t> Drain(std::vector<Candidate> pending,
                            const std::function<bool(const Candidate&)>& drop,
                            const Candidate* direct = nullptr)
{
  std::vector<Group> blocked;
  std::vector<uint32_t> order;
  if (direct)
    pending.push_back(*direct);
  while (true)
  {
    const int next = SelectNext(pending, blocked);
    if (next < 0)
      break;
    const Candidate candidate = pending[next];
    if (candidate.id == DIRECT_DROP || !drop(candidate))
    {
      blocked.push_back(candidate.group);
      continue;
    }
    order.push_back(candidate.bufferIndex);
    pending.erase(pending.begin() + next);
  }
  return order;
}

bool DropAll(const Candidate&)
{
  return true;
}
} // namespace

TEST(TestAMLReturnOrder, DrainsOldestIndexFirstRegardlessOfSlotOrder)
{
  const std::vector<Candidate> pending{
      {0, A, 7, false}, {1, A, 5, false}, {2, A, 8, false}, {3, A, 6, false}};
  EXPECT_EQ(Drain(pending, DropAll), (std::vector<uint32_t>{5, 6, 7, 8}));
}

TEST(TestAMLReturnOrder, IndexOrderIsWrapSafe)
{
  const std::vector<Candidate> pending{
      {0, A, 1, false}, {1, A, 0xFFFFFFFE, false}, {2, A, 0, false}, {3, A, 0xFFFFFFFF, false}};
  EXPECT_EQ(Drain(pending, DropAll), (std::vector<uint32_t>{0xFFFFFFFE, 0xFFFFFFFF, 0, 1}));
}

TEST(TestAMLReturnOrder, SettledEntriesNeverWaitBehindABlockedReturn)
{
  // Index 3 is fenced; the settled reservation and invalidated entry still go.
  const std::vector<Candidate> pending{
      {0, A, 3, false}, {1, A, 4, false}, {2, Group{nullptr, 0}, 0, true}, {3, A2, 1, true}};
  const auto order = Drain(pending, [](const Candidate& c) { return c.bufferIndex != 3; });
  EXPECT_EQ(order, (std::vector<uint32_t>{0, 1}));
}

TEST(TestAMLReturnOrder, BlockedReturnHoldsNewerIndicesOfItsOperationOnly)
{
  const std::vector<Candidate> pending{
      {0, A, 10, false}, {1, A, 11, false}, {2, A2, 2, false}, {3, B, 50, false}};
  const auto order = Drain(pending, [](const Candidate& c) { return c.bufferIndex != 10; });
  // 11 must not overtake the fenced 10; indices of other operations are not
  // compared against it and drain in their own order.
  EXPECT_EQ(order.size(), 2u);
  EXPECT_NE(std::find(order.begin(), order.end(), 2u), order.end());
  EXPECT_NE(std::find(order.begin(), order.end(), 50u), order.end());
  EXPECT_EQ(std::find(order.begin(), order.end(), 11u), order.end());
}

TEST(TestAMLReturnOrder, StaleEpochDoesNotHeadOfLineBlockNewOperation)
{
  // Old-epoch index 1 is lower than the new epoch's indices but unrelated.
  const std::vector<Candidate> pending{{0, A, 1, false}, {1, A2, 6, false}, {2, A2, 5, false}};
  const auto order = Drain(pending, [](const Candidate& c) { return c.group != A; });
  EXPECT_EQ(order, (std::vector<uint32_t>{5, 6}));
}

TEST(TestAMLReturnOrder, FailingSettledEntryIsNotRetriedForever)
{
  const std::vector<Candidate> pending{{0, A, 3, true}, {1, B, 4, false}};
  const auto order = Drain(pending, [](const Candidate& c) { return c.group != A; });
  EXPECT_EQ(order, (std::vector<uint32_t>{4}));
}

TEST(TestAMLReturnOrder, DirectDropWaitsForOlderPendingOfSameOperation)
{
  const std::vector<Candidate> pending{
      {0, A, 5, false}, {1, A2, 1, false}, {2, A, 2, true}, {3, B, 1, false}};
  EXPECT_TRUE(HasOlderPending(pending, A, 6));
  EXPECT_FALSE(HasOlderPending(pending, A, 5));
  EXPECT_FALSE(HasOlderPending(pending, A, 4)); // only settled index 2 is older
  EXPECT_FALSE(HasOlderPending(pending, A2, 1));
  EXPECT_TRUE(HasOlderPending(pending, A2, 2));
  EXPECT_FALSE(HasOlderPending({}, A, 0));
}

TEST(TestAMLReturnOrder, DrainBeforeDirectDropKeepsNewerIndicesBack)
{
  // Index 10 is being dropped directly; pending 11 of its operation must not
  // be dropped first, older 9 and other operations may.
  const Candidate direct{DIRECT_DROP, A, 10, false};
  const std::vector<Candidate> pending{
      {0, A, 11, false}, {1, A, 9, false}, {2, B, 50, false}, {3, A2, 12, false}};
  const auto order = Drain(pending, DropAll, &direct);
  EXPECT_EQ(order.size(), 3u);
  EXPECT_EQ(std::find(order.begin(), order.end(), 11u), order.end());
  EXPECT_LT(std::find(order.begin(), order.end(), 9u), order.end());
  EXPECT_EQ(Drain({{0, A, 11, false}}, DropAll, &direct), (std::vector<uint32_t>{}));
  // Without the direct candidate (after its drop) 11 drains normally.
  EXPECT_EQ(Drain({{0, A, 11, false}}, DropAll), (std::vector<uint32_t>{11}));
}
