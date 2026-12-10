/*
 *  Copyright (C) 2017-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>

#define DVD_TIME_BASE 1000000
#define DVD_NOPTS_VALUE 0xFFF0000000000000

constexpr int64_t DVD_TIME_TO_MSEC(double x)
{
  return static_cast<int64_t>(x * 1000 / DVD_TIME_BASE);
}
constexpr double DVD_SEC_TO_TIME(double x) { return x * DVD_TIME_BASE; }
constexpr double DVD_MSEC_TO_TIME(double x) { return x * DVD_TIME_BASE / 1000; }

#define DVD_PLAYSPEED_PAUSE       0       // frame stepping
#define DVD_PLAYSPEED_NORMAL      1000

#ifdef __cplusplus
// A tempo ("playback speed") change runs the clock at 0.75x-1.55x but is still
// normal playback: every frame is shown and decoded. Fast-forward starts at 2x,
// so anything strictly between 0.75x and 2x, other than 1x, is tempo.
constexpr bool DVD_IsTempoSpeed(int speed)
{
  return speed > DVD_PLAYSPEED_NORMAL * 3 / 4 && speed < DVD_PLAYSPEED_NORMAL * 2 &&
         speed != DVD_PLAYSPEED_NORMAL;
}
// Normal playback, possibly at a tempo
constexpr bool DVD_IsNormalSpeed(int speed)
{
  return speed == DVD_PLAYSPEED_NORMAL || DVD_IsTempoSpeed(speed);
}
// Fast-forward proper, not tempo
constexpr bool DVD_IsFastForward(int speed)
{
  return speed > DVD_PLAYSPEED_NORMAL && !DVD_IsTempoSpeed(speed);
}
#endif
