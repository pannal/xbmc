/*
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "windowing/Resolution.h"

#include <atomic>
#include <string>
#include <vector>

class CVariant;

namespace AML::HDMI
{
// The GUI can temporarily use another enumerated mode without changing the
// preferred resolution, boot mode, calibrations or playback whitelist.
RESOLUTION TemporaryGuiMode();
void FilterPlaybackModes(std::vector<CVariant>& choices);
RESOLUTION PlaybackMode(RESOLUTION selected);

struct Recovery
{
  // Playback selection and stop can read this off the GUI thread.
  std::atomic<RESOLUTION> fallback{RES_INVALID};
  RESOLUTION preferred{RES_INVALID};
  std::string knownModes;
  std::string candidate;
  std::string attempted;
  uint64_t generation{0};
  unsigned int attempts{0};
  bool verify{false};
  bool queued{false};
};
} // namespace AML::HDMI
