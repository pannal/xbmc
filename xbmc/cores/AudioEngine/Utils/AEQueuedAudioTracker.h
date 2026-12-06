/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <chrono>

/*!
 * \brief Tracks whether a sink's device buffer may still hold real (non keep-alive) audio.
 *
 * At each real write the sink reports how much audio is queued in the device. Once that much
 * time has passed, everything still queued was written later, so if all later writes were
 * keep-alive silence the queue can be dropped instead of drained.
 */
class CAEQueuedAudioTracker
{
public:
  using Clock = std::chrono::steady_clock;

  void OnRealWrite(Clock::time_point now, std::chrono::milliseconds queued)
  {
    m_realPlayedOutAt = now + queued;
    m_silenceLast = false;
  }

  void OnSilenceWrite() { m_silenceLast = true; }

  //! The device buffer is empty, e.g. after a drain or a sink reopen.
  void Reset()
  {
    m_silenceLast = false;
    m_realPlayedOutAt = Clock::time_point::min();
  }

  //! True only if the last write was keep-alive silence and all real audio has played out.
  bool CanDropQueue(Clock::time_point now) const
  {
    return m_silenceLast && now >= m_realPlayedOutAt;
  }

private:
  bool m_silenceLast = false;
  Clock::time_point m_realPlayedOutAt = Clock::time_point::min();
};
