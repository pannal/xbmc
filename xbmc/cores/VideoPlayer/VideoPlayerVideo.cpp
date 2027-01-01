/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayerVideo.h"

#include "DVDCodecs/DVDCodecUtils.h"
#include "DVDCodecs/DVDFactoryCodec.h"
#include "DVDCodecs/Overlay/DVDOverlay.h"
#include "DVDCodecs/Video/DVDVideoCodecFFmpeg.h"
#include "ServiceBroker.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayLibass.h"
#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "utils/MathUtils.h"
#if defined(HAS_LIBAMCODEC)
#include "utils/AMLUtils.h"
#endif
#include "threads/PerformanceCores.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include "platform/linux/SysfsPath.h"

#include <chrono>
#include <iomanip>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <sstream>
#include <utility>

using namespace std::chrono_literals;

namespace
{
double MPEG2NowMs()
{
  return std::chrono::duration<double, std::milli>(
             std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

class CDVDMsgVideoCodecChange : public CDVDMsg
{
public:
  CDVDMsgVideoCodecChange(const CDVDStreamInfo& hints,
                          std::unique_ptr<CDVDVideoCodec> codec,
                          uint64_t recoveryGeneration)
    : CDVDMsg(GENERAL_STREAMCHANGE),
      m_codec(std::move(codec)),
      m_hints(hints),
      m_recoveryGeneration(recoveryGeneration)
  {}
  ~CDVDMsgVideoCodecChange() override = default;

  std::unique_ptr<CDVDVideoCodec> m_codec;
  CDVDStreamInfo m_hints;
  uint64_t m_recoveryGeneration;
};


CVideoPlayerVideo::CVideoPlayerVideo(CDVDClock* pClock
                                ,CDVDOverlayContainer* pOverlayContainer
                                ,CDVDMessageQueue& parent
                                ,CRenderManager& renderManager
                                ,CProcessInfo &processInfo
                                ,double messageQueueTimeSize)
: CThread("VideoPlayerVideo")
, IDVDStreamPlayerVideo(processInfo)
, m_messageQueue("video")
, m_messageParent(parent)
, m_renderManager(renderManager)
{
  m_pClock = pClock;
  m_pOverlayContainer = pOverlayContainer;
  m_speed = DVD_PLAYSPEED_NORMAL;

  m_bRenderSubs = false;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_iSubtitleDelay = 0;
  m_iLateFrames = 0;
  m_iDroppedRequest = 0;
  m_fForcedAspectRatio = 0;

  // allows max bitrate of 128 Mbit/s (e.g. UHD Blu-Ray) during messageQueueTimeSize seconds
  m_messageQueue.SetMaxDataSize(128 * (messageQueueTimeSize / 8) * 1024 * 1024);
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_iDroppedFrames = 0;
  m_fFrameRate = 25;
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_bAllowDrop = false;
  m_iFrameRateErr = 0;
  m_iFrameRateLength = 0;
  m_bFpsInvalid = false;
}

CVideoPlayerVideo::~CVideoPlayerVideo()
{
  m_bAbortOutput = true;
  StopThread();
#if defined(HAS_LIBAMCODEC)
  StopSubtitleProbe();
#endif
}

double CVideoPlayerVideo::GetOutputDelay()
{
  double time = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET);
  if( m_fFrameRate )
    time = (time * DVD_TIME_BASE) / m_fFrameRate;
  else
    time = 0.0;

  if( m_speed != 0 )
    time = time * DVD_PLAYSPEED_NORMAL / abs(m_speed);

  return time;
}

bool CVideoPlayerVideo::OpenStream(CDVDStreamInfo hint)
{
  if (hint.flags & AV_DISPOSITION_ATTACHED_PIC)
    return false;
  if (!hint.extradata)
  {
    // codecs which require extradata
    // clang-format off
    if (hint.codec == AV_CODEC_ID_NONE ||
        hint.codec == AV_CODEC_ID_MPEG1VIDEO ||
        hint.codec == AV_CODEC_ID_MPEG2VIDEO ||
        (hint.codec == AV_CODEC_ID_H264 && (hint.codec_tag == 0 || hint.codec_tag == MKTAG('a','v','c','1') || hint.codec_tag == MKTAG('a','v','c','2'))) ||
        hint.codec == AV_CODEC_ID_HEVC ||
        hint.codec == AV_CODEC_ID_MPEG4 ||
        hint.codec == AV_CODEC_ID_WMV3 ||
        hint.codec == AV_CODEC_ID_VC1 ||
        hint.codec == AV_CODEC_ID_AV1)
    {
      CLog::LogF(LOGERROR, "Codec id {} require extradata.", hint.codec);
      return false;
    }
    // clang-format on
  }

  CLog::Log(LOGINFO, "Creating video codec with codec id: {:d}", hint.codec);
  hint.pClock = m_pClock;

  if (m_messageQueue.IsInited())
  {
    if (m_pVideoCodec && !m_processInfo.IsVideoHwDecoder())
    {
      hint.codecOptions |= CODEC_ALLOW_FALLBACK;
    }

    std::unique_ptr<CDVDVideoCodec> codec = CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo);
    if (!codec)
    {
      CLog::Log(LOGINFO, "CVideoPlayerVideo::OpenStream - could not open video codec");
    }

    SendMessage(std::make_shared<CDVDMsgVideoCodecChange>(hint, std::move(codec),
                                                          m_nextRecoveryGeneration.load()),
                0);
  }
  else
  {
    m_processInfo.ResetVideoCodecInfo();
    hint.codecOptions |= CODEC_ALLOW_FALLBACK;

    std::unique_ptr<CDVDVideoCodec> codec = CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo);
    if (!codec)
    {
      CLog::Log(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      return false;
    }

    m_syncEpoch = ++m_syncRequest;
    OpenStream(hint, std::move(codec), m_nextRecoveryGeneration.load());
    CLog::Log(LOGINFO, "Creating video thread");
    m_messageQueue.Init();
    Create();
  }
  return true;
}

void CVideoPlayerVideo::OpenStream(CDVDStreamInfo& hint,
                                   std::unique_ptr<CDVDVideoCodec> codec,
                                   uint64_t recoveryGeneration)
{
  CLog::Log(LOGDEBUG, "CVideoPlayerVideo::OpenStream - open stream with codec id: {:d} fps:{:d}/{:d} options:{:02x}",
    hint.codec, hint.fpsrate, hint.fpsscale, hint.codecOptions);

  m_processInfo.GetVideoBufferManager().ReleasePools();

  //reported fps is usually not completely correct
  if (hint.fpsrate && hint.fpsscale)
  {
    m_fFrameRate = DVD_TIME_BASE / CDVDCodecUtils::NormalizeFrameduration(
                                       (double)DVD_TIME_BASE * hint.fpsscale / hint.fpsrate);

    m_bFpsInvalid = false;

    if (hint.codecOptions & CODEC_UNKNOWN_I_P)
    {
      if (MathUtils::FloatEquals(static_cast<float>(m_fFrameRate), 25.0f, 0.01f))
      {
        m_fFrameRate = 50.0;
        m_processInfo.SetVideoInterlaced(true);
      }
      else if (MathUtils::FloatEquals(static_cast<float>(m_fFrameRate), 29.97f, 0.01f))
      {
        m_fFrameRate = 60000.0 / 1001.0;
        m_processInfo.SetVideoInterlaced(true);
      }
      else
        m_processInfo.SetVideoInterlaced(false);
    }
    else
      m_processInfo.SetVideoInterlaced((hint.codecOptions & CODEC_INTERLACED) == CODEC_INTERLACED);

    m_retryProgressive = 0;
    m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
  }
  else
  {
    m_fFrameRate = 50;
    m_processInfo.SetVideoInterlaced(true);
    m_bFpsInvalid = true;
    m_processInfo.SetVideoFps(0);
  }
  m_processInfo.SetVideoFpsSnapped(hint.fpssnapped);

  m_ptsTracker.ResetVFRDetection();
  ResetFrameRateCalc();

  m_iDroppedRequest = 0;
  m_iLateFrames = 0;

  if( m_fFrameRate > 120 || m_fFrameRate < 5 )
  {
    CLog::Log(LOGERROR,
              "CVideoPlayerVideo::OpenStream - Invalid framerate {}, using forced 25fps and just "
              "trust timestamps",
              (int)m_fFrameRate);
    m_fFrameRate = 50;
    m_processInfo.SetVideoInterlaced(true);
  }

  // use aspect in stream if available
  if (hint.forced_aspect)
    m_fForcedAspectRatio = static_cast<float>(hint.aspect);
  else
    m_fForcedAspectRatio = 0.0f;

#if defined(HAS_LIBAMCODEC)
  StopSubtitleProbe(); // retire the installed software route before codec replacement
#endif
  if (m_pVideoCodec && m_pVideoCodec->Reconfigure(hint))
  {
    // reuse old decoder
    codec = std::move(m_pVideoCodec);
  }

  m_pVideoCodec.reset();

  if (!codec)
  {
    CLog::Log(LOGINFO, "CVideoPlayerVideo::OpenStream - Creating video codec with codec id: {:d} fps:{:d}/{:d} options:{:02x}",
      hint.codec, hint.fpsrate, hint.fpsscale, hint.codecOptions);
    hint.pClock = m_pClock;
    hint.codecOptions |= CODEC_ALLOW_FALLBACK;
    codec = CDVDFactoryCodec::CreateVideoCodec(hint, m_processInfo);
    if (!codec)
    {
      CLog::Log(LOGERROR, "CVideoPlayerVideo::OpenStream - could not open video codec");
      m_pendingNoOutputRecovery.reset();
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_ABORT));
      StopThread();
    }
  }

  m_pVideoCodec = std::move(codec);
  m_hwDataLevel = 0;
  m_hints = hint;
  // Annex B H.264 and software decoders can bypass the bitstream converter.
  // Publish the accepted stream's original hints. Leave HEVC and VP9 to their
  // existing paths, which can already have identified a more specific format.
  if (m_pVideoCodec &&
      (m_hints.codec == AV_CODEC_ID_AV1 || m_hints.codec == AV_CODEC_ID_H264 ||
       m_hints.codec == AV_CODEC_ID_PRORES || m_hints.codec == AV_CODEC_ID_VVC))
    m_dataCacheCore.SetVideoSourceHdrType(m_hints.hdrType);

  m_mpeg2SourceRate = m_fFrameRate;
  m_mpeg2RateChanged = false;
  ResetMPEG2Cadence();
  m_isEOS = false;
  m_inputEnded = false;
  m_recoveryGeneration.AdvanceTo(recoveryGeneration);
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;
  m_rewindStalled = false;
  m_packets.clear();
  m_decoderFlushRecovery.Reset();
  m_pendingNoOutputRecovery.reset();
  m_waitForDiscPts = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_renderManager.ShowVideo(false);
}

void CVideoPlayerVideo::CloseStream(bool bWaitForBuffers)
{
  // wait until buffers are empty
  if (bWaitForBuffers && m_speed > 0)
  {
    SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::VIDEO_DRAIN, true), 0);
    m_messageQueue.WaitUntilEmpty();
    // The queue is empty when the drain starts. The last pictures come from the
    // decoder after that, and the renderer shows the queued pictures at their
    // times: a stop before them cut the end of every video.
    XbmcThreads::EndTime<> timer(2s);
    int lateFrames, queued, discard;
    double presentPts;
    while (!timer.IsTimePast() &&
           (!m_isEOS || (m_renderManager.GetStats(lateFrames, presentPts, queued, discard) &&
                         queued > 0)))
      CThread::Sleep(10ms);
  }

  ++m_syncRequest; // Reject reports still queued by the retiring stream.
  m_messageQueue.Abort();

  // wait for decode_video thread to end
  CLog::Log(LOGINFO, "waiting for video thread to exit");

  m_bAbortOutput = true;
  StopThread();

  m_messageQueue.End();

  CLog::Log(LOGINFO, "deleting video codec");
  if (auto request = std::atomic_load(&m_flushRequest);
      request && request->state == CVideoFlushRequest::State::PENDING)
    request->state = CVideoFlushRequest::State::CANCELLED;
  m_pendingResetMessage.reset();
  m_drain = {};
  m_draining = false;
  m_pendingRecoveryDiscard = false;
  m_pendingNoOutputRecovery.reset();
#if defined(HAS_LIBAMCODEC)
  StopSubtitleProbe(); // video thread has retired; no new software startup can race this join
#endif
  m_pVideoCodec.reset();
  m_hwDataLevel = 0;
  m_mpeg2LastPacket.reset();
  m_mpeg2Cadence.Reset(false, 0.0, false, MPEG2NowMs());
  m_mpeg2SourceRate = 0.0;
  m_mpeg2RateChanged = false;

  if (m_picture.videoBuffer)
  {
    m_picture.videoBuffer->Release();
    m_picture.videoBuffer = nullptr;
  }
}

bool CVideoPlayerVideo::AcceptsData() const
{
  bool full = m_messageQueue.IsFull();
  return !full;
}

bool CVideoPlayerVideo::HasData() const
{
  // A hardware decoder can hold a lot of input: a low bitrate file can sit
  // entirely in its buffer long before the end. Counting only the message
  // queue made the player hit demuxer EOF there and leave its main loop, which
  // froze the time display and ignored seeks while the tail kept playing.
  // A drain still has pictures to show. At the end of the input, the player
  // waits for them.
  return m_messageQueue.GetDataSize() > 0 || m_hwDataLevel > 0 || m_draining;
}

bool CVideoPlayerVideo::IsInited() const
{
  return m_messageQueue.IsInited();
}

inline void CVideoPlayerVideo::SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority)
{
  if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN))
    m_isEOS = false;
  if (m_messageQueue.Put(pMsg, priority) == MSGQ_OK && pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    ++m_inputSerial;
}

inline void CVideoPlayerVideo::SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg, int priority)
{
  m_messageQueue.PutBack(pMsg, priority);
}

inline void CVideoPlayerVideo::FlushMessages()
{
  m_messageQueue.Flush();
}

inline MsgQueueReturnCode CVideoPlayerVideo::GetMessage(std::shared_ptr<CDVDMsg>& pMsg,
                                                        std::chrono::milliseconds timeout,
                                                        int& priority)
{
  return m_messageQueue.Get(pMsg, timeout, priority);
}

void CVideoPlayerVideo::Process()
{
  CLog::Log(LOGINFO, "running thread: video_thread");
  PERFORMANCE_CORES::ApplyCurrentThread("video-decode-output", m_renderManager.DiagnosticId());
  m_diagnostics = {};

  double pts = 0;
  double frametime = (double)DVD_TIME_BASE / m_fFrameRate;

  bool bRequestDrop = false;
  int iDropDirective;
  bool onlyPrioMsgs = false;

  m_vfmt.clear();
  int vfmtCheckCount = 0;

  m_picture.Reset();
  m_videoStats.Start();
  m_droppingStats.Reset();
  m_iDroppedFrames = 0;
  m_rewindStalled = false;
  m_retryOutput.reset();

  while (!m_bStop)
  {
    const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
    // Detailed stage timing is collected only while debug logging is enabled.
    if (diagnostics)
    {
      const auto iteration = PLAYBACK_DIAGNOSTICS::NowUs();
      m_diagnostics.BeginIteration(iteration, m_paused || m_speed == DVD_PLAYSPEED_PAUSE ? 1 :
          m_syncState != IDVDStreamPlayer::SYNC_INSYNC ? 2 : m_isEOS ? 3 : m_stalled ? 4 : 0);
      LogDiagnostics();
    }
    else
      m_diagnostics = {};
    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::micro>(m_stalled ? frametime : frametime * 10));
    int iPriority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      iPriority = 1;

    if (!CanOutputPicture())
      iPriority = 1;

    // Packets and stream changes follow the drain
    if (m_drain.kind != DrainKind::NONE)
      iPriority = 1;

    if (onlyPrioMsgs)
    {
      iPriority = 1;
      timeout = 1ms;
    }

    const auto lifecycleStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
    const bool lifecyclePending = m_pVideoCodec && !m_pVideoCodec->ContinueLifecycle();
    if (diagnostics)
      m_diagnostics.lifecycle.Add(PLAYBACK_DIAGNOSTICS::NowUs() - lifecycleStart);
    if (diagnostics && lifecyclePending)
      m_diagnostics.modes |= uint64_t{1} << 5;
    if (m_pVideoCodec && m_pVideoCodec->LifecycleFailed())
    {
      m_pendingNoOutputRecovery.reset();
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_ABORT));
      break;
    }
    if (!lifecyclePending && m_pendingRecoveryDiscard)
    {
      m_renderManager.DiscardBuffer();
      m_pendingRecoveryDiscard = false;
      ResetMPEG2Cadence();
      frametime = DVD_TIME_BASE / m_fFrameRate;
      PublishNoOutputRecovery();
    }
    std::shared_ptr<CDVDMsg> pMsg;
    bool continuingReset = false;
    MsgQueueReturnCode ret;
    if (!lifecyclePending && m_pendingResetMessage)
    {
      pMsg = std::move(m_pendingResetMessage);
      continuingReset = true;
      ret = MSGQ_OK;
    }
    else
    {
      // Poll immediately after a picture. If the decoder is still working,
      // wait briefly on the queue so a control message can wake us early.
      const bool drainStep =
          !lifecyclePending && m_drain.kind != DrainKind::NONE && CanOutputPicture();
      const auto drainWait = m_drain.decoderPending ? 1ms : 0ms;
      const auto inputStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
      // Even priority replay packets must not replace a retained picture.
      const int filter =
          lifecyclePending ? 1 : (m_retryOutput ? CDVDMessageQueue::PRIORITY_CONTROLS : 0);
      // A packet arriving during the wait invalidates this timeout, even if the
      // worker has already taken it out of the queue when the parent checks.
      const auto inputSerial = m_inputSerial.load();
      ret = m_messageQueue.Get(pMsg, filter ? 10ms : drainStep ? drainWait : timeout, iPriority, filter);
      if (ret == MSGQ_TIMEOUT && !iPriority && !filter && !drainStep)
        m_exhaustedSerial = inputSerial;
      if (diagnostics)
        m_diagnostics.input.Add(PLAYBACK_DIAGNOSTICS::NowUs() - inputStart);
      if (diagnostics && ret == MSGQ_TIMEOUT)
      {
        ++m_diagnostics.messagesTimedOut;
        if (m_messageQueue.GetDataSize() == 0)
          ++m_diagnostics.inputEmpty;
      }
    }

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::Log(LOGERROR, "MSGQ_IS_ERROR returned true ({})", ret);

      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (lifecyclePending)
        continue;
      if (m_retryOutput)
      {
        if (!CanOutputPicture())
          continue;
        onlyPrioMsgs = OutputFrame(frametime, *m_retryOutput);
        if (!m_retryOutput && m_processInfo.IsVideoHwDecoder())
        {
          vfmtCheckCount = 16;
          CLog::Log(LOGDEBUG, "CVideoPlayerVideo - OUTPUT_AGAIN - vfmt, interlace should be checked.");
        }
        continue;
      }
      else if (m_drain.kind != DrainKind::NONE)
      {
        // The decoder outputs no picture that the renderer cannot take
        if (CanOutputPicture())
          ContinueDrain(frametime, pts);
        continue;
      }
      // don't ask for a new frame if we can't deliver it to renderer
      else if (CanOutputPicture())
      {
        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
          continue;
        }
      }

      // if we only wanted priority messages, this isn't a stall
      if (iPriority)
        continue;

      //Okey, start rendering at stream fps now instead, we are likely in a stillframe
      if (!m_stalled)
      {
        // Squeeze pictures out. A pause is no still frame, and the renderer takes
        // no picture in a pause.
        if (CanOutputPicture())
          StartDrain(DrainKind::STILL, DVD_CODEC_CTRL_DRAIN);
        continue;
      }

      // Waiting timed out, output last picture
      if (m_picture.videoBuffer)
      {
        m_picture.pts = pts;
        OutputFrame(frametime, {pts, false});
        pts += frametime;
      }

      continue;
    }

    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_VIDEO))
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_SYNCHRONIZE");
      }
      else
        SendMessage(pMsg, 1); /* push back as prio message, to process other prio messages */
      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC) || pMsg->IsType(CDVDMsg::VIDEO_RESYNC_NO_PTS))
    {
      m_waitForDiscPts = pMsg->IsType(CDVDMsg::VIDEO_RESYNC_NO_PTS);
      pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;

      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_droppingStats.Reset();
      m_rewindStalled = false;
      m_renderManager.ShowVideo(true);
      LogSyncTransition("resync", pts);

      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_RESYNC({:f})", pts);
      if (m_processInfo.IsVideoHwDecoder())
      {
        vfmtCheckCount = 16;
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - OUTPUT_AGAIN - vfmt, interlace should be checked.");
      }
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_SET_ASPECT))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::VIDEO_SET_ASPECT");
      m_fForcedAspectRatio = static_cast<float>(*std::static_pointer_cast<CDVDMsgDouble>(pMsg));
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      m_retryOutput.reset();
      AbortDrain();
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      // The parent advanced the generation before queueing the reset.
      m_recoveryGeneration.AdvanceTo(m_nextRecoveryGeneration.load());
      m_isEOS = false;
      m_inputEnded = false;
      if (m_pVideoCodec && !continuingReset)
      {
#if defined(HAS_LIBAMCODEC)
        ResetSubtitleProbe();
#endif
        m_pVideoCodec->Reset();
      }
      if (m_pVideoCodec && m_pVideoCodec->LifecyclePending())
      {
        m_pendingResetMessage = pMsg;
        continue;
      }

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      ResetMPEG2Cadence();
      frametime = DVD_TIME_BASE / m_fFrameRate;
      m_droppingStats.Reset();
      m_waitForDiscPts = false;
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;
      m_renderManager.ShowVideo(false);
      LogSyncTransition("reset-complete", DVD_NOPTS_VALUE);
      m_rewindStalled = false;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH)) // private message sent by (CVideoPlayerVideo::Flush())
    {
      m_retryOutput.reset();
      AbortDrain();
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      m_recoveryGeneration.AdvanceTo(
          std::static_pointer_cast<CDVDMsgVideoFlush>(pMsg)->recoveryGeneration);
      m_isEOS = false;
      m_inputEnded = false;
      m_messageQueue.Flush(CDVDMsg::VIDEO_DRAIN);
      m_syncEpoch = std::static_pointer_cast<CDVDMsgStreamFlush>(pMsg)->epoch;
      m_waitForDiscPts = false;
      bool sync = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      if (m_pVideoCodec && !continuingReset)
      {
#if defined(HAS_LIBAMCODEC)
        ResetSubtitleProbe();
#endif
        m_pVideoCodec->Reset();
      }
      if (m_pVideoCodec && m_pVideoCodec->LifecyclePending())
      {
        m_pendingResetMessage = pMsg;
        continue;
      }

      if (m_picture.videoBuffer)
      {
        m_picture.videoBuffer->Release();
        m_picture.videoBuffer = nullptr;
      }
      m_packets.clear();
      ResetMPEG2Cadence();
      frametime = DVD_TIME_BASE / m_fFrameRate;
      pts = 0;
      m_rewindStalled = false;

      m_ptsTracker.Flush();
      //we need to recalculate the framerate
      //! @todo this needs to be set on a streamchange instead
      ResetFrameRateCalc();
      m_droppingStats.Reset();

      m_stalled = true;
      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_renderManager.ShowVideo(false);
      }

      m_renderManager.DiscardBuffer();
      LogSyncTransition("flush-complete", DVD_NOPTS_VALUE);
      // A queued seek flush ends the old target lifetime. Local decoder resets
      // retain it so convergence replay cannot publish old preroll again.
      if (m_pVideoCodec)
        m_pVideoCodec->SetPrerollTarget(DVD_NOPTS_VALUE);
      FlushMessages();
      std::static_pointer_cast<CDVDMsgVideoFlush>(pMsg)->request->state =
          CVideoFlushRequest::State::COMPLETED;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      m_speed = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
      if (m_pVideoCodec)
        m_pVideoCodec->SetSpeed(m_speed);

      m_droppingStats.Reset();
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      // No packet follows before OpenStream replaces or reconfigures the decoder
      StartDrain(DrainKind::STREAM_CHANGE, DVD_CODEC_CTRL_DRAIN | DVD_CODEC_CTRL_END_OF_INPUT,
                 pMsg);
    }
    else if (pMsg->IsType(CDVDMsg::VIDEO_DRAIN))
    {
      StartDrain(DrainKind::INPUT,
                 DVD_CODEC_CTRL_DRAIN | (std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value
                                             ? DVD_CODEC_CTRL_END_OF_INPUT
                                             : 0));
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::GENERAL_PAUSE: {}", m_paused);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.epoch = m_syncEpoch;
      msg.player = VideoPlayer_VIDEO;
      msg.syncState = m_syncState;
      m_messageParent.Put(
          std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      // A pause can arrive after queue selection, including a priority replay.
      // Leave the packet owned by the queue until a frame can be delivered.
      if (!CanOutputPicture())
      {
        SendMessageBack(pMsg);
        continue;
      }
      m_inputEnded = false;
      m_isEOS = false;
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();
      const auto& prerollTarget =
          std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->m_prerollTarget;
      if (prerollTarget)
        m_pVideoCodec->SetPrerollTarget(*prerollTarget);

      // Carry 3D MVC subtitle depth (ss_offset_sequence_id from MPLS) into
      // the video picture and per-picture overlay metadata. This does not
      // change the renderer's existing effective subtitle depth.
      m_iSubtitlePlane = pPacket->subtitlePlane;

      if (m_stalled)
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - Stillframe left, switching to normal playback");
        m_stalled = false;
      }

      bRequestDrop = false;
      iDropDirective = CalcDropRequirement(pts);
      if ((iDropDirective & DROP_VERYLATE) &&
           m_bAllowDrop &&
          !bPacketDrop)
      {
        bRequestDrop = true;
      }
      if (iDropDirective & DROP_DROPPED)
      {
        m_iDroppedFrames++;
        m_ptsTracker.Flush();
      }
      if (m_messageQueue.GetDataSize() == 0 ||  m_speed < 0)
      {
        bRequestDrop = false;
        m_iDroppedRequest = 0;
        m_iLateFrames = 0;
      }

      int codecControl = 0;
      if (iDropDirective & DROP_BUFFER_LEVEL)
        codecControl |= DVD_CODEC_CTRL_HURRY;
      if (DVD_IsFastForward(m_speed))
        codecControl |= DVD_CODEC_CTRL_NO_POSTPROC;
      if (bPacketDrop)
        codecControl |= DVD_CODEC_CTRL_DROP;
      if (bRequestDrop)
        codecControl |= DVD_CODEC_CTRL_DROP_ANY;
      if (!m_renderManager.Supports(RENDERFEATURE_ROTATION))
        codecControl |= DVD_CODEC_CTRL_ROTATE;
      m_pVideoCodec->SetInputPauseAllowed(m_syncState == IDVDStreamPlayer::SYNC_INSYNC);
      m_pVideoCodec->SetCodecControl(codecControl);

      const auto addStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
      // Retrying the same queued message must not supply new cadence evidence.
      if (!bPacketDrop && pPacket->pData && pPacket->iSize > 0 &&
          m_mpeg2Cadence.Eligible() && m_mpeg2LastPacket.lock() != pMsg)
      {
        m_mpeg2LastPacket = pMsg;
        m_mpeg2Cadence.Observe(pPacket->duration, DVD_TIME_BASE, MPEG2NowMs());
      }
      const bool accepted = m_pVideoCodec->AddData(*pPacket);
      if (diagnostics)
        m_diagnostics.add.Add(PLAYBACK_DIAGNOSTICS::NowUs() - addStart);
      if (diagnostics && !accepted)
        ++m_diagnostics.addRejected;
      if (accepted)
      {
        // buffer packets so we can recover should decoder flush for some reason
        if (m_pVideoCodec->GetConvergeCount() > 0)
        {
          m_packets.emplace_back(pMsg, 0);
          if (m_packets.size() > m_pVideoCodec->GetConvergeCount() ||
              m_packets.size() * frametime > DVD_SEC_TO_TIME(10))
            m_packets.pop_front();
        }

        m_videoStats.AddSampleBytes(pPacket->iSize);
        UpdatePlayerInfo();

        if (ProcessDecoderOutput(frametime, pts))
        {
          onlyPrioMsgs = true;
        }

        if (vfmtCheckCount > 0 && --vfmtCheckCount % 5 == 0)
        {
          CSysfsPath frame_format{"/sys/class/deinterlace/di0/frame_format"};
          if (frame_format.Exists())
            m_vfmt = frame_format.Get<std::string>().value();
          // Only update interlace state from vfmt when it gives a definitive answer.
          // For MBAFF content, the DI module transiently reports "progressive"
          // (reflecting current macroblock type), then falls back to "null".
          // Don't let a transient "progressive" clear interlace when the demuxer
          // flagged the stream as interlaced — the demuxer is authoritative for
          // the overall stream type, vfmt only for truly misidentified content.
          if (m_vfmt.size() > 4)
          {
            bool vfmtIsInterlaced = m_vfmt.compare("progressive") != 0;
            if (!m_mpeg2Cadence.Eligible() &&
                !(m_processInfo.IsVideoHwDecoder() &&
                  m_picture.mpeg2OutputMode != MPEG2OutputMode::UNKNOWN) &&
                (vfmtIsInterlaced || !(m_hints.codecOptions & CODEC_INTERLACED)))
              m_processInfo.SetVideoInterlaced(vfmtIsInterlaced);
          }
          CLog::Log(LOGDEBUG, "CVideoPlayerVideo - CDVDMsg::DEMUXER_PACKET - checking interlace vfmt: {}", m_vfmt);
        }
      }
      else
      {
        SendMessageBack(pMsg);
        onlyPrioMsgs = true;
      }
    }
  }
  LogDiagnostics(true);
}

void CVideoPlayerVideo::UpdatePlayerInfo()
{
  // Rate-limit DataCache updates: lock + bitrate stats + atomic writes
  // at decode rate (25-60fps) is wasteful; 10Hz is sufficient for UI.
  if (!m_playerInfoTimer.IsTimePast()) return;
  m_playerInfoTimer.Set(100ms);

  m_dataCacheCore.SetVideoLiveBitRate(GetVideoBitrate());
  m_dataCacheCore.SetVideoQueueLevel(std::min(99, m_messageQueue.GetLevel()));
  m_dataCacheCore.SetVideoQueueDataLevel(std::min(99, m_messageQueue.GetLevel(true)));
}

void CVideoPlayerVideo::LogSyncTransition(const char* event, double pts)
{
  CLog::Log(LOGINFO,
            "p3i-video-sync t_us={} player={} sync_epoch={} event={} state={} pts={} "
            "clock={} vsync_adjust_us={}",
            PLAYBACK_DIAGNOSTICS::NowUs(), m_renderManager.DiagnosticId(), m_syncEpoch,
            event, static_cast<int>(m_syncState), pts, m_pClock->GetClock(), m_pClock->GetVsyncAdjust());
}

void CVideoPlayerVideo::LogDiagnostics(bool final)
{
  if (!PLAYBACK_DIAGNOSTICS::Enabled())
    return;
  const auto now = PLAYBACK_DIAGNOSTICS::NowUs();
  if (!final && now - m_diagnostics.sinceUs < 5000000)
    return;
  const auto& d = m_diagnostics;
  CLog::Log(LOGDEBUG,
            "p3i-video t_us={} player={} sync_epoch={} interval_us={} cpu={} speed={} paused={} "
            "sync={} eof={} still={} reset_pending={} modes={} input_bytes={} "
            "message_timeout={} empty_input={} add_rejected={} decoder_needs_input={} decoder_pending={} decoder_no_buffer={} pictures={} "
            "decoder_error={} decoder_eof={} capacity_rejected={} dropped_total={} max_loop_us={} "
            "input(calls/us/max)={}/{}/{} add={}/{}/{} decode={}/{}/{} capacity={}/{}/{} "
            "lifecycle={}/{}/{} overlay_publish={}/{}/{}",
            now, m_renderManager.DiagnosticId(), m_syncEpoch, now - d.sinceUs,
            PERFORMANCE_CORES::CurrentCpu(), m_speed, m_paused, static_cast<int>(m_syncState),
            m_isEOS.load(), m_stalled.load(), bool(m_pendingResetMessage), d.modes, m_messageQueue.GetDataSize(),
            d.messagesTimedOut, d.inputEmpty, d.addRejected, d.decoderBuffer, d.decoderNone, d.decoderNoBuffer, d.pictures,
            d.decoderErrors, d.decoderEof, d.capacityRejected, m_iDroppedFrames, d.maxLoopUs,
            d.input.calls, d.input.totalUs, d.input.maxUs, d.add.calls, d.add.totalUs, d.add.maxUs,
            d.decode.calls, d.decode.totalUs, d.decode.maxUs,
            d.capacity.calls, d.capacity.totalUs, d.capacity.maxUs,
            d.lifecycle.calls, d.lifecycle.totalUs, d.lifecycle.maxUs,
            d.publish.calls, d.publish.totalUs, d.publish.maxUs);
  m_diagnostics = {};
  // Preserve the completed-loop boundary across a report, including a stall
  // before the next iteration. Default construction stays clock-free when off.
  m_diagnostics.sinceUs = m_diagnostics.loopUs = now;
}

void CVideoPlayerVideo::PublishNoOutputRecovery()
{
  const auto generation = std::exchange(m_pendingNoOutputRecovery, std::nullopt);
  if (!generation || m_pendingNoOutputEpoch != m_syncRequest.load() || m_bStop ||
      m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_RESET) > 0 ||
      m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_FLUSH) > 0 ||
      m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_STREAMCHANGE) > 0 ||
      m_messageQueue.GetPacketCount(CDVDMsg::VIDEO_DRAIN) > 0)
    return;

  // The parent logs a warning only when it accepts the request.
  CLog::Log(LOGDEBUG,
            "CVideoPlayerVideo - Amlogic decoder produced no frame after its flush/reset; "
            "requesting generation-checked parent recovery");
  m_messageParent.Put(std::make_shared<CDVDMsgVideoRecoveryRequest>(*generation));
}

// The renderer takes a new picture while the playback runs or steps a frame,
// and for the first picture after a reset
bool CVideoPlayerVideo::CanOutputPicture() const
{
  const bool paused = m_speed == DVD_PLAYSPEED_PAUSE || m_processInfo.GetNewSpeed() == 0.0f;
  return (!paused || m_processInfo.IsFrameAdvance() ||
          m_syncState != IDVDStreamPlayer::SYNC_INSYNC) &&
         !m_paused;
}

// A drain that is in progress ends first
void CVideoPlayerVideo::StartDrain(DrainKind kind, int control, std::shared_ptr<CDVDMsg> streamChange)
{
  AbortDrain();
  m_drain = {kind, control, false, std::move(streamChange)};
  m_draining = true;
}

void CVideoPlayerVideo::ContinueDrain(double& frametime, double& pts)
{
  if (m_pVideoCodec && !m_drain.started)
  {
    if (m_drain.kind == DrainKind::INPUT && (m_drain.control & DVD_CODEC_CTRL_END_OF_INPUT) &&
        m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) > 0)
    {
      // More input came after the end of the input (a growing file), so the
      // input did not end. A drain would stop the decoder until the queue is empty.
      CLog::Log(LOGDEBUG, "CVideoPlayerVideo - more input after the end of the input, no drain");
      m_drain = {};
      m_draining = false;
      return;
    }
    if (m_drain.kind == DrainKind::INPUT)
    {
      m_inputEnded = true;
      // The tail is decoded as is; the parent also rejects recovery at end of stream.
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      m_isEOS = false;
    }
    if (m_drain.kind != DrainKind::STILL)
      m_mpeg2Cadence.Drain();
    m_drain.started = true;
  }
  if (m_pVideoCodec)
  {
    m_pVideoCodec->SetCodecControl(m_drain.control);
    if (ProcessDecoderOutput(frametime, pts))
      return;
  }
  EndDrain(frametime, pts);
}

void CVideoPlayerVideo::EndDrain(double& frametime, double& pts)
{
  const SDrain drain{std::exchange(m_drain, {})};
  m_draining = false;
  if (drain.kind == DrainKind::STILL)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - Stillframe detected, switching to forced {:f} fps",
              m_fFrameRate);
    m_stalled = true;
    pts += frametime * 4;

    // Waiting timed out, output last picture
    if (m_picture.videoBuffer)
    {
      m_picture.pts = pts;
      OutputFrame(frametime, {pts, false});
      pts += frametime;
    }
  }
  else if (drain.kind == DrainKind::STREAM_CHANGE)
  {
    if (m_pVideoCodec && m_pVideoCodec->LifecyclePending())
      m_pendingResetMessage = drain.streamChange;
    else
      OpenStreamChange(drain.streamChange);
  }
}

// A flush or a reset discards the pictures of the drain. A held stream change
// opens the next stream before the flush or the reset, as the drain did.
void CVideoPlayerVideo::AbortDrain()
{
  const SDrain drain{std::exchange(m_drain, {})};
  m_draining = false;
  if (drain.kind == DrainKind::STREAM_CHANGE)
    OpenStreamChange(drain.streamChange);
}

void CVideoPlayerVideo::OpenStreamChange(const std::shared_ptr<CDVDMsg>& msg)
{
  auto change = std::static_pointer_cast<CDVDMsgVideoCodecChange>(msg);
  OpenStream(change->m_hints, std::move(change->m_codec), change->m_recoveryGeneration);
  if (m_picture.videoBuffer)
  {
    m_picture.videoBuffer->Release();
    m_picture.videoBuffer = nullptr;
  }
}

bool CVideoPlayerVideo::ProcessDecoderOutput(double &frametime, double &pts)
{
  const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
  const auto decodeStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
  CDVDVideoCodec::VCReturn decoderState = m_pVideoCodec->GetPicture(&m_picture);
  m_drain.decoderPending = decoderState == CDVDVideoCodec::VC_NONE;
  // Sampled here, on the video thread that owns the codec. VC_EOF means the
  // drain is over: never let a leftover in the buffer keep the player waiting.
  m_hwDataLevel = (decoderState != CDVDVideoCodec::VC_EOF && m_processInfo.IsVideoHwDecoder())
                      ? m_pVideoCodec->GetDataLevel()
                      : 0;
  if (diagnostics)
  {
    m_diagnostics.decode.Add(PLAYBACK_DIAGNOSTICS::NowUs() - decodeStart);
    if (decoderState == CDVDVideoCodec::VC_BUFFER)
      ++m_diagnostics.decoderBuffer;
    if (decoderState == CDVDVideoCodec::VC_NONE)
      ++m_diagnostics.decoderNone;
    if (decoderState == CDVDVideoCodec::VC_NOBUFFER)
      ++m_diagnostics.decoderNoBuffer;
    if (decoderState == CDVDVideoCodec::VC_PICTURE)
      ++m_diagnostics.pictures;
    if (decoderState == CDVDVideoCodec::VC_ERROR)
      ++m_diagnostics.decoderErrors;
    if (decoderState == CDVDVideoCodec::VC_EOF)
      ++m_diagnostics.decoderEof;
  }
  m_picture.m_3dSubtitleDepth = m_iSubtitlePlane;

  if (decoderState == CDVDVideoCodec::VC_BUFFER)
  {
    return false;
  }

  // if decoder was flushed, we need to seek back again to resume rendering
  if (decoderState == CDVDVideoCodec::VC_FLUSHED ||
      decoderState == CDVDVideoCodec::VC_FLUSHED_TIMEOUT)
  {
    // The first picture is already queued; presentation is waiting for the
    // parent's A/V resync. Held native buffers can prevent further output.
    // A local reset here discards those pictures and advances decode ahead of
    // the frozen clock, creating another timeout before playback can catch up.
    // Keep real dequeue errors and startup without a first picture recoverable.
    if (decoderState == CDVDVideoCodec::VC_FLUSHED_TIMEOUT &&
        m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
    {
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
      return false;
    }

    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - video decoder was flushed");
    bool requestRecovery = false;
    CVideoRecoveryPlaybackState playback;
    playback.normalPlayback = m_processInfo.GetNewSpeed() == 1.0f;
    playback.streamPaused = m_speed == DVD_PLAYSPEED_PAUSE;
    // Startup decoding continues with paused stream speed while SetCaching waits for a frame.
    // A full video queue proves this is decoder backpressure, rather than missing source input.
    playback.buffering = playback.streamPaused;
    playback.streamStarting = m_syncState == IDVDStreamPlayer::SYNC_STARTING;
    playback.videoQueueFull = m_messageQueue.IsFull();
    // No output is no evidence of a wedge while input is starved (stalled) or while
    // WAITSYNC holds packet intake for A/V sync after the first post-seek frame.
    if (decoderState == CDVDVideoCodec::VC_FLUSHED_TIMEOUT && playback.normalPlayback &&
        (DVD_IsNormalSpeed(m_speed) || playback.DecoderOutputBlocked()) && !m_paused &&
        !m_stalled && m_syncState != IDVDStreamPlayer::SYNC_WAITSYNC)
    {
      requestRecovery = m_decoderFlushRecovery.OnNoOutputTimeout();
    }
    else
    {
      m_decoderFlushRecovery.OnStreamFlush();
      m_pendingNoOutputRecovery.reset();
    }
    // Retain the detecting identity until an asynchronous local reset completes.
    m_pendingNoOutputRecovery =
        requestRecovery ? std::optional<uint64_t>{m_recoveryGeneration.Get()} : std::nullopt;
    m_pendingNoOutputEpoch = m_syncRequest.load();
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().message);
      m_packets.pop_front();

      SendMessage(msg, 10);
    }

#if defined(HAS_LIBAMCODEC)
    ResetSubtitleProbe();
#endif
    m_pVideoCodec->Reset();
    if (m_pVideoCodec->LifecyclePending())
    {
      m_pendingRecoveryDiscard = true;
      return false;
    }
    m_packets.clear();
    ResetMPEG2Cadence();
    frametime = DVD_TIME_BASE / m_fFrameRate;
    //picture.iFlags &= ~DVP_FLAG_ALLOCATED;
    m_renderManager.DiscardBuffer();

    PublishNoOutputRecovery();
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_REOPEN)
  {
    m_decoderFlushRecovery.OnStreamFlush();
    m_pendingNoOutputRecovery.reset();
    while (!m_packets.empty())
    {
      auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(m_packets.front().message);
      m_packets.pop_front();
      SendMessage(msg, 10);
    }

#if defined(HAS_LIBAMCODEC)
    StopSubtitleProbe();
#endif
    m_pVideoCodec->Reopen();
    if (m_pVideoCodec->LifecyclePending())
    {
      m_pendingRecoveryDiscard = true;
      return false;
    }
    m_packets.clear();
    ResetMPEG2Cadence();
    frametime = DVD_TIME_BASE / m_fFrameRate;
    m_renderManager.DiscardBuffer();
    return false;
  }

  // if decoder had an error, tell it to reset to avoid more problems
  if (decoderState == CDVDVideoCodec::VC_ERROR)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayerVideo - video decoder returned error");
    return false;
  }

  if (decoderState == CDVDVideoCodec::VC_EOF)
  {
#if defined(HAS_LIBAMCODEC)
    // No picture may have reached route admission. Do not hold an empty stream.
    aml_subtitle_active_area_startup_admitted(m_hints.subtitleProbeSource);
    if (m_inputEnded && m_syncState == IDVDStreamPlayer::SYNC_STARTING)
      aml_subtitle_active_area_startup_complete(m_hints.subtitleProbeSource);
#endif
    m_mpeg2Cadence.Drain();
    m_isEOS = true;
    // A replacement flush already assigned the new sync epoch. The retiring
    // decoder's EOF must finish its drain without starting the new clock.
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING && m_drain.kind != DrainKind::STREAM_CHANGE)
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      SStartMsg msg;
      msg.epoch = m_syncEpoch;
      msg.player = VideoPlayer_VIDEO;
      msg.subtitleProbeSource = m_hints.subtitleProbeSource;
      msg.cachetime = DVD_MSEC_TO_TIME(50);
      msg.cachetotal = DVD_MSEC_TO_TIME(100);
      msg.timestamp = DVD_NOPTS_VALUE;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
    }
    return false;
  }

  // check for a new picture
  if (decoderState == CDVDVideoCodec::VC_PICTURE)
  {
    m_decoderFlushRecovery.OnDecoderOutput();

    // AV1 may only reveal HDR10+ in decoded frame side data. Keep the source
    // label across frames without metadata and leave renderer signalling alone.
    if (m_picture.hasHdr10Plus && m_hints.codec == AV_CODEC_ID_AV1 &&
        m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 &&
        m_dataCacheCore.GetVideoSourceHdrType() == StreamHdrType::HDR_TYPE_HDR10)
      m_dataCacheCore.SetVideoSourceHdrType(StreamHdrType::HDR_TYPE_HDR10PLUS);

    bool hasTimestamp = true;

    // Corrupt-splice recovery: the decoder flagged a frame whose pts stepped
    // backwards onto an already-output timestamp (broken splice / duplicate
    // GOP) or back inside a wild forward excursion. The hardware presentation
    // chain can come out of such a GOP displaying late while every Kodi-side
    // sync metric stays clean, and only a seek re-latches it — so run a quiet
    // forward reseek past the damage. Where inside a multi-second corrupt
    // span the detection fires varies per run, so a fixed +1s hop sometimes
    // lands short and replays the damage (field log: 2 of 3 runs cleared,
    // the third re-detected and was left stranded by the debounce): chain up
    // to 3 recoveries with a doubling hop (1s/2s/4s) while re-detections
    // arrive within 15s of the last one, then back off for 60s.
    if ((m_picture.iFlags & DVP_FLAG_STREAM_CORRUPTION) &&
        m_syncState == IDVDStreamPlayer::SYNC_INSYNC && DVD_IsNormalSpeed(m_speed))
    {
      const auto now = std::chrono::steady_clock::now();
      const bool fresh = m_lastCorruptionRecovery == std::chrono::steady_clock::time_point{} ||
                         now - m_lastCorruptionRecovery >= std::chrono::seconds(60);
      const bool chained = !fresh && m_corruptionRecoveryCount < 3 &&
                           now - m_lastCorruptionRecovery <= std::chrono::seconds(15);
      if (fresh || chained)
      {
        m_corruptionRecoveryCount = fresh ? 1 : m_corruptionRecoveryCount + 1;
        m_lastCorruptionRecovery = now;
        const int hopMs = 1000 << (m_corruptionRecoveryCount - 1);
        CLog::Log(LOGWARNING,
                  "CVideoPlayerVideo - corrupt stream signature at pts {:.3f}, "
                  "recovering via internal reseek (+{}ms, attempt {})",
                  m_picture.pts / DVD_TIME_BASE, hopMs, m_corruptionRecoveryCount);
        CDVDMsgPlayerSeek::CMode mode;
        mode.time = hopMs;
        mode.relative = true;
        mode.backward = false;
        mode.accurate = true;
        mode.sync = true;
        mode.restore = false;
        mode.trickplay = true;
        mode.recovery = true;
        m_messageParent.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
      }
    }

    UpdateMPEG2Cadence(frametime);

    // Detect progressive content misidentified as interlaced: if picture
    // duration consistently equals double what the fps implies, halve fps.
    // Never override when the demuxer flagged interlaced (CODEC_INTERLACED) —
    // MBAFF streams have genuine progressive macroblocks that cause transient
    // "progressive" vfmt readings and 40ms frame durations, but the stream
    // is still interlaced overall. Only allow for runtime-detected interlace
    // (not demuxer-flagged) when hardware confirms progressive.
    if (m_processInfo.GetVideoInterlaced() &&
        !(m_hints.codecOptions & CODEC_INTERLACED) &&
        m_vfmt == "progressive" &&
        MathUtils::FloatEquals(static_cast<float>(m_picture.iDuration), static_cast<float>(2 * DVD_TIME_BASE) / m_processInfo.GetVideoFps(), 700.0f))
    {
      if (++m_retryProgressive > 3)
      {
        float halvedFps = m_processInfo.GetVideoFps() / 2.0f;
        m_processInfo.SetVideoFps(halvedFps);
        m_processInfo.SetVideoInterlaced(false);
        m_renderManager.TriggerUpdateResolution(halvedFps, m_hints.width, m_hints.height, m_hints.stereo_mode);
      }
    }
    else
      m_retryProgressive = 0;

    m_picture.iDuration = frametime;

    // validate picture timing,
    // if both dts/pts invalid, use pts calculated from picture.iDuration
    // if pts invalid use dts, else use picture.pts as passed
    if (m_picture.dts == DVD_NOPTS_VALUE && m_picture.pts == DVD_NOPTS_VALUE)
    {
      m_picture.pts = pts;
      hasTimestamp = false;
    }
    else if (m_picture.pts == DVD_NOPTS_VALUE)
      m_picture.pts = m_picture.dts;

    // use forced aspect if any
    if (m_fForcedAspectRatio != 0.0f)
    {
      m_picture.iDisplayWidth = (int) (m_picture.iDisplayHeight * m_fForcedAspectRatio);
      if (m_picture.iDisplayWidth > m_picture.iWidth)
      {
        m_picture.iDisplayWidth =  m_picture.iWidth;
        m_picture.iDisplayHeight = (int) (m_picture.iDisplayWidth / m_fForcedAspectRatio);
      }
    }

    // set stereo mode if not set by decoder
    if (m_picture.stereoMode.empty())
    {
      std::string stereoMode;
      switch(m_processInfo.GetVideoSettings().m_StereoMode)
      {
        case RENDER_STEREO_MODE_SPLIT_VERTICAL:
          stereoMode = "left_right";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "right_left";
          break;
        case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
          stereoMode = "top_bottom";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "bottom_top";
          break;
        case RENDER_STEREO_MODE_HARDWAREBASED:
          stereoMode = "block_lr";
          if (m_processInfo.GetVideoSettings().m_StereoInvert)
            stereoMode = "block_rl";
          break;
        default:
          stereoMode = m_hints.stereo_mode;
          break;
      }
      if (!stereoMode.empty() && stereoMode != "mono")
      {
        m_picture.stereoMode = stereoMode;
      }
    }

    // if frame has a pts (usually originating from demux packet), use that
    if (m_picture.pts != DVD_NOPTS_VALUE)
    {
      pts = m_picture.pts;
    }

    const auto timing = CMPEG2Cadence::PictureTiming(
        m_picture.iDuration, m_picture.iRepeatPicture, m_mpeg2Cadence.Film(), hasTimestamp);
    m_picture.iDuration = timing.duration;
    m_picture.pts = pts + timing.offset;
    // guess next frame pts. iDuration is always valid
    if (m_speed != 0)
      pts += m_picture.iDuration * m_speed / abs(m_speed);

    return OutputFrame(frametime, {pts, hasTimestamp});
  }

  return true;
}

bool CVideoPlayerVideo::OutputFrame(double& frametime, OutputTiming timing)
{
  const auto output = OutputPicture(&m_picture);
  if (output == OUTPUT_AGAIN)
  {
    m_retryOutput = timing;
    return true;
  }
  m_retryOutput.reset();
  if (output == OUTPUT_ABORT)
    return false;

  if (output == OUTPUT_DROPPED && !(m_picture.iFlags & DVP_FLAG_DROPPED))
  {
    m_iDroppedFrames++;
    m_ptsTracker.Flush();
  }

  // A tail picture can also complete on a renderer retry during that drain.
  const bool lateVideoPts = m_waitForDiscPts && timing.hasTimestamp &&
                            m_syncState == IDVDStreamPlayer::SYNC_INSYNC;
  if ((m_syncState == IDVDStreamPlayer::SYNC_STARTING || lateVideoPts) &&
      output == OUTPUT_NORMAL && m_drain.kind != DrainKind::STREAM_CHANGE &&
      !(m_picture.iFlags & DVP_FLAG_DROPPED))
  {
    // A provisional resync already released playback. Do not wait for a
    // second resync or let a stale report block a replacement stream.
    m_waitForDiscPts = false;
    if (!lateVideoPts)
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
    SStartMsg msg;
    msg.lateVideoPts = lateVideoPts;
    msg.epoch = m_syncEpoch;
    msg.player = VideoPlayer_VIDEO;
    msg.subtitleProbeSource = m_hints.subtitleProbeSource;
    msg.cachetime = DVD_MSEC_TO_TIME(50); //! @todo implement
    msg.cachetotal = DVD_MSEC_TO_TIME(100); //! @todo implement

    // Amlogic hardware deinterlace pipeline latency compensation.
    // When interlaced content is decoded by AML hardware, the VFM pipeline
    // includes a deinterlace module (di0) that buffers multiple fields before
    // producing output (buffer_keep_count=3, start_frame_drop=2, plus post-
    // processing). Kodi captures PTS via V4L2 DQBUF *before* the DI stage,
    // so the frame appears on screen ~240ms later than Kodi's sync expects.
    // Shift the video start timestamp forward to delay audio accordingly.
    //
    // For VC-1 the demuxer flag is required as well, because di0/frame_format
    // is not a reliable interlace oracle there. It prints "interlace" whenever
    // the DI's cur_prog_flag is clear, and that flag is reset to 0 and only
    // refreshed on a source change, so a progressive stream that misses the
    // refresh reads back as interlaced for the rest of the playback. Observed
    // on progressive VC-1: the decoder emits VIDTYPE_PROGRESSIVE while the
    // node still says "interlace", and the resulting half-second shift put
    // audio that far ahead of the picture. Restricted to VC-1 on purpose -
    // that is where the mismatch is evidenced, and for every other codec a
    // runtime-detected interlace verdict still compensates as before.
    const bool isVc1 =
        (m_hints.codec == AV_CODEC_ID_VC1 || m_hints.codec == AV_CODEC_ID_WMV3);

    double diCompensation = 0;
    if (m_processInfo.GetVideoInterlaced() && m_processInfo.IsVideoHwDecoder() &&
        CSysfsPath{"/sys/class/deinterlace/di0/frame_format"}.Exists())
    {
      if (!isVc1 || (m_hints.codecOptions & CODEC_INTERLACED))
      {
        constexpr int DI_PIPELINE_FIELDS = 12;
        diCompensation = DI_PIPELINE_FIELDS * DVD_TIME_BASE / m_fFrameRate;
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - DI pipeline latency compensation: "
                  "{:.0f}ms ({} fields at {:.1f}Hz)",
                  diCompensation / (DVD_TIME_BASE / 1000), DI_PIPELINE_FIELDS, m_fFrameRate);
      }
      else
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerVideo - DI pipeline latency compensation skipped: "
                  "VC-1 interlace came from vfmt only, demuxer says progressive");
      }
    }

    msg.timestamp = timing.hasTimestamp
                        ? timing.pts + m_renderManager.GetDelay() * 1000 + diCompensation
                        : DVD_NOPTS_VALUE;
    LogSyncTransition(lateVideoPts ? "late-disc-pts" : "waitsync", msg.timestamp);
    m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));
  }

  frametime = DVD_TIME_BASE / m_fFrameRate;
  return true;
}

void CVideoPlayerVideo::OnExit()
{
  CLog::Log(LOGINFO, "thread end: video_thread");
}

void CVideoPlayerVideo::SetSpeed(int speed)
{
  if(m_messageQueue.IsInited())
    SendMessage(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SETSPEED, speed), 1);
  else
    m_speed = speed;
}

bool CVideoPlayerVideo::IsFlushPending() const
{
  auto request = std::atomic_load(&m_flushRequest);
  return request && request->state == CVideoFlushRequest::State::PENDING;
}

bool CVideoPlayerVideo::FlushFailed() const
{
  auto request = std::atomic_load(&m_flushRequest);
  return request && request->state == CVideoFlushRequest::State::CANCELLED;
}

void CVideoPlayerVideo::Flush(bool sync)
{
  /* flush using message as this get's called from VideoPlayer thread */
  /* and any demux packet that has been taken out of queue need to */
  /* be disposed of before we flush */
  if (m_pVideoCodec)
    m_pVideoCodec->Abort();
  if (m_messageQueue.IsInited())
  {
    auto request = std::make_shared<CVideoFlushRequest>();
    std::atomic_store(&m_flushRequest, request);
    SendMessage(std::make_shared<CDVDMsgVideoFlush>(sync, request, ++m_syncRequest,
                                                    m_nextRecoveryGeneration.load()),
                1);
  }
  else
  {
    ++m_syncRequest;
    std::atomic_store(&m_flushRequest, std::shared_ptr<CVideoFlushRequest>{});
  }
  m_bAbortOutput = true;
}

OVERLAY::CRenderer::OverlayBatch CVideoPlayerVideo::ProcessOverlays(const VideoPicture* pSource,
                                                                double pts)
{
  OVERLAY::CRenderer::OverlayBatch batch;

  double subsPts = pts - m_iSubtitleDelay;
#if defined(HAS_LIBAMCODEC)
  const bool waitForActiveArea =
      aml_subtitle_active_area_startup_pending(m_hints.subtitleProbeSource);
#else
  const bool waitForActiveArea = false;
#endif

  // remove any overlays that are out of time
  if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
    m_pOverlayContainer->CleanUp(subsPts);

  VecRenderOverlays overlays;

  {
    std::unique_lock<CCriticalSection> lock(*m_pOverlayContainer);

    // A timed menu composition waits for its picture.
    const std::shared_ptr<CDVDOverlay> discMenu = m_pOverlayContainer->GetDueDiscMenu(pts);

    VecOverlays* pVecOverlays = m_pOverlayContainer->GetOverlays();
    auto it = pVecOverlays->begin();

    //Check all overlays and render those that should be rendered, based on time and forced
    //Both forced and subs should check timing
    while (it != pVecOverlays->end())
    {
      std::shared_ptr<CDVDOverlay>& pOverlay = *it++;
      if (pOverlay->IsDiscMenuOverlay() && pOverlay != discMenu)
        continue;
      if (!pOverlay->IsDiscMenuOverlay() && waitForActiveArea)
        continue;
      if (!pOverlay->IsDiscMenuOverlay() && !pOverlay->bForced && !m_bRenderSubs)
        continue;

      double pts2 = pOverlay->bForced ? pts : subsPts;
      auto libassOverlay = std::dynamic_pointer_cast<CDVDOverlayLibass>(pOverlay);
      if (libassOverlay) {
        if (!libassOverlay->GetLibassHandler()->EventActive(pts2))
          continue;
      }

      if (pOverlay->IsDiscMenuOverlay() ||
          (pOverlay->iPTSStartTime <= pts2 &&
           (pOverlay->iPTSStopTime > pts2 || pOverlay->iPTSStopTime == 0LL)))
      {

        const auto content = pOverlay->GetPublishedRenderContent();
        if (content->IsOverlayType(DVDOVERLAY_TYPE_GROUP))
          overlays.insert(overlays.end(),
                          static_cast<const CDVDOverlayGroup&>(*content).m_overlays.begin(),
                          static_cast<const CDVDOverlayGroup&>(*content).m_overlays.end());
        else
          overlays.push_back(content);
      }
    }

    const auto& menuStill = m_pOverlayContainer->GetMenuStill();
    for (auto it = overlays.begin(); it != overlays.end(); ++it)
    {
      if (menuStill && (*it)->IsDiscMenuOverlay())
        continue;
      double pts2 = (*it)->bForced ? pts : subsPts;
      const int depth = (*it)->IsDiscMenuOverlay() ? 0 : pSource->m_3dSubtitleDepth;
      batch.emplace_back(pts2, *it, depth);
    }
    if (menuStill)
      batch.emplace_back(pts, menuStill);
  }
  return batch;
}

#if defined(HAS_LIBAMCODEC)
void CVideoPlayerVideo::UpdateSubtitleProbe(const VideoPicture& picture)
{
  // ProcessInfo can already describe a prospective codec queued by the player.
  // Use the installed decoder after format negotiation, never that shared flag.
  auto* softwareCodec = dynamic_cast<CDVDVideoCodecFFmpeg*>(m_pVideoCodec.get());
  if (!softwareCodec || softwareCodec->GetHWAccel() ||
      m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
  {
    StopSubtitleProbe(); // format renegotiation may change the installed decoder route
    aml_subtitle_active_area_startup_admitted(m_hints.subtitleProbeSource);
    return;
  }
  // Display dimensions alone can contain a square-pixel fallback when SAR is
  // missing. Require explicit source DAR and agreement with this decoded frame;
  // four display pixels allow the software decoder's alignment rounding.
  const double aspect = picture.iDisplayWidth > 0 && picture.iDisplayHeight > 0 &&
      m_hints.aspect > 0.0 &&
      std::abs(m_hints.aspect * picture.iDisplayHeight - picture.iDisplayWidth) <= 4.0
          ? m_hints.aspect : 0.0;
  if (m_subtitleProbeSource == m_hints.subtitleProbeSource &&
      m_subtitleProbeWidth == picture.iWidth && m_subtitleProbeHeight == picture.iHeight &&
      m_subtitleProbeAspect == aspect)
    return;
  if (!aml_subtitle_active_area_configure(picture.iWidth, picture.iHeight, false, true,
                                        m_hints.subtitleProbeSource, aspect))
    return;
  m_subtitleProbeSource = m_hints.subtitleProbeSource;
  m_subtitleProbeWidth = picture.iWidth;
  m_subtitleProbeHeight = picture.iHeight;
  m_subtitleProbeAspect = aspect;
  aml_dv_detect_active_area_start(); // generic geometry only; existing opt-in/throttle/eligibility
}

void CVideoPlayerVideo::ResetSubtitleProbe()
{
  auto* softwareCodec = dynamic_cast<CDVDVideoCodecFFmpeg*>(m_pVideoCodec.get());
  const auto& source = m_hints.subtitleProbeSource;
  if (softwareCodec && !softwareCodec->GetHWAccel() &&
      m_hints.hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION &&
      source && source == aml_subtitle_active_area_source())
  {
    aml_subtitle_active_area_invalidate(true, true);
    // Reset has retired the old decode call. Renew its source now, so an EOF
    // before the next picture can resolve admission without reviving that run.
    aml_subtitle_active_area_reset(source);
  }
  // The next configured decoded picture must restart a cancelled run, including
  // when a flush arrived before any file-wide geometry had been accepted.
  m_subtitleProbeWidth = 0;
  m_subtitleProbeHeight = 0;
  m_subtitleProbeAspect = 0.0;
}

void CVideoPlayerVideo::StopSubtitleProbe()
{
  if (m_subtitleProbeSource && m_subtitleProbeSource == aml_subtitle_active_area_source())
  {
    aml_dv_detect_active_area_stop(); // supersede, cancel/join, then clear source geometry
    aml_subtitle_active_area_configure(0, 0, false, false, m_subtitleProbeSource);
  }
  m_subtitleProbeSource.reset();
  m_subtitleProbeWidth = 0;
  m_subtitleProbeHeight = 0;
  m_subtitleProbeAspect = 0.0;
}
#endif

CVideoPlayerVideo::EOutputState CVideoPlayerVideo::OutputPicture(const VideoPicture* pPicture)
{
  m_bAbortOutput = false;

  if (m_processInfo.GetVideoStereoMode() != pPicture->stereoMode)
  {
    m_processInfo.SetVideoStereoMode(pPicture->stereoMode);
    // signal about changes in video parameters
    m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  }

  double config_framerate = m_bFpsInvalid ? 0.0 : m_fFrameRate;
  if (m_processInfo.GetVideoInterlaced())
  {
    if (MathUtils::FloatEquals(config_framerate, 25.0, 0.02))
      config_framerate = 50.0;
    else if (MathUtils::FloatEquals(config_framerate, 29.97, 0.02))
      config_framerate = 59.94;
  }

  int sorient = m_processInfo.GetVideoSettings().m_Orientation;
  int orientation = sorient != 0 ? (sorient + m_hints.orientation) % 360
                                 : m_hints.orientation;

  const auto configuration = m_renderManager.Configure(
      *pPicture, static_cast<float>(config_framerate), orientation, m_hints.hdrType,
      m_pVideoCodec->GetAllowedReferences());
  if (m_bAbortOutput || m_bStop || m_syncEpoch != m_syncRequest.load() ||
      configuration == CRenderLifecycle::Status::CANCELLED)
    return OUTPUT_ABORT;
  if (configuration == CRenderLifecycle::Status::PENDING)
    return OUTPUT_AGAIN;
  if (configuration != CRenderLifecycle::Status::COMPLETED)
  {
    CLog::Log(LOGERROR, "{} - failed to configure renderer", __FUNCTION__);
#if defined(HAS_LIBAMCODEC)
    aml_subtitle_active_area_startup_admitted(m_hints.subtitleProbeSource);
    aml_subtitle_active_area_startup_complete(m_hints.subtitleProbeSource);
#endif
    return OUTPUT_ABORT;
  }

#if defined(HAS_LIBAMCODEC)
  UpdateSubtitleProbe(*pPicture);
#endif

  //try to calculate the framerate
  m_ptsTracker.Add(pPicture->pts);
  if (!m_stalled)
    CalcFrameRate();

  // signal to clock what our framerate is, it may want to adjust it's
  // speed to better match with our video renderer's output speed
  m_pClock->UpdateFramerate(m_fFrameRate);

  // calculate the time we need to delay this picture before displaying
  double iPlayingClock, iCurrentClock;

  iPlayingClock = m_pClock->GetClock(iCurrentClock, false); // snapshot current clock

  if ((pPicture->iFlags & DVP_FLAG_DROPPED))
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    CLog::Log(LOGDEBUG, "{} - dropped in output", __FUNCTION__);
    return OUTPUT_DROPPED;
  }

  auto timeToDisplay = std::chrono::milliseconds(DVD_TIME_TO_MSEC(pPicture->pts - iPlayingClock));

  // make sure waiting time is not negative
  std::chrono::milliseconds maxWaitTime = std::min(std::max(timeToDisplay + 500ms, 50ms), 500ms);
  // don't wait when going ff
  if (DVD_IsFastForward(m_speed))
    maxWaitTime = std::max(timeToDisplay, 0ms);

  CRenderManager::BufferReservation reservation;
  const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
  const auto capacityStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
  int buffer = m_renderManager.WaitForBuffer(reservation, m_bAbortOutput, maxWaitTime);
  if (diagnostics)
    m_diagnostics.capacity.Add(PLAYBACK_DIAGNOSTICS::NowUs() - capacityStart);
  if (diagnostics && buffer < 0)
    ++m_diagnostics.capacityRejected;
  CLog::Log(LOGDEBUG,"CVideoPlayerVideo::{} - ttd:{:d}ms pts:{:.3f} Clock:{:.3f} Level:{:d}",
        __FUNCTION__, timeToDisplay.count(), pPicture->pts/DVD_TIME_BASE, static_cast<double>(iPlayingClock/DVD_TIME_BASE), buffer);
  if (buffer < 0)
  {
    if (m_bAbortOutput || m_bStop || m_syncEpoch != m_syncRequest.load())
      return OUTPUT_ABORT;
    if (m_speed != DVD_PLAYSPEED_PAUSE)
      CLog::Log(LOGWARNING, "{} - timeout waiting for buffer", __FUNCTION__);
    return OUTPUT_AGAIN;
  }

  const auto publishStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
  auto overlays = ProcessOverlays(pPicture, pPicture->pts);

  EINTERLACEMETHOD deintMethod = EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
  deintMethod = m_processInfo.GetVideoSettings().m_InterlaceMethod;
  if (!m_processInfo.Supports(deintMethod))
    deintMethod = m_processInfo.GetDeinterlacingMethodDefault();

  const bool published = m_renderManager.AddVideoPicture(reservation, *pPicture, std::move(overlays), m_bAbortOutput,
                                       deintMethod, (m_syncState == ESyncState::SYNC_STARTING));
  if (diagnostics)
    m_diagnostics.publish.Add(PLAYBACK_DIAGNOSTICS::NowUs() - publishStart);
  if (!published)
  {
    m_droppingStats.AddOutputDropGain(pPicture->pts, 1);
    return OUTPUT_DROPPED;
  }

  return OUTPUT_NORMAL;
}

std::string CVideoPlayerVideo::GetPlayerInfo()
{
  int width, height;
  m_processInfo.GetVideoDimensions(width, height);
  std::ostringstream s;
  s << "vq:"   << std::setw(2) << std::min(99, m_messageQueue.GetLevel()) << "% (" << std::setw(2) << std::min(99, m_messageQueue.GetLevel(true)) << "%)";
  s << ", Mb/s:" << std::fixed << std::setprecision(2) << (double)GetVideoBitrate() / (1024.0*1024.0);
  s << ", dc:"   << m_processInfo.GetVideoDecoderName().c_str();
  s << ", " << width << "x" << height << (m_processInfo.GetVideoInterlaced() ? "i" : "p") << " [" << std::setprecision(2) << m_processInfo.GetVideoDAR() << "]@" << std::fixed << std::setprecision(3) << m_processInfo.GetVideoFps() << ", deint:" << m_processInfo.GetVideoDeintMethod();
  s << ", drop:" << m_iDroppedFrames;
  s << ", skip:" << m_renderManager.GetSkippedFrames();

  int pc = m_ptsTracker.GetPatternLength();
  if (pc > 0)
    s << ", pc:" << pc;
  else
    s << ", pc:none";

  return s.str();
}

int CVideoPlayerVideo::GetVideoBitrate()
{
  return (int)m_videoStats.GetBitrate();
}

void CVideoPlayerVideo::ResetMPEG2Cadence()
{
  const bool mpeg = m_hints.codec == AV_CODEC_ID_MPEG1VIDEO ||
                    m_hints.codec == AV_CODEC_ID_MPEG2VIDEO;
  const bool eligible = mpeg && !m_processInfo.IsVideoHwDecoder() &&
                        (m_hints.codecOptions & CODEC_INTERLACED);
  if (m_mpeg2RateChanged)
  {
    m_fFrameRate = m_mpeg2SourceRate;
    m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
    m_processInfo.SetVideoInterlaced((m_hints.codecOptions & CODEC_INTERLACED) != 0);
    m_ptsTracker.Flush();
    ResetFrameRateCalc();
  }
  m_mpeg2RateChanged = false;
  m_mpeg2LastPacket.reset();
  m_mpeg2Cadence.Reset(eligible, m_mpeg2SourceRate, m_hints.fpsrate_doubled, MPEG2NowMs());
}

void CVideoPlayerVideo::UpdateMPEG2Cadence(double& frametime)
{
  const auto mode = m_picture.mpeg2OutputMode;
  if (mode == MPEG2OutputMode::UNKNOWN)
    return;
  double rate = m_mpeg2SourceRate;
  if (m_mpeg2Cadence.Eligible())
    rate = m_mpeg2Cadence.Update(mode, MPEG2NowMs());
  else if (m_processInfo.IsVideoHwDecoder() && mode == MPEG2OutputMode::PROGRESSIVE &&
           std::isfinite(m_picture.iDuration) && m_picture.iDuration > 0.0)
  {
    // Only the successfully applied optional AML mode publishes this evidence.
    const double decodedRate = DVD_TIME_BASE / m_picture.iDuration;
    if (decodedRate >= 15.0 && decodedRate <= 120.0)
      rate = decodedRate;
  }
  else if (!m_processInfo.IsVideoHwDecoder())
    return; // PAL and other rates retain the existing policy.

  const bool interlaced = mode == MPEG2OutputMode::INTERLACED_FRAME ||
                          mode == MPEG2OutputMode::INTERLACED_FIELD ||
                          (!m_mpeg2Cadence.Film() && !m_mpeg2Cadence.FrameOutput() &&
                           !m_processInfo.IsVideoHwDecoder() &&
                           (m_hints.codecOptions & CODEC_INTERLACED));
  if (std::abs(rate - m_fFrameRate) > 0.01 ||
      interlaced != m_processInfo.GetVideoInterlaced())
  {
    m_fFrameRate = rate;
    m_mpeg2RateChanged = true;
    frametime = DVD_TIME_BASE / rate;
    m_processInfo.SetVideoFps(static_cast<float>(rate));
    m_processInfo.SetVideoInterlaced(interlaced);
    m_ptsTracker.Flush();
    ResetFrameRateCalc();
  }
}

void CVideoPlayerVideo::ResetFrameRateCalc()
{
  m_fStableFrameRate = 0.0;
  m_iFrameRateCount = 0;
  m_iFrameRateLength = 1;
  m_iFrameRateErr = 0;
  m_bAllowDrop = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0;
}

double CVideoPlayerVideo::GetCurrentPts()
{
  double renderPts = m_renderManager.GetRenderPts();
 
  if (renderPts == DVD_NOPTS_VALUE)
    return DVD_NOPTS_VALUE;
  else if (m_stalled)
    return DVD_NOPTS_VALUE;
  else if (DVD_IsNormalSpeed(m_speed))
  {
    if (renderPts < 0)
      renderPts = 0;
  }
  return renderPts;
}

double CVideoPlayerVideo::GetCurrentFramePts()
{
  return m_renderManager.GetFramePts();
}

#define MAXFRAMERATEDIFF   0.01
#define MAXFRAMESERR    1000

void CVideoPlayerVideo::CalcFrameRate()
{
  if (m_iFrameRateLength >= 128 || CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 0)
    return; //don't calculate the fps

  if (!m_ptsTracker.HasFullBuffer())
    return; //we can only calculate the frameduration if m_pullupCorrection has a full buffer

  //see if m_pullupCorrection was able to detect a pattern in the timestamps
  //and is able to calculate the correct frame duration from it
  double frameduration = m_ptsTracker.GetFrameDuration();
  if (m_ptsTracker.VFRDetection())
    frameduration = m_ptsTracker.GetMinFrameDuration();

  if ((frameduration==DVD_NOPTS_VALUE) ||
      ((CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoFpsDetect == 1) && ((m_ptsTracker.GetPatternLength() > 1) && !m_ptsTracker.VFRDetection())))
  {
    //reset the stored framerates if no good framerate was detected
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
    m_iFrameRateErr++;

    if (m_iFrameRateErr == MAXFRAMESERR && m_iFrameRateLength == 1)
    {
      CLog::Log(LOGDEBUG,
                "{} counted {} frames without being able to calculate the framerate, giving up",
                __FUNCTION__, m_iFrameRateErr);
      m_bAllowDrop = true;
      m_iFrameRateLength = 128;
    }
    return;
  }

  double framerate = DVD_TIME_BASE / frameduration;

  //store the current calculated framerate if we don't have any yet
  if (m_iFrameRateCount == 0)
  {
    m_fStableFrameRate = framerate;
    m_iFrameRateCount++;
  }
  //check if the current detected framerate matches with the stored ones
  else if (fabs(m_fStableFrameRate / m_iFrameRateCount - framerate) <= MAXFRAMERATEDIFF)
  {
    m_fStableFrameRate += framerate; //store the calculated framerate
    m_iFrameRateCount++;

    //if we've measured m_iFrameRateLength seconds of framerates,
    if (m_iFrameRateCount >= MathUtils::round_int(framerate) * m_iFrameRateLength)
    {
      //store the calculated framerate if it differs too much from m_fFrameRate
      if (fabs(m_fFrameRate - (m_fStableFrameRate / m_iFrameRateCount)) > MAXFRAMERATEDIFF || m_bFpsInvalid)
      {
        double calculated = m_fStableFrameRate / m_iFrameRateCount;
        // For demuxer-flagged interlaced content (e.g. MBAFF), don't let the
        // calculated frame rate halve the field rate just because progressive
        // sections dominate the measurement window — the stream is still
        // interlaced overall, and halving m_fFrameRate to 25 makes the
        // renderer and DI output path behave as if it were 25fps progressive.
        bool skipHalving = (m_hints.codecOptions & CODEC_INTERLACED) &&
                           !m_mpeg2Cadence.FrameOutput() && !m_mpeg2Cadence.Film() &&
                           calculated > 0 &&
                           fabs(m_fFrameRate - 2.0 * calculated) < MAXFRAMERATEDIFF;
        if (skipHalving)
        {
          CLog::Log(LOGDEBUG, "{} skipping halve: interlaced stream, keeping fps {:f} (measured {:f})",
                    __FUNCTION__, m_fFrameRate, calculated);
        }
        else
        {
          CLog::Log(LOGDEBUG, "{} framerate was:{:f} calculated:{:f}", __FUNCTION__, m_fFrameRate,
                    calculated);
          m_fFrameRate = calculated;
          m_bFpsInvalid = false;
          m_processInfo.SetVideoFps(static_cast<float>(m_fFrameRate));
        }
      }

      //reset the stored framerates
      m_fStableFrameRate = 0.0;
      m_iFrameRateCount = 0;
      m_iFrameRateLength *= 2; //double the length we should measure framerates

      //we're allowed to drop frames because we calculated a good framerate
      m_bAllowDrop = true;
    }
  }
  else //the calculated framerate didn't match, reset the stored ones
  {
    m_fStableFrameRate = 0.0;
    m_iFrameRateCount = 0;
  }
}

int CVideoPlayerVideo::CalcDropRequirement(double pts)
{
  int result = 0;
  int lateframes;
  double iDecoderPts, iRenderPts;
  int iSkippedPicture = -1;
  int iDroppedFrames = -1;
  int iBufferLevel;
  int queued, discard;

  m_droppingStats.m_lastPts = pts;

  // get decoder stats
  if (!m_pVideoCodec->GetCodecStats(iDecoderPts, iDroppedFrames, iSkippedPicture))
    iDecoderPts = pts;
  if (iDecoderPts == DVD_NOPTS_VALUE)
    iDecoderPts = pts;

  // get render stats
  m_renderManager.GetStats(lateframes, iRenderPts, queued, discard);
  iBufferLevel = queued + discard;

  if (iBufferLevel < 0)
    result |= DROP_BUFFER_LEVEL;
  else if (iBufferLevel < 2)
  {
    result |= DROP_BUFFER_LEVEL;
    CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayerVideo::CalcDropRequirement - hurry: {}",
              iBufferLevel);
  }

  if (m_bAllowDrop)
  {
    if (iSkippedPicture > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iSkippedPicture;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += gain.frames;
      result |= DROP_DROPPED;
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CVideoPlayerVideo::CalcDropRequirement - dropped pictures, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iSkippedPicture);
    }
    if (iDroppedFrames > 0)
    {
      CDroppingStats::CGain gain;
      gain.frames = iDroppedFrames;
      gain.pts = iDecoderPts;
      m_droppingStats.m_gain.push_back(gain);
      m_droppingStats.m_totalGain += iDroppedFrames;
      result |= DROP_DROPPED;
      CLog::Log(LOGDEBUG, LOGVIDEO,
                "CVideoPlayerVideo::CalcDropRequirement - dropped in decoder, lateframes: {}, "
                "Bufferlevel: {}, dropped: {}",
                lateframes, iBufferLevel, iDroppedFrames);
    }
  }

  // subtract gains
  while (!m_droppingStats.m_gain.empty() &&
         iRenderPts >= m_droppingStats.m_gain.front().pts)
  {
    m_droppingStats.m_totalGain -= m_droppingStats.m_gain.front().frames;
    m_droppingStats.m_gain.pop_front();
  }

  // calculate lateness
  int lateness = lateframes - m_droppingStats.m_totalGain;

  if (lateness > 0 && m_speed)
  {
    result |= DROP_VERYLATE;
  }
  return result;
}

void CDroppingStats::Reset()
{
  m_gain.clear();
  m_totalGain = 0;
}

void CDroppingStats::AddOutputDropGain(double pts, int frames)
{
  CDroppingStats::CGain gain;
  gain.frames = frames;
  gain.pts = pts;
  m_gain.push_back(gain);
  m_totalGain += frames;
}
