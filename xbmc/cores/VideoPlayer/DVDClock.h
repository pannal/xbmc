/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "threads/CriticalSection.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackSyncTrace.h"

#include <memory>
#include <stdint.h>

class CVideoReferenceClock;

class CDVDClock
{
public:

  CDVDClock();
  ~CDVDClock();

  double GetClock(bool interpolated = true);
  double GetClock(bool& paused, int64_t& advanceCount, bool interpolated = true,
                  uint64_t* serial = nullptr, bool* presentationHeld = nullptr);
  double GetClock(double& absolute, bool interpolated = true);

  PLAYBACK_DIAGNOSTICS::ClockHistory::Report GetDiagnosticEvents(uint64_t after);
  // Enabled only during player construction, before either producer starts.
  void EnableSyncTrace() { m_syncTrace = std::make_unique<PLAYBACK_DIAGNOSTICS::SyncTrace>(); }
  PLAYBACK_DIAGNOSTICS::SyncTrace* GetSyncTrace() const { return m_syncTrace.get(); }

  double ErrorAdjust(double error, const char* log);
  void Discontinuity(double clock, double absolute);
  bool StartupDiscontinuity(double clock, double absolute, uint64_t generation);
  // Freezes playback until StartupDiscontinuity commits the first audible audio,
  // CancelStartupHold resumes it, a pause takes ownership, or the timeout expires.
  bool StartupHold(double timeoutSeconds, uint64_t& generation);
  void CancelStartupHold(uint64_t generation = 0);
  bool IsStartupHeld(uint64_t generation = 0);
  // Keeps pictures off screen (the player reports buffering) from stream start
  // until the startup hold ends. An armed startup hold implies it; release,
  // pause, CancelStartupHold() or the timeout show pictures again. Resuming before
  // the hold is released or expires hides them again.
  void HoldStartupPresentation(double timeoutSeconds);
  void ReleaseStartupPresentation();
  bool IsStartupPresentationHeld();
  void Discontinuity(double clock = 0LL)
  {
    Discontinuity(clock, GetAbsoluteClock());
  }

  void Reset();
  void SetSpeed(int iSpeed);
  void SetSpeedAdjust(double adjust);
  double GetSpeedAdjust();

  double GetPlaySpeed(); /**< the speed set with SetSpeed (tempo, ff), without refclock or sync trim */
  double GetClockSpeed(); /**< get the current speed of the clock relative normal system time */
  bool IsPaused();

  /* tells clock at what framerate video is, to  *
   * allow it to adjust speed for a better match */
  int UpdateFramerate(double fps, double* interval = NULL);

  void SetMaxSpeedAdjust(double speed);

  double GetAbsoluteClock(bool interpolated = true);
  double GetFrequency() { return (double)m_systemFrequency ; }

  bool GetClockInfo(int& MissedVblanks, double& ClockSpeed, double& RefreshRate) const;
  void SetVsyncAdjust(double adjustment);
  double GetVsyncAdjust();

  void Pause(bool pause);
  void Advance(double time, int frames = 1);

protected:
  double SystemToAbsolute(int64_t system);
  int64_t AbsoluteToSystem(double absolute);
  double SystemToPlaying(int64_t system);
  void ExpireStartupHold(int64_t system);

  PLAYBACK_DIAGNOSTICS::ClockHistory m_diagnosticHistory;
  std::unique_ptr<PLAYBACK_DIAGNOSTICS::SyncTrace> m_syncTrace;
  CCriticalSection m_critSection;
  int64_t m_systemUsed;
  int64_t m_startClock;
  int64_t m_pauseClock;
  int64_t m_advanceCount{0};
  double m_iDisc;
  bool m_bReset;
  bool m_paused;
  int m_speedAfterPause;
  bool m_startupHold{false};
  uint64_t m_startupHoldGeneration{0};
  int m_startupHoldSpeed;
  int64_t m_startupHoldDeadline{0};
  bool m_startupPresentation{false};
  bool m_startupPresentationParked{false};
  int64_t m_startupPresentationDeadline{0};
  std::unique_ptr<CVideoReferenceClock> m_videoRefClock;

  int64_t m_systemFrequency;
  int64_t m_systemOffset;
  CCriticalSection m_systemsection;

  int64_t m_systemAdjust;
  int64_t m_lastSystemTime;
  double m_speedAdjust;
  double m_vSyncAdjust;
  double m_frameTime;

  double m_maxspeedadjust;
  CCriticalSection m_speedsection;
};
