/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "DebugRenderer.h"
#include "RenderLifecycle.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodec.h"
#include "cores/DataCacheCore.h"
#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayRenderer.h"
#include "cores/VideoSettings.h"
#include "application/ApplicationPlayer.h"
#include "threads/CriticalSection.h"
#include "threads/Event.h"
#include "threads/SystemClock.h"
#include "utils/Geometry.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/StreamDetails.h"
#include "windowing/Resolution.h"
#include "windowing/amlogic/AMLNativeTransaction.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <list>
#include <map>
#include <optional>

#include "PlatformDefs.h"

class CRenderCapture;
class CDVDOverlayGroup;
struct VideoPicture;

class CWinRenderer;
class CLinuxRenderer;
class CLinuxRendererGL;
class CLinuxRendererGLES;
class CRenderManager;
class CAMLPresenterSession;
class CAMLCodec;

class IRenderMsg
{
  friend CRenderManager;
public:
  virtual ~IRenderMsg() = default;
protected:
  virtual void VideoParamsChange() = 0;
  virtual void GetDebugInfo(std::string &audio, std::string &video, std::string &general) = 0;
  virtual void UpdateClockSync(bool enabled) = 0;
  virtual void UpdateRenderInfo(CRenderInfo &info) = 0;
  virtual void UpdateRenderBuffers(int queued, int discard, int free) = 0;
  virtual void UpdateGuiRender(bool gui) = 0;
  virtual void UpdateVideoRender(bool video) = 0;
  virtual CVideoSettings GetVideoSettings() const = 0;
};

class CRenderManager
{
public:
  CRenderManager(CDVDClock &clock, IRenderMsg *player);
  virtual ~CRenderManager();

  void SetProcessInfoLifetime(std::shared_ptr<const void> lifetime)
  { m_processInfoLifetime = std::move(lifetime); }

  uint64_t DiagnosticId() const { return m_diagnosticId; }

  // A producer-stack reservation must not outlive its render manager.
  // Destruction cancels unpublished capacity; it never calls the renderer.
  class BufferReservation
  {
  public:
    BufferReservation() = default;
    ~BufferReservation();
    BufferReservation(const BufferReservation&) = delete;
    BufferReservation& operator=(const BufferReservation&) = delete;
    BufferReservation(BufferReservation&& other) noexcept;
    BufferReservation& operator=(BufferReservation&& other) noexcept;

  private:
    friend class CRenderManager;
    CRenderManager* m_owner{nullptr};
    int m_index{-1};
    uint64_t m_serial{0};
#if defined(HAS_LIBAMCODEC)
    std::shared_ptr<CAMLPresenterSession> m_asyncOwner;
#endif
  };

  // Functions called from render thread
  void GetVideoRect(CRect& source, CRect& dest, CRect& view) const;
  float GetAspectRatio() const;
  void FrameMove();
  void SetPausedMenu(std::shared_ptr<const CDVDOverlayGroup> menu)
  {
    m_pausedMenu = std::move(menu);
  }
  void FrameWait(std::chrono::milliseconds duration);
  void Render(bool clear, DWORD flags = 0, DWORD alpha = 255, bool gui = true);
  bool IsVideoLayer();
  bool IsVideoPresentationIndependent() const;
  RESOLUTION GetResolution();
  void UpdateResolution(bool force = false);
  void TriggerUpdateResolution(float fps, int width, int height, std::string &stereomode);
  void TriggerUpdateResolutionHdr(StreamHdrType m_hdrType);
  void SetViewMode(int iViewMode);
  bool PreInit();
  bool UnInit();
  std::shared_ptr<CRenderLifecycle::Request> RequestUnInit();
  void ProcessLifecycleRequests();
  bool Flush(bool wait, bool saveBuffers);
  bool FlushForSkinReload(std::function<void()>& restore);
  std::shared_ptr<CRenderLifecycle::Request> RequestFlush(bool saveBuffers, bool newSession = false);
  bool IsConfigured() const;
  void ToggleDebug();
  void ToggleDebugVideo();

  /*!
   * \brief Set the subtitle vertical position,
   * it depends on current screen resolution
   * \param value The subtitle position in pixels
   * \param save If true, the value will be saved to resolution info
   */
  void SetSubtitleVerticalPosition(const int value, bool save);
  void SetSubtitleEnabled(bool enabled) { m_subtitleEnabled.store(enabled); }

  unsigned int AllocRenderCapture();
  void ReleaseRenderCapture(unsigned int captureId);
  void StartRenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags);
  bool RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size);

  // Functions called from GUI
  bool Supports(ERENDERFEATURE feature) const;
  bool Supports(ESCALINGMETHOD method) const;

  int GetSkippedFrames()  { return m_QueueSkip; }

  CRenderLifecycle::Status Configure(const VideoPicture& picture,
                                     float fps,
                                     unsigned int orientation,
                                     StreamHdrType hdrType,
                                     int buffers = 0);
  bool AddVideoPicture(BufferReservation& reservation,
                       const VideoPicture& picture,
                       OVERLAY::CRenderer::OverlayBatch overlays,
                       volatile std::atomic_bool& bStop,
                       EINTERLACEMETHOD deintMethod,
                       bool wait);
  void ShowVideo(bool enable);

  /**
   * Reserve capacity before collecting overlays and publishing a picture.
   * Returns the buffer level, or -1 on timeout/abort. With the GUI inactive,
   * returns 0 after the existing bounded wait even if no slot can be reserved;
   * AddVideoPicture then rejects the empty reservation without waiting.
   */
  int WaitForBuffer(BufferReservation& reservation,
                    volatile std::atomic_bool& bStop,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(100));

  /**
   * Can be called by player for lateness detection. This is done best by
   * looking at the end of the queue.
   */
  bool GetStats(int &lateframes, double &pts, int &queued, int &discard);

  double GetRenderPts();
  double GetFramePts();

  /**
   * Video player call this on flush in oder to discard any queued frames
   */
  void DiscardBuffer();

  void SetDelay(int delay) { m_videoDelay = delay; }
  void SetRealtimeStream(bool realtime) { m_realtimeStream = realtime; }
  int GetDelay() { return m_videoDelay; }

  void SetVideoSettings(const CVideoSettings& settings);

  void UpdateAudioLatencyTweak(double audioLatency);

protected:

  void PrepareNextRender();
  bool IsPresenting();
  bool IsGuiLayer();

  bool Configure();
  bool ContinueDeferredDV(bool staleOnly);
  void CancelDeferredDV();
  bool m_deferredDVResolutionAttempted{false}; // reset before each FrameMove resolution attempt
  std::shared_ptr<const void> m_deferredDVSession;
  std::unique_ptr<CAMLNativeTransaction> m_deferredDVNative; // original main owner only
  void AdvanceSessionOnMain();
  void PreInitOnMain();
  void UnInitOnMain();
  bool FlushOnMain(bool saveBuffers);
  std::shared_ptr<CRenderLifecycle> m_lifecycle;
  std::shared_ptr<CRenderLifecycle::Request> m_configRequest;
  bool m_configuredFramePending{false};
  std::atomic<bool> m_closing{false};
  uint64_t m_lifecycleGeneration{0};
  uint64_t m_flushGeneration{0};
  void CreateRenderer();
  void DeleteRenderer();
  void ManageCaptures();

  void UpdateLatencyTweak();
  void CheckEnableClockSync();

  CBaseRenderer *m_pRenderer = nullptr;
  OVERLAY::CRenderer m_overlays;
  std::shared_ptr<const CDVDOverlayGroup> m_pausedMenu; // GUI thread only
  CDebugRenderer m_debugRenderer;
  mutable CCriticalSection m_statelock;
  CCriticalSection m_resolutionlock;
  CCriticalSection m_presentlock;
  CCriticalSection m_datalock;
  // Main-owned completion of window work; readiness may arrive on a later Present.
  struct AppliedResolution
  {
    float fps;
    unsigned int width;
    unsigned int height;
    std::string videoStereoMode;
    StreamHdrType hdrType;
    RESOLUTION resolution;
    int stereoMode;
    uint64_t displayGeneration;

    bool Matches(const AppliedResolution& other) const
    {
      return fps == other.fps && width == other.width && height == other.height &&
             videoStereoMode == other.videoStereoMode && hdrType == other.hdrType &&
             resolution == other.resolution && stereoMode == other.stereoMode &&
             displayGeneration == other.displayGeneration;
    }
  };
  std::optional<AppliedResolution> m_appliedResolution;
  bool m_bTriggerUpdateResolution = false;
  bool m_bRenderGUI = true;
  bool m_renderedOverlay = false;
  bool m_renderDebug = false;
  bool m_renderDebugVideo = false;
  XbmcThreads::EndTime<> m_debugTimer;
  std::atomic_bool m_showVideo = {false};

  enum EPRESENTSTEP
  {
    PRESENT_IDLE     = 0
  , PRESENT_FLIP
  , PRESENT_FRAME
  , PRESENT_FRAME2
  , PRESENT_READY
  };

  enum EPRESENTMETHOD
  {
    PRESENT_METHOD_SINGLE = 0,
    PRESENT_METHOD_BLEND,
    PRESENT_METHOD_BOB,
  };

  enum ERENDERSTATE
  {
    STATE_UNCONFIGURED = 0,
    STATE_CONFIGURING,
    STATE_CONFIGURED,
  };
  ERENDERSTATE m_renderState = STATE_UNCONFIGURED;

  /// Display latency tweak value from AdvancedSettings for the current refresh rate and resolution, and audio
  /// in milliseconds
  double m_latencyTweak = 0.0;
  double m_audioLatencyTweak = 0.0;
  /// Display latency updated in PrepareNextRender in DVD clock units, includes m_latencyTweak
  double m_displayLatency = 0.0;
  std::atomic_int m_videoDelay = {};
  std::atomic_bool m_realtimeStream{false};

  int m_QueueSize = 2;
  int m_QueueSkip = 0;

  struct SPresent
  {
    double         pts;
    EFIELDSYNC     presentfield;
    EPRESENTMETHOD presentmethod;
    AML_FRAME_L5::Bounds liveL5;
#if defined(HAS_LIBAMCODEC)
    bool timedText{false};
    int64_t advanceCount{0};
    // Consumed count before the paused step that selected this picture.
    std::optional<int64_t> stepBase{};
#endif
  } m_Queue[NUM_BUFFERS]{};

  // Selection identity and list membership are stable until the next FrameMove
  // or main-thread lifecycle cancellation. Payloads are still shared; this is
  // not an immutable draw result or an asynchronous renderer-buffer lease.
  struct FrameSelection
  {
    int source;
    int past;
    SPresent present;
    OVERLAY::CRenderer::OverlayBatch overlays;
  };
  std::shared_ptr<const FrameSelection> m_frameSelection;

  struct VideoRenderPass
  {
    bool clear;
    DWORD flags;
    DWORD alpha;
  };

  // Per-Render values, not a buffer lease. BOB's step is sampled at the actual
  // draw, independently of the longer-lived FrameSelection. These inputs are
  // consumed synchronously; backend geometry still evaluates in RenderUpdate.
  struct PreparedVideoDraw
  {
    int source;
    int past;
    std::array<VideoRenderPass, 2> passes{};
    unsigned int count{1};
  };

  static PreparedVideoDraw PrepareVideoDraw(const FrameSelection& frame,
                                           EPRESENTSTEP step,
                                           bool clear,
                                           DWORD flags,
                                           DWORD alpha);
  bool SubmitVideoDraw(const PreparedVideoDraw& draw);

  std::deque<int> m_free;
  std::deque<int> m_queued;
  std::deque<int> m_discard;

  std::unique_ptr<VideoPicture> m_pConfigPicture;

  VideoPicture m_picture{};

  float m_fps = 0.0;
  unsigned int m_orientation = 0;
  StreamHdrType m_hdrType = StreamHdrType::HDR_TYPE_NONE;
  StreamHdrType m_hdrType_override = StreamHdrType::HDR_TYPE_NONE;
  bool m_hdrOverrideApplied{false};
  std::shared_ptr<const void> m_hdrOverrideSession; // main thread only
  int m_NumberBuffers = 0;
  int m_lateframes = -1;
  double m_presentpts = 0.0;
  EPRESENTSTEP m_presentstep = PRESENT_IDLE;
  XbmcThreads::EndTime<> m_presentTimer;
  bool m_forceNext = false;
  bool m_presentstarted = false;
  int m_presentsource = 0;
  int m_presentsourcePast = -1;
  XbmcThreads::ConditionVariable m_presentevent;
  CDVDClock &m_dvdClock;
  IRenderMsg *m_playerPort;

  struct CClockSync
  {
    void Reset();
    double m_error;
    int m_errCount;
    double m_syncOffset;
    bool m_enabled;
  };
  CClockSync m_clockSync;

  void RenderCapture(CRenderCapture* capture);
  void RemoveCaptures();
  CCriticalSection m_captCritSect;
  std::map<unsigned int, CRenderCapture*> m_captures;
  static unsigned int m_nextCaptureId;
  unsigned int m_captureWaitCounter = 0;
  //set to true when adding something to m_captures, set to false when m_captures is made empty
  //std::list::empty() isn't thread safe, using an extra bool will save a lock per render when no captures are requested
  bool m_hasCaptures = false;

private:
  const uint64_t m_diagnosticId{PLAYBACK_DIAGNOSTICS::NextId()};
  std::shared_ptr<const void> m_processInfoLifetime;
#if defined(HAS_LIBAMCODEC)
  // Sampled by main at playback PreInit; GUI changes do not transfer a live owner.
  bool m_amlIndependentPresenter{false};
  std::shared_ptr<CAMLPresenterSession> m_amlPresenter;
  bool UpdateAMLPresenter();
  bool HasUpcomingAMLText(double pts);
  void StopAMLPresenter(bool migrate);
  void RestoreAMLPresenter(uint64_t lifecycle, uint64_t flush,
                           const std::shared_ptr<CAMLCodec>& codec, uint64_t epoch);
  void LogAMLPresenter(const char* event, bool transition = false);
#endif
  // Called synchronously by FrameMove on the application thread.
  void ProcessPresentationQueue();
  void SelectFrame();
  void ClearFrameSelection();
  void UpdateGuiPresentationState(bool firstFrame);

  // Reserve/Invalidate/Retire are called with m_presentlock held.
  void ReserveBuffer(BufferReservation& reservation);
  void CancelReservation(BufferReservation& reservation);
  void InvalidateReservations();
  void RetireBuffer(int index);
  std::array<uint64_t, NUM_BUFFERS> m_reservations{};
  uint64_t m_nextReservation{0};
  uint64_t m_reservationEpoch{0};

  CRect CalcOverlayActiveArea(CRect& src, CRect& dst, CRect& view, bool useActiveArea, double pts);
  CRect CalcPictureActiveArea(const CRect& src, const CRect& dst, const CRect& view,
                             double pts, bool canvasOverride, bool allowSubtitleEstimate = false,
                             const AML_FRAME_L5::Bounds& liveL5 = {});
  void UpdateActivePicture();

  std::atomic_bool m_subtitleEnabled{false};
  CDataCacheCore &m_dataCacheCore;
  std::shared_ptr<const CApplicationPlayer> m_appPlayer;
};
