/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cores/VideoPlayer/DVDClock.h"
#include "threads/PerformanceCores.h"
#include "utils/log.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/VideoRenderers/AMLPresenter.h"
#include "cores/VideoPlayer/VideoRenderers/BaseRenderer.h"
#include "cores/VideoPlayer/VideoRenderers/OverlayRenderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>

inline bool IsAMLTimedText(const OVERLAY::CRenderer::SElement& item)
{
  // FFmpeg emits IMAGE for bitmap subtitles and NONE to clear them.
  // Both need the same GUI lookahead as text when video is presented independently.
  return item.overlay_dvd && !item.overlay_dvd->IsDiscMenuOverlay() &&
         (item.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_SSA) ||
          item.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_TEXT) ||
          item.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_IMAGE) ||
          item.overlay_dvd->IsOverlayType(DVDOVERLAY_TYPE_NONE));
}

inline bool IsAMLTimedTextBatch(const OVERLAY::CRenderer::OverlayBatch& overlays)
{
  return !overlays.empty() && std::all_of(overlays.begin(), overlays.end(), IsAMLTimedText);
}

// Original-session adapter. Destruction joins before releasing the clock owner;
// codecs keep ProcessInfo alive even if a deferred pool return outlives playback.
class CAMLPresenterSession
{
public:
  struct OverlayObservation
  {
    OVERLAY::CRenderer::OverlayBatch overlays;
    EFIELDSYNC field{FS_NONE};
    CAMLPresenter::Method method{CAMLPresenter::Method::SINGLE};
    AML_FRAME_L5::Bounds liveL5;
  };
  struct Frame final : CAMLPresenter::Frame
  {
    VideoPicture picture;
    CAMLVideoBuffer* buffer;
    Frame(const VideoPicture& source, std::shared_ptr<const OverlayObservation> overlays)
      : buffer(dynamic_cast<CAMLVideoBuffer*>(source.videoBuffer))
    {
      picture.CopyRef(source);
      pts = source.pts;
      epoch = buffer->OperationEpoch();
      method = overlays->method;
      if (!overlays->overlays.empty())
        overlayContent = IsAMLTimedTextBatch(overlays->overlays)
                             ? CAMLPresenter::OverlayContent::TEXT
                             : CAMLPresenter::OverlayContent::OTHER;
      observation = std::move(overlays);
    }
    Submission Submit(int& previousPts) override
    {
      auto codec = buffer->Codec();
      if (codec->IsOperationInvalidated(epoch))
        return Submission::INVALIDATED;
      auto permit = buffer->AcquirePresentation();
      if (!permit)
        return Submission::BLOCKED;
      if (!buffer->Submit(permit, previousPts))
        return buffer->WasSubmitted() ? Submission::REUSED : Submission::DUPLICATE;
      codec->RefreshDecoderRate(permit);
      return Submission::SUBMITTED;
    }
    bool Poll() override
    {
      m_nativePaced = false;
      auto permit = buffer->AcquirePresentation();
      if (!permit)
        return false;
      pollingSubmitted = buffer->WasSubmitted();
      m_nativePaced = buffer->Poll(permit);
      pollingSubmitted = false;
      return true;
    }
    bool PollPaces() const override { return m_nativePaced; }
    bool Retire() override { return buffer->DropInOrder(); }

  private:
    bool m_nativePaced{false};
  };

  CAMLPresenterSession(std::shared_ptr<CAMLCodec> codec,
                       CDVDClock& clock,
                       size_t capacity,
                       std::shared_ptr<const void> processInfo,
                       std::function<void(bool)> reportClock = {},
                       std::function<void(double)> reportSelection = {},
                       std::function<bool()> frameAdvance = {},
                       std::shared_ptr<CAMLPresenter::Frame> current = {},
                       std::vector<std::shared_ptr<CAMLPresenter::Frame>> queued = {},
                       int previousPts = -1)
    : m_codec(std::move(codec)), m_main(std::this_thread::get_id()), m_clock(clock)
  {
    m_codec->RetainProcessInfo(std::move(processInfo));
    CAMLPresenter::Hooks hooks;
    hooks.enter = [this] {
      PERFORMANCE_CORES::ApplyCurrentThread("aml-presenter", m_codec->GetDiagnostics().id);
    };
    hooks.sampleCpu = [] { return PERFORMANCE_CORES::CurrentCpu(); };
    hooks.start = [this] {
      const bool accepted = m_codec->AcceptPresentationOwner(m_toWorker, true);
      if (accepted)
      {
        const auto state = m_codec->GetDiagnostics();
        CLog::Log(LOGINFO, "p3i-transition t_us={} session={} epoch={} owner_gen={} owner=presenter accepted",
                  PLAYBACK_DIAGNOSTICS::NowUs(), state.id, state.epoch, state.owner);
      }
      return accepted;
    };
    hooks.finish = [this] { m_toMain = m_codec->RequestPresentationOwner(m_main); };
    hooks.timing = [this, reportClock, frameAdvance]
    {
      CAMLPresenter::Timing timing;
      double fps;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        timing.refresh = m_refresh;
        timing.latency = m_latency;
        fps = m_fps;
      }
      if (auto* trace = m_clock.GetSyncTrace(); trace && PLAYBACK_DIAGNOSTICS::Enabled())
        timing.trace = trace;
      timing.clock = m_clock.GetClock(timing.paused, timing.advanceCount, true,
                                      timing.trace ? &timing.clockSerial : nullptr);
      timing.speed = m_clock.GetClockSpeed();
      timing.frameAdvance = frameAdvance && frameAdvance();
      if (m_realtime)
      {
        timing.latency += queue->LiveShift();
        if (!timing.paused)
          ScheduleLagMeasure(timing.speed, timing.clock);
      }
      double speed, refresh;
      int missed;
      const bool running = m_clock.GetClockInfo(missed, speed, refresh);
      if (running && fps > 0)
      {
        double ratio = timing.refresh / (fps * speed);
        if (ratio < 1)
          ratio = 1 / ratio;
        timing.sync = std::abs(std::round(ratio) - ratio) < 0.0005;
        // Pictures held for 2 and 3 refreshes alternately (or 1 and 2): the
        // clock-domain refresh is fps * round(2 * ratio) / 2.
        // timing.speed also carries the reference-clock speed lock; normal
        // play is when it matches that lock (not FF/RW or tempo).
        const bool normal = speed > 0 && std::abs(timing.speed / speed - 1) < 0.005;
        if (!timing.sync && normal && timing.refresh > fps * speed &&
            std::abs(std::round(2 * ratio) - 2 * ratio) < 0.001)
          timing.halfSyncUnit = DVD_TIME_BASE / (fps * std::round(2 * ratio));
      }
      if (reportClock)
        reportClock(timing.sync);
      return timing;
    };
    hooks.selected = std::move(reportSelection);
    hooks.adjustClock = [this](double value) { m_clock.SetVsyncAdjust(value); };
    hooks.cadenceChanged = [](int kind)
    {
      CLog::Log(LOGDEBUG, "p3i-lipsync: pictures are now {}",
                kind == 1 ? "fields" : "whole frames");
    };
    hooks.liveDropped = [](int dropped, double requested, size_t depth, double nextPts)
    {
      CLog::Log(LOGINFO,
                "p3i-lipsync: dropped {} frame(s) for {:.1f} ms requested (queue {}), next "
                "pts={:.3f}",
                dropped, requested / 1000.0, depth, nextPts / DVD_TIME_BASE);
    };
    hooks.liveHeld = [](double heldUs, double newShiftUs, size_t depth, double nextPts)
    {
      CLog::Log(LOGINFO,
                "p3i-lipsync: held 1 refresh ({:.1f} ms), shift now {:.1f} ms (queue {}), next "
                "pts={:.3f}",
                heldUs / 1000.0, newShiftUs / 1000.0, depth, nextPts / DVD_TIME_BASE);
    };
    queue = std::make_unique<CAMLPresenter>(capacity, std::move(hooks));
    queue->Restore(std::move(current), std::move(queued), previousPts);
    m_toWorker = m_codec->RequestPresentationOwner(queue->Launch());
    if (!m_toWorker)
      throw std::runtime_error("AML presentation owner transfer refused");
  }
  // Main calls this only after the native GUI wait prerequisite is established.
  void Authorize() { queue->Authorized(); }
  ~CAMLPresenterSession()
  {
    if (!Stop())
      std::terminate(); // Never silently free the original owner after failed transfer.
  }
  bool Stop()
  {
    if (m_stopped)
      return true;
    queue->Stop(); // worker joined: no new measurement can start
    JoinLagMeasure();
    if (m_toMain)
    {
      if (!m_codec->AcceptPresentationOwner(m_toMain, true))
        return false;
    }
    else if (!m_codec->CancelPresentationOwner(m_toWorker))
      return false;
    m_stopped = true;
    return true;
  }
  void SetRealtime(bool realtime)
  {
    if (m_realtime.exchange(realtime) == realtime)
      return;
    // Live state changed (new session, or timeshift moved more than 10 s from
    // the live edge and back). The kernel delay may differ and a stored
    // correction would come back without its matching frame drops, so start
    // afresh: no correction, no pending drop, first measurement 8 s from now.
    std::lock_guard<std::mutex> lock(m_lagMutex);
    ++m_lagGeneration;
    m_lagApplied = false;
    m_lagReset = true;
    m_lagFollowUp = -1;
    m_lagStep = 0;
    m_lagStepBase = 0;
    m_lagFailedSteps = 0;
    queue->ResetLiveShift();
    CLog::Log(LOGINFO, "p3i-lipsync: stream {} live, correction reset",
              realtime ? "is" : "is no longer");
  }
  void SetFullscreen(bool fullscreen)
  {
    if (m_fullscreen.exchange(fullscreen) == fullscreen)
      return;
    // Windowed video (TV guide preview, menus) is scaled by the kernel path and
    // shows a different delay. Never measure or correct while windowed, and
    // re-measure soon after fullscreen returns.
    ++m_viewGeneration;
    m_viewChanged = true;
    if (m_realtime)
      CLog::Log(LOGINFO, "p3i-lipsync: video {} fullscreen", fullscreen ? "is" : "is no longer");
  }
  void SetTiming(double refresh, double fps, double latency)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_refresh != refresh || m_fps != fps)
      queue->ResetClock();
    m_refresh = refresh;
    m_fps = fps;
    m_latency = latency;
  }
  bool ApplyControl(const CRect& source, const CRect& destination)
  {
    const auto request = queue->PendingControl();
    if (!request.frame)
      return true;
    if (!queue->IsCurrentControl(request))
      return false;
    auto frame = std::static_pointer_cast<Frame>(request.frame);
    auto permit = m_codec->AcquireMainControl(frame->epoch);
    if (!permit)
      return false;
    frame->buffer->ApplyGeometry(permit, source, destination);
    return queue->CompleteControl(request);
  }
  bool RequiresNativeGuiWait() const
  {
    const auto owner = m_codec->GetDiagnostics();
    // RequestOwner already fences synchronous polling during outgoing transfer.
    // Keep GUI waiting through worker ownership and pending return, until main
    // accepts the return. Decoder/display fences do not change this ownership.
    return owner.transferring || !owner.mainOwner;
  }
  CAMLSession::DiagnosticSnapshot AdmissionDiagnostics() const { return m_codec->GetDiagnostics(); }
  PLAYBACK_DIAGNOSTICS::ClockHistory::Report ClockDiagnostics()
  {
    auto report = m_clock.GetDiagnosticEvents(m_reportedClockSerial);
    m_reportedClockSerial = report.serial;
    return report;
  }
  PLAYBACK_DIAGNOSTICS::MainService mainService; // main-owned diagnostic interval
  std::unique_ptr<CAMLPresenter> queue;

private:
  std::shared_ptr<CAMLCodec> m_codec;
  std::thread::id m_main;
  CDVDClock& m_clock;
  CAMLSession::OwnerTransfer m_toWorker, m_toMain;
  uint64_t m_reportedClockSerial{0}; // main-owned report cursor
  bool m_stopped{false};
  std::mutex m_mutex;
  double m_refresh{60}, m_fps{0}, m_latency{0};

  // Live TV display-lag correction. The presenter hands a frame to the AML video
  // path when clock + latency reaches its pts; the kernel path (ppmgr/
  // deinterlace/amvideo, freerun) then shows it a further 0-90 ms later, varying
  // per tune and fixed for the session. Measure when amvideo actually shows each
  // pts, compare with when the stock latency intends it to be shown, and present
  // that much earlier. A latency increase only reaches the screen once the
  // presenter is back on schedule, and it skips only frames more than 62 ms
  // late, so the matching whole frames are dropped at the same time.
  using SteadyClock = std::chrono::steady_clock;
  static constexpr double LAG_UPDATE_THRESHOLD_MS = 10;
  static constexpr double LAG_QUANTUM_MARGIN_MS = 1.5; // measurement noise allowance
  static constexpr double LAG_HOLD_MAX_MS = 25; // above this, a held direction is retried
  static constexpr double LAG_MIN_CORRECTION_MS = -150;
  static constexpr double LAG_MAX_CORRECTION_MS = 300;
  // ErrorAdjust steps the clock by a whole refresh or frame (20-40 ms); normal
  // tick-to-tick jitter is well under a millisecond.
  static constexpr double CLOCK_STEP_THRESHOLD_US = 10000;
  std::atomic_bool m_realtime{false};
  // Applied live shift is owned by CAMLPresenter::LiveShift().
  std::atomic_bool m_lagRunning{false}, m_lagStop{false}, m_lagApplied{false}, m_lagReset{false};
  std::atomic<uint64_t> m_lagGeneration{0};
  std::atomic_bool m_fullscreen{true}, m_viewChanged{false};
  std::atomic<uint64_t> m_viewGeneration{0};
  std::mutex m_lagMutex; // live-state reset vs applying a measurement
  std::thread m_lagThread;
  SteadyClock::time_point m_lagNext{}; // worker-owned
  uint64_t m_seenCadence{0};           // worker-owned
  double m_lastClock{0};               // worker-owned, clock at the previous tick
  SteadyClock::time_point m_lastClockAt{}; // worker-owned
  std::atomic<int> m_lagFollowUp{-1};  // seconds to the next measurement, from the helper
  // Helper-owned, under m_lagMutex: the last step (signed), checked by the next
  // measurement, failed steps in one direction, and the view and picture
  // cadence they were made in.
  double m_lagStep{0}, m_lagStepBase{0};
  int m_lagFailedSteps{0}, m_lagFailedSign{0};
  uint64_t m_lagContextView{0}, m_lagContextCadence{0};

public:
  // Error (ms) worth correcting once a correction is in. Steps are whole display
  // refreshes, so an error of half a refresh or less cannot be improved: a step
  // would land as far out on the other side and the next check would step back
  // (+10.5 -> -9.5 -> +10.5 ms at 50 Hz, a visible hold or drop every 5 s).
  static double UpdateThresholdMs(double refreshHz)
  {
    const double half = refreshHz > 0 ? 500.0 / refreshHz : 0;
    return std::max(LAG_UPDATE_THRESHOLD_MS, half + LAG_QUANTUM_MARGIN_MS);
  }

  // How far the clock moved beyond the time that passed (DVD time units), or 0
  // when the previous sample is unknown or too old to compare (pause, stall).
  static double ClockStep(double lastClock, double clock, double elapsedUs, double speed)
  {
    if (elapsedUs <= 0 || elapsedUs > 1000000)
      return 0;
    return clock - (lastClock + elapsedUs * speed);
  }

private:
  void ScheduleLagMeasure(double speed, double clock) // presenter worker
  {
    const auto now = SteadyClock::now();
    if (m_lagReset.exchange(false))
    {
      m_lagNext = {};
      m_seenCadence = queue->CadenceGeneration();
      m_lastClockAt = {};
    }
    if (m_lagNext == SteadyClock::time_point{})
      m_lagNext = now + std::chrono::seconds(8);
    const int followUp = m_lagFollowUp.exchange(-1);
    if (followUp >= 0)
      m_lagNext = now + std::chrono::seconds(followUp);
    // The kernel delay differs between fields and whole frames, and broadcasts
    // switch mid-programme; it can also change with the view. Re-measure soon
    // after either, once the first correction is in.
    const bool viewChanged = m_viewChanged.exchange(false);
    const uint64_t cadence = queue->CadenceGeneration();
    const bool cadenceChanged = cadence != m_seenCadence;
    m_seenCadence = cadence;
    // To keep audio in sync, Kodi steps the clock by a refresh (ErrorAdjust)
    // when audio drifts too far; the picture does not move with it, so the
    // display lag jumps by the step. Re-measure soon instead of up to 30 s later.
    const double step =
        m_lastClockAt == SteadyClock::time_point{}
            ? 0
            : ClockStep(m_lastClock, clock,
                        std::chrono::duration<double, std::micro>(now - m_lastClockAt).count(),
                        speed);
    m_lastClock = clock;
    m_lastClockAt = now;
    const bool clockStepped = std::abs(step) > CLOCK_STEP_THRESHOLD_US;
    if (clockStepped)
      CLog::Log(LOGDEBUG, "p3i-lipsync: clock stepped {:+.1f} ms", step / 1000.0);
    if ((viewChanged || cadenceChanged || clockStepped) && m_fullscreen && m_lagApplied)
      m_lagNext = std::min(m_lagNext, now + std::chrono::seconds(4));
    if (m_lagRunning || now < m_lagNext)
      return;
    if (!m_fullscreen)
    {
      m_lagNext = now + std::chrono::seconds(2); // never measure windowed video
      return;
    }
    if (std::abs(speed - 1.0) > 0.01)
    {
      m_lagNext = now + std::chrono::seconds(2); // never measure while the clock is adjusted
      return;
    }
    if (m_lagThread.joinable())
      m_lagThread.join();
    m_lagRunning = true;
    m_lagNext = now + std::chrono::seconds(30);
    m_lagThread = std::thread([this] { MeasureLag(); });
  }

  void JoinLagMeasure()
  {
    m_lagStop = true;
    if (m_lagThread.joinable())
      m_lagThread.join();
  }

  // The pts on screen. vframe_states has it as well, but only while the next
  // picture waits: one that stays up for two refreshes is not seen there before
  // its second, and reads a refresh late.
  static bool ReadDisplayedVpts(uint32_t& vpts)
  {
    FILE* f = std::fopen("/sys/class/tsync/pts_video", "r");
    if (!f)
      return false;
    const bool ok = std::fscanf(f, "%x", &vpts) == 1;
    std::fclose(f);
    return ok;
  }

  void MeasureLag() // helper thread, about 2 s
  {
    const uint64_t generation = m_lagGeneration;
    const uint64_t view = m_viewGeneration;
    const uint64_t cadence = queue->CadenceGeneration();
    int followUp = 30; // seconds to the next measurement
    // Keep off CPU2 (presenter) and CPU3 (xhci IRQ): use the other A73 cores.
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(4, &set);
    CPU_SET(5, &set);
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);

    // vpts is the presented pts in 90 kHz, 32-bit.
    constexpr double wrapUs = 4294967296.0 * DVD_TIME_BASE / 90000.0;
    std::vector<double> lags;
    uint32_t last = 0;
    bool haveLast = false;
    const auto end = SteadyClock::now() + std::chrono::milliseconds(2000);
    bool valid = true;
    while (!m_lagStop && SteadyClock::now() < end)
    {
      uint32_t vpts;
      if (ReadDisplayedVpts(vpts))
      {
        // ActiveAE syncs audio to GetClock() + GetVsyncAdjust(); include it so
        // the random vsync phase cancels out instead of biasing live sync early.
        const double clock = m_clock.GetClock() + m_clock.GetVsyncAdjust();
        if (std::abs(m_clock.GetClockSpeed() - 1.0) > 0.01 || !m_fullscreen ||
            view != m_viewGeneration || cadence != queue->CadenceGeneration())
        {
          valid = false;
          break;
        }
        if (haveLast && vpts != last)
        {
          // A transition is the first moment this pts is on screen.
          double lag = clock - static_cast<double>(vpts) * DVD_TIME_BASE / 90000.0;
          lag -= std::round(lag / wrapUs) * wrapUs;
          lags.push_back(lag);
        }
        last = vpts;
        haveLast = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (valid && !m_lagStop && lags.size() >= 20)
    {
      std::sort(lags.begin(), lags.end());
      const double median = lags[lags.size() / 2];
      const double iqr = lags[lags.size() * 3 / 4] - lags[lags.size() / 4];
      double stockLatency, refresh;
      {
        std::lock_guard<std::mutex> lock(m_mutex);
        stockLatency = m_latency; // latency tweaks and the user audio offset
        refresh = m_refresh;
      }
      // Intended: pts on screen at clock + stock latency, i.e. lag = -stockLatency.
      const double error = median + stockLatency;
      std::lock_guard<std::mutex> lock(m_lagMutex);
      if (view != m_viewGeneration || !m_fullscreen)
      {
        CLog::Log(LOGINFO, "p3i-lipsync: measurement discarded, view changed during it");
        m_lagRunning = false;
        return;
      }
      if (generation != m_lagGeneration)
      {
        CLog::Log(LOGINFO, "p3i-lipsync: measurement discarded, live state changed during it");
        m_lagRunning = false;
        return;
      }
      if (cadence != queue->CadenceGeneration())
      {
        CLog::Log(LOGINFO, "p3i-lipsync: measurement discarded, pictures switched between fields and frames");
        m_lagFollowUp = 4;
        m_lagRunning = false;
        return;
      }
      if (view != m_lagContextView || cadence != m_lagContextCadence)
      {
        m_lagContextView = view;
        m_lagContextCadence = cadence;
        m_lagStep = 0;
        m_lagStepBase = 0;
        m_lagFailedSteps = 0;
      }
      const double minShift = DVD_MSEC_TO_TIME(LAG_MIN_CORRECTION_MS);
      const double maxShift = DVD_MSEC_TO_TIME(LAG_MAX_CORRECTION_MS);
      const double before = queue->LiveShift();
      const double actualStep = m_lagStep != 0 ? before - m_lagStepBase : 0;
      const double expectedResidual = m_lagStep - actualStep;
      const double residualDelta = error - expectedResidual;
      const bool usable = std::abs(median) < DVD_MSEC_TO_TIME(500) && iqr < DVD_MSEC_TO_TIME(15);
      double requested = 0;
      const char* note = "";
      if (!usable)
        followUp = 5;
      else if (m_lagStep != 0 && actualStep == 0)
      {
        // Requested shift was below a frame/refresh quantum or queue-blocked,
        // so LiveShift() did not move: count it as a failed step in that
        // direction (nothing to undo) so we don't retry every 3 s forever.
        const int sign = m_lagStep > 0 ? 1 : -1;
        m_lagFailedSteps = sign == m_lagFailedSign ? m_lagFailedSteps + 1 : 1;
        m_lagFailedSign = sign;
        m_lagStep = 0;
        m_lagStepBase = before;
        followUp = 5;
        note = ", last step was not applied";
      }
      else if (actualStep != 0 &&
               (actualStep > 0 ? residualDelta > actualStep / 2 : residualDelta < actualStep / 2))
      {
        // The last step that actually dropped/held did not reach the screen:
        // request the exact inverse shift so presenter state stays exact.
        requested = -actualStep;
        queue->RequestShift(requested, minShift, maxShift);
        const int sign = actualStep > 0 ? 1 : -1;
        m_lagFailedSteps = sign == m_lagFailedSign ? m_lagFailedSteps + 1 : 1;
        m_lagFailedSign = sign;
        m_lagStep = 0;
        m_lagStepBase = before;
        followUp = 5;
        note = ", last step did not reach the screen, undone";
      }
      else
      {
        if (actualStep != 0)
          m_lagFailedSteps = 0; // it landed
        m_lagStep = 0;
        m_lagStepBase = before;
        bool apply = !m_lagApplied || std::abs(error) > DVD_MSEC_TO_TIME(UpdateThresholdMs(refresh));
        // Hold only sub-frame errors: a step that small may never reach the screen.
        // A larger error (the kernel delay moved again) is always corrected.
        if (apply && m_lagFailedSteps >= 2 && (error > 0 ? 1 : -1) == m_lagFailedSign &&
            std::abs(error) < DVD_MSEC_TO_TIME(LAG_HOLD_MAX_MS))
        {
          apply = false;
          note = ", holding: two steps this way did not reach the screen";
        }
        if (apply)
        {
          const double target = std::clamp(before + error, minShift, maxShift);
          requested = target - before;
          m_lagApplied = true;
          if (requested != 0)
          {
            queue->RequestShift(requested, minShift, maxShift);
            m_lagStepBase = before;
            m_lagStep = requested;
            followUp = 3; // check it landed
          }
        }
      }
      CLog::Log(LOGINFO,
                "p3i-lipsync: display lag {:.1f} ms vs intended {:.1f} ms (n={} iqr={:.1f} ms), "
                "shift {:.1f} ms, requesting {:+.1f} ms{}",
                median / 1000.0, -stockLatency / 1000.0, lags.size(), iqr / 1000.0,
                before / 1000.0, requested / 1000.0, note);
      m_lagFollowUp = followUp;
    }
    else if (!m_lagStop)
    {
      CLog::Log(LOGDEBUG, "p3i-lipsync: measurement skipped (valid={} samples={})", valid,
                lags.size());
      std::lock_guard<std::mutex> lock(m_lagMutex);
      if (generation == m_lagGeneration)
        m_lagFollowUp = 5;
    }
    m_lagRunning = false;
  }
};
