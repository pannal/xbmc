/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/VideoPlayer/Interface/TimingConstants.h"

#include <cstdint>

namespace AML::PTS
{
// Zero means no timestamp to the decoder. Nine full 90 kHz wraps keep its
// 32-bit clock unchanged while making negative starts representable.
// See CoreELEC/xbmc a3bae73c7b.
inline constexpr uint64_t BASE = 100ULL << 32;

// The HEVC driver can use either the check-in or the native FEL RPU trailer
// for the same picture. Apply this conversion once at each decoder boundary.
constexpr double ToDecoder(double pts)
{
  if (!(pts >= -static_cast<double>(BASE) / 2 &&
        pts < static_cast<double>(DVD_NOPTS_VALUE) - BASE))
    return DVD_NOPTS_VALUE;
  return pts + BASE;
}

constexpr double FromDecoder(uint64_t pts)
{
  // Preserve missing timestamps and the driver's count-up from zero on a lookup miss.
  if (pts < BASE / 2 || pts == DVD_NOPTS_VALUE)
    return static_cast<double>(pts);
  return static_cast<double>(pts) - BASE;
}
} // namespace AML::PTS
