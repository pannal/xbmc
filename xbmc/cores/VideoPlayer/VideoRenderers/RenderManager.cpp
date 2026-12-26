/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "RenderManager.h"
#include "BitmapSubtitlePosition.h"
#if defined(HAS_LIBAMCODEC)
#include "HwDecRender/AMLPresenterSession.h"
#include "HwDecRender/RendererAML.h"
#endif
#include "windowing/amlogic/AMLNativeTransaction.h"

/* to use the same as player */
#include "../VideoPlayer/DVDClock.h"
#include "RenderCapture.h"
#include "RenderFactory.h"
#include "RenderFlags.h"
#include "ServiceBroker.h"
#include "application/Application.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayMenuStill.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/StereoscopicsManager.h"
#include "messaging/ApplicationMessenger.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#include "utils/AMLUtils.h"
#include "utils/AMLVideoMute.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackEndDiagnostics.h"
#include "utils/StringUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <cmath>
#include <memory>
#include <mutex>
#include <utility>

using namespace std::chrono_literals;

CRenderManager::BufferReservation::~BufferReservation()
{
  if (m_owner)
    m_owner->CancelReservation(*this);
}

CRenderManager::BufferReservation::BufferReservation(BufferReservation&& other) noexcept
  : m_owner(std::exchange(other.m_owner, nullptr)),
    m_index(other.m_index),
    m_serial(other.m_serial)
#if defined(HAS_LIBAMCODEC)
    , m_asyncOwner(std::move(other.m_asyncOwner))
#endif
{
}

CRenderManager::BufferReservation& CRenderManager::BufferReservation::operator=(
    BufferReservation&& other) noexcept
{
  if (this != &other)
  {
    if (m_owner)
      m_owner->CancelReservation(*this);
    m_owner = std::exchange(other.m_owner, nullptr);
    m_index = other.m_index;
    m_serial = other.m_serial;
#if defined(HAS_LIBAMCODEC)
    m_asyncOwner = std::move(other.m_asyncOwner);
#endif
  }
  return *this;
}

void CRenderManager::CClockSync::Reset()
{
  m_error = 0;
  m_errCount = 0;
  m_syncOffset = 0;
  m_enabled = false;
}

unsigned int CRenderManager::m_nextCaptureId = 0;

CRenderManager::CRenderManager(CDVDClock &clock, IRenderMsg *player) :
  m_lifecycle(CRenderLifecycle::Create(CServiceBroker::GetAppMessenger()->GetProcessThreadId())),
  m_dvdClock(clock),
  m_playerPort(player),
  m_dataCacheCore(CServiceBroker::GetDataCacheCore()),
  m_appPlayer(CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>())
{
}

CRenderManager::~CRenderManager()
{
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    std::terminate(); // Main-owned UnInit must have joined and transferred first.
#endif
  // Player teardown has acknowledged main-owned UnInit. Retire any remaining
  // CPU dispatch records before releasing this original target.
  if (!m_lifecycle->Close())
    std::terminate(); // Reentrant destruction inside this target's callback.
  delete m_pRenderer;
}

void CRenderManager::GetVideoRect(CRect& source, CRect& dest, CRect& view) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->GetVideoRect(source, dest, view);
}

float CRenderManager::GetAspectRatio() const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->GetAspectRatio();
  else
    return 1.0f;
}

void CRenderManager::SetVideoSettings(const CVideoSettings& settings)
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
  {
    m_pRenderer->SetVideoSettings(settings);
  }
}

CRenderLifecycle::Status CRenderManager::Configure(const VideoPicture& picture,
                                                  float fps,
                                                  unsigned int orientation,
                                                  StreamHdrType hdrType,
                                                  int buffers)
{
  using Status = CRenderLifecycle::Status;
  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  if (m_closing)
    return Status::CANCELLED;

  uint64_t generation;
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (m_closing)
      return Status::CANCELLED;
    generation = m_lifecycleGeneration;

    if (m_configRequest)
    {
      const auto status = m_configRequest->status.load();
      if (status == Status::PENDING || status == Status::EXECUTING)
        return Status::PENDING;
      m_configRequest.reset();
      if (status != Status::COMPLETED)
        return status;
      // A seek may have replaced the picture while the old request ran.
      // Recheck the new parameters even after successful completion.
    }
    // Inactive GUI rendering may defer changes to a working renderer, but
    // failed setup also clears m_bRenderGUI while retiring that renderer.
    // Such a retry must configure again instead of reporting false success.
    if (!m_bRenderGUI && m_renderState == STATE_CONFIGURED && m_pRenderer != nullptr)
      return Status::COMPLETED;

    if (m_renderState == STATE_CONFIGURED && m_picture.IsSameParams(picture) && m_fps == fps && m_orientation == orientation &&
        m_NumberBuffers == buffers && m_pRenderer != nullptr &&
        !m_pRenderer->ConfigChanged(picture))
    {
      return Status::COMPLETED;
    }

    // If only fps changed, update it without full reconfigure to avoid
    // destroying/recreating the renderer mid-playback. The display mode
    // switch (if needed) is handled by UpdateResolution() in FrameMove().
    // Only valid while the whitelist keeps the current screen geometry: this
    // path rebuilds neither the renderer view nor the codec dst rect, so a
    // switch to a mode with different dimensions or pixel ratio (e.g. GUI
    // 1080p -> anamorphic 576p50 after fps re-detection on a badly muxed
    // file) would present with stale geometry and skip the AV resync.
    if (m_renderState == STATE_CONFIGURED && m_pRenderer != nullptr && m_fps != fps &&
        m_picture.IsSameParams(picture) && m_orientation == orientation &&
        m_NumberBuffers == buffers && !m_pRenderer->ConfigChanged(picture))
    {
      bool sameScreen = true;
      if (fps > 0.0f &&
          CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
              CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF)
      {
        CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
        const RESOLUTION_INFO curInfo = gfx.GetResInfo(gfx.GetVideoResolution());
        const RESOLUTION_INFO newInfo = gfx.GetResInfo(CResolutionUtils::ChooseBestResolution(
            fps, picture.iWidth, picture.iHeight, !picture.stereoMode.empty()));
        sameScreen = curInfo.iScreenWidth == newInfo.iScreenWidth &&
                     curInfo.iScreenHeight == newInfo.iScreenHeight &&
                     curInfo.fPixelRatio == newInfo.fPixelRatio;
      }
      if (sameScreen)
      {
        CLog::Log(LOGDEBUG,
                  "CRenderManager::Configure - fps change only ({:4.2f} -> {:4.2f}), "
                  "updating without full reconfigure",
                  m_fps, fps);
        m_fps = fps;
        m_bTriggerUpdateResolution = true;
        // Clear the vsync phase state the way the full reconfigure below does:
        // the clock sync accumulator averages fmod(..., frametime) samples, so
        // once fps changes the pending samples were measured against the old
        // frametime and m_syncOffset describes the old cadence. Keeping them
        // biases renderPts for the ~31 frames it takes to refill the average,
        // and feeds one polluted value to SetVsyncAdjust().
#if defined(HAS_LIBAMCODEC)
        if (m_amlPresenter)
          m_amlPresenter->queue->ResetClock();
        else
#endif
        {
          m_clockSync.Reset();
          m_dvdClock.SetVsyncAdjust(0);
        }
        return Status::COMPLETED;
      }
      CLog::Log(LOGDEBUG,
                "CRenderManager::Configure - fps change ({:4.2f} -> {:4.2f}) moves display to a "
                "different screen geometry, doing full reconfigure",
                m_fps, fps);
    }
  }

  CLog::Log(LOGDEBUG,
            "CRenderManager::Configure - change configuration. {}x{}. display: {}x{}. framerate: "
            "{:4.2f} hdrType: {}.",
            picture.iWidth, picture.iHeight, picture.iDisplayWidth, picture.iDisplayHeight, fps, CStreamDetails::DynamicRangeToString(hdrType));

#if defined(HAS_LIBAMCODEC)
  // The video plane shows and playback starts before UpdateResolution sets
  // the title's mode. When that mode set will run the black refresh change
  // delay, start the black now so no frame goes out at the old rate.
  {
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    if (fps > 0.0f && settings->GetInt("videoscreen.delayrefreshchange") > 0 &&
        settings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
            ADJUST_REFRESHRATE_OFF)
    {
      CGraphicContext& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
      const RESOLUTION_INFO target = gfx.GetResInfo(CResolutionUtils::ChooseBestResolution(
          fps, picture.iWidth, picture.iHeight, !picture.stereoMode.empty()));
      if (aml_display_mode_changing(target))
        aml_refresh_preblack_begin();
    }
  }
#endif
#if defined(HAS_LIBAMCODEC)
  std::shared_ptr<CAMLPresenterSession> presenter;
  {
    std::unique_lock<CCriticalSection> present(m_presentlock);
    presenter = m_amlPresenter;
  }
  if (presenter && !presenter->queue->WaitIdle(5000ms))
    return m_closing ? Status::CANCELLED : Status::FAILED;
#endif
  // make sure any queued frame was fully presented
  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);
    XbmcThreads::EndTime<> endtime(5000ms);
    m_forceNext = true;
    while (m_presentstep != PRESENT_IDLE)
    {
      if (m_closing)
      {
        m_forceNext = false;
        return Status::CANCELLED;
      }
      if (endtime.IsTimePast())
      {
        CLog::Log(LOGWARNING, "CRenderManager::Configure - timeout waiting for state");
        m_forceNext = false;
        return Status::FAILED;
      }
      m_presentevent.wait(lock, endtime.GetTimeLeft());
    }
    m_forceNext = false;
  }

  auto payload = std::make_shared<VideoPicture>();
  payload->CopyRef(picture);
  std::shared_ptr<CRenderLifecycle::Request> request;
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (m_closing || generation != m_lifecycleGeneration)
      return Status::CANCELLED;
    request = m_lifecycle->Submit([this, payload, fps, orientation, buffers, generation,
                                   native = std::shared_ptr<CAMLNativeTransaction>{}]() mutable
                                    -> std::optional<bool> {
      CancelDeferredDV();
      if (m_closing)
        return false;
      {
        std::unique_lock<CCriticalSection> state(m_statelock);
        if (generation != m_lifecycleGeneration)
          return false;
      }
      if (!native)
        native = std::make_shared<CAMLNativeTransaction>();
      if (!native->TryBegin())
        return std::nullopt;
      {
        std::unique_lock<CCriticalSection> state(m_statelock);
        m_picture.SetParams(*payload);
        m_fps = fps;
        m_orientation = orientation;
        m_NumberBuffers = buffers;
        m_clockSync.Reset();
        m_dvdClock.SetVsyncAdjust(0);
        m_pConfigPicture = std::make_unique<VideoPicture>();
        m_pConfigPicture->CopyRef(*payload);
      }
      bool result;
      try
      {
        result = Configure();
      }
      catch (...)
      {
        UnInitOnMain();
        throw;
      }
      if (!result)
        UnInitOnMain(); // Failed initialization retires resources before acknowledgment.
      native.reset(); // Display admission must not nest beneath native admission.
      m_configuredFramePending = result;
      if (result)
        UpdateResolution();
      return result;
    });
    if (!request)
      return Status::FAILED;
    m_configRequest = request;
    m_renderState = STATE_CONFIGURING;
    m_dataCacheCore.SetVideoActivePicture({});
    std::unique_lock<CCriticalSection> present(m_presentlock);
    InvalidateReservations();
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }
  ProcessLifecycleRequests();
  // Give an ordinary main-loop dispatch a chance to finish. A slow modeset
  // returns control to the video message pump with the same picture pinned.
  request->Wait(20ms);
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_closing || generation != m_lifecycleGeneration || m_configRequest != request)
    return Status::CANCELLED;
  const auto status = request->status.load();
  if (status == Status::PENDING || status == Status::EXECUTING)
    return Status::PENDING;
  m_configRequest.reset();
  return status;
}

bool CRenderManager::Configure()
{
  m_appliedResolution.reset();
#if defined(HAS_LIBAMCODEC)
  StopAMLPresenter(false);
#endif
  // lock all interfaces
  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);
  ++m_flushGeneration;
  ClearFrameSelection();
  InvalidateReservations();

  if (m_pRenderer)
  {
    DeleteRenderer();
  }

  if (!m_pRenderer)
  {
    CreateRenderer();
    if (!m_pRenderer)
    {
      m_renderState = STATE_UNCONFIGURED;
      m_presentstep = PRESENT_IDLE;
      m_presentevent.notifyAll();
      m_pConfigPicture.reset();
      return false;
    }
  }

  m_pRenderer->SetVideoSettings(m_playerPort->GetVideoSettings());
  bool result = m_pRenderer->Configure(*m_pConfigPicture, m_fps, m_orientation);
  if (result)
  {
    CRenderInfo info = m_pRenderer->GetRenderInfo();
    int renderbuffers = info.max_buffer_size;
    m_QueueSize = renderbuffers;
    if (m_NumberBuffers > 0)
      m_QueueSize = std::min(m_NumberBuffers, renderbuffers);

    if(m_QueueSize < 2)
    {
      m_QueueSize = 2;
      CLog::Log(LOGWARNING, "CRenderManager::Configure - queue size too small ({}, {}, {})",
                m_QueueSize, renderbuffers, m_NumberBuffers);
    }

    m_pRenderer->SetBufferSize(m_QueueSize);
    m_pRenderer->Update();

    m_playerPort->UpdateRenderInfo(info);
    m_playerPort->UpdateGuiRender(true);
    m_playerPort->UpdateVideoRender(!m_pRenderer->IsGuiLayer());

    m_queued.clear();
    m_discard.clear();
    m_free.clear();
    m_presentstarted = false;
    m_presentsource = 0;
    m_presentsourcePast = -1;
    for (int i = 0; i < m_QueueSize; i++)
      m_free.push_back(i);

    m_bRenderGUI = true;
    m_bTriggerUpdateResolution = true;
    m_presentstep = PRESENT_IDLE;
    m_presentpts = DVD_NOPTS_VALUE;
    m_lateframes = -1;
    m_presentevent.notifyAll();
    m_renderedOverlay = false;
    m_renderDebug = false;
    m_clockSync.Reset();
    m_dvdClock.SetVsyncAdjust(0);
    m_overlays.Reset();
    m_overlays.SetStereoMode(m_picture.stereoMode);

    m_renderState = STATE_CONFIGURED;
#if defined(HAS_LIBAMCODEC)
    auto* aml = dynamic_cast<CRendererAML*>(m_pRenderer);
    // A software/non-AML successor has no codec hold to adopt the close
    // handoff. Supersede it after successful configuration, including a late
    // old close, without releasing another decoder's active owner.
    if (!aml)
      aml_video_mute_controller().CancelHandoff();
    const bool enabled = m_amlIndependentPresenter;
    const bool stereo = !(m_picture.stereoMode.empty() || m_picture.stereoMode == "mono") ||
        CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() != RENDER_STEREO_MODE_OFF;
    const char* reason = !enabled ? "disabled" : !aml ? "non-aml" : stereo ? "stereo" :
                         !m_processInfoLifetime ? "missing-lifetime" : "activate";
    CLog::Log(LOGINFO, "p3i-transition t_us={} render={} configure={} option={} lifecycle={}",
              PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticId, reason, enabled, m_lifecycleGeneration);
    if (enabled && aml && !stereo && m_processInfoLifetime)
    {
      m_amlPresenter = std::make_shared<CAMLPresenterSession>(
          aml->PresenterCodec(), m_dvdClock, m_QueueSize, m_processInfoLifetime,
          [this](bool enabled) { m_playerPort->UpdateClockSync(enabled); },
          [this](double pts) { m_dataCacheCore.SetRenderPts(pts); },
          [this] { return m_dataCacheCore.IsFrameAdvance(); });
      if (UpdateAMLPresenter())
      {
        m_amlPresenter->queue->Show(m_showVideo);
        LogAMLPresenter("start-requested", true);
      }
    }
#endif

    CLog::Log(LOGDEBUG, "CRenderManager::Configure - {}", m_QueueSize);
  }
  else
  {
    m_renderState = STATE_UNCONFIGURED;
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
  }

  m_pConfigPicture.reset();

  m_playerPort->VideoParamsChange();
  return result;
}

bool CRenderManager::IsConfigured() const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_renderState == STATE_CONFIGURED)
    return true;
  else
    return false;
}

void CRenderManager::ShowVideo(bool enable)
{
  m_showVideo = enable;
#if defined(HAS_LIBAMCODEC)
  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);
    if (m_amlPresenter)
      m_amlPresenter->queue->Show(enable);
  }
#endif
  if (!enable)
    DiscardBuffer();
}

void CRenderManager::FrameWait(std::chrono::milliseconds duration)
{
  XbmcThreads::EndTime<> timeout{duration};
  std::unique_lock<CCriticalSection> lock(m_presentlock);
  while(m_presentstep == PRESENT_IDLE && !timeout.IsTimePast())
    m_presentevent.wait(lock, timeout.GetTimeLeft());
}

bool CRenderManager::IsPresenting()
{
  if (!IsConfigured())
    return false;

  std::unique_lock<CCriticalSection> lock(m_presentlock);
  if (!m_presentTimer.IsTimePast())
    return true;
  else
    return false;
}

// Resolve only the interactive plane, once for both PQ and regular GUI passes.
// The queued batch, picture timestamps and video presentation stay untouched.
static OVERLAY::CRenderer::OverlayBatch SelectMenuStill(
    OVERLAY::CRenderer::OverlayBatch batch,
    std::shared_ptr<const CDVDOverlayGroup> group = nullptr)
{
  double pts = DVD_NOPTS_VALUE;
  if (group)
  {
    // The feature picture was submitted before the disc paused playback.
    // Replace its interactive images only, keeping picture-timed subtitles.
    batch.erase(std::remove_if(batch.begin(), batch.end(), [&pts](const auto& item)
    {
      if (!item.overlay_dvd || !item.overlay_dvd->IsDiscMenuOverlay())
        return false;
      pts = item.pts;
      return true;
    }), batch.end());
  }
  else
  {
    if (batch.empty() || !batch.back().overlay_dvd ||
        !batch.back().overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_MENU_STILL))
      return batch;

    group = static_cast<const CDVDOverlayMenuStill&>(*batch.back().overlay_dvd).Snapshot();
    pts = batch.back().pts;
    batch.pop_back();
  }
  if (group)
  {
    for (const auto& image : group->m_overlays)
      if (image->IsDiscMenuOverlay())
        batch.emplace_back(pts, image);
  }
  return batch;
}

void CRenderManager::FrameMove()
{
  // Also expires attempts which never reached Render (inactive GUI, skipped
  // rendering or failed BeginRender), before a possible display update.
  ClearFrameSelection();
  bool firstFrame = m_configuredFramePending;
  m_configuredFramePending = false;
  m_deferredDVResolutionAttempted = false;
  UpdateResolution();
#if defined(HAS_LIBAMCODEC)
  if (!m_amlPresenter)
    CServiceBroker::GetWinSystem()->SetNativeGuiWait(false);
#endif
  if (!CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo())
    CancelDeferredDV();
  else if (!m_deferredDVResolutionAttempted || !m_deferredDVNative)
    ContinueDeferredDV(true);

  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (m_renderState == STATE_UNCONFIGURED)
      return;
    else if (m_renderState == STATE_CONFIGURING)
      return;
    if (firstFrame)
    {
      lock.unlock();
      FrameWait(50ms);
      lock.lock();
    }

#if defined(HAS_LIBAMCODEC)
    if (!m_amlPresenter)
#endif
      CheckEnableClockSync();
  }

#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
  {
    if (CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() != RENDER_STEREO_MODE_OFF)
    {
      LogAMLPresenter("stereo-fallback", true);
      StopAMLPresenter(true);
    }
    else if (UpdateAMLPresenter())
    {
      double submittedPts;
      const auto observed = m_amlPresenter->queue->ObserveForGui(
          m_appPlayer->GetPlaySpeed() == 1 && !m_appPlayer->IsCaching(), submittedPts);
      if (observed.payload)
      {
        static_cast<CRendererAML*>(m_pRenderer)->SetPresentationEpoch(observed.epoch);
        auto content = std::static_pointer_cast<const CAMLPresenterSession::OverlayObservation>(observed.payload);
        std::unique_lock<CCriticalSection> present(m_presentlock);
        SPresent info{observed.pts, content->field, static_cast<EPRESENTMETHOD>(content->method),
                      content->liveL5};
        m_frameSelection = std::make_shared<const FrameSelection>(FrameSelection{
            -1, -1, info, SelectMenuStill(content->overlays, m_pausedMenu)});
        m_presentstarted = true;
        m_presentpts = submittedPts;
        m_presentTimer.Set(1000ms);
      }
    }
  }
  if (!m_amlPresenter)
#endif
    ProcessPresentationQueue();
  UpdateGuiPresentationState(firstFrame);
  UpdateActivePicture();

#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter && m_amlPresenter->queue->PendingControl().frame)
    return; // Capture retries after the submitted frame's main control effect.
#endif
  ManageCaptures();
}

void CRenderManager::ProcessPresentationQueue()
{
  std::unique_lock<CCriticalSection> lock2(m_presentlock);

  if (m_queued.empty())
  {
    // An empty producer queue does not complete the selected frame/field.
    // It may still be waiting for a video pass or native admission.
    if (m_presentstep == PRESENT_READY)
      m_presentstep = PRESENT_IDLE;
#if defined(HAS_LIBAMCODEC)
    // Resume expires outstanding steps even when no picture is queued.
    if (m_presentstarted && dynamic_cast<CRendererAML*>(m_pRenderer))
    {
      bool paused;
      int64_t advanceCount;
      m_dvdClock.GetClock(paused, advanceCount);
      if (!paused || !m_dataCacheCore.IsFrameAdvance())
      {
        m_Queue[m_presentsource].advanceCount = advanceCount;
        m_Queue[m_presentsource].stepBase.reset();
      }
    }
#endif
  }
  else
  {
    m_presentTimer.Set(1000ms);
  }

  if (m_presentstep == PRESENT_READY)
    PrepareNextRender();

  if (m_presentstep == PRESENT_FLIP)
  {
    m_presentstep = PRESENT_FRAME;
    m_presentevent.notifyAll();
  }

  // release all previous
  for (std::deque<int>::iterator it = m_discard.begin(); it != m_discard.end(); )
  {
    // renderer may want to keep the frame for postprocessing
    if (!m_pRenderer->NeedBuffer(*it) || !m_bRenderGUI)
    {
      RetireBuffer(*it);
      it = m_discard.erase(it);
    }
    else
      ++it;
  }

  m_bRenderGUI = true;
  SelectFrame();
}

void CRenderManager::RetireBuffer(int index)
{
  // This remains on the render thread: generic renderers may release GL resources.
  // The discarded slot is unavailable until both video and overlays are retired.
  m_pRenderer->ReleaseBuffer(index);
  m_overlays.Release(index);
  m_free.push_back(index);
}

void CRenderManager::SelectFrame()
{
  // Called under m_presentlock after queue processing on the main thread.
  // Once presentation starts, current/past slots remain renderer-owned until
  // the next queue pass. Before that, source 0 is only the startup placeholder.
  m_frameSelection = std::make_shared<const FrameSelection>(FrameSelection{
      m_presentsource, m_presentsourcePast, m_Queue[m_presentsource],
      SelectMenuStill(m_overlays.GetOverlays(m_presentsource), m_pausedMenu)});
}

void CRenderManager::ClearFrameSelection()
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
  m_frameSelection.reset();
}

void CRenderManager::UpdateGuiPresentationState(bool firstFrame)
{
  const auto frame = m_frameSelection;
  if (!frame)
    return;

  aml_set_disc_menu_visible(m_overlays.HasDiscMenuOverlay(frame->overlays));

  // Disc menu composite: report PQ menu graphics before the frame is drawn,
  // in or out of fullscreen video (Kodi's own windows cover them and uncover
  // them again at any moment), so the composite is engaged when they are.
  CServiceBroker::GetWinSystem()->RequestMenuComposite(
      !m_pRenderer->IsGuiLayer() && m_overlays.HasPqMenuOverlay(frame->overlays));

  // Hardware video can skip Render(gui=true) when no overlays are present.
  // Keep the track-enabled policy live here, including gaps and paused frames.
  // The visible mode still evaluates overlap in Render; clear it here when
  // there is no overlay (also handles switching away from track-enabled mode).
  const int subsSignalMode = aml_dv_l5_subs_signal_mode();
  if (subsSignalMode != 2 || !m_overlays.HasOverlay(frame->overlays))
    aml_dv_set_subtitles(subsSignalMode == 1 && m_subtitleEnabled.load() &&
                         m_appPlayer->GetSubtitleCount() > 0);

  bool drawGui = firstFrame || IsGuiLayer();
#if defined(HAS_LIBAMCODEC)
  if (!drawGui)
    drawGui = HasUpcomingAMLText(frame->present.pts);
#endif
  m_playerPort->UpdateGuiRender(drawGui);
}

#if defined(HAS_LIBAMCODEC)
bool CRenderManager::HasUpcomingAMLText(double pts)
{
  if (!dynamic_cast<CRendererAML*>(m_pRenderer) || pts == DVD_NOPTS_VALUE ||
      m_appPlayer->GetPlaySpeed() != 1 || m_appPlayer->IsCaching())
    return false;

  const double refresh = CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
  if (refresh <= 0)
    return false;

  // Fullscreen GUI processing consumes the redraw request on the next iteration.
  // Allow that iteration and three scanout buffers to run before the first glyph.
  // When the output repeats video frames, the selected PTS advances in source
  // frame steps. Include the next such step, allowing for millisecond mux timing.
  const double fps = static_cast<double>(m_dataCacheCore.GetVideoFps());
  const double until = CAMLPresenter::TextPrerollEnd(pts, refresh, fps);
  if (m_amlPresenter)
    return m_amlPresenter->queue->HasUpcomingText(pts, until);

  std::unique_lock<CCriticalSection> lock(m_presentlock);
  return m_showVideo && std::any_of(m_queued.begin(), m_queued.end(), [&](int slot) {
    const auto& frame = m_Queue[slot];
    return frame.timedText && frame.pts > pts && frame.pts <= until;
  });
}
#endif

void CRenderManager::PreInitOnMain()
{
  m_dataCacheCore.SetVideoActivePicture({});
  m_appliedResolution.reset();
#if defined(HAS_LIBAMCODEC)
  PLAYBACK_DIAGNOSTICS::endDisplay.Record(PLAYBACK_DIAGNOSTICS::NowUs(), "renderer-preinit", [&] {
    return fmt::format("player={}", DiagnosticId());
  });
#endif
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (m_renderState != STATE_UNCONFIGURED)
      return;
  }

  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);
  ClearFrameSelection();
  InvalidateReservations();

#if defined(HAS_LIBAMCODEC)
  m_amlIndependentPresenter =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_amlIndependentPresenter;
  CLog::Log(LOGINFO, "p3i-transition t_us={} render={} presenter={} source=advancedsettings apply=playback-preinit",
            PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticId, m_amlIndependentPresenter);
#endif

  if (!m_pRenderer)
  {
    CreateRenderer();
  }

  UpdateLatencyTweak();

  m_QueueSize   = 2;
  m_QueueSkip   = 0;
  m_presentstep = PRESENT_IDLE;
  m_bRenderGUI = true;

}

void CRenderManager::UnInitOnMain()
{
  m_dataCacheCore.SetVideoActivePicture({});
  m_appliedResolution.reset();
#if defined(HAS_LIBAMCODEC)
  PLAYBACK_DIAGNOSTICS::endDisplay.Record(PLAYBACK_DIAGNOSTICS::NowUs(), "renderer-retire", [&] {
    return fmt::format("player={}", DiagnosticId());
  });
#endif
#if defined(HAS_LIBAMCODEC)
  StopAMLPresenter(false);
#endif
  aml_set_disc_menu_visible(false);
  aml_refresh_preblack_end("playback ended");
  // Playback is ending: no disc menu graphics any more. Render thread only,
  // which owns the disc menu composite's state.
  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
    CServiceBroker::GetWinSystem()->RequestMenuComposite(false);

  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);
  ClearFrameSelection();
  InvalidateReservations();

  m_overlays.UnInit();
  m_subtitleEnabled.store(false);
  aml_dv_set_subtitles(false);
  m_debugRenderer.Dispose();

  DeleteRenderer();

  m_renderState = STATE_UNCONFIGURED;
  m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
  m_picture.Reset();
  m_bRenderGUI = false;
  CServiceBroker::GetWinSystem()->GetGfxContext().SetHDRType(m_picture.hdrType);
  RemoveCaptures();

}

void CRenderManager::ProcessLifecycleRequests()
{
  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
    m_lifecycle->Process();
}

// Called with m_statelock held, after the previous session's executor has left.
void CRenderManager::AdvanceSessionOnMain()
{
  m_lifecycle->AdvanceSession();
  m_configRequest.reset();
  if (m_renderState == STATE_CONFIGURING)
  {
    // A superseded request never ran Configure() to clear PRESENT_READY.
    // No frame can complete that wait for the next file.
    std::unique_lock<CCriticalSection> present(m_presentlock);
    m_renderState = STATE_UNCONFIGURED;
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
  }
  m_closing = false;
}

bool CRenderManager::PreInit()
{
  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  std::shared_ptr<CRenderLifecycle::Request> request;
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    const auto generation = ++m_lifecycleGeneration;
    request = m_lifecycle->Submit([this, generation] {
      std::unique_lock<CCriticalSection> state(m_statelock);
      if (generation != m_lifecycleGeneration)
        return false;
      AdvanceSessionOnMain();
      state.unlock();
      PreInitOnMain();
      return true;
    });
  }
  ProcessLifecycleRequests();
  return request && request->Wait(2000ms);
}

std::shared_ptr<CRenderLifecycle::Request> CRenderManager::RequestUnInit()
{
  std::shared_ptr<CRenderLifecycle::Request> request;
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    m_closing = true;
    m_dataCacheCore.SetVideoActivePicture({});
    const auto generation = ++m_lifecycleGeneration;
    request = m_lifecycle->Submit([this, generation,
                                   native = std::shared_ptr<CAMLNativeTransaction>{}]() mutable
                                    -> std::optional<bool> {
      CancelDeferredDV();
      {
        std::unique_lock<CCriticalSection> state(m_statelock);
        if (generation != m_lifecycleGeneration)
          return false;
        m_closing = true;
      }
      if (!native)
        native = std::make_shared<CAMLNativeTransaction>();
      if (!native->TryBegin())
        return std::nullopt;
      UnInitOnMain();
      native.reset();
      if (auto* gui = CServiceBroker::GetGUI())
        gui->GetWindowManager().RetirePlayerInfoOverlays();
      return true;
    });
  }
  return request;
}

bool CRenderManager::UnInit()
{
  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  auto request = RequestUnInit();
  ProcessLifecycleRequests();
  return request && request->Wait(2000ms);
}

std::shared_ptr<CRenderLifecycle::Request> CRenderManager::RequestFlush(bool saveBuffers,
                                                                     bool newSession)
{
  std::unique_lock<CCriticalSection> state(m_statelock);
  const auto generation = m_lifecycleGeneration;
  if (newSession)
  {
    m_closing = true;
    m_dataCacheCore.SetVideoActivePicture({});
  }
  return m_lifecycle->Submit([this, saveBuffers, newSession, generation] {
    {
      std::unique_lock<CCriticalSection> state(m_statelock);
      if (generation != m_lifecycleGeneration)
        return false;
    }
    CancelDeferredDV();
    const bool result = FlushOnMain(saveBuffers);
    if (result && newSession)
    {
      std::unique_lock<CCriticalSection> state(m_statelock);
      if (generation != m_lifecycleGeneration)
        return false;
      ++m_lifecycleGeneration;
      AdvanceSessionOnMain();
      m_renderDebug = false;
      m_debugRenderer.Dispose();
      state.unlock();
      if (auto* gui = CServiceBroker::GetGUI())
        gui->GetWindowManager().RetirePlayerInfoOverlays();
    }
    return result;
  });
}

bool CRenderManager::Flush(bool wait, bool saveBuffers)
{
  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  auto request = RequestFlush(saveBuffers);
  ProcessLifecycleRequests();
  return request && request->Wait(wait ? 1000ms : 0ms);
}

bool CRenderManager::FlushOnMain(bool saveBuffers)
{
#if defined(HAS_LIBAMCODEC)
  StopAMLPresenter(true);
#endif
  CLog::Log(LOGDEBUG, "{} - flushing renderer", __FUNCTION__);

// fix deadlock on Windows only when is enabled 'Sync playback to display'
#ifndef TARGET_WINDOWS
  CSingleExit exitlock(CServiceBroker::GetWinSystem()->GetGfxContext());
#endif

  std::unique_lock<CCriticalSection> lock(m_statelock);
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  std::unique_lock<CCriticalSection> lock3(m_datalock);
  ++m_flushGeneration;
  m_dataCacheCore.SetVideoActivePicture({});

  if (m_pRenderer)
  {
    ClearFrameSelection();
    m_overlays.Flush();
    m_debugRenderer.Flush();

    const bool buffersSaved = m_pRenderer->Flush(saveBuffers);
    InvalidateReservations();
    if (!buffersSaved)
    {
      m_queued.clear();
      m_discard.clear();
      m_free.clear();
      m_presentstarted = false;
      m_presentsource = 0;
      m_presentsourcePast = -1;
      m_presentstep = PRESENT_IDLE;
      for (int i = 0; i < m_QueueSize; i++)
        m_free.push_back(i);
    }

  }
  return true;
}

bool CRenderManager::FlushForSkinReload(std::function<void()>& restore)
{
  restore = {};
  auto completion = std::make_shared<std::function<void()>>();
  std::shared_ptr<CRenderLifecycle::Request> request;
  {
    std::unique_lock<CCriticalSection> state(m_statelock);
    const auto lifecycle = m_lifecycleGeneration;
    request = m_lifecycle->Submit([this, lifecycle, completion] {
      std::unique_lock<CCriticalSection> state(m_statelock);
      std::unique_lock<CCriticalSection> present(m_presentlock);
      std::unique_lock<CCriticalSection> data(m_datalock);
      if (m_closing || lifecycle != m_lifecycleGeneration)
        return false;
#if defined(HAS_LIBAMCODEC)
      auto* aml = dynamic_cast<CRendererAML*>(m_pRenderer);
      const bool eligible = aml && m_amlPresenter &&
          (m_amlPresenter->queue->State() == CAMLPresenter::Phase::RUNNING ||
           m_amlPresenter->queue->State() == CAMLPresenter::Phase::STARTING);
      const auto codec = eligible ? aml->PresenterCodec() : nullptr;
      const auto epoch = codec ? codec->GetOperationEpoch() : 0;
      // Return ownership before capturing the CPU overlay leases. Skin teardown
      // can then release GPU resources without discarding the held frame's text.
      StopAMLPresenter(true);
      std::vector<OVERLAY::CRenderer::OverlayBatch> overlays;
      for (int i = 0; i < m_QueueSize; ++i)
        overlays.push_back(m_overlays.GetOverlays(i));
#endif
      CancelDeferredDV();
      if (!FlushOnMain(true))
        return false;
#if defined(HAS_LIBAMCODEC)
      for (int i = 0; i < m_QueueSize; ++i)
        m_overlays.SetOverlays(std::move(overlays[i]), i);
      if (codec)
      {
        const auto flush = m_flushGeneration;
        *completion = [this, lifecycle, flush, codec, epoch] {
          RestoreAMLPresenter(lifecycle, flush, codec, epoch);
        };
      }
#endif
      return true;
    });
  }
  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  ProcessLifecycleRequests();
  if (!request || !request->Wait(1000ms))
    return false;
  restore = std::move(*completion);
  return true;
}

void CRenderManager::CreateRenderer()
{
  if (!m_pRenderer)
  {
    CVideoBuffer *buffer = nullptr;
    if (m_pConfigPicture)
      buffer = m_pConfigPicture->videoBuffer;

    auto renderers = VIDEOPLAYER::CRendererFactory::GetRenderers();
    for (auto &id : renderers)
    {
      if (id == "default")
        continue;

      m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer(id, buffer);
      if (m_pRenderer)
      {
        return;
      }
    }
    m_pRenderer = VIDEOPLAYER::CRendererFactory::CreateRenderer("default", buffer);
  }
}

void CRenderManager::DeleteRenderer()
{
  if (m_pRenderer)
  {
    CLog::Log(LOGDEBUG, "{} - deleting renderer", __FUNCTION__);

    delete m_pRenderer;
    m_pRenderer = NULL;
  }
}

unsigned int CRenderManager::AllocRenderCapture()
{
  if (m_pRenderer)
  {
    CRenderCapture* capture = m_pRenderer->GetRenderCapture();
    if (capture)
    {
      m_captures[m_nextCaptureId] = capture;
      return m_nextCaptureId++;
    }
  }

  return m_nextCaptureId;
}

void CRenderManager::ReleaseRenderCapture(unsigned int captureId)
{
  std::unique_lock<CCriticalSection> lock(m_captCritSect);

  std::map<unsigned int, CRenderCapture*>::iterator it;
  it = m_captures.find(captureId);

  if (it != m_captures.end())
    it->second->SetState(CAPTURESTATE_NEEDSDELETE);
}

void CRenderManager::StartRenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags)
{
  std::unique_lock<CCriticalSection> lock(m_captCritSect);

  std::map<unsigned int, CRenderCapture*>::iterator it;
  it = m_captures.find(captureId);
  if (it == m_captures.end())
  {
    CLog::Log(LOGERROR, "CRenderManager::Capture - unknown capture id: {}", captureId);
    return;
  }

  CRenderCapture *capture = it->second;

  capture->SetState(CAPTURESTATE_NEEDSRENDER);
  capture->SetUserState(CAPTURESTATE_WORKING);
  capture->SetWidth(width);
  capture->SetHeight(height);
  capture->SetFlags(flags);
  capture->GetEvent().Reset();

  if (CServiceBroker::GetAppMessenger()->IsProcessThread())
  {
    if (flags & CAPTUREFLAG_IMMEDIATELY)
    {
      //render capture and read out immediately
      RenderCapture(capture);
      capture->SetUserState(capture->GetState());
      capture->GetEvent().Set();
    }
  }

  if (!m_captures.empty())
    m_hasCaptures = true;
}

bool CRenderManager::RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size)
{
  std::unique_lock<CCriticalSection> lock(m_captCritSect);

  std::map<unsigned int, CRenderCapture*>::iterator it;
  it = m_captures.find(captureId);
  if (it == m_captures.end())
    return false;

  m_captureWaitCounter++;

  {
    if (!millis)
      millis = 1000;

    CSingleExit exitlock(m_captCritSect);
    if (!it->second->GetEvent().Wait(std::chrono::milliseconds(millis)))
    {
      m_captureWaitCounter--;
      return false;
    }
  }

  m_captureWaitCounter--;

  if (it->second->GetUserState() != CAPTURESTATE_DONE)
    return false;

  unsigned int srcSize = it->second->GetWidth() * it->second->GetHeight() * 4;
  unsigned int bytes = std::min(srcSize, size);

  memcpy(buffer, it->second->GetPixels(), bytes);
  return true;
}

void CRenderManager::ManageCaptures()
{
  //no captures, return here so we don't do an unnecessary lock
  if (!m_hasCaptures)
    return;

  std::unique_lock<CCriticalSection> lock(m_captCritSect);

  std::map<unsigned int, CRenderCapture*>::iterator it = m_captures.begin();
  while (it != m_captures.end())
  {
    CRenderCapture* capture = it->second;

    if (capture->GetState() == CAPTURESTATE_NEEDSDELETE)
    {
      delete capture;
      it = m_captures.erase(it);
      continue;
    }

    if (capture->GetState() == CAPTURESTATE_NEEDSRENDER)
      RenderCapture(capture);
    else if (capture->GetState() == CAPTURESTATE_NEEDSREADOUT)
      capture->ReadOut();

    if (capture->GetState() == CAPTURESTATE_DONE || capture->GetState() == CAPTURESTATE_FAILED)
    {
      //tell the thread that the capture is done or has failed
      capture->SetUserState(capture->GetState());
      capture->GetEvent().Set();

      if (capture->GetFlags() & CAPTUREFLAG_CONTINUOUS)
      {
        capture->SetState(CAPTURESTATE_NEEDSRENDER);

        //if rendering this capture continuously, and readout is async, render a new capture immediately
        if (capture->IsAsync() && !(capture->GetFlags() & CAPTUREFLAG_IMMEDIATELY))
          RenderCapture(capture);
      }
      ++it;
    }
    else
    {
      ++it;
    }
  }

  if (m_captures.empty())
    m_hasCaptures = false;
}

void CRenderManager::RenderCapture(CRenderCapture* capture)
{
  // Both callers execute capture rendering on main. Before the first frame
  // selection, preserve the existing current-source fallback (including AML's
  // hardware screenshot path); never select a queued frame just for capture.
  const int source = m_frameSelection ? m_frameSelection->source : m_presentsource;
  if (!m_pRenderer || !m_pRenderer->RenderCapture(source, capture))
    capture->SetState(CAPTURESTATE_FAILED);
}

void CRenderManager::RemoveCaptures()
{
  std::unique_lock<CCriticalSection> lock(m_captCritSect);

  while (m_captureWaitCounter > 0)
  {
    for (auto entry : m_captures)
    {
      entry.second->GetEvent().Set();
    }
    CSingleExit lockexit(m_captCritSect);
    KODI::TIME::Sleep(10ms);
  }

  for (auto entry : m_captures)
  {
    delete entry.second;
  }
  m_captures.clear();
}

void CRenderManager::SetViewMode(int iViewMode)
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    m_pRenderer->SetViewMode(iViewMode);
  m_playerPort->VideoParamsChange();
}

RESOLUTION CRenderManager::GetResolution()
{
  RESOLUTION res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();

  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_renderState == STATE_UNCONFIGURED)
    return res;

  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF)
    res = CResolutionUtils::ChooseBestResolution(m_fps, m_picture.iWidth, m_picture.iHeight,
                                                 !m_picture.stereoMode.empty());

  return res;
}

CRect CRenderManager::CalcPictureActiveArea(const CRect& src, const CRect& dst, const CRect& view,
                                           double pts, bool canvasOverride,
                                           bool allowSubtitleEstimate,
                                           const AML_FRAME_L5::Bounds& liveL5)
{
  // Source/detector geometry is shared with subtitle placement. The public
  // snapshot additionally maps applicable absolute overrides from the final
  // padded L5 canvas, preserving the existing subtitle placement policy.
  const CRect coded(0.0f, 0.0f, static_cast<float>(m_picture.iWidth),
                    static_cast<float>(m_picture.iHeight));
  CRect inFrame;
  const bool nativeDV = m_picture.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                        aml_subtitle_native_dv();
  const bool stereo = (!m_picture.stereoMode.empty() && m_picture.stereoMode != "mono") ||
      CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() != RENDER_STEREO_MODE_OFF;
  uint16_t top = 0, bottom = 0, left = 0, right = 0;
  if (nativeDV && !stereo)
  {
    const bool override = (!canvasOverride ||
        CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
            CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5)) &&
        aml_dv_get_l5_override(top, bottom, left, right);
    if (override && canvasOverride)
      return OVERLAY::GetActivePictureAreaWithCanvasOverride(
          src, dst, view, m_picture.iWidth, m_picture.iHeight, top, bottom, left, right);
    const bool phantom = aml_dv_auto_letterbox_active() && !aml_dv_auto_letterbox_additive();
    auto& dataCache = CServiceBroker::GetDataCacheCore();
    const auto metadata = dataCache.GetVideoDoViFrameMetadata(pts);
    bool felSubtitles = false;
    if (allowSubtitleEstimate && !override && !phantom)
    {
      const auto dovi = dataCache.GetVideoDoViStreamInfo();
      felSubtitles = dovi.dovi.dv_profile == 7 && dovi.dovi_el_type == DOVIELType::TYPE_FEL;
    }
    const bool authoredL5 = metadata.has_level5_metadata && !metadata.level5_detected &&
        (metadata.level5_active_area_top_offset || metadata.level5_active_area_bottom_offset ||
         metadata.level5_active_area_left_offset || metadata.level5_active_area_right_offset) &&
        (!felSubtitles ||
         (metadata.level5_active_area_top_offset + metadata.level5_active_area_bottom_offset <
              m_picture.iHeight &&
          metadata.level5_active_area_left_offset + metadata.level5_active_area_right_offset <
              m_picture.iWidth));
    // Authored FEL L5 belongs to this picture. The live tap can lead it.
    const bool preferAuthoredL5 = felSubtitles && authoredL5;
    const bool detectedOverride = !override && !phantom && !preferAuthoredL5 &&
        aml_dv_detect_active_area_override_get(m_picture.iWidth, m_picture.iHeight,
                                               top, bottom, left, right);
    // Manual/phantom geometry and trusted FEL subtitle L5 take priority.
    if (!detectedOverride && !override && !phantom && authoredL5)
    {
      top = metadata.level5_active_area_top_offset;
      bottom = metadata.level5_active_area_bottom_offset;
      left = metadata.level5_active_area_left_offset;
      right = metadata.level5_active_area_right_offset;
    }
    else if (!detectedOverride && !override && !phantom && liveL5 &&
             aml_dv_live_frame_l5_eligible(m_picture.amlDVSession))
    {
      // The same held decoder picture supplies Dolby's fill-only L5. This
      // input is independent of placement estimates and suppressed output.
      top = (*liveL5)[0];
      bottom = (*liveL5)[1];
      left = (*liveL5)[2];
      right = (*liveL5)[3];
    }
    else if (!detectedOverride && !override && !phantom)
      aml_subtitle_detect_active_area_get(m_picture.iWidth, m_picture.iHeight, top, bottom, left,
                                         right, allowSubtitleEstimate);
    if (!override && !phantom && allowSubtitleEstimate && !preferAuthoredL5)
    {
      // Native/public geometry follows the authority chosen above. Adapted dialogue
      // may need a tighter pixel-supported rectangle when native
      // offsets understate visible bars; manual and phantom paths stay above.
      uint16_t textTop = 0, textBottom = 0, textLeft = 0, textRight = 0;
      bool preferLiveFEL = false;
      if (aml_subtitle_detect_active_area_get(m_picture.iWidth, m_picture.iHeight,
                                             textTop, textBottom, textLeft, textRight, true,
                                             &preferLiveFEL))
      {
        // A file-wide L5 estimate can be larger than the current FEL borders.
        const uint16_t confinedTop = preferLiveFEL ? textTop : std::max(top, textTop);
        const uint16_t confinedBottom = preferLiveFEL ? textBottom : std::max(bottom, textBottom);
        const uint16_t confinedLeft = preferLiveFEL ? textLeft : std::max(left, textLeft);
        const uint16_t confinedRight = preferLiveFEL ? textRight : std::max(right, textRight);
        if (confinedTop + confinedBottom < m_picture.iHeight &&
            confinedLeft + confinedRight < m_picture.iWidth)
        {
          top = confinedTop;
          bottom = confinedBottom;
          left = confinedLeft;
          right = confinedRight;
        }
      }
    }
    inFrame = CRect(static_cast<float>(left), static_cast<float>(top),
                    coded.x2 - right, coded.y2 - bottom);
  }
  else if (!stereo && aml_subtitle_detect_active_area_get(
               m_picture.iWidth, m_picture.iHeight, top, bottom, left, right, allowSubtitleEstimate))
    inFrame = CRect(static_cast<float>(left), static_cast<float>(top),
                    coded.x2 - right, coded.y2 - bottom);

  return OVERLAY::GetActivePictureArea(src, dst, view, coded, inFrame, !canvasOverride);
}

CRect CRenderManager::CalcOverlayActiveArea(CRect& src, CRect& dst, CRect& view,
                                          bool useActiveArea, double pts)
{
  const CRect active = CalcPictureActiveArea(src, dst, view, pts, false, true);
  const bool stereo = (!m_picture.stereoMode.empty() && m_picture.stereoMode != "mono") ||
      CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() != RENDER_STEREO_MODE_OFF;
  const bool applyUserPos = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_COREELEC_AMLOGIC_DV_RESTRICT_SUBS_USER_POS);
  m_overlays.SetActivePicture(active, useActiveArea && !stereo, applyUserPos);
  return active;
}

void CRenderManager::UpdateActivePicture()
{
  // Publication and close/replacement invalidation share the state lock. A
  // queued teardown cannot be followed by an in-flight stale publication.
  std::unique_lock<CCriticalSection> lock(m_statelock);
  CDataCacheCore::VideoActivePicture picture;
  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  if (!m_closing && m_renderState == STATE_CONFIGURED && m_presentstarted && m_showVideo &&
      m_pRenderer && m_frameSelection && m_orientation % 360 == 0 &&
      (m_picture.stereoMode.empty() || m_picture.stereoMode == "mono") &&
      gfx.GetStereoMode() == RENDER_STEREO_MODE_OFF &&
      gfx.GetVideoResolution() != RES_INVALID &&
      !CDisplaySettings::GetInstance().IsNonLinearStretched())
  {
    // Do not depend on Render(gui=true): native video with no subtitles or
    // dialogs can skip that pass, including during paused playback.
    m_pRenderer->UpdateVideoRect();
    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);
    // The public active picture follows submitted video. Its GUI overlay may
    // already be prepared for the next refresh of independent playback.
    double picturePts = m_frameSelection->present.pts;
#if defined(HAS_LIBAMCODEC)
    if (m_amlPresenter)
      picturePts = m_presentpts;
#endif
    picture.bounds = CalcPictureActiveArea(src, dst, view, picturePts, true);

    // Use a fresh reference transform rather than the current window/group's
    // final matrix. Include overscan, GUI insets, skin zoom and pixel ratio.
    RESOLUTION_INFO reference;
    reference.iWidth = 1920;
    reference.iHeight = 1080;
    float scaleX, scaleY;
    TransformMatrix matrix;
    gfx.GetGUIScaling(reference, scaleX, scaleY, &matrix);
    if (!picture.bounds.IsEmpty() && std::isfinite(scaleX) && scaleX > 0.0f &&
        std::isfinite(scaleY) && scaleY > 0.0f)
    {
      matrix.InverseTransformPosition(picture.bounds.x1, picture.bounds.y1);
      matrix.InverseTransformPosition(picture.bounds.x2, picture.bounds.y2);
      picture.valid = std::isfinite(picture.bounds.x1) && std::isfinite(picture.bounds.y1) &&
                      std::isfinite(picture.bounds.x2) && std::isfinite(picture.bounds.y2) &&
                      picture.bounds.Width() > 0.0f && picture.bounds.Height() > 0.0f;
    }
  }
  m_dataCacheCore.SetVideoActivePicture(picture.valid ? picture : CDataCacheCore::VideoActivePicture{});
}

void CRenderManager::Render(bool clear, DWORD flags, DWORD alpha, bool gui)
{
  CSingleExit exitLock(CServiceBroker::GetWinSystem()->GetGfxContext());

  {
    std::unique_lock<CCriticalSection> lock(m_statelock);
    if (!m_presentstarted || (m_renderState != STATE_CONFIGURED))
      return;
  }

  const auto frame = m_frameSelection;
  if (!frame)
    return;

  if (!gui && m_pRenderer->IsGuiLayer())
    return;

  bool videoComplete = false;
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    UpdateAMLPresenter();
  else
#endif
  if (!gui || m_pRenderer->IsGuiLayer())
  {
    const auto step =
        frame->present.presentmethod == PRESENT_METHOD_BOB ? m_presentstep : PRESENT_IDLE;
    const PreparedVideoDraw draw = PrepareVideoDraw(*frame, step, clear, flags, alpha);
    videoComplete = SubmitVideoDraw(draw);
  }

  if (gui)
  {
    if (!m_pRenderer->IsGuiLayer())
      m_pRenderer->Update();

    m_renderedOverlay = m_overlays.HasOverlay(frame->overlays);
    const bool restrictSubsToActiveArea = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
        CSettings::SETTING_COREELEC_AMLOGIC_DV_RESTRICT_SUBS_ACTIVE_AREA);
    CRect src, dst, view;
    m_pRenderer->GetVideoRect(src, dst, view);

    m_overlays.SetVideoRect(src, dst, view);
    CalcOverlayActiveArea(src, dst, view, restrictSubsToActiveArea, frame->present.pts);
    // Disc menu composite: report PQ-authored menu graphics, and while the
    // composite is active draw them raw into its own layer (redrawn, or
    // emptied, every frame). m_overlays.Render then skips them.
    CWinSystemBase* winSystem = CServiceBroker::GetWinSystem();
    // A GUI-layer renderer draws the video inside this GUI pass, where the
    // composite would re-encode it: keep the existing path there.
    const bool pqMenu = !m_pRenderer->IsGuiLayer() && m_overlays.HasPqMenuOverlay(frame->overlays);
    winSystem->RequestMenuComposite(pqMenu);
    if (winSystem->BeginMenuOverlayRender())
    {
      if (pqMenu)
        m_overlays.RenderPqMenu(frame->overlays);
      winSystem->EndMenuOverlayRender();
    }


    // Convert, zoom, group and confine once. Overlap and draw share final bounds,
    // including Original and oversized dialogue; restriction is not proof of fit.
    const auto prepared = m_overlays.PrepareRenderItems(frame->overlays);
    const int subsSignalMode = aml_dv_l5_subs_signal_mode();
    if (subsSignalMode == 2)
    {
      // Placement can use subtitle-only estimates. Compare the final draw against L5 geometry.
      const CRect signalActive = CalcPictureActiveArea(src, dst, view, frame->present.pts, false,
                                                      false, frame->present.liveL5);
      bool signalSubtitles = m_overlays.HasTextSubOutsideActiveArea(prepared, signalActive, view);
      if (m_picture.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION && aml_subtitle_native_dv())
        signalSubtitles |= m_overlays.HasImageSubOutsideActiveArea(prepared, signalActive);
      aml_dv_set_subtitles(signalSubtitles);
    }

    m_overlays.RenderPrepared(prepared, frame->overlays);

    if (m_renderDebug)
    {
      if (m_renderDebugVideo)
      {
        DEBUG_INFO_VIDEO video = m_pRenderer->GetDebugInfo(frame->source);
        DEBUG_INFO_RENDER render = CServiceBroker::GetWinSystem()->GetDebugInfo();

        m_debugRenderer.SetInfo(video, render);
      }
      else
      {
        DEBUG_INFO_PLAYER info;

        m_playerPort->GetDebugInfo(info.audio, info.video, info.player);

        double refreshrate, clockspeed;
        int missedvblanks;
        info.vsync = StringUtils::Format("VSyncOff: {:.1f} latency: {:.3f} at:{:.3f} vt:{:.3f}",
                                         (m_clockSync.m_syncOffset / 1000),
                                         (DVD_TIME_TO_MSEC(m_displayLatency) / 1000.0f),
                                         (m_audioLatencyTweak / 1000.0),
                                         (m_latencyTweak / 1000.0));
        if (m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate))
        {
          info.vsync += StringUtils::Format(" VSync: refresh:{:.3f} missed:{} speed:{:.3f}%",
                                            refreshrate, missedvblanks, clockspeed * 100);
        }

        m_debugRenderer.SetInfo(info);
      }

      m_debugRenderer.Render(src, dst, view);

      m_debugTimer.Set(1000ms);
      m_renderedOverlay = true;
    }
  }

#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    return; // The executor alone advances presentation state.
#endif
  if (!videoComplete)
    return; // GUI-only work and rejected native passes cannot complete video.
  const SPresent& m = frame->present;

  {
    std::unique_lock<CCriticalSection> lock(m_presentlock);

    if (m_presentstep == PRESENT_FRAME)
    {
      if (m.presentmethod == PRESENT_METHOD_BOB)
        m_presentstep = PRESENT_FRAME2;
      else
        m_presentstep = PRESENT_IDLE;
    }
    else if (m_presentstep == PRESENT_FRAME2)
      m_presentstep = PRESENT_IDLE;

    if (m_presentstep == PRESENT_IDLE)
    {
      if (!m_queued.empty())
        m_presentstep = PRESENT_READY;
    }

    m_presentevent.notifyAll();
  }
}

bool CRenderManager::IsGuiLayer()
{
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (!m_pRenderer)
      return false;

    std::unique_lock<CCriticalSection> presentLock(m_presentlock);
    if ((m_pRenderer->IsGuiLayer() && IsPresenting()) ||
        m_renderedOverlay || (m_frameSelection && m_overlays.HasOverlay(m_frameSelection->overlays)))
      return true;

    if (m_renderDebug && m_debugTimer.IsTimePast())
      return true;
  }
  return false;
}

bool CRenderManager::IsVideoPresentationIndependent() const
{
#if defined(HAS_LIBAMCODEC)
  // Main owns session creation/retirement and calls this after FrameMove/Render.
  // Match their bypass of synchronous presentation, including startup/drain.
  return m_amlPresenter != nullptr;
#else
  return false;
#endif
}

bool CRenderManager::IsVideoLayer()
{
  {
    std::unique_lock<CCriticalSection> lock(m_statelock);

    if (!m_pRenderer)
      return false;

    if (!m_pRenderer->IsGuiLayer())
      return true;
  }
  return false;
}

CRenderManager::PreparedVideoDraw CRenderManager::PrepareVideoDraw(const FrameSelection& frame,
                                                                 EPRESENTSTEP step,
                                                                 bool clear,
                                                                 DWORD flags,
                                                                 DWORD alpha)
{
  PreparedVideoDraw draw{frame.source, frame.past};
  const auto field = frame.present.presentfield;

  if (frame.present.presentmethod == PRESENT_METHOD_BOB)
  {
    if (step == PRESENT_FRAME)
      flags |= (field == FS_BOT ? RENDER_FLAG_BOT : RENDER_FLAG_TOP) | RENDER_FLAG_FIELD0;
    else
      flags |= (field == FS_TOP ? RENDER_FLAG_BOT : RENDER_FLAG_TOP) | RENDER_FLAG_FIELD1;
  }
  else if (frame.present.presentmethod == PRESENT_METHOD_BLEND)
  {
    draw.passes[0] = {
        clear, flags | (field == FS_BOT ? RENDER_FLAG_BOT : RENDER_FLAG_TOP) | RENDER_FLAG_NOOSD, alpha};
    draw.passes[1] = {false, flags | (field == FS_BOT ? RENDER_FLAG_TOP : RENDER_FLAG_BOT), alpha / 2};
    draw.count = 2;
    return draw;
  }
  else
  {
    if (field == FS_BOT)
      flags |= RENDER_FLAG_BOT;
    else if (field == FS_TOP)
      flags |= RENDER_FLAG_TOP;
  }

  draw.passes[0] = {clear, flags, alpha};
  return draw;
}

bool CRenderManager::SubmitVideoDraw(const PreparedVideoDraw& draw)
{
  for (unsigned int i = 0; i < draw.count; ++i)
  {
    const auto& pass = draw.passes[i];
    if (!m_pRenderer->RenderUpdateVideo(draw.source, draw.past, pass.clear, pass.flags, pass.alpha))
      return false;
  }
  return true;
}

void CRenderManager::UpdateLatencyTweak()
{
  float fps = CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
  const RESOLUTION_INFO res = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();

  float refresh = fps;
  if (CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution() == RES_WINDOW)
    refresh = 0; // No idea about refresh rate when windowed, just get the default latency
  m_latencyTweak = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetLatencyTweak(
          refresh, res.iScreenHeight));
}

void CRenderManager::CancelDeferredDV()
{
  m_deferredDVNative.reset();
  m_deferredDVSession.reset();
}

bool CRenderManager::ContinueDeferredDV(bool staleOnly)
{
  if (!staleOnly)
    m_deferredDVResolutionAttempted = true;
  if (m_closing || m_renderState != STATE_CONFIGURED)
  {
    CancelDeferredDV();
    return true;
  }
  const auto session = m_picture.amlDVSession;
  if (session != m_deferredDVSession)
    CancelDeferredDV();
  const bool pending = aml_dv_deferred_disc_pending(session, staleOnly);
  if (pending)
  {
    m_deferredDVSession = session;
    if (!m_deferredDVNative)
      m_deferredDVNative = std::make_unique<CAMLNativeTransaction>();
    if (!m_deferredDVNative->TryBegin())
      return false;
  }
  else
    CancelDeferredDV();

  // Consume before effects: exceptions cannot replay an admitted request. The
  // utility rechecks session identity under the DV lock before touching state.
  auto native = std::move(m_deferredDVNative);
  m_deferredDVSession.reset();
  if (!staleOnly)
  {
    m_appliedResolution.reset();
    m_bTriggerUpdateResolution = false;
    m_hdrType_override = StreamHdrType::HDR_TYPE_NONE;
  }
  if (pending)
  {
    if (staleOnly)
      aml_dv_engage_stale_deferred_disc(session);
    else
      aml_dv_engage_deferred_disc(false, session);
  }
  // Normal completion follows display readiness and any follow-up requested by
  // aml_dv_on(). A windowed fallback completes at the current mode, since no
  // fullscreen update runs there. In fullscreen, retain any follow-up requested
  // by the fallback too. An idle stale poll cannot discharge a pending update.
  auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
  const bool fullscreen = gfx.IsFullScreenVideo() && gfx.IsFullScreenRoot();
  if ((!staleOnly && !m_bTriggerUpdateResolution) ||
      (staleOnly && pending && (!fullscreen || !m_bTriggerUpdateResolution)))
    aml_dv_complete_output_transition(session);
  return true;
}

void CRenderManager::UpdateResolution(bool force)
{
  std::unique_lock<CCriticalSection> lock(m_resolutionlock);
  if (m_bTriggerUpdateResolution)
  {
    if (force ||
        (CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo() &&
         CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot()))
    {
      RENDER_STEREO_MODE user_stereo_mode =
        CServiceBroker::GetGUI()->GetStereoscopicsManager().GetStereoModeByUser();
      STEREOSCOPIC_PLAYBACK_MODE playbackMode =
        static_cast<STEREOSCOPIC_PLAYBACK_MODE>(CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE));
      if (!m_picture.stereoMode.empty() &&
          playbackMode == STEREOSCOPIC_PLAYBACK_MODE_ASK &&
          user_stereo_mode == RENDER_STEREO_MODE_UNDEFINED)
        m_bTriggerUpdateResolution = false;
      if (m_bTriggerUpdateResolution &&
          CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF && m_fps > 0.0f)
      {

        StreamHdrType actual_hdrType = (m_hdrType_override != StreamHdrType::HDR_TYPE_NONE) ? m_hdrType_override : m_picture.hdrType;

        auto* window = CServiceBroker::GetWinSystem();
        auto& gfx = window->GetGfxContext();
        // Re-evaluate selection so whitelist/refresh policy changes supersede a
        // waiting apply without copying policy state into RenderManager.
        const RESOLUTION res = CResolutionUtils::ChooseBestResolution(
            m_fps, m_picture.iWidth, m_picture.iHeight, !m_picture.stereoMode.empty());
        AppliedResolution applied{m_fps, m_picture.iWidth, m_picture.iHeight,
                                  m_picture.stereoMode, actual_hdrType, res,
                                  static_cast<int>(gfx.GetRequestedStereoMode()),
                                  window->GetDisplayGeneration()};
        if (!m_appliedResolution || !m_appliedResolution->Matches(applied))
        {
          CLog::Log(LOGINFO,
                    "CRenderManager::{} Before - Set fps [{}] width [{}] height [{}] stereomode empty [{}] hdr type [{}]",
                    __FUNCTION__, m_fps, m_picture.iWidth, m_picture.iHeight,
                    m_picture.stereoMode.empty(), CStreamDetails::DynamicRangeToString(actual_hdrType));
          m_appliedResolution.reset();
          const auto previousHdrType = gfx.GetHDRType();
          gfx.SetHDRType(actual_hdrType);
          CancelDeferredDV(); // Release a pending native fence before display work.
          // This trigger owns retries; the graphics pump must not also apply it.
          if (!gfx.SetVideoResolution(res, false, false))
          {
            if (window->IsDisplayChangePending())
              gfx.SetHDRType(previousHdrType);
            return; // Failed/pending window work must still retry.
          }
          UpdateLatencyTweak();
          if (m_pRenderer)
            m_pRenderer->Update();
          // A successful window apply can still be waiting for delayed reset.
          // Record its resulting generation, not the one before the mutation.
          applied.displayGeneration = window->GetDisplayGeneration();
          m_appliedResolution = std::move(applied);
          CLog::Log(LOGINFO,
                    "CRenderManager::{} After - Set fps [{}] width [{}] height [{}] stereomode empty [{}] hdr type [{}]",
                    __FUNCTION__, m_fps, m_picture.iWidth, m_picture.iHeight,
                    m_picture.stereoMode.empty(), CStreamDetails::DynamicRangeToString(actual_hdrType));
        }
      }
#if defined(HAS_LIBAMCODEC)
      // The mode work is done: a delayed mode set took the early black over,
      // otherwise (no mode change after all) give the picture back.
      aml_refresh_preblack_end("no delayed mode change");
      // Without a refresh switch above, the native GUI still has to make way
      // for a DV FEL stream at the current mode (aml_native_gui_prepare).
      {
        auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
        if (aml_native_gui_needs_update(gfx.GetVideoResolution()))
        {
          CancelDeferredDV();
          if (!gfx.SetVideoResolution(gfx.GetVideoResolution(), false, false))
            return;
          if (m_pRenderer)
            m_pRenderer->Update();
        }
      }
#endif
      // A changed playback policy can withdraw a pending mode request even in fullscreen.
      CServiceBroker::GetWinSystem()->GetGfxContext().ReleaseFullscreenResolutionRetry();
      if (!CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo())
      {
        CancelDeferredDV();
        return; // Do not bypass a pending/failed display with the no-mode DV engage.
      }
      // No mode set (refresh switching off, already at the title's mode, or a
      // window change without a mode switch): the deferred first
      // DV engage is applied here instead.
      // After the reset, so the resolution update aml_dv_on() may request
      // (DV-Std colour depth, 60 Hz VS10 to DV) is kept for the next frame.
      if (!ContinueDeferredDV(false))
        return;
      m_playerPort->VideoParamsChange();
    }
  }
}

void CRenderManager::TriggerUpdateResolutionHdr(StreamHdrType hdrType)
{
  CLog::Log(LOGINFO, "CRenderManager::{} - hdr type [{}] current trigger [{}]",
    __FUNCTION__, CStreamDetails::DynamicRangeToString(hdrType), m_bTriggerUpdateResolution);

  m_hdrType_override = hdrType;
  m_bTriggerUpdateResolution = true;
}

void CRenderManager::TriggerUpdateResolution(float fps, int width, int height, std::string &stereomode)
{
  CLog::Log(LOGINFO, "CRenderManager::{} - fps [{}] width [{}] height [{}] stereomode empty [{}] current trigger [{}]", 
    __FUNCTION__, fps, width, height, m_picture.stereoMode.empty(), m_bTriggerUpdateResolution);

  if (width)
  {
    m_fps = fps;
    m_picture.iWidth = width;
    m_picture.iHeight = height;
    m_picture.stereoMode = stereomode;
  }
  m_bTriggerUpdateResolution = true;
}

void CRenderManager::ToggleDebug()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = false;
}

void CRenderManager::ToggleDebugVideo()
{
  bool isEnabled = !m_renderDebug;
  if (isEnabled)
    m_debugRenderer.Initialize();
  else
    m_debugRenderer.Dispose();

  m_renderDebug = isEnabled;
  m_debugTimer.SetExpired();
  m_renderDebugVideo = true;
}

void CRenderManager::SetSubtitleVerticalPosition(int value, bool save)
{
  m_overlays.SetSubtitleVerticalPosition(value, save);
}

bool CRenderManager::AddVideoPicture(BufferReservation& reservation,
                                    const VideoPicture& picture,
                                    OVERLAY::CRenderer::OverlayBatch overlays,
                                    volatile std::atomic_bool& bStop,
                                    EINTERLACEMETHOD deintMethod,
                                    bool wait)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);

#if defined(HAS_LIBAMCODEC)
  if (reservation.m_owner == this && reservation.m_index == -1)
  {
    if (!m_amlPresenter || reservation.m_asyncOwner != m_amlPresenter ||
        !dynamic_cast<CAMLVideoBuffer*>(picture.videoBuffer))
      return false;
    auto content = std::make_shared<CAMLPresenterSession::OverlayObservation>();
    content->overlays = std::move(overlays);
    content->liveL5 = picture.amlFrameL5;
    if ((picture.iFlags & DVP_FLAG_INTERLACED) && deintMethod != VS_INTERLACEMETHOD_NONE)
    {
      content->field = (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST) ? FS_TOP : FS_BOT;
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        content->method = CAMLPresenter::Method::BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        content->method = CAMLPresenter::Method::BOB;
    }
    auto frame = std::make_shared<CAMLPresenterSession::Frame>(picture, std::move(content));
    frame->force = wait;
    if (!m_amlPresenter->queue->Publish(reservation.m_serial, frame))
      return false;
    reservation.m_owner = nullptr;
    reservation.m_asyncOwner.reset();
    if (wait)
      m_amlPresenter->queue->WaitSelected(frame, 200ms);
    return true;
  }
#endif
  if (reservation.m_owner != this || reservation.m_index < 0 ||
      m_reservations[reservation.m_index] != reservation.m_serial)
    return false;

  const int index = reservation.m_index;

  {
    std::unique_lock<CCriticalSection> lock(m_datalock);
    if (!m_pRenderer)
      return false;

    m_pRenderer->AddVideoPicture(picture, index);
#if defined(HAS_LIBAMCODEC)
    m_Queue[index].timedText = IsAMLTimedTextBatch(overlays);
#endif
    m_overlays.SetOverlays(std::move(overlays), index);
  }

  // set fieldsync if picture is interlaced
  EFIELDSYNC displayField = FS_NONE;
  if (picture.iFlags & DVP_FLAG_INTERLACED)
  {
    if (deintMethod != EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE)
    {
      if (picture.iFlags & DVP_FLAG_TOP_FIELD_FIRST)
        displayField = FS_TOP;
      else
        displayField = FS_BOT;
    }
  }

  EPRESENTMETHOD presentmethod = PRESENT_METHOD_SINGLE;
  if (deintMethod == VS_INTERLACEMETHOD_NONE)
  {
    presentmethod = PRESENT_METHOD_SINGLE;
    displayField = FS_NONE;
  }
  else
  {
    if (displayField == FS_NONE)
      presentmethod = PRESENT_METHOD_SINGLE;
    else
    {
      if (deintMethod == VS_INTERLACEMETHOD_RENDER_BLEND)
        presentmethod = PRESENT_METHOD_BLEND;
      else if (deintMethod == VS_INTERLACEMETHOD_RENDER_BOB)
        presentmethod = PRESENT_METHOD_BOB;
      else
      {
        if (!m_pRenderer->WantsDoublePass())
          presentmethod = PRESENT_METHOD_SINGLE;
        else
          presentmethod = PRESENT_METHOD_BOB;
      }
    }
  }


  SPresent& m = m_Queue[index];
  m.presentfield = displayField;
  m.presentmethod = presentmethod;
  m.pts = picture.pts;
  m.liveL5 = picture.amlFrameL5;
  m_queued.push_back(index);
  m_reservations[index] = 0;
  reservation.m_owner = nullptr;

  // signal to any waiters to check state
  if (m_presentstep == PRESENT_IDLE)
  {
    m_presentstep = PRESENT_READY;
    m_presentevent.notifyAll();
  }

  if (wait)
  {
    m_forceNext = true;
    XbmcThreads::EndTime<> endtime(200ms);
    while (m_presentstep == PRESENT_READY)
    {
      m_presentevent.wait(lock, 20ms);
      if(endtime.IsTimePast() || bStop)
      {
        if (!bStop)
        {
          CLog::Log(LOGWARNING, "CRenderManager::AddVideoPicture - timeout waiting for render");
        }
        break;
      }
    }
    m_forceNext = false;
  }

  return true;
}

void CRenderManager::ReserveBuffer(BufferReservation& reservation)
{
  if (m_free.empty())
    return;

  const int index = m_free.front();
  // As in WaitForBuffer before reservations, retire any CPU overlay list left
  // in a free slot. This does not release the main-owned texture cache.
  m_overlays.Release(index);
  m_free.pop_front();
  if (++m_nextReservation == 0)
    ++m_nextReservation;
  m_reservations[index] = m_nextReservation;
  reservation.m_owner = this;
  reservation.m_index = index;
  reservation.m_serial = m_nextReservation;
}

void CRenderManager::CancelReservation(BufferReservation& reservation)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  if (reservation.m_owner == this && reservation.m_index == -1)
  {
    if (reservation.m_asyncOwner)
      reservation.m_asyncOwner->queue->Cancel(reservation.m_serial);
    reservation.m_asyncOwner.reset();
    reservation.m_owner = nullptr;
    return;
  }
#endif
  if (reservation.m_owner == this && reservation.m_index >= 0 &&
      m_reservations[reservation.m_index] == reservation.m_serial)
  {
    // No picture or overlays were attached to an unpublished reservation.
    // In particular, do not call a renderer's GL-capable ReleaseBuffer here.
    m_reservations[reservation.m_index] = 0;
    m_free.push_front(reservation.m_index);
    m_presentevent.notifyAll();
  }
  reservation.m_owner = nullptr;
}

void CRenderManager::InvalidateReservations()
{
  ++m_reservationEpoch;
  for (int index = NUM_BUFFERS - 1; index >= 0; --index)
  {
    if (m_reservations[index] != 0)
    {
      m_reservations[index] = 0;
      m_free.push_front(index);
    }
  }
  m_presentevent.notifyAll();
}

bool CRenderManager::Supports(ERENDERFEATURE feature) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(feature);
  else
    return false;
}

bool CRenderManager::Supports(ESCALINGMETHOD method) const
{
  std::unique_lock<CCriticalSection> lock(m_statelock);
  if (m_pRenderer)
    return m_pRenderer->Supports(method);
  else
    return false;
}

int CRenderManager::WaitForBuffer(BufferReservation& reservation,
                                volatile std::atomic_bool& bStop,
                                std::chrono::milliseconds timeout)
{
  reservation = BufferReservation{};
  std::unique_lock<CCriticalSection> lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
  {
    // Reserve does not need main processing, renderer slots or an active GUI.
    auto presenter = m_amlPresenter;
    lock.unlock();
    const auto serial = presenter->queue->Reserve(timeout);
    lock.lock();
    if (!serial || bStop || presenter != m_amlPresenter)
    {
      if (serial)
        presenter->queue->Cancel(serial);
      return -1;
    }
    reservation.m_owner = this;
    reservation.m_index = -1;
    reservation.m_asyncOwner = presenter;
    reservation.m_serial = serial;
    const auto stats = presenter->queue->Stats();
    return stats.queued + stats.discard;
  }
#endif
  const uint64_t epoch = m_reservationEpoch;

  // check if gui is active and discard buffer if not
  // this keeps videoplayer going
  if (!m_bRenderGUI || !g_application.GetRenderGUI())
  {
    m_bRenderGUI = false;
    double presenttime = 0;
    double clock = m_dvdClock.GetClock();
    if (!m_queued.empty())
    {
      int idx = m_queued.front();
      presenttime = m_Queue[idx].pts;
    }
    else
      presenttime = clock + 0.02;

    auto sleeptime = std::chrono::milliseconds(static_cast<int>((presenttime - clock) * 1000));
    if (sleeptime < 0ms)
      sleeptime = 0ms;
    sleeptime = std::min(sleeptime, 20ms);
    m_presentevent.wait(lock, sleeptime);
    if (epoch != m_reservationEpoch)
      return 0; // The interrupted no-GUI request still must not wait for capacity.
    DiscardBuffer();
    ReserveBuffer(reservation);
    return 0;
  }

  XbmcThreads::EndTime<> endtime{timeout};
  while(m_free.empty())
  {
    m_presentevent.wait(lock, std::min(50ms, timeout));
    if (endtime.IsTimePast() || bStop || epoch != m_reservationEpoch)
    {
      return -1;
    }
  }

  ReserveBuffer(reservation);

  // return buffer level
  return m_queued.size() + m_discard.size();
}

void CRenderManager::UpdateAudioLatencyTweak(double audioLatency)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
  m_audioLatencyTweak = audioLatency;
}

void CRenderManager::PrepareNextRender()
{
  bool pausedStep = false;
  bool forwardStep = false;
#if defined(HAS_LIBAMCODEC)
  bool paused;
  int64_t advanceCount;
  const double frameOnScreen = m_dvdClock.GetClock(paused, advanceCount);
  int64_t consumedAdvances = advanceCount;
  if (auto* aml = dynamic_cast<CRendererAML*>(m_pRenderer); aml && m_presentstarted)
  {
    const auto* buffer = dynamic_cast<CAMLVideoBuffer*>(aml->PresentationBuffer(m_presentsource));
    const auto codec = buffer ? buffer->Codec() : nullptr;
    // A display fence can reopen; an obsolete decoder epoch cannot hold a pause.
    const bool selectedValid =
        codec && !codec->IsOperationInvalidated(buffer->OperationEpoch());
    const bool frameAdvance = m_dataCacheCore.IsFrameAdvance();
    if (!paused || !frameAdvance)
    {
      m_Queue[m_presentsource].advanceCount = advanceCount;
      m_Queue[m_presentsource].stepBase.reset();
    }
    else if (!selectedValid && buffer && !buffer->WasSubmitted() &&
             m_Queue[m_presentsource].stepBase)
    {
      // A step selection invalidated before it was ever displayed refunds the
      // step, so the next picture (even beyond a PTS gap) can still take it.
      m_Queue[m_presentsource].advanceCount = *m_Queue[m_presentsource].stepBase;
      m_Queue[m_presentsource].stepBase.reset();
    }
    consumedAdvances = m_Queue[m_presentsource].advanceCount;
    if (paused && selectedValid && (!frameAdvance || advanceCount == consumedAdvances) && !m_forceNext)
      return;
    pausedStep = paused && frameAdvance && advanceCount != consumedAdvances && !m_forceNext;
    // A paused clock never reaches a picture beyond a PTS gap; an explicit
    // forward step selects the next picture regardless.
    forwardStep = pausedStep && advanceCount > consumedAdvances;
  }
#else
  const double frameOnScreen = m_dvdClock.GetClock();
#endif
  if (m_queued.empty())
  {
    CLog::Log(LOGERROR, "CRenderManager::PrepareNextRender - asked to prepare with nothing available");
    m_presentstep = PRESENT_IDLE;
    m_presentevent.notifyAll();
    return;
  }

  if (!m_showVideo && !m_forceNext)
    return;

  // Make sure the queued are sorted by pts and no duplicates.
  std::sort(m_queued.begin(), m_queued.end(), [this](int a, int b) { return m_Queue[a].pts < m_Queue[b].pts; });
  auto last = std::unique(m_queued.begin(), m_queued.end());
  m_queued.erase(last, m_queued.end());

  double frametime = 1.0 /
                     static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) *
                     DVD_TIME_BASE;

  m_displayLatency = DVD_MSEC_TO_TIME(
      m_latencyTweak +
      m_audioLatencyTweak -
      m_videoDelay);

  double renderPts = frameOnScreen + m_displayLatency;

  int nextFrameIndex = m_queued.front();
  double nextFramePts = m_Queue[nextFrameIndex].pts;
  if (m_dvdClock.GetClockSpeed() < 0)
    nextFramePts = renderPts;

  if (m_clockSync.m_enabled)
  {
    if (!pausedStep)
    {
      double err = fmod(renderPts - nextFramePts, frametime);
      m_clockSync.m_error += err;
      m_clockSync.m_errCount ++;
      if (m_clockSync.m_errCount > 30)
      {
        double average = m_clockSync.m_error / m_clockSync.m_errCount;
        m_clockSync.m_syncOffset = average;
        m_clockSync.m_error = 0;
        m_clockSync.m_errCount = 0;
        m_dvdClock.SetVsyncAdjust(-average);
      }
    }
    renderPts += frametime / 2 - m_clockSync.m_syncOffset;
  }
  else if (!pausedStep)
  {
    m_dvdClock.SetVsyncAdjust(0);
  }

  CLog::LogFC(LOGDEBUG, LOGAVTIMING,
              "frameOnScreen: {:.3f} renderPts: {:.3f} nextFramePts: {:.3f} -> diff: {:.3f}  render: {:d} "
              "forceNext: {:d}",
              frameOnScreen / DVD_TIME_BASE, renderPts / DVD_TIME_BASE, nextFramePts / DVD_TIME_BASE,
              (renderPts - nextFramePts) / DVD_TIME_BASE, renderPts >= nextFramePts, m_forceNext);

  bool combined = false;
  if (m_presentsourcePast >= 0)
  {
    m_discard.push_back(m_presentsourcePast);
    m_presentsourcePast = -1;
    combined = true;
  }
 
  if (renderPts >= nextFramePts || m_forceNext || forwardStep)
  {
    // push back present source index before other lates to keep order
    if (m_presentstarted) m_discard.push_back(m_presentsource);

    double diff = (renderPts - nextFramePts);
    while (!pausedStep && diff > 62000 && m_queued.size() > 2)
    {
      // skip late frames if possible; if the queue is almost empty, we don't skip
      // even if we should to avoid emptying the queue too fast
      int late = m_queued.front();
      m_queued.pop_front();

      m_discard.push_back(late);
      m_QueueSkip++;

      diff = (renderPts - m_Queue[m_queued.front()].pts);
    }

    int idx = m_queued.front();

    m_lateframes = static_cast<int>(std::max(0.0, diff / frametime));
    m_presentstep = PRESENT_FLIP;
    m_presentsource = idx;
#if defined(HAS_LIBAMCODEC)
    m_Queue[m_presentsource].advanceCount =
        pausedStep ? consumedAdvances + (advanceCount > consumedAdvances ? 1 : -1) : advanceCount;
    m_Queue[m_presentsource].stepBase =
        pausedStep ? std::optional<int64_t>(consumedAdvances) : std::nullopt;
#endif
    m_presentstarted = true;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts;
    m_presentevent.notifyAll();

  }
  else if (!combined && renderPts > (nextFramePts - frametime))
  {
    m_lateframes = 0;
    m_presentstep = PRESENT_FLIP;
    // Before the first presentation, source 0 is only a placeholder. It is
    // not a past frame and may alias the new source or an unpublished slot.
    m_presentsourcePast = m_presentstarted ? m_presentsource : -1;
    m_presentsource = m_queued.front();
#if defined(HAS_LIBAMCODEC)
    m_Queue[m_presentsource].advanceCount =
        pausedStep ? consumedAdvances + (advanceCount > consumedAdvances ? 1 : -1) : advanceCount;
    m_Queue[m_presentsource].stepBase =
        pausedStep ? std::optional<int64_t>(consumedAdvances) : std::nullopt;
#endif
    m_presentstarted = true;
    m_queued.pop_front();
    m_presentpts = m_Queue[m_presentsource].pts - frametime / 2;
    m_presentevent.notifyAll();
  }

  if (m_presentstarted) m_dataCacheCore.SetRenderPts(m_Queue[m_presentsource].pts);

}

void CRenderManager::DiscardBuffer()
{
  std::unique_lock<CCriticalSection> lock2(m_presentlock);
  InvalidateReservations();
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    m_amlPresenter->queue->Discard();
#endif

  while(!m_queued.empty())
  {
    m_discard.push_back(m_queued.front());
    m_queued.pop_front();
  }

  // Explicit discard cancels a selected field as well as queued work. After a
  // decoder reset its old epoch can never regain native admission; fresh
  // pictures must be allowed to replace it. Keep the slot until replacement.
  m_presentstep = PRESENT_IDLE;
  m_presentevent.notifyAll();
}

bool CRenderManager::GetStats(int &lateframes, double &pts, int &queued, int &discard)
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
  {
    const auto stats = m_amlPresenter->queue->Stats();
    lateframes = stats.late;
    pts = stats.pts;
    queued = stats.queued;
    discard = stats.discard;
    return true;
  }
#endif
  lateframes = m_lateframes / 10;
  pts = m_presentpts - m_displayLatency;
  queued = m_queued.size();
  discard  = m_discard.size();
  return true;
}

double CRenderManager::GetRenderPts()
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    return m_amlPresenter->queue->RenderPts();
#endif
  return (m_presentpts - m_displayLatency);
}

double CRenderManager::GetFramePts()
{
  std::unique_lock<CCriticalSection> lock(m_presentlock);
#if defined(HAS_LIBAMCODEC)
  if (m_amlPresenter)
    return m_amlPresenter->queue->Stats().framePts;
#endif
  return m_presentpts;
}

void CRenderManager::CheckEnableClockSync()
{
  // refresh rate can be a multiple of video fps
  double diff = 1.0;
  bool refClockRunning = false;

  if (m_fps != 0)
  {
    double fps = static_cast<double>(m_fps);
    double refreshrate, clockspeed;
    int missedvblanks;
    refClockRunning = m_dvdClock.GetClockInfo(missedvblanks, clockspeed, refreshrate);
    if (refClockRunning)
    {
      fps *= clockspeed;
    }

    diff = static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()) / fps;
    if (diff < 1.0)
      diff = 1.0 / diff;

    // Calculate distance from nearest integer proportion
    diff = std::abs(std::round(diff) - diff);
  }

  // Upstream semantics (sync the clock to vsync phase when fps is an integer
  // ratio of the refresh rate), additionally gated on the vsync reference
  // clock actually driving CDVDClock: with the clock on system time the
  // fmod-phase average in PrepareNextRender is noise and SetVsyncAdjust would
  // quantize audio corrections against a cadence nothing is locked to.
  if (refClockRunning && diff < 0.0005)
  {
    m_clockSync.m_enabled = true;
  }
  else
  {
    m_clockSync.m_enabled = false;
    m_dvdClock.SetVsyncAdjust(0);
  }

  m_playerPort->UpdateClockSync(m_clockSync.m_enabled);
}

#if defined(HAS_LIBAMCODEC)
void CRenderManager::RestoreAMLPresenter(uint64_t lifecycle, uint64_t flush,
                                       const std::shared_ptr<CAMLCodec>& codec, uint64_t epoch)
{
  std::unique_lock<CCriticalSection> state(m_statelock);
  std::unique_lock<CCriticalSection> present(m_presentlock);
  std::unique_lock<CCriticalSection> data(m_datalock);
  auto* aml = dynamic_cast<CRendererAML*>(m_pRenderer);
  if (m_closing || lifecycle != m_lifecycleGeneration || flush != m_flushGeneration ||
      m_renderState != STATE_CONFIGURED || m_amlPresenter || !m_amlIndependentPresenter ||
      !aml || aml->PresenterCodec() != codec || codec->GetOperationEpoch() != epoch ||
      codec->IsOperationInvalidated(epoch) || !m_processInfoLifetime ||
      !(m_picture.stereoMode.empty() || m_picture.stereoMode == "mono") ||
      CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() != RENDER_STEREO_MODE_OFF)
    return;
  const auto owner = codec->GetDiagnostics();
  if (!owner.mainOwner || owner.transferring)
    return;

  std::shared_ptr<CAMLPresenter::Frame> current;
  std::vector<std::shared_ptr<CAMLPresenter::Frame>> queued;
  std::vector<int> imported;
  auto copy = [&](int index) -> std::shared_ptr<CAMLPresenter::Frame> {
    auto* buffer = dynamic_cast<CAMLVideoBuffer*>(aml->PresentationBuffer(index));
    if (!buffer || buffer->Codec() != codec || buffer->OperationEpoch() != epoch)
      return {};
    VideoPicture picture;
    picture.SetParams(m_picture);
    picture.videoBuffer = buffer;
    buffer->Acquire();
    picture.pts = m_Queue[index].pts;
    picture.amlFrameL5 = m_Queue[index].liveL5;
    auto observation = std::make_shared<CAMLPresenterSession::OverlayObservation>();
    observation->overlays = m_overlays.GetOverlays(index);
    observation->liveL5 = picture.amlFrameL5;
    observation->field = m_Queue[index].presentfield;
    observation->method = static_cast<CAMLPresenter::Method>(m_Queue[index].presentmethod);
    imported.push_back(index);
    auto frame = std::make_shared<CAMLPresenterSession::Frame>(picture, std::move(observation));
    frame->advanceCount = m_Queue[index].advanceCount;
    return frame;
  };
  if (m_presentstarted)
  {
    current = copy(m_presentsource);
    if (!current)
      return;
  }
  for (int index : m_queued)
  {
    auto frame = copy(index);
    if (!frame)
      return;
    queued.push_back(std::move(frame));
  }
  // Retire discarded/past slots while main still owns the native obligation.
  // Only reference release is permitted for the imported current/FIFO slots.
  for (int i = 0; i < m_QueueSize; ++i)
  {
    if (std::find(imported.begin(), imported.end(), i) == imported.end())
      aml->ReleaseBuffer(i);
  }
  std::shared_ptr<CAMLPresenterSession> presenter;
  try
  {
    presenter = std::make_shared<CAMLPresenterSession>(
        codec, m_dvdClock, m_QueueSize, m_processInfoLifetime,
        [this](bool enabled) { m_playerPort->UpdateClockSync(enabled); },
        [this](double pts) { m_dataCacheCore.SetRenderPts(pts); },
        [this] { return m_dataCacheCore.IsFrameAdvance(); },
        std::move(current), std::move(queued), aml->PreviousPts());
  }
  catch (const std::exception& error)
  {
    CLog::Log(LOGERROR, "AML skin reload restoration failed: {}", error.what());
    return;
  }
  aml->ReleasePresentationReferences();
  ClearFrameSelection();
  InvalidateReservations();
  m_queued.clear();
  m_discard.clear();
  m_free.clear();
  m_presentstarted = false;
  m_presentsource = 0;
  m_presentsourcePast = -1;
  m_presentstep = PRESENT_IDLE;
  for (int i = 0; i < m_QueueSize; ++i)
    m_free.push_back(i);
  m_amlPresenter = std::move(presenter);
  m_amlPresenter->queue->Show(m_showVideo);
  if (UpdateAMLPresenter())
    LogAMLPresenter("skin-reload-restored", true);
  m_presentevent.notifyAll();
}

bool CRenderManager::UpdateAMLPresenter()
{
  std::unique_lock<CCriticalSection> state(m_statelock);
  std::unique_lock<CCriticalSection> present(m_presentlock);
  if (!m_amlPresenter)
    return false;
  const auto wait = CServiceBroker::GetWinSystem()->SetNativeGuiWait(
      m_amlPresenter->RequiresNativeGuiWait());
  if (wait == CWinSystemBase::NativeGuiWaitResult::FAILED)
  {
    LogAMLPresenter("native-wait-fallback", true);
    StopAMLPresenter(true);
    return false;
  }
  LogAMLPresenter("periodic");
  auto* renderer = static_cast<CRendererAML*>(m_pRenderer);
  CRect source, destination;
  const auto generation = renderer->PrepareIndependentControl(source, destination);
  m_amlPresenter->SetRealtime(m_realtimeStream);
  m_amlPresenter->SetFullscreen(CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo());
  m_amlPresenter->SetTiming(
      static_cast<double>(CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS()),
      static_cast<double>(m_fps),
      DVD_MSEC_TO_TIME(m_latencyTweak + m_audioLatencyTweak - m_videoDelay));
  m_amlPresenter->queue->SetControl(generation);
  m_amlPresenter->ApplyControl(source, destination);
  m_QueueSkip = m_amlPresenter->queue->Skipped();
  if (wait == CWinSystemBase::NativeGuiWaitResult::READY)
    m_amlPresenter->Authorize();
  return true;
}

void CRenderManager::LogAMLPresenter(const char* event, bool transition)
{
  if (transition)
    CLog::Log(LOGINFO, "p3i-presenter render={} event={}", m_diagnosticId, event);
  if (!PLAYBACK_DIAGNOSTICS::Enabled())
  {
    m_amlPresenter->mainService = {};
    return;
  }
  const auto q = m_amlPresenter->queue->Diagnostics();
  const auto report = m_amlPresenter->mainService.Observe(q.sample, transition);
  if (!transition && !report)
    return;
  const auto a = m_amlPresenter->AdmissionDiagnostics();
  const auto& p = q.sample.progress;
  CLog::Log(LOGDEBUG,
            "p3i-presenter t_us={} render={} event={} session={} epoch={} request={} owner_gen={} "
            "main_owner={} transferring={} phase={} native={} display={} fences={}/{}/{} "
            "native_phase={} native_age_us={} display_phase={} control_pending={} "
            "cpu={} cpu_sample_us={} wake_late_max_us={} loop_gap_max_us={} cadence_missed={} skip_events_lost={} leases={}/{} control={}/{} pending_us={} operation={}:{}us "
            "capacity={} outstanding={} queued={} reserved={} retiring={} show={} speed={} clock={} next_pts={} skipped={} late={} "
            "published={} selected={} submit_consumed={} pass_complete={} polls={} retired={} discarded={} "
            "qbuf_calls={} drop_calls={} qbuf_errors={} blocked={} qbuf_us={} poll(ready/timeout/error/other/us)={}/{}/{}/{}/{} "
            "native_us={}/{}/{} control_us={} main_control_wait_us={} hold_us={} active_us={} denied={}",
            q.sample.atUs, m_diagnosticId, event, a.id, a.epoch, a.request, a.owner,
            a.mainOwner, a.transferring, static_cast<int>(q.phase), a.native, a.display,
            a.fenced, a.displayFenced, a.nativeFenced, a.nativePhase, a.nativeUs, a.displayPhase, a.controlPending, q.sampledCpu, q.cpuSampleUs, q.wakeLateMaxUs, q.loopGapMaxUs, q.missedDeadlines, q.lostSkipEpisodes, a.active, a.retiring,
            q.control, q.applied, q.pendingControlUs, q.operation, q.operationUs,
            q.capacity, q.outstanding, q.queued, q.reservations, q.retiring, q.show, q.speed, q.clock, q.nextPts, q.skipped, q.late,
            p.published, p.selected, p.qbufAttempts, p.completed, p.polls, p.retired, p.discarded,
            a.qbufCalls, a.dropCalls, a.qbufErrors, p.blocked, a.qbufUs,
            a.pollReady, a.pollTimeout, a.pollError, a.pollOther, a.pollUs,
            p.submitUs, p.pollUs, p.retireUs, p.controlUs,
            a.controlWaitUs, a.controlHoldUs, a.controlActiveUs, a.controlDenied);
  const auto clock = m_amlPresenter->ClockDiagnostics();
  if (clock.lost)
    CLog::Log(LOGDEBUG, "p3i-clock render={} session={} events_lost={} through_serial={}",
              m_diagnosticId, a.id, clock.lost, clock.serial);
  for (const auto& change : clock.events)
  {
    CLog::Log(LOGDEBUG,
              "p3i-clock render={} session={} serial={} t_us={} absolute={} target={} "
              "correction={} error_us={} adjustment_us={} vsync_adjust_us={}",
              m_diagnosticId, a.id, change.serial, change.atUs, change.absolute, change.target,
              change.correction, change.error, change.adjustment, change.vsync);
  }
  for (const auto& skip : m_amlPresenter->queue->TakeSkipEpisodes())
  {
    CLog::Log(LOGDEBUG,
              "p3i-presenter-skip render={} session={} episode={} t_us={} epoch={} count={} "
              "queued={} clock={} pts={} render_pts={} diff_us={} refresh={} latency_us={} "
              "speed={} sync={} sync_offset_us={} loop_gap_us={} wake_late_us={}",
              m_diagnosticId, a.id, skip.serial, skip.atUs, skip.epoch, skip.count, skip.queued,
              skip.timing.clock, skip.pts, skip.render, skip.render - skip.pts,
              skip.timing.refresh, skip.timing.latency, skip.timing.speed, skip.timing.sync,
              skip.syncOffset, skip.loopGapUs, skip.wakeLateUs);
  }
  if (report && report->gaps)
  {
    const auto& gap = report->worst;
    const auto& delta = gap.progress;
    CLog::Log(LOGDEBUG,
              "p3i-presenter-gap render={} session={} gaps={} from_us={} to_us={} duration_us={} "
              "published={} selected={} submit_consumed={} pass_complete={} polls={} retired={} "
              "discarded={} blocked={} native_us={}/{}/{} control_completed_us={}",
              m_diagnosticId, a.id, report->gaps, gap.fromUs, gap.toUs, gap.toUs - gap.fromUs,
              delta.published, delta.selected, delta.qbufAttempts, delta.completed, delta.polls,
              delta.retired, delta.discarded, delta.blocked,
              delta.submitUs, delta.pollUs, delta.retireUs, delta.controlUs);
  }
}

void CRenderManager::StopAMLPresenter(bool migrate)
{
  std::unique_lock<CCriticalSection> present(m_presentlock);
  if (!m_amlPresenter)
    return;
  // The worker never takes any RenderManager lock, invokes main, or waits for
  // its control receipt while stopping. Native return time remains unbounded.
  LogAMLPresenter(migrate ? "stop-migrate-begin" : "stop-retire-begin", true);
  if (!m_amlPresenter->Stop())
  {
    LogAMLPresenter("stop-failed", true);
    throw std::runtime_error("AML presentation owner did not return to main");
  }
  LogAMLPresenter("stop-owner-returned", true);
  CServiceBroker::GetWinSystem()->SetNativeGuiWait(false);
  auto consumedAdvances = m_amlPresenter->queue->ConsumedAdvanceCount();
  auto frames = m_amlPresenter->queue->TakeFrames();
  static_cast<CRendererAML*>(m_pRenderer)->ResumeIndependentPresentation(m_amlPresenter->queue->PreviousPts());
  m_amlPresenter.reset();
  m_clockSync.Reset();
  m_dvdClock.SetVsyncAdjust(0);
  ClearFrameSelection();
  InvalidateReservations();
  m_queued.clear();
  m_discard.clear();
  m_free.clear();
  m_presentstarted = false;
  m_presentsource = 0;
  m_presentsourcePast = -1;
  m_presentstep = PRESENT_IDLE;
  for (int i = 0; i < m_QueueSize; ++i)
    m_free.push_back(i);
  if (migrate)
  {
    for (const auto& record : frames)
    {
      auto frame = std::static_pointer_cast<CAMLPresenterSession::Frame>(record);
      if (frame->buffer->Codec()->IsOperationInvalidated(frame->epoch))
      {
        // An invalidated selection refunds a step it never displayed.
        if (!m_presentstarted && frame->stepBase)
          consumedAdvances = frame->stepBase;
        continue;
      }
      const int index = m_free.front();
      m_free.pop_front();
      auto overlays = std::static_pointer_cast<const CAMLPresenterSession::OverlayObservation>(frame->observation);
      m_pRenderer->AddVideoPicture(frame->picture, index);
      m_overlays.SetOverlays(overlays->overlays, index);
      m_Queue[index] = {frame->pts, overlays->field, static_cast<EPRESENTMETHOD>(frame->method),
                        frame->picture.amlFrameL5,
                        frame->overlayContent == CAMLPresenter::OverlayContent::TEXT,
                        frame->advanceCount, std::nullopt};
      if (!m_presentstarted)
      {
        // Queued pictures carry no step accounting; the first one shown in
        // place of the presenter's picture inherits its consumed count.
        if (consumedAdvances)
          m_Queue[index].advanceCount = *consumedAdvances;
        m_presentsource = index;
        m_presentstarted = true;
        m_presentpts = frame->pts;
      }
      else
        m_queued.push_back(index);
    }
    m_presentstep = m_queued.empty() ? PRESENT_IDLE : PRESENT_READY;
  }
  m_presentevent.notifyAll();
}
#endif
