/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <algorithm>
#include <chrono>

/*!
 * \brief Tracks whether a sink's device buffer may still hold real (non keep-alive) audio.
 *
 * At each real write the sink reports how much audio is queued in the device. Once that much
 * time has passed, everything still queued was written later, so if all later writes were
 * keep-alive silence the queue can be dropped instead of drained.
 *
 * This trusts the sink's reported delay to cover everything still queued in the device and the
 * device to keep playing between writes, so CActiveAESink only uses it with ALSA.
 */
class CAEQueuedAudioTracker
{
public:
  using Clock = std::chrono::steady_clock;

  //! \p queued is the delay the sink reported after the write. It is rounded up so a fractional
  //! remainder is never treated as already played out. A later, smaller report never moves the
  //! deadline earlier, because audio written before it may still be queued.
  void OnRealWrite(Clock::time_point now, std::chrono::duration<double> queued)
  {
    m_realPlayedOutAt =
        std::max(m_realPlayedOutAt, now + std::chrono::ceil<Clock::duration>(queued));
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
