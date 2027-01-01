/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AudioSinkAE.h"
#include "DVDClock.h"
#include "DVDCodecs/Audio/FloatingAverage.h"
#include "DVDMessageQueue.h"
#include "DVDStreamInfo.h"
#include "IVideoPlayer.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "settings/lib/ISettingCallback.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"
#include "utils/BitstreamStats.h"

#include <atomic>
#include <chrono>
#include <list>
#include <mutex>
#include <utility>


class CVideoPlayer;
class CDVDAudioCodec;
class CDVDAudioCodec;

class CVideoPlayerAudio : public CThread, public IDVDStreamPlayerAudio, public ISettingCallback
{
public:
  CVideoPlayerAudio(
    CDVDClock* pClock, 
    CDVDMessageQueue& parent,
    CRenderManager& renderManager,
    CProcessInfo &processInfo,
    double messageQueueTimeSize);
  ~CVideoPlayerAudio() override;

  bool OpenStream(CDVDStreamInfo hints) override;
  void CloseStream(bool bWaitForBuffers) override;

  void SetSpeed(int speed) override;
  void Flush(bool sync, bool isSeek) override;

  // waits until all available data has been rendered
  bool AcceptsData() const override;
  // Demux packets still queued, and after GENERAL_EOF whatever the codec held
  // back when the demuxer ran dry: CVideoPlayer ends playback once this is
  // false, and a decoder that answers later than it is asked can still be
  // holding the last second or two of the soundtrack.
  bool HasData() const override { return m_messageQueue.GetDataSize() > 0 || m_eofPending; }
  void SetMaxTimeSize(double seconds, bool timeBound = false) override
  {
    m_messageQueue.SetMaxTimeSize(seconds, timeBound);
  }
  double GetQueueTimeSize() const override { return m_messageQueue.GetTimeSizeSeconds(); }
  int  GetLevel() const override { return m_messageQueue.GetLevel(); }
  bool IsInited() const override { return m_messageQueue.IsInited(); }
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override
  {
    // Before it is queued, so that HasData cannot read false in between.
    if (pMsg->IsType(CDVDMsg::GENERAL_EOF))
      m_eofPending = true;
    // Queue first so a writer interrupted by display loss can immediately
    // consume the pause, even if it was just about to enter AddPackets.
    if (m_messageQueue.Put(pMsg, priority) == MSGQ_OK && pMsg->IsType(CDVDMsg::GENERAL_PAUSE) &&
        std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value)
      m_audioSink.AbortAddPackets();
  }
  void FlushMessages() override
  {
    m_messageQueue.Flush();
    m_messageQueue.Flush(CDVDMsg::GENERAL_EOF);
    m_eofPending = false;
  }

  void SetDynamicRangeCompression(long drc) override { m_audioSink.SetDynamicRangeCompression(drc); }
  float GetDynamicRangeAmplification() const override { return 0.0f; }

  std::string GetPlayerInfo() override;
  int GetAudioChannels() override;

  double GetCurrentPts() override
  {
    std::unique_lock<CCriticalSection> lock(m_info_section);
    return m_info.pts;
  }

  double GetCurrentFramePts() override
  {
    std::unique_lock<CCriticalSection> lock(m_info_section);
    return m_info.fpts;
  }

  bool IsStalled() const override { return m_stalled;  }
  double GetSinkDelay() override { return m_audioSink.GetDelay(); }
  bool IsPassthrough() const override;
  bool ArmStartupSync(bool forPlay) override { return m_audioSink.ArmStartupSync(forPlay); }
  void NoteDisplayPause() override { m_audioSink.NoteDisplayPause(); }
  // Partial writes are kept in framesOut and offered again, as for a speed change.
  void WakeForMessages() override { m_audioSink.AbortAddPackets(); }
  double GetFirstSourcePts() const override { return m_audioSink.GetFirstSourcePts(); }

  // ISettingCallback - passthrough codec toggles changed (e.g. override.ini)
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

protected:

  void OnStartup() override;
  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(DVDAudioFrame &audioframe);
  void UpdatePlayerInfo();
  void OpenStream(CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec);
  //! Switch codec if needed. Called when the sample rate gotten from the
  //! codec changes, in which case we may want to switch passthrough on/off.
  bool SwitchCodecIfNeeded();
  void ArmAnchorTrim(bool fromDisplayReset = false);
  void CloseAnchorTrimEpoch(const char* reason, double lastErrorMs);
  bool IsTrueHDStartupLead(double pts, double delay) const;
  void SetSyncType(bool passthrough);

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;

  // Access to adjust the tweak the latency because of audio
  CRenderManager& m_renderManager;

  // holds stream information for current playing stream
  CDVDStreamInfo m_streaminfo;
  // pristine demuxer hints - m_streaminfo gets the current codec's output
  // (e.g. a passthrough codec's RAW transport layout) folded in, which a
  // decoder probe in SwitchCodecIfNeeded can fail to open with
  CDVDStreamInfo m_streaminfoOrig;

  double m_audioClock;
  bool m_hasAudioTimestamp{false};
  bool m_seekResyncPending{false};
  bool m_trueHDStartPending{false};

  CAudioSinkAE m_audioSink; // audio output device
  CDVDClock* m_pClock; // dvd master clock
  std::unique_ptr<CDVDAudioCodec> m_pAudioCodec; // audio codec
  BitstreamStats m_audioStats;

  int m_speed;
  std::atomic_bool m_stalled;
  bool m_paused;
  IDVDStreamPlayer::ESyncState m_syncState;
  XbmcThreads::EndTime<> m_syncTimer;

  int m_synctype;
  int m_prevsynctype;

  bool   m_prevskipped;
  double m_maxspeedadjust;

  struct SpeedMsg
  {
    int speed;
    uint64_t armSerial;
  };

  struct SInfo
  {
    std::string      info;
    double           pts = DVD_NOPTS_VALUE;
    double           fpts = DVD_NOPTS_VALUE;
    bool             passthrough = false;
  };

  mutable CCriticalSection m_info_section;
  SInfo            m_info;

  bool m_displayReset = false;
  bool m_rendererPending = false;
  unsigned int m_rendererFailures = 0;
  std::atomic<bool> m_audioSettingsChanged{false};

  // GENERAL_EOF is queued, or the codec is still handing over what it asked
  // for - see HasData. Written from both threads.
  std::atomic<bool> m_eofPending{false};
  // The audio thread has passed GENERAL_EOF on to the codec, and clears this
  // with m_eofPending once the codec has nothing left.
  bool m_eofDraining = false;

  // anchor epoch state (see SYNC_DISCON block): clock stepping is held after
  // a resync/unpause until the AE error average has settled
  bool m_anchorTrimDone = true;
  unsigned int m_anchorTrimErrorTime = 0;
  double m_anchorTrimPrevError = 0.0;
  bool m_anchorTrimHavePrev = false;
  bool m_anchorTrimFromReset = false;
  bool m_avrStartResyncDone = false;
  unsigned int m_lastSyncLostCount = 0;
  XbmcThreads::EndTime<> m_syncLostRecovery;
  bool m_awaitingReseekResync = false;
  XbmcThreads::EndTime<> m_correctionHold;
  XbmcThreads::EndTime<> m_correctionCooldown;
  XbmcThreads::EndTime<> m_anchorTrimWindow;
  XbmcThreads::EndTime<> m_anchorTrimMinAge;
  unsigned int m_disconAdjustTimeMs = 30; // maximum sync-off before adjusting
  int m_disconAdjustCounter = 0;
  // LAV Full smoothing active on the current codec path (passthrough codec
  // internal clock or the PCM jitter tracker below) — precondition for the
  // tightened SYNC_DISCON gate
  bool m_lavFullSyncEnabled{false};

  //============================================================================
  // LAV Jitter Tracking for PCM/Decoded Audio
  // These members are only used when m_lavStylePcmSyncEnabled = true
  //============================================================================
  bool m_lavStylePcmSyncEnabled{false};  // Toggle LAV PCM sync on/off
  
  static constexpr size_t PCM_JITTER_WINDOW_SIZE = 64;
  static constexpr double PCM_JITTER_THRESHOLD = 10000.0;  // 10ms in DVD_TIME_BASE units
  AudioSync::CFloatingAverage<double, PCM_JITTER_WINDOW_SIZE> m_pcmJitterTracker;
  double m_pcmOutputClock{0.0};       // Separate running output timestamp (like LAV's m_rtStart)
  bool m_pcmResyncTimestamp{true};    // Flag to resync on next valid PTS (like LAV's m_bResyncTimestamp)
};
