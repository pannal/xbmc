/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/Utils/AEQueuedAudioTracker.h"

#include <gtest/gtest.h>

using namespace std::chrono_literals;
using Clock = CAEQueuedAudioTracker::Clock;

TEST(TestAEQueuedAudioTracker, DrainsWhenRealAudioMayStillBeQueued)
{
  CAEQueuedAudioTracker t;
  const Clock::time_point t0{1s};
  t.OnRealWrite(t0, 200ms);
  t.OnSilenceWrite();
  EXPECT_FALSE(t.CanDropQueue(t0 + 100ms));
  EXPECT_FALSE(t.CanDropQueue(t0 + 199ms));
}

TEST(TestAEQueuedAudioTracker, DropsSilenceOnceRealAudioHasPlayedOut)
{
  CAEQueuedAudioTracker t;
  const Clock::time_point t0{1s};
  t.OnRealWrite(t0, 200ms);
  t.OnSilenceWrite();
  EXPECT_TRUE(t.CanDropQueue(t0 + 200ms));
  EXPECT_TRUE(t.CanDropQueue(t0 + 10s));
}

TEST(TestAEQueuedAudioTracker, FractionalDelayIsRoundedUp)
{
  CAEQueuedAudioTracker t;
  const Clock::time_point t0{1s};
  // 199.6 ms used to be truncated to 199 ms, allowing a drop while real audio was still queued.
  t.OnRealWrite(t0, std::chrono::duration<double>(0.1996));
  t.OnSilenceWrite();
  EXPECT_FALSE(t.CanDropQueue(t0 + 199ms));
  EXPECT_FALSE(t.CanDropQueue(t0 + 199500us));
  EXPECT_TRUE(t.CanDropQueue(t0 + 200ms));
}

TEST(TestAEQueuedAudioTracker, SmallerLaterDelayKeepsEarlierDeadline)
{
  CAEQueuedAudioTracker t;
  const Clock::time_point t0{1s};
  t.OnRealWrite(t0, 200ms);
  t.OnRealWrite(t0 + 1ms, 0ms);
  t.OnSilenceWrite();
  EXPECT_FALSE(t.CanDropQueue(t0 + 100ms));
  EXPECT_TRUE(t.CanDropQueue(t0 + 200ms));
}

TEST(TestAEQueuedAudioTracker, DrainsWhenLastWriteWasReal)
{
  CAEQueuedAudioTracker t;
  const Clock::time_point t0{1s};
  t.OnSilenceWrite();
  t.OnRealWrite(t0, 0ms);
  EXPECT_FALSE(t.CanDropQueue(t0 + 10s));
}

TEST(TestAEQueuedAudioTracker, SilenceOnlyCanBeDropped)
{
  CAEQueuedAudioTracker t;
  EXPECT_FALSE(t.CanDropQueue(Clock::now()));
  t.OnSilenceWrite();
  EXPECT_TRUE(t.CanDropQueue(Clock::now()));
}

TEST(TestAEQueuedAudioTracker, ResetClearsSilenceState)
{
  CAEQueuedAudioTracker t;
  t.OnSilenceWrite();
  t.Reset();
  EXPECT_FALSE(t.CanDropQueue(Clock::now()));
}
