/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * See LICENSES/README.md for more information.
 */
#pragma once

#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackSyncTrace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

// One bounded video executor. No renderer index, GUI pointer or GPU resource is
// accepted here. Native operations are supplied by the original AML session.
// Main owns control effects and observes complete CPU overlay compositions.
class CAMLPresenter
{
public:
  enum class Method
  {
    SINGLE,
    BLEND,
    BOB
  };
  enum class Phase
  {
    STARTING,
    RUNNING,
    STOPPING,
    STOPPED,
    FAILED
  };
  struct Timing
  {
    double clock{0}; // DVD clock units (microseconds)
    double speed{1};
    double refresh{60};
    double latency{0};
    bool sync{false};
    bool paused{false};
    bool frameAdvance{false};
    int64_t advanceCount{0};
    PLAYBACK_DIAGNOSTICS::SyncTrace* trace{nullptr};
    uint64_t clockSerial{0};
    // Clock-domain spacing between 3:2 cadence ties when refresh/fps is a
    // half-integer (e.g. 24p at 60 Hz); 0 when there is no such ratio.
    double halfSyncUnit{0};
  };
  enum class OverlayContent
  {
    EMPTY,
    TEXT,
    OTHER
  };
  struct Frame
  {
    double pts{0};
    uint64_t epoch{0};
    Method method{Method::SINGLE};
    bool force{false};
    bool presented{false};
    int64_t advanceCount{0}; // consumed frame steps; preserved through skin migration
    // Count before this frame consumed a paused step, refunded if it is
    // invalidated before its first successful submission.
    std::optional<int64_t> stepBase;
    std::atomic<bool> selected{false};
    // A submitted picture may supply the GUI during an admitted native pacing wait.
    std::atomic<bool> pollingSubmitted{false};
    OverlayContent overlayContent{OverlayContent::EMPTY};
    std::shared_ptr<const void> observation; // CPU only; never holds the video lease
    virtual ~Frame() = default;
    // No permit is retained on return. SUBMITTED includes a failed QBUF attempt;
    // cancellation must never return that index again. DUPLICATE remains droppable.
    enum class Submission
    {
      BLOCKED,
      DUPLICATE,
      SUBMITTED,
      REUSED,
      INVALIDATED
    };
    virtual Submission Submit(int& previousPts) = 0;
    virtual bool Poll() = 0;
    // Whether the last Poll used the native pacing source. Readiness may be a
    // previous IRQ's notification; this is not a receipt for this frame.
    virtual bool PollPaces() const { return false; }
    virtual bool Retire() = 0;
  };
  struct Observation
  {
    std::shared_ptr<const void> payload;
    double pts{0};
    uint64_t epoch{0};
    OverlayContent overlayContent{OverlayContent::EMPTY};
  };
  struct ControlRequest
  {
    uint64_t generation{0};
    std::shared_ptr<Frame> frame;
  };
  struct Hooks
  {
    // Start/finish run on worker. Authorization and acceptance by main are
    // separate caller operations; these callbacks cannot impersonate main.
    std::function<void()> enter;
    std::function<int()> sampleCpu;
    std::function<bool()> start;
    std::function<void()> finish;
    std::function<Timing()> timing;
    std::function<void(double)> adjustClock;
    std::function<void(double)> selected;
    std::function<void(int)> cadenceChanged;
    std::function<void(int, double, size_t, double)> liveDropped;
    std::function<void(double, double, size_t, double)> liveHeld;
  };

  CAMLPresenter(size_t capacity, Hooks hooks)
    : m_capacity(std::max<size_t>(2, capacity)), m_hooks(std::move(hooks))
  {
  }
  ~CAMLPresenter() { Stop(); }
  CAMLPresenter(const CAMLPresenter&) = delete;
  CAMLPresenter& operator=(const CAMLPresenter&) = delete;

  // Main seeds the exact held selection and FIFO before launching the owner.
  void Restore(std::shared_ptr<Frame> current,
               std::vector<std::shared_ptr<Frame>> queued,
               int previousPts)
  {
    if (m_thread.joinable() || m_count || queued.size() + (current ? 1 : 0) > m_capacity)
      throw std::logic_error("invalid AML presenter restoration");
    m_current = std::move(current);
    for (auto& frame : queued)
      m_queue.push_back(std::move(frame));
    m_count = m_queue.size() + (m_current ? 1 : 0);
    m_previousPts = previousPts;
    if (m_current)
    {
      m_current->selected = true;
      m_renderPts = m_current->pts;
    }
  }

  // The thread waits until the caller has authorized its exact thread identity.
  std::thread::id Launch()
  {
    m_thread = std::thread([this] { Run(); });
    return m_thread.get_id();
  }
  void Authorized()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_authorized = true;
    m_changed.notify_all();
  }
  Phase State() const { return m_phase.load(); }

  uint64_t Reserve(std::chrono::milliseconds timeout)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_changed.wait_for(lock, timeout, [&] { return m_stop || m_count < m_capacity; });
    if (m_stop || m_count == m_capacity)
      return 0;
    const auto serial = ++m_serial;
    m_reservations.push_back(serial);
    ++m_count;
    return serial;
  }
  bool Publish(uint64_t serial, std::shared_ptr<Frame> frame)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = std::find(m_reservations.begin(), m_reservations.end(), serial);
    if (m_stop || !frame || it == m_reservations.end())
      return false;
    m_reservations.erase(it);
    m_queue.push_back(std::move(frame));
    ++m_progress.published;
    m_changed.notify_all();
    return true;
  }
  bool WaitSelected(const std::shared_ptr<Frame>& frame, std::chrono::milliseconds timeout)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_changed.wait_for(lock, timeout, [&] { return m_stop || frame->selected.load(); }) &&
           frame->selected;
  }
  bool IsCurrentControl(const ControlRequest& request) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_stop && request.frame && request.frame == m_pending.frame &&
           request.generation == m_pending.generation && request.generation == m_control;
  }
  // Live display-lag trim (any thread): positive drops due frames, negative
  // holds display refreshes, updating LiveShift() by the exact amount applied.
  void RequestShift(double deltaUs, double minShiftUs = -150000.0, double maxShiftUs = 300000.0)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_shiftRequest = deltaUs;
    m_liveShiftMin = minShiftUs;
    m_liveShiftMax = maxShiftUs;
  }
  void ResetLiveShift()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_liveShift.store(0);
    m_shiftRequest = 0;
  }
  double LiveShift() const { return m_liveShift.load(); }
  // Changes when the presented pictures switch between fields and whole frames.
  uint64_t CadenceGeneration() const { return m_cadenceGeneration; }
  void ResetClock()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_timingGeneration;
    m_resetClock = true;
    m_changed.notify_all();
  }
  void Cancel(uint64_t serial)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = std::find(m_reservations.begin(), m_reservations.end(), serial);
    if (it != m_reservations.end())
    {
      m_reservations.erase(it);
      --m_count;
      m_changed.notify_all();
    }
  }
  void Show(bool show)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_timingGeneration;
    m_show = show;
    if (!show)
      CancelQueued();
    m_changed.notify_all();
  }
  void Discard()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_timingGeneration;
    CancelQueued();
    m_changed.notify_all();
  }
  void SetControl(uint64_t generation)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_control = generation;
    m_changed.notify_all();
  }
  ControlRequest PendingControl() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_pending;
  }
  bool CompleteControl(const ControlRequest& request)
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_stop || !request.frame || request.frame != m_pending.frame ||
        request.generation != m_pending.generation || request.generation != m_control)
      return false;
    if (m_controlSinceUs)
      m_progress.controlUs += PLAYBACK_DIAGNOSTICS::NowUs() - m_controlSinceUs;
    m_controlSinceUs = 0;
    m_applied = request.generation;
    m_appliedEpoch = request.frame->epoch;
    m_pending = {};
    m_changed.notify_all();
    return true;
  }
  Observation Observe() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_observation;
  }
  Observation ObserveForGui(bool playing, double& submittedPts) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    submittedPts = m_observation.pts;
    if (!m_current || !m_current->pollingSubmitted || m_pending.frame ||
        m_control != m_applied || m_current->epoch != m_appliedEpoch ||
        m_current->overlayContent == OverlayContent::OTHER ||
        m_observation.overlayContent == OverlayContent::OTHER)
      return m_observation;

    const Frame* gui = m_current.get();
    // GUI drawn in this refresh will be scanned with the next video tick.
    // Use a real queued composition only if that tick can select its picture.
    if (playing && m_show && !m_forceNext && m_guiTimingGeneration == m_timingGeneration &&
        m_guiRefreshPeriod > 0 && !gui->force && gui->method == Method::SINGLE && !m_queue.empty())
    {
      const auto nextFrame = std::min_element(
          m_queue.begin(), m_queue.end(), [](const auto& a, const auto& b) { return a->pts < b->pts; });
      const Frame& next = **nextFrame;
      if (next.epoch == gui->epoch && next.method == Method::SINGLE && !next.force &&
          next.overlayContent != OverlayContent::OTHER && next.pts > gui->pts &&
          (gui->overlayContent == OverlayContent::TEXT || next.overlayContent == OverlayContent::TEXT) &&
          !ShouldSkip(m_nextRefreshPts - next.pts, m_queue.size()) &&
          (m_nextRefreshPts >= next.pts || CanCombine(m_nextRefreshPts, next.pts, m_guiRefreshPeriod, bool(m_past))))
        gui = &next;
    }
    if (gui == m_current.get() && gui->overlayContent == OverlayContent::EMPTY &&
        m_observation.overlayContent == OverlayContent::EMPTY)
      return m_observation;
    submittedPts = m_current->pts;
    return {gui->observation, gui->pts, gui->epoch, gui->overlayContent};
  }
  static double TextPrerollEnd(double pts, double refresh, double fps)
  {
    const double picture = fps > 0 ? DVD_TIME_BASE / fps + DVD_MSEC_TO_TIME(1) : 0;
    return pts + std::max(4 * DVD_TIME_BASE / refresh, picture);
  }

  bool HasUpcomingText(double pts, double until) const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_show || m_pending.frame || m_control != m_applied)
      return false;
    return std::any_of(m_queue.begin(), m_queue.end(), [&](const auto& frame) {
      return frame->epoch == m_appliedEpoch && frame->overlayContent == OverlayContent::TEXT &&
             frame->pts > pts && frame->pts <= until;
    });
  }
  size_t Outstanding() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_count;
  }
  struct Statistics
  {
    int queued;
    int discard;
    int late;
    double pts;
    double framePts;
  };
  Statistics Stats() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    // Selection alone is not presentation: EOF must still wait for a blocked
    // submission, changed control, or second BOB pass. A completed held still
    // does not keep playback busy. Include worker-local returns in discard.
    const bool unfinished = m_current && (!m_current->presented || m_pending.frame);
    const size_t retiring = m_count - m_reservations.size() - m_queue.size() -
                            (m_current ? 1 : 0) - (m_past ? 1 : 0);
    return {static_cast<int>(m_queue.size()) + (unfinished ? 1 : 0),
            static_cast<int>(retiring), m_late / 10,
            m_renderPts, m_current ? m_current->pts : m_renderPts};
  }
  struct SkipEpisode
  {
    uint64_t serial, atUs, epoch;
    size_t queued;
    int count;
    Timing timing;
    double pts, render, syncOffset;
    uint64_t loopGapUs, wakeLateUs;
  };
  std::vector<SkipEpisode> TakeSkipEpisodes()
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<SkipEpisode> result(m_skipEpisodes.begin(), m_skipEpisodes.end());
    m_skipEpisodes.clear();
    return result;
  }
  struct DiagnosticSnapshot
  {
    PLAYBACK_DIAGNOSTICS::Sample sample;
    size_t capacity, outstanding, queued, reservations, retiring;
    uint64_t control, applied, epoch, pendingControlUs, operationUs;
    int operation; // 0 idle, 1 Submit/admission, 2 Poll/admission, 3 Retire/admission
    Phase phase;
    uint64_t wakeLateMaxUs, loopGapMaxUs, missedDeadlines, lostSkipEpisodes;
    int sampledCpu;
    uint64_t cpuSampleUs;
    bool show;
    double speed, clock, nextPts;
    int skipped, late;
  };
  DiagnosticSnapshot Diagnostics() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto operation = m_operationToken.load(std::memory_order_relaxed);
    const auto now = PLAYBACK_DIAGNOSTICS::NowUs();
    return {{now, m_progress}, m_capacity, m_count, m_queue.size(), m_reservations.size(),
            m_count - m_reservations.size() - m_queue.size() -
                (m_current ? 1 : 0) - (m_past ? 1 : 0),
            m_control, m_applied, m_current ? m_current->epoch : 0,
            m_pending.frame && m_controlSinceUs ? now - m_controlSinceUs : 0,
            operation ? now - (operation >> 2) : 0, static_cast<int>(operation & 3), m_phase.load(), m_wakeLateMaxUs, m_loopGapMaxUs, m_missedDeadlines, m_lostSkipEpisodes, m_sampledCpu, m_cpuSampleUs, m_show, m_diagnosticTiming.speed,
            m_diagnosticTiming.clock, m_queue.empty() ? DVD_NOPTS_VALUE : m_queue.front()->pts,
            m_skipped, m_late};
  }
  bool WaitIdle(std::chrono::milliseconds timeout)
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    m_forceNext = true;
    m_changed.notify_all();
    const bool completed =
        m_changed.wait_for(lock, timeout,
                           [&]
                           {
                             return m_stop || (m_queue.empty() && !m_pending.frame &&
                                               (!m_current || m_current->presented));
                           });
    m_forceNext = false;
    return completed && !m_stop;
  }
  int Skipped() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_skipped;
  }
  double RenderPts() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_renderPts;
  }

  // No timeout is interpreted as completion. Caller must hold no lock needed by
  // native operations, and must accept the reverse owner receipt after join.
  // Native ioctl/poll return time is a platform limitation, not a promised bound.
  void Stop()
  {
    {
      std::lock_guard<std::mutex> lock(m_mutex);
      m_stop = true;
      if (m_phase != Phase::FAILED && m_phase != Phase::STOPPED)
        m_phase = Phase::STOPPING;
      m_changed.notify_all();
    }
    if (m_thread.joinable())
      m_thread.join();
  }
  // After Stop, main may migrate these leases to the synchronous renderer.
  // No frame destruction or native callback occurs under the executor mutex.
  std::vector<std::shared_ptr<Frame>> TakeFrames()
  {
    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_thread.joinable())
      return {};
    std::vector<std::shared_ptr<Frame>> frames;
    if (m_current)
      frames.push_back(std::move(m_current));
    auto past = std::move(m_past);
    for (auto& frame : m_queue)
      frames.push_back(std::move(frame));

    m_queue.clear();
    auto retired = std::move(m_retired);
    auto pending = std::move(m_pending);
    m_reservations.clear();
    m_count = 0;
    lock.unlock();
    return frames;
  }
  int PreviousPts() const { return m_previousPts; } // only after Stop
  // Only after Stop and before TakeFrames: the paused-step count consumed by
  // the selected picture, or retained after that picture was invalidated.
  std::optional<int64_t> ConsumedAdvanceCount() const
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_current)
      return m_current->advanceCount;
    return m_invalidatedAdvanceCount;
  }

private:
  void CancelQueued() // mutex held
  {
    m_shiftRequest = 0;
    m_count -= m_reservations.size();
    m_reservations.clear();
    while (!m_queue.empty())
    {
      ++m_progress.discarded;
      m_queue.front()->selected = true;
      m_retired.push_back(std::move(m_queue.front()));
      m_queue.pop_front();
    }
  }
  static bool ShouldSkip(double lateness, size_t queued)
  {
    return lateness > 62000 && queued > 2;
  }
  static bool CanCombine(double render, double next, double duration, bool combined)
  {
    return !combined && render > next - duration;
  }
  void TrackCadence(double pts) // worker, mutex held
  {
    const double step = pts - m_cadencePts;
    m_cadencePts = pts;
    if (!(step > 0 && step < 100000))
    {
      m_cadenceRun = 0;
      return;
    }
    const int kind = step < 30000 ? 1 : 2; // 1: fields (50/60 a second), 2: whole frames
    if (kind != m_cadenceCandidate)
    {
      m_cadenceCandidate = kind;
      m_cadenceRun = 0;
    }
    if (++m_cadenceRun < 25 || kind == m_cadence)
      return;
    const bool first = m_cadence == 0;
    m_cadence = kind;
    if (!first)
    {
      ++m_cadenceGeneration;
      if (m_hooks.cadenceChanged)
        m_hooks.cadenceChanged(kind);
    }
  }
  void ApplyLiveDrop(double& render, double& applied, int& dropped) // worker, mutex held
  {
    double drop = m_shiftRequest;
    m_shiftRequest = 0;
    const double requested = drop;
    const double baseShift = m_liveShift.load();
    const size_t depth = m_queue.size();
    while (drop > 0 && m_queue.size() >= 3 && !m_queue.front()->force)
    {
      const double frame = m_queue[1]->pts - m_queue[0]->pts;
      if (frame <= 0 || drop < frame / 2 || baseShift + applied + frame > m_liveShiftMax)
        break;
      m_retired.push_back(std::move(m_queue.front()));
      m_queue.pop_front();
      ++m_progress.discarded;
      ++dropped;
      drop -= frame;
      applied += frame;
    }
    if (applied > 0)
    {
      m_liveShift.store(baseShift + applied);
      render += applied;
    }
    if (requested > 0 && m_hooks.liveDropped)
      m_hooks.liveDropped(dropped, requested, depth, m_queue.front()->pts);
  }
  // At a half-integer ratio every second picture boundary falls a whole
  // number of refreshes from the previous one and the others half a refresh
  // later, so (render - next) modulo half a refresh is the same for all
  // pictures. Left alone that phase is wherever playback started; near zero
  // clock jitter flips the 3:2 pattern back and forth. Lock it to the middle,
  // a quarter refresh from either tie, and only move the lock for a coherent
  // change larger than the hysteresis.
  void ResetHalfSync()
  {
    m_halfUnit = m_halfPhase = m_halfShift = 0;
    m_halfCos = m_halfSin = 0;
    m_halfSamples = 0;
    m_halfLocked = m_halfPaused = m_halfFresh = false;
  }
  double HalfSyncPhase(double error, const Timing& timing) // worker, mutex held
  {
    const double unit = timing.halfSyncUnit;
    if (unit != m_halfUnit)
    {
      ResetHalfSync();
      m_halfUnit = unit;
    }
    if (timing.paused)
      m_halfPaused = true;
    else
    {
      if (m_halfPaused)
      {
        // The clock resumes at a new phase: measure afresh, no hysteresis.
        m_halfPaused = false;
        m_halfCos = m_halfSin = 0;
        m_halfSamples = 0;
        m_halfFresh = true;
      }
      const double angle = 2 * M_PI * std::fmod(error, unit) / unit;
      m_halfCos += std::cos(angle);
      m_halfSin += std::sin(angle);
      if (++m_halfSamples >= 30)
      {
        // Only a coherent phase is a lock; a spread one is noise.
        if (std::hypot(m_halfCos, m_halfSin) > 0.5 * m_halfSamples)
        {
          const double phase = unit * std::atan2(m_halfSin, m_halfCos) / (2 * M_PI);
          if (!m_halfLocked)
          {
            // Picks happen where (render - next) is phase or phase + unit.
            // With phase in [0, unit) a shift within half a unit keeps every
            // picture on the refresh it already had, only with more margin.
            m_halfPhase = phase < 0 ? phase + unit : phase;
            m_halfShift = unit / 2 - m_halfPhase;
            m_halfLocked = true;
          }
          else
          {
            // Follow the phase continuously, so a relock moves render only by
            // the measured change and never jumps across a tie.
            const double move = std::remainder(phase - m_halfPhase, unit);
            if (m_halfFresh || std::abs(move) > unit / 8)
            {
              m_halfPhase += move;
              m_halfShift -= move;
              if (std::abs(m_halfShift) > unit)
              {
                // Bound slow drift; recentring costs one cadence break.
                m_halfPhase = m_halfPhase - unit * std::floor(m_halfPhase / unit);
                m_halfShift = unit / 2 - m_halfPhase;
              }
            }
          }
          m_halfFresh = false;
        }
        m_halfCos = m_halfSin = 0;
        m_halfSamples = 0;
      }
    }
    if (!m_halfLocked)
      return 0;
    // Pictures are picked at (render - next) of unit/2 or 3*unit/2, so video
    // is on average (unit - shift) late; give audio the same delay. This is
    // never zero, so audio corrections step by whole pictures, keeping phase.
    if (!timing.paused)
    {
      const double adjust = m_halfShift - unit;
      m_hooks.adjustClock(adjust != 0 ? adjust : -1);
    }
    return m_halfShift;
  }
  void Select(const Timing& timing) // worker, mutex held
  {
    // An ordinary pause returns below before the half-ratio lock runs.
    if (timing.paused && m_halfUnit > 0)
      m_halfPaused = true;
    if (!timing.paused || !timing.frameAdvance)
      m_invalidatedAdvanceCount.reset();
    if (m_current && (!timing.paused || !timing.frameAdvance))
      m_current->advanceCount = timing.advanceCount;
    if (m_queue.empty() || (!m_show && !m_forceNext && !m_queue.front()->force))
      return;
    const auto consumed = m_current ? std::optional<int64_t>{m_current->advanceCount}
                                    : m_invalidatedAdvanceCount;
    const bool stepped = timing.frameAdvance && consumed &&
                         timing.advanceCount != *consumed;
    if (timing.paused && !stepped && m_current &&
        !m_forceNext && !m_queue.front()->force)
      return;
    const bool pausedStep = timing.paused && stepped &&
                            !m_forceNext && !m_queue.front()->force;
    const auto* previous = m_current.get();
    const auto advanceCount = consumed.value_or(timing.advanceCount);
    // A paused clock never reaches a picture beyond a PTS gap; an explicit
    // forward step selects the next picture regardless.
    const bool forwardStep = pausedStep && timing.advanceCount > advanceCount;
    std::stable_sort(m_queue.begin(), m_queue.end(),
                     [](const auto& a, const auto& b) { return a->pts < b->pts; });
    const double duration = static_cast<double>(DVD_TIME_BASE) / timing.refresh;
    double render = timing.clock + timing.latency;
    const double next = timing.speed < 0 ? render : m_queue.front()->pts;
    const double phaseBefore = m_syncOffset;
    const int samplesBefore = m_samples;
    const int skipsBefore = m_skipped;
    const auto depthBefore = m_queue.size();
    const auto headEpoch = m_queue.front()->epoch;
    const bool canShift =
        !timing.paused && timing.speed > 0 && !m_forceNext && !m_queue.front()->force;
    if (canShift && m_current && m_shiftRequest < 0)
    {
      const double liveShift = m_liveShift.load();
      if (-m_shiftRequest >= duration / 2 && liveShift - duration >= m_liveShiftMin)
      {
        m_shiftRequest += duration;
        if (m_shiftRequest > -duration / 2)
          m_shiftRequest = 0;
        const double newShift = liveShift - duration;
        m_liveShift.store(newShift);
        if (m_past)
          m_retired.push_back(std::move(m_past));
        if (m_hooks.liveHeld)
          m_hooks.liveHeld(duration, newShift, m_queue.size(), m_queue.front()->pts);
        return;
      }
      m_shiftRequest = 0;
    }
    if (timing.halfSyncUnit <= 0 && m_halfUnit > 0)
      ResetHalfSync();
    if (timing.sync)
    {
      if (!timing.paused)
      {
        m_error += std::fmod(render - next, duration);
        if (++m_samples > 30)
        {
          m_syncOffset = m_error / m_samples;
          m_error = 0;
          m_samples = 0;
          m_hooks.adjustClock(-m_syncOffset);
        }
      }
      render += duration / 2 - m_syncOffset;
    }
    else if (timing.halfSyncUnit > 0)
      render += HalfSyncPhase(render - next, timing);
    else if (!timing.paused)
      m_hooks.adjustClock(0);

    const bool combined = bool(m_past);
    if (m_past)
      m_retired.push_back(std::move(m_past));
    double applied = 0;
    double traceNext = next;
    if (render >= next || m_forceNext || m_queue.front()->force || forwardStep)
    {
      // Live latency step: drop the frames requested, update LiveShift() by
      // the exact frame time removed, and advance render by the same amount so
      // diff and ShouldSkip stay invariant.
      int dropped = 0;
      if (canShift && m_shiftRequest > 0)
        ApplyLiveDrop(render, applied, dropped);
      if (m_current)
        m_retired.push_back(std::move(m_current));
      const double postDropNext = dropped > 0 ? m_queue.front()->pts : next;
      traceNext = postDropNext;
      double diff = render - postDropNext;
      const auto queued = m_queue.size();
      const auto epoch = m_queue.front()->epoch;
      const int skipped = m_skipped;
      while (!pausedStep && ShouldSkip(diff, m_queue.size()))
      {
        m_retired.push_back(std::move(m_queue.front()));
        m_queue.pop_front();
        ++m_skipped;
        ++m_progress.discarded;
        diff = render - m_queue.front()->pts;
      }
      if (PLAYBACK_DIAGNOSTICS::Enabled() && m_skipped != skipped)
      {
        if (m_skipEpisodes.size() == 8)
        {
          m_skipEpisodes.pop_front();
          ++m_lostSkipEpisodes;
        }
        Timing epTiming = timing;
        epTiming.latency += applied;
        m_skipEpisodes.push_back({++m_skipSerial, PLAYBACK_DIAGNOSTICS::NowUs(), epoch,
                                  queued, m_skipped - skipped, epTiming, postDropNext, render,
                                  m_syncOffset, m_loopGapUs, m_wakeLateUs});
      }
      m_late = static_cast<int>(std::max(0.0, diff / duration));
      m_current = std::move(m_queue.front());
      m_queue.pop_front();
      TrackCadence(m_current->pts);
      m_renderPts = m_current->pts - (timing.latency + applied);
    }
    else if (CanCombine(render, next, duration, combined))
    {
      int dropped = 0;
      if (canShift && m_shiftRequest > 0)
        ApplyLiveDrop(render, applied, dropped);
      if (dropped > 0)
        traceNext = m_queue.front()->pts;
      m_late = 0;
      m_past = std::move(m_current);
      m_current = std::move(m_queue.front());
      m_queue.pop_front();
      TrackCadence(m_current->pts);
      m_renderPts = m_current->pts - duration / 2 - (timing.latency + applied);
    }
    if (timing.trace && timing.sync && !timing.paused && timing.speed > 0)
    {
      timing.trace->video.Add({PLAYBACK_DIAGNOSTICS::NowUs(), timing.clockSerial, headEpoch,
                               timing.clock, timing.latency + applied, duration, traceNext,
                               phaseBefore, m_syncOffset, render - traceNext,
                               m_current ? m_current->pts : DVD_NOPTS_VALUE, depthBefore,
                               samplesBefore, m_skipped - skipsBefore,
                               m_current.get() != previous});
    }
    if (m_current && m_current.get() != previous)
    {
      m_current->stepBase = pausedStep ? std::optional<int64_t>{advanceCount} : std::nullopt;
      m_current->advanceCount = pausedStep
                                    ? advanceCount + (timing.advanceCount > advanceCount ? 1 : -1)
                                    : timing.advanceCount;
      m_invalidatedAdvanceCount.reset();
    }
  }
  void Run()
  {
    bool started = false;
    try
    {
      {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_changed.wait(lock, [&] { return m_authorized || m_stop; });
        if (m_stop)
        {
          m_phase = Phase::STOPPED;
          return;
        }
      }
      if (m_hooks.enter)
        m_hooks.enter();
      while (!m_stop)
      {
        if (m_hooks.start())
        {
          started = true;
          break;
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        m_changed.wait_for(lock, std::chrono::milliseconds(2), [&] { return m_stop.load(); });
      }
      if (started)
        m_phase = Phase::RUNNING;
      unsigned int passes = 0;
      bool submitted = false;
      bool advance = !m_current;
      std::chrono::steady_clock::time_point nextTick{}, previousIteration{};
      double scheduledRefresh = 0;
      bool firstIteration = true;
      double previousClock = DVD_NOPTS_VALUE;
      while (started && !m_stop)
      {
        const auto iterationStart = std::chrono::steady_clock::now();
        const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
        if (diagnostics && m_hooks.sampleCpu && PLAYBACK_DIAGNOSTICS::NowUs() - m_cpuSampleUs >= 5000000)
        {
          const int cpu = m_hooks.sampleCpu();
          std::lock_guard<std::mutex> lock(m_mutex);
          m_sampledCpu = cpu;
          m_cpuSampleUs = PLAYBACK_DIAGNOSTICS::NowUs();
        }
        uint64_t timingGeneration;
        {
          std::lock_guard<std::mutex> lock(m_mutex);
          timingGeneration = m_timingGeneration;
        }
        // The session timing hook takes its own lock. Keep it outside ours,
        // but reject a sample if a seek replaced the queue while it was read.
        const Timing timing = m_hooks.timing();
        if (!(timing.refresh > 0) || !std::isfinite(timing.refresh))
          throw std::runtime_error("invalid presenter refresh rate");
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / timing.refresh));
        if (period <= std::chrono::steady_clock::duration::zero())
          throw std::runtime_error("invalid presenter refresh period");
        bool selectionChanged = false;
        std::shared_ptr<Frame> frame;
        std::vector<std::shared_ptr<Frame>> retired;
        {
          std::lock_guard<std::mutex> lock(m_mutex);
          if (timingGeneration != m_timingGeneration)
            continue;
          if (diagnostics)
          {
            m_diagnosticTiming = timing;
            m_loopGapUs = firstIteration ? 0 : static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(
                    iterationStart - previousIteration).count());
            m_loopGapMaxUs = std::max(m_loopGapMaxUs, m_loopGapUs);
            previousIteration = iterationStart;
          }
          firstIteration = !diagnostics;

          // Keep a continuous refresh timeline: rebasing every tick to now
          // accumulates even small wake delays until healthy frames are late.
          if (scheduledRefresh != timing.refresh || m_resetClock)
            nextTick = iterationStart;
          scheduledRefresh = timing.refresh;
          nextTick += period;
          if (nextTick <= iterationStart)
          {
            // Skip expired timer slots after a stall; do not replay catch-up ticks.
            const auto missed = (iterationStart - nextTick) / period + 1;
            nextTick += period * missed;
            m_missedDeadlines += missed;
          }
          if (m_resetClock)
          {
            m_error = 0;
            m_samples = 0;
            m_syncOffset = 0;
            ResetHalfSync();
            m_resetClock = false;
            m_hooks.adjustClock(0);
          }
          if (advance && !passes && !m_pending.frame)
          {
            auto previous = m_current;
            Select(timing);
            if (previous != m_current)
            {
              selectionChanged = true;
              ++m_progress.selected;
              submitted = false;
              advance = false;
              m_current->selected = true;
              m_changed.notify_all();
            }
          }
          // Project the same media clock, latency and phase used by Select
          // through one output refresh, including refreshes that repeat video.
          m_guiTimingGeneration = timingGeneration;
          m_guiRefreshPeriod = timing.speed > 0 && timing.clock > previousClock
                                   ? static_cast<double>(DVD_TIME_BASE) / timing.refresh
                                   : 0;
          previousClock = timing.clock;
          m_nextRefreshPts = timing.clock + timing.latency + m_guiRefreshPeriod * timing.speed;
          if (timing.sync)
            m_nextRefreshPts += m_guiRefreshPeriod / 2 - m_syncOffset;
          else if (m_halfLocked && m_halfUnit > 0 && timing.halfSyncUnit == m_halfUnit)
            m_nextRefreshPts += m_halfShift;
          frame = m_current;
          retired.swap(m_retired);
        }
        if (selectionChanged && m_hooks.selected)
          m_hooks.selected(frame->pts);
        for (auto& old : retired)
        {
          BeginOperation(3);
          const bool returned = old->Retire();
          const auto retireUs = EndOperation();
          if (returned)
          {
            old.reset();
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_count;
            ++m_progress.retired;
            m_progress.retireUs += retireUs;
            m_changed.notify_all();
          }
          else
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_progress.retireUs += retireUs;
            m_retired.push_back(std::move(old));
          }
        }
        bool nativePaced = false;
        bool waitingForControl = false;
        if (frame)
        {
          BeginOperation(1);
          const auto result = frame->Submit(m_previousPts);
          const auto submitUs = EndOperation();
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_progress.submitUs += submitUs;
            if (result == Frame::Submission::SUBMITTED)
              ++m_progress.qbufAttempts;
            if (result == Frame::Submission::BLOCKED)
              ++m_progress.blocked;
            if (result == Frame::Submission::SUBMITTED || result == Frame::Submission::REUSED)
              frame->stepBase.reset();
          }
          if (result == Frame::Submission::SUBMITTED || result == Frame::Submission::REUSED)
            submitted = true;
          if (result == Frame::Submission::INVALIDATED)
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_pending = {};
            m_controlSinceUs = 0;
            ++m_progress.discarded;
            m_invalidatedAdvanceCount =
                m_current->stepBase.value_or(m_current->advanceCount);
            m_retired.push_back(std::move(m_current));
            advance = true;
            submitted = false;
            passes = 0;
          }
          bool ready =
              result != Frame::Submission::BLOCKED && result != Frame::Submission::INVALIDATED;
          {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (submitted && (m_applied != m_control || m_appliedEpoch != frame->epoch))
            {
              if (!m_pending.frame)
                m_controlSinceUs = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
              m_pending = {m_control, frame};
              ready = false;
              waitingForControl = true;
            }
          }
          if (ready)
          {
            if (!passes)
              passes = frame->method == Method::SINGLE ? 1 : 2;
            const unsigned int attempts = frame->method == Method::BLEND ? passes : 1;
            for (unsigned int pass = 0; pass < attempts && !m_stop; ++pass)
            {
              BeginOperation(2);
              const bool polled = frame->Poll();
              nativePaced = polled && frame->PollPaces();
              const auto pollUs = EndOperation();
              std::lock_guard<std::mutex> lock(m_mutex);
              m_progress.pollUs += pollUs;
              if (!polled)
                break;
              --passes;
              ++m_progress.polls;
              m_observation = {frame->observation, frame->pts, frame->epoch, frame->overlayContent};
              advance = passes == 0;
              if (advance && !frame->presented)
              {
                ++m_progress.completed; // software pass completion, not scanout
                frame->presented = true;
              }
              m_changed.notify_all();
            }
          }
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        if (nativePaced)
        {
          // As in the serialized renderer, poll again on the next pass even
          // when holding the same frame. A stale notification then leads to a
          // fresh IRQ wait instead of an unrelated timer phase between polls.
          // Re-enter timer fallback from now if native pacing becomes unavailable.
          scheduledRefresh = 0;
          m_wakeLateUs = 0;
          continue;
        }
        // Main-thread setup can finish well before the fallback deadline.
        // Resume polling on its receipt, including one that preceded this wait.
        // Other notifications must not turn unavailable native pacing into a spin.
        const bool woke = m_changed.wait_until(lock, nextTick, [&]
        {
          return m_stop.load() || (waitingForControl && !m_pending.frame);
        });
        if (woke)
          scheduledRefresh = 0;
        if (diagnostics)
        {
          const auto late = std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - nextTick).count();
          m_wakeLateUs = late > 0 ? static_cast<uint64_t>(late) : 0;
          m_wakeLateMaxUs = std::max(m_wakeLateMaxUs, m_wakeLateUs);
        }
      }
      if (started)
        m_hooks.finish();
      m_phase = Phase::STOPPED;
    }
    catch (...)
    {
      m_stop = true;
      m_phase = Phase::FAILED;
      // A failed operation cannot acknowledge an owner transfer.
    }
  }

  void BeginOperation(int operation)
  {
    // No additional hot-path mutex: one token publishes operation and start.
    if (PLAYBACK_DIAGNOSTICS::Enabled())
      m_operationToken.store((PLAYBACK_DIAGNOSTICS::NowUs() << 2) | operation,
                             std::memory_order_relaxed);
  }
  uint64_t EndOperation()
  {
    const auto token = m_operationToken.exchange(0, std::memory_order_relaxed);
    return token ? PLAYBACK_DIAGNOSTICS::NowUs() - (token >> 2) : 0;
  }
  Timing m_diagnosticTiming;
  PLAYBACK_DIAGNOSTICS::Progress m_progress;
  uint64_t m_controlSinceUs{0};
  std::atomic<uint64_t> m_operationToken{0};
  int m_sampledCpu{-1};
  uint64_t m_wakeLateMaxUs{0}, m_cpuSampleUs{0};
  uint64_t m_wakeLateUs{0}, m_loopGapUs{0}, m_loopGapMaxUs{0}, m_missedDeadlines{0};
  uint64_t m_skipSerial{0}, m_lostSkipEpisodes{0};
  std::deque<SkipEpisode> m_skipEpisodes; // At most eight events per report, with loss counted.
  const size_t m_capacity;
  Hooks m_hooks;
  mutable std::mutex m_mutex;
  std::condition_variable m_changed;
  std::thread m_thread;
  std::atomic<Phase> m_phase{Phase::STARTING};
  std::atomic<bool> m_stop{false};
  bool m_authorized{false};
  bool m_show{false};
  bool m_forceNext{false};
  bool m_resetClock{false};
  uint64_t m_timingGeneration{0};
  uint64_t m_serial{0};
  size_t m_count{0};
  std::vector<uint64_t> m_reservations;
  std::deque<std::shared_ptr<Frame>> m_queue;
  std::atomic<double> m_liveShift{0}; // applied live shift, DVD time units (written under m_mutex)
  double m_shiftRequest{0};           // pending live shift, DVD time units (m_mutex)
  double m_liveShiftMin{-150000.0}, m_liveShiftMax{300000.0}; // m_mutex
  std::atomic<uint64_t> m_cadenceGeneration{0};
  double m_cadencePts{0};
  int m_cadence{0}, m_cadenceCandidate{0}, m_cadenceRun{0};
  std::shared_ptr<Frame> m_current, m_past;
  std::optional<int64_t> m_invalidatedAdvanceCount;
  std::vector<std::shared_ptr<Frame>> m_retired;
  Observation m_observation;
  uint64_t m_guiTimingGeneration{0};
  double m_guiRefreshPeriod{0}, m_nextRefreshPts{0};
  ControlRequest m_pending;
  uint64_t m_control{1}, m_applied{0}, m_appliedEpoch{0};
  double m_error{0}, m_syncOffset{0}, m_renderPts{DVD_NOPTS_VALUE};
  int m_samples{0}, m_skipped{0}, m_previousPts{-1}, m_late{-1};
  double m_halfUnit{0}, m_halfPhase{0}, m_halfShift{0}, m_halfCos{0}, m_halfSin{0};
  int m_halfSamples{0};
  bool m_halfLocked{false}, m_halfPaused{false}, m_halfFresh{false};
};
