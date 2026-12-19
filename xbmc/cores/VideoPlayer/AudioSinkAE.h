/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Interfaces/AEStream.h"
#include "cores/AudioEngine/Utils/AEChannelInfo.h"
#include "threads/CriticalSection.h"

#include <atomic>
#include <cstdint>
#include <mutex>

#include "PlatformDefs.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

typedef struct stDVDAudioFrame DVDAudioFrame;

class CDVDClock;

class CAudioSinkAE : IAEClockCallback
{
public:
  explicit CAudioSinkAE(CDVDClock *clock);
  ~CAudioSinkAE() override;

  void SetVolume(float fVolume);
  void SetDynamicRangeCompression(long drc);
  void Pause();
  // Records the holds armed before a display loss; only those are cancelled by the
  // display pause, which PauseForDisplay() handles on the audio thread.
  void NoteDisplayPause();
  void PauseForDisplay();
  // A speed pause is queued on the player thread and handled later on the audio
  // thread. Taken when it is queued, the serial lets PauseForSpeed() skip a pause
  // superseded by a hold armed since for play. Only arms that also queue normal
  // speed count; the display-reset re-arm does not.
  uint64_t GetPlayArmSerial() const;
  bool PauseForSpeed(uint64_t queuedArmSerial);
  void Resume(AEStreamResume reason = AEStreamResume::NORMAL);
  //! \brief A stream exists and plays nothing: it was created paused or Pause()d
  //! since, and neither Resume() nor Drain() has started it
  bool IsPaused();
  bool Create(const DVDAudioFrame &audioframe, AVCodecID codec, bool needresampler);
  bool IsValidFormat(const DVDAudioFrame &audioframe);
  void Destroy(bool finish);
  unsigned int AddPackets(const DVDAudioFrame &audioframe);
  double GetPlayingPts();
  double GetPlayingFramePts();
  double GetCacheTime();
  double GetCacheTotal(); // returns total time a stream can buffer
  double GetMaxDelay(); // returns total time of audio in AE for the stream
  double GetDelay(); // returns the time it takes to play a packet if we add one at this time
  double GetSyncError();
  //! \brief Timestamp of the AE error average GetSyncError() is based on -
  //! changes exactly when a fresh average has been published
  unsigned int GetSyncErrorTime() const { return m_syncErrorTime; }
  void SetSyncErrorCorrection(double correction);

  /*!
   * \brief Returns the resample ratio, or 0.0 if unknown/invalid
   */
  double GetResampleRatio();

  void SetResampleMode(int mode);
  void Flush();
  void Drain();
  void AbortAddPackets();

  double GetClock() override;
  double GetClockSpeed() override;
  double GetPlaySpeed() override;
  bool ArmStartupSync(bool forPlay = false);
  bool ConsumeStartupResync();
  double GetFirstSourcePts() const { return m_firstSourcePts.load(); }
  bool WantsStartupSync() const override;
  bool SyncStartupClock(double pts, const AEDelayStatus& status) override;
  void CancelStartupSync() override;

  CAEStreamInfo::DataType GetPassthroughStreamType(AVCodecID codecId, int samplerate, int profile);

protected:
  bool IsStartupSyncPending() const;

  IAE::StreamPtr m_pAudioStream;
  double m_playingPts;
  double m_playingFramePts;
  double m_timeOfPts;
  double m_syncError;
  unsigned int m_syncErrorTime;
  double m_resampleRatio = 0.0; // invalid
  CCriticalSection m_critSection;
  unsigned int m_addPacketUnlockTime;

  AEDataFormat m_dataFormat;
  unsigned int m_sampleRate;
  int m_iBitsPerSample;
  bool m_bPassthrough;
  CAEChannelInfo m_channelLayout;
  CAEStreamInfo::DataType m_dataType;
  bool m_bPaused;

  std::atomic_bool m_bAbort{false};
  mutable std::atomic_bool m_startupSync{false};
  void PauseStream();
  void CancelStartupSyncLocked();
  mutable std::mutex m_startupMutex;
  mutable std::atomic_bool m_startupResync{false};
  uint64_t m_startupHoldGeneration{0};
  uint64_t m_startupArmSerial{0};
  uint64_t m_playArmSerial{0};
  uint64_t m_displayPauseArmSerial{UINT64_MAX};
  std::atomic<double> m_firstSourcePts;
  CDVDClock *m_pClock;
};
