/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "utils/PlaybackDiagnostics.h"

#include <array>
#include <cstddef>

namespace PLAYBACK_DIAGNOSTICS
{
// One writer per history (ActiveAE or the current AML presenter). The player
// owns the storage for the lifetime of the clock. Read only after both stop.
template<typename T, size_t Capacity>
class SyncHistory
{
public:
  void Add(const T& sample) { m_samples[m_count++ % Capacity] = sample; }
  uint64_t Count() const { return m_count; }
  uint64_t Lost() const { return m_count > Capacity ? m_count - Capacity : 0; }

  template<typename Visitor>
  void Visit(Visitor visitor) const
  {
    for (uint64_t i = Lost(); i < m_count; ++i)
      visitor(m_samples[i % Capacity]);
  }

private:
  std::array<T, Capacity> m_samples{};
  uint64_t m_count{0};
};

struct SyncTrace
{
  struct Audio
  {
    uint64_t atUs;
    double ptsMs, delayMs, rawErrorMs;
    int state;
  };
  struct Video
  {
    uint64_t atUs, clockSerial, epoch;
    double clock, latency, period, head, before, after, lateness, selected;
    size_t depth;
    int samples, skipped;
    bool advanced;
  };

  SyncHistory<Audio, 8192> audio;
  SyncHistory<Video, 1536> video;
};
} // namespace PLAYBACK_DIAGNOSTICS
