/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace AML_RETURN_ORDER
{

// A V4L index is only ordered against indices of the same decoder operation.
using Group = std::pair<const void*, uint64_t>; // codec, operation epoch

struct Candidate
{
  int id;
  Group group;
  uint32_t bufferIndex;
  // No driver index left to return (unused reservation, consumed, no codec) or
  // the operation was invalidated: the drop cannot publish anything.
  bool settled;
};

// Candidate id of a buffer about to be dropped directly rather than from the
// pending set. A drain never drops it; selecting it blocks its group, so newer
// pending indices of that operation wait for the direct drop.
constexpr int DIRECT_DROP = -1;

// Wrap-safe: a was dequeued before b.
inline bool IsOlder(uint32_t a, uint32_t b)
{
  return static_cast<int32_t>(a - b) < 0;
}

// Arbitrary but stable order between groups; their indices are unrelated.
inline bool GroupLess(const Group& a, const Group& b)
{
  if (a.first != b.first)
    return std::less<const void*>()(a.first, b.first);
  return a.second < b.second;
}

/*!
 * Position of the next pending return to drop, or -1 if none may be dropped.
 * Settled entries go first so they never wait behind a blocked return. Then the
 * oldest index of the first group not yet blocked in this drain; a newer index
 * of a blocked group must wait, other groups are unaffected. A group is blocked
 * once one of its drops fails (settled entries included, so a failing entry
 * cannot be retried forever within one drain).
 */
inline int SelectNext(const std::vector<Candidate>& candidates, const std::vector<Group>& blocked)
{
  const auto isBlocked = [&blocked](const Group& group) {
    return std::find(blocked.begin(), blocked.end(), group) != blocked.end();
  };

  for (size_t i = 0; i < candidates.size(); ++i)
    if (candidates[i].settled && !isBlocked(candidates[i].group))
      return static_cast<int>(i);

  int best = -1;
  for (size_t i = 0; i < candidates.size(); ++i)
  {
    const Candidate& c = candidates[i];
    if (isBlocked(c.group))
      continue;
    if (best < 0)
    {
      best = static_cast<int>(i);
      continue;
    }
    const Candidate& b = candidates[best];
    if (c.group == b.group ? IsOlder(c.bufferIndex, b.bufferIndex) : GroupLess(c.group, b.group))
      best = static_cast<int>(i);
  }
  return best;
}

// Whether a pending, unsettled return of the same group is older than index.
inline bool HasOlderPending(const std::vector<Candidate>& candidates,
                            const Group& group,
                            uint32_t bufferIndex)
{
  return std::any_of(candidates.begin(), candidates.end(), [&](const Candidate& c) {
    return !c.settled && c.group == group && IsOlder(c.bufferIndex, bufferIndex);
  });
}

} // namespace AML_RETURN_ORDER
