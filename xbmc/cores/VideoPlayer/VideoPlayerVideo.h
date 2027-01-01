/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "DVDCodecs/Video/DVDVideoCodec.h"
#include "DVDMessageQueue.h"
#include "DVDOverlayContainer.h"
#include "DVDStreamInfo.h"
#include "DecoderFlushRecovery.h"
#include "IVideoPlayer.h"
#include "PTSTracker.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"
#include "utils/BitstreamStats.h"
#include "utils/PlaybackDiagnostics.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

#define DROP_DROPPED 1
#define DROP_VERYLATE 2
#define DROP_BUFFER_LEVEL 4

class CDemuxStreamVideo;

class CDroppingStats
{
public:
  void Reset();
  void AddOutputDropGain(double pts, int frames);
  struct CGain
  {
    int frames;
    double pts;
  };
  std::deque<CGain> m_gain;
  int m_totalGain;
  double m_lastPts;
};

class CVideoPlayerVideo : public CThread, public IDVDStreamPlayerVideo
{
public:
  CVideoPlayerVideo(CDVDClock* pClock
                 ,CDVDOverlayContainer* pOverlayContainer
                 ,CDVDMessageQueue& parent
                 ,CRenderManager& renderManager
                 ,CProcessInfo &processInfo
                 ,double messageQueueTimeSize);
  ~CVideoPlayerVideo() override;

  bool OpenStream(CDVDStreamInfo hint) override;
  void CloseStream(bool bWaitForBuffers) override;
  void SetSpeed(int iSpeed) override;
  void Flush(bool sync) override;
  bool IsFlushPending() const override;
  bool FlushFailed() const override;
  std::shared_ptr<CVideoFlushRequest> GetFlushRequest() const override
  {
    return std::atomic_load(&m_flushRequest);
  }
  void SetRecoveryGeneration(uint64_t generation) override
  {
    m_nextRecoveryGeneration.store(generation);
  }
  bool AcceptsData() const override;
  bool HasData() const override;
  void SetMaxTimeSize(double seconds, bool timeBound = false) override
  {
    m_messageQueue.SetMaxTimeSize(seconds, timeBound);
  }
  double GetQueueTimeSize() const override { return m_messageQueue.GetTimeSizeSeconds(); }
  int  GetLevel() const override { return m_messageQueue.GetLevel(); }
  bool IsInited() const override;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override;
  void FlushMessages() override;

  void EnableSubtitle(bool bEnable) override
  {
    m_bRenderSubs = bEnable;
    m_renderManager.SetSubtitleEnabled(bEnable);
  }
  bool IsSubtitleEnabled() override { return m_bRenderSubs; }
  double GetSubtitleDelay() override { return m_iSubtitleDelay; }
  void SetSubtitleDelay(double delay) override { m_iSubtitleDelay = delay; }
  bool IsStalled() const override { return m_stalled; }
  bool IsInputExhausted() const override { return m_exhaustedSerial == m_inputSerial; }
  bool IsRewindStalled() const override { return m_rewindStalled; }
  double GetCurrentPts() override;
  double GetCurrentFramePts() override;
  double GetOutputDelay() override; /* returns the expected delay, from that a packet is put in queue */
  std::string GetPlayerInfo() override;
  int GetVideoBitrate() override;
  bool IsEOS() override { return m_isEOS; }
  bool SupportsExtention() const override { return m_pVideoCodec && m_pVideoCodec->SupportsExtention(); }

  // classes
  CDVDOverlayContainer* m_pOverlayContainer;
  CDVDClock* m_pClock;

protected:
  std::atomic_bool m_isEOS{false};
  bool m_inputEnded{false}; // explicit drain, not a temporary decoder EOF during reset

  enum EOutputState
  {
    OUTPUT_NORMAL,
    OUTPUT_ABORT,
    OUTPUT_DROPPED,
    OUTPUT_AGAIN
  };

  void OnExit() override;
  void Process() override;

  bool ProcessDecoderOutput(double &frametime, double &pts);
  bool CanOutputPicture() const;

  // A drain squeezes the last pictures out of the decoder. One step goes per loop,
  // so that the messages that pause, resume, flush or sync the playback come
  // between the steps.
  enum class DrainKind
  {
    NONE,
    STILL, // no input for a while: the stream shows a still picture
    INPUT, // VIDEO_DRAIN: the end of the input, or a Blu-ray clip boundary
    STREAM_CHANGE, // the held GENERAL_STREAMCHANGE opens the next stream after the drain
  };
  void StartDrain(DrainKind kind, int control, std::shared_ptr<CDVDMsg> streamChange = {});
  void ContinueDrain(double& frametime, double& pts);
  void EndDrain(double& frametime, double& pts);
  void AbortDrain();
  void OpenStreamChange(const std::shared_ptr<CDVDMsg>& msg);
  void UpdatePlayerInfo();
  void SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority = 0);
  MsgQueueReturnCode GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                std::chrono::milliseconds timeout,
                                int& priority);

  EOutputState OutputPicture(const VideoPicture* src);
  OVERLAY::CRenderer::OverlayBatch ProcessOverlays(const VideoPicture* pSource, double pts);
  void OpenStream(CDVDStreamInfo& hint,
                  std::unique_ptr<CDVDVideoCodec> codec,
                  uint64_t recoveryGeneration);

  void ResetMPEG2Cadence();
  void UpdateMPEG2Cadence(double& frametime);
  CMPEG2Cadence m_mpeg2Cadence;
  double m_mpeg2SourceRate{0.0};
  bool m_mpeg2RateChanged{false};
  std::weak_ptr<CDVDMsg> m_mpeg2LastPacket;

  void ResetFrameRateCalc();
  void CalcFrameRate();
  int CalcDropRequirement(double pts);

  double m_iSubtitleDelay;

  int m_retryProgressive;
  std::string m_vfmt;
  int m_iLateFrames;
  PLAYBACK_DIAGNOSTICS::VideoStages m_diagnostics; // decode/output thread only
  void LogDiagnostics(bool final = false);
  void LogSyncTransition(const char* event, double pts);
  int m_iDroppedFrames;
  int m_iDroppedRequest;

  double m_fFrameRate;       //framerate of the video currently playing
  double m_fStableFrameRate; //place to store calculated framerates
  int m_iFrameRateCount;     //how many calculated framerates we stored in m_fStableFrameRate
  bool m_bAllowDrop;         //we can't drop frames until we've calculated the framerate
  int m_iFrameRateErr;       //how many frames we couldn't calculate the framerate, we give up after a while
  int m_iFrameRateLength;    //how many seconds we should measure the framerate
                             //this is increased exponentially from CVideoPlayerVideo::CalcFrameRate()

  bool m_bFpsInvalid;        // needed to ignore fps (e.g. dvd stills)
  std::atomic_bool m_bRenderSubs;
  float m_fForcedAspectRatio;
  int m_speed;
  std::atomic_bool m_stalled = false;
  // Only an unrestricted input timeout after the last packet confirms starvation.
  std::atomic<uint64_t> m_inputSerial{1};
  std::atomic<uint64_t> m_exhaustedSerial{0};
  // Hardware decoder buffer level, sampled on the video thread for HasData().
  std::atomic_int m_hwDataLevel{0};
  std::atomic_bool m_rewindStalled;
  bool m_paused;
  IDVDStreamPlayer::ESyncState m_syncState;
  bool m_waitForDiscPts{false};
  std::atomic_bool m_bAbortOutput;
  // Debounce for the corrupt-splice recovery reseek (DVP_FLAG_STREAM_CORRUPTION)
  std::chrono::steady_clock::time_point m_lastCorruptionRecovery{};
  int m_corruptionRecoveryCount = 0;
  void PublishNoOutputRecovery();
  std::optional<uint64_t> m_pendingNoOutputRecovery;
  uint64_t m_pendingNoOutputEpoch{0};
  CDecoderFlushRecovery m_decoderFlushRecovery;
  // Written by the parent; read by the video thread when it handles GENERAL_RESET.
  std::atomic<uint64_t> m_nextRecoveryGeneration{0};
  CVideoRecoveryGeneration m_recoveryGeneration;

  BitstreamStats m_videoStats;

  CDVDMessageQueue m_messageQueue;
  CDVDMessageQueue& m_messageParent;
  CDVDStreamInfo m_hints;
#if defined(HAS_LIBAMCODEC)
  void UpdateSubtitleProbe(const VideoPicture& picture);
  void ResetSubtitleProbe();
  void StopSubtitleProbe();
  std::shared_ptr<const void> m_subtitleProbeSource;
  unsigned int m_subtitleProbeWidth{0};
  unsigned int m_subtitleProbeHeight{0};
  double m_subtitleProbeAspect{0.0};
#endif
  int m_iSubtitlePlane{0}; ///< 3D MVC subtitle depth plane (ss_offset_sequence_id)
  std::unique_ptr<CDVDVideoCodec> m_pVideoCodec;
  std::shared_ptr<CDVDMsg> m_pendingResetMessage;
  struct SDrain
  {
    DrainKind kind{DrainKind::NONE};
    int control{0}; // DVD_CODEC_CTRL_DRAIN and DVD_CODEC_CTRL_END_OF_INPUT
    bool started{false};
    std::shared_ptr<CDVDMsg> streamChange;
    bool decoderPending{false};
  };
  SDrain m_drain;
  // The parent reads HasData() while the video thread drains
  std::atomic_bool m_draining{false};
  bool m_pendingRecoveryDiscard{false};
  std::shared_ptr<CVideoFlushRequest> m_flushRequest;
  CPtsTracker m_ptsTracker;
  std::list<DVDMessageListItem> m_packets;
  CDroppingStats m_droppingStats;
  CRenderManager& m_renderManager;
  VideoPicture m_picture;

  // Keep the original decoder timing across renderer and buffer retries.
  struct OutputTiming
  {
    double pts;
    bool hasTimestamp;
  };
  std::optional<OutputTiming> m_retryOutput;
  bool OutputFrame(double& frametime, OutputTiming timing);

  XbmcThreads::EndTime<> m_playerInfoTimer;
};
