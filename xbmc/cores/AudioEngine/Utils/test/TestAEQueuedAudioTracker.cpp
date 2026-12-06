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
