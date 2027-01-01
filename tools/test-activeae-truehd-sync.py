#!/usr/bin/env python3
"""Replay ActiveAE sync accounting with captured TrueHD start and seek errors.

Runs the production resume path, sampler arithmetic, SyncStream, CSyncError and
raw output queueing. The clock, delay, timer and packet pools are controlled
host boundaries. Receiver timing and physical delivery need device tests.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
AE = ROOT / "xbmc/cores/AudioEngine/Engines/ActiveAE"


def block(text, marker):
    start = text.index(marker)
    opening = text.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


def harness(engine):
    header = (AE / "ActiveAEStream.h").read_text()
    # Include the actual TrueHD predicate and sampler, not a duplicate equation.
    predicate = re.search(r"const bool isTrueHDPassthrough =.*?;", engine, re.S).group()
    sample = engine[engine.index("        AEDelayStatus status;", engine.index("// calculate sync error")):
                    engine.index("        if (error > maxError)", engine.index("// calculate sync error"))]
    sample = sample.replace("(*it)->", "stream->")
    constants = "\n".join(re.findall(r"constexpr double TRUEHD_SYNC_ERROR_SCALE = .*?;", engine))
    # Historical inputs predate the resume message or the pool wait result.
    controls = engine if 'waitForSilence' in engine else (AE / 'ActiveAE.cpp').read_text()
    flush = block(controls, "void CActiveAE::SFlushStream(")
    flush = flush[flush.index('stream->m_paused ='):flush.index('stream->ResetFreeBuffers();')]
    # Exercise both control handlers with the resume payload copied by the sender.
    case = "case CActiveAEControlProtocol::RESUMESTREAM:"
    play, idle = [block(s, case)[len(case):] for s in
                  (controls, controls[controls.index('case AE_TOP_CONFIGURED_IDLE:'):])]
    raw_guard = 'if (!(*it)->m_processingBuffers->m_outputSamples.empty()'
    raw = block(controls[controls.rindex(raw_guard, 0, controls.index('buffer = SyncStream(*it')):], raw_guard)
    mix_start = controls.index('bool waitForSilence;', controls.index('// mix streams and sounds'))
    mix = controls[mix_start:controls.index('(*it)->m_started = true;', mix_start)]
    sync = block(engine, "CSampleBuffer* CActiveAE::SyncStream(")
    if 'waitForSilence' not in sync:
        sync = sync[:sync.index('(')] + '(CActiveAEStream* stream, bool& waitForSilence, ' \
            'std::array<CSampleBuffer*, 2>* extraPauses)\n{\n' \
            '  waitForSilence = false; (void)extraPauses;\n' + sync.split('{', 1)[1]
    control = '\n'.join([
        block((AE / 'ActiveAEStream.cpp').read_text(), 'void CActiveAEStream::Resume('),
        block(controls, 'void CActiveAE::ResumeStream('),
        block((ROOT / 'xbmc/cores/VideoPlayer/AudioSinkAE.cpp').read_text(),
              'void CAudioSinkAE::Resume(')])
    reason = block((AE.parents[1] / "Interfaces/AEStream.h").read_text(), "enum class AEStreamResume")
    resume_sync = block(controls, "void CActiveAE::SResumeStream(")
    send_paused = block(controls, "void CActiveAE::SendPausedSinkSamples(")
    return r'''
#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include "utils/PlaybackSyncTrace.h"
using namespace std::chrono_literals;
static long nowMs = 0;
namespace XbmcThreads {
template<class T = void> struct EndTime {
  long start = 0, duration = 0;
  void Set(std::chrono::milliseconds value) {start = nowMs; duration = value.count();}
  bool IsTimePast() const {return nowMs - start >= duration;}
  auto GetStartTime() const {return std::chrono::steady_clock::time_point(std::chrono::milliseconds(start));}
};
}
@REASON@;
@SYNC_ERROR@;
constexpr int LOGDEBUG = 0, LOGAUDIO = 1, LOGINFO = 2, LOGWARNING = 3;
struct CLog {template<class... T> static void Log(int, T...) {}};
struct CAESyncInfo {enum AESyncState {SYNC_START, SYNC_MUTE, SYNC_ADJUST, SYNC_INSYNC, SYNC_STARTUP};};
struct CAEStreamInfo {
  enum Type {STREAM_TYPE_TRUEHD, STREAM_TYPE_AC3};
  Type m_type = STREAM_TYPE_TRUEHD;
  double duration = 20;
  bool m_dtsX = false;
  double GetDuration() const {return duration;}
};
struct Format {CAEStreamInfo m_streamInfo; int m_frames = 960;};
namespace AEStartupPrime {
constexpr bool IsPrimeType(CAEStreamInfo::Type type) {
  return type == CAEStreamInfo::STREAM_TYPE_TRUEHD || type == CAEStreamInfo::STREAM_TYPE_AC3;
}
}
@STARTUP@;
struct Clock {
  double value = 1000;
  double GetClock() const {return value;}
  // The requested play speed (tempo) and the DISCON trim are independent:
  // GetClockSpeed() carries both, GetPlaySpeed() only the request.
  double playSpeed = 1, trim = 0;
  double GetClockSpeed() const {return playSpeed + trim;}
  double GetPlaySpeed() const {return playSpeed;}
  PLAYBACK_DIAGNOSTICS::SyncTrace* trace = nullptr;
  auto GetSyncTrace() const {return trace;}
  // Startup prime is off, so the player never arms a startup hold.
  bool WantsStartupSync() const {return false;} void CancelStartupSync() {assert(false);}
};
struct Config {int sample_rate = 48000, channels = 1;};
struct Packet {
  Config config;
  int nb_samples = 960, max_nb_samples = 48000, pause_burst_ms = 0;
  int planes = 1, bytes_per_sample = 1, linesize = 48000;
  unsigned char storage[48000]{};
  unsigned char* data[1]{storage};
};
struct CSampleBuffer {
  Packet packet;
  Packet* pkt = &packet;
  double timestamp = 0;
  int pkt_start_offset = 0;
  int returned=0;
  void Return() {++returned;}
};
struct Buffers {
  void SetRR(double value, double threshold, bool) {SetRR(value, threshold);}
  Format m_inputFormat;
  std::deque<CSampleBuffer*> m_outputSamples, m_inputSamples;
  double rr = 0;
  void SetRR(double value, double) {rr = value;}
  double GetRR() const {return rr;}
};
struct Pool {
  CSampleBuffer buffer, extra, second;
  bool available = true;
  size_t spares = 2;
  std::deque<CSampleBuffer*> m_freeSamples;
  void reset() {
    m_freeSamples.clear();
    if (available) m_freeSamples.push_back(&buffer);
    if (available && spares) m_freeSamples.push_back(&extra);
    if (available && spares>1) m_freeSamples.push_back(&second);
  }
  CSampleBuffer* GetFreeBuffer() {
    if (m_freeSamples.empty()) return nullptr;
    auto* sample=m_freeSamples.front();
    m_freeSamples.pop_front();
    return sample;
  }
};
struct CActiveAE;
struct CActiveAEStream {
  CActiveAE* m_activeAE = nullptr;
  unsigned int m_id = 1;
  uint64_t m_earlyGen = 0; // no early prime key with the prime off
  bool m_startupPrimeOffer = false; // music only; every stream here has a clock
  bool m_paused = false, m_started = false;
  AEStreamResume m_resumeReason=AEStreamResume::NORMAL;
  void Resume(AEStreamResume);
  Clock clock;
  Clock* m_pClock = &clock;
  Buffers buffers;
  Buffers* m_processingBuffers = &buffers;
  Format m_format;
  CAESyncInfo::AESyncState m_syncState = CAESyncInfo::SYNC_START;
  CSyncError m_syncError;
  bool m_resampleMode = false;
  double m_resampleIntegral = 0, m_lastSyncError = 0;
  std::chrono::milliseconds GetErrorInterval() const {return 1000ms;}
  double CalcResampleRatio(double) const {return 1;}
};
@RESUME_MESSAGE@;
struct CActiveAEControlProtocol {enum {RESUMESTREAM};};
struct CSinkControlProtocol {enum {STREAMING, STARTUPDELAY, CANCELSTARTUP, ACC, STARTUPNOTNEEDED};};
struct Message {int signal = 0; void Release() {}};
struct CSinkDataProtocol {enum {SAMPLE};};
using CCriticalSection = std::mutex;
struct CAudioSinkAE {
  CCriticalSection m_critSection;
  CActiveAEStream* m_pAudioStream;
  bool m_bPaused = true;
  void Resume(AEStreamResume);
};
struct AEDelayStatus {double delay = 0; double GetDelay() const {return delay;}};
struct Stats {
  double delay = 0.1;
  int queued = 0;
  void GetDelay(AEDelayStatus& status) {status.delay = delay;}
  void UpdateStream(CActiveAEStream*) {}
  void AddSamples(int count, int) {queued+=count;}
};
@CONSTANTS@
struct CActiveAE {
  struct Port {
    MsgStreamResume message{};
    void SendOutMessage(int signal, const void* ptr, size_t size) {
      assert(signal==CActiveAEControlProtocol::RESUMESTREAM && size==sizeof(message));
      std::memcpy(&message,ptr,size);
    }
  } m_controlPort;
  struct Sink {
    struct SinkPort {
      void SendOutMessage(int signal, void* value, size_t) {
        assert(signal == CSinkControlProtocol::STREAMING && *static_cast<bool*>(value));
      }
      // No startup hold is armed, so SyncStream never requests the native startup delay.
      bool SendOutMessageSync(int, Message**, std::chrono::seconds, const void*, size_t) {
        assert(false); return false;
      }
    } m_controlPort;
    struct {
      std::deque<CSampleBuffer*> sent;
      void SendOutMessage(int signal, void* value, size_t) {
        assert(signal == CSinkDataProtocol::SAMPLE);
        sent.push_back(*static_cast<CSampleBuffer**>(value));
      }
    } m_dataPort;
  } m_sink;
  std::deque<CSampleBuffer*> m_pausedSinkSamples;
  bool m_pausePreserved = false, m_resumeEpoch = false, m_trueHDPauseHeld = false;
  XbmcThreads::EndTime<> m_resumeEpochTimer;
  void SendPausedSinkSamples();
  void SResumeStream(CActiveAEStream* stream, AEStreamResume reason = AEStreamResume::NORMAL);
  enum {AE_TOP_CONFIGURED_PLAY};
  int m_state = -1;
  std::chrono::milliseconds m_extTimeout{};
  uint64_t m_startupEpoch = 0;
  bool m_startupFormatChanged = false;
  void OfferClocklessStartupPrime(CActiveAEStream*) {assert(false);}
  // Startup prime is off: no stream reaches SYNC_STARTUP, so production's cancel is a no-op.
  void CancelStartupSync(CActiveAEStream* s, bool = true) {assert(s->m_syncState != CAESyncInfo::SYNC_STARTUP);}
  void ResumeStream(CActiveAEStream*,AEStreamResume);
  void dispatch(bool idle) {
    struct Message {void* data;} message{&m_controlPort.message};
    auto* msg=&message;
    bool streaming=false;
    if (idle) @IDLE@
    CActiveAEStream* stream;
    @PLAY@
  }
  void flush(CActiveAEStream* stream) {@FLUSH@}
  enum Mode {MODE_RAW, MODE_PCM, MODE_TRANSCODE};
  Mode m_mode = MODE_RAW;
  Format m_sinkFormat, m_encoderFormat;
  struct {double atempoThreshold = 0;} m_settings;
  Pool pool;
  Pool* m_silenceBuffers = &pool;
  Stats m_stats;
  CSampleBuffer* SyncStream(CActiveAEStream* stream, bool& waitForSilence,
                            std::array<CSampleBuffer*, 2>* extraPauses=nullptr);
  CSampleBuffer* syncNow(CActiveAEStream* stream) {
    bool wait=false;
    auto* out=SyncStream(stream,wait);
    assert(!wait);
    return out;
  }
  Buffers sinkBuffers, *m_sinkBuffers=&sinkBuffers;
  int m_streams=1;
  void rawStep(CActiveAEStream* stream) {
    auto it=&stream;
    CSampleBuffer* buffer;
    do { @RAW@ } while (false);
  }
  bool mixStep(CActiveAEStream* stream, CSampleBuffer*& out) {
    auto it=&stream;
    do {
      @MIX@
      return true; // mixer would consume the stream's real samples
    } while (false);
    return false;
  }
  void Sample(CActiveAEStream* stream) {
    auto* buf = stream->m_processingBuffers->m_outputSamples.front();
    @PREDICATE@
    @SAMPLE@
    (void)maxError;
    stream->m_syncError.Add(error);
  }
};
@CONTROL@
@SYNC_STREAM@
@SEND_PAUSED@
@RESUME_SYNC@
static void near(double actual, double expected) {
  if (std::abs(actual - expected) > 1e-7) {
    std::cerr << "expected " << expected << ", got " << actual << '\n';
    std::abort();
  }
}
struct Replay {
  CActiveAE engine;
  CActiveAEStream stream;
  CSampleBuffer packet;
  double rawError = 0, scale = 0.45;
  int pauseMs = 0, droppedMs = 0;
  Replay(bool truehd = true, bool pcm = false) {
    nowMs = 0;
    stream.m_activeAE = &engine;
    stream.m_syncError.Flush();
    stream.buffers.m_outputSamples.push_back(&packet);
    if (!truehd) {
      engine.m_sinkFormat.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
      stream.m_format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    }
    if (pcm) engine.m_mode = CActiveAE::MODE_PCM;
    if (!truehd || pcm) scale = 1;
  }
  void resume(bool seek, bool idle=false) {
    resume(seek ? AEStreamResume::TRUEHD_SEEK : AEStreamResume::NORMAL,idle);
  }
  void resume(AEStreamResume reason, bool idle=false) {
    CAudioSinkAE sink;
    sink.m_pAudioStream=&stream;
    stream.m_paused=true;
    sink.Resume(reason);
    engine.dispatch(idle);
    assert(!stream.m_paused && stream.m_syncState==CAESyncInfo::SYNC_START);
  }
  void dispatchResume(bool idle, AEStreamResume reason=AEStreamResume::NORMAL) {
    engine.m_controlPort.message = MsgStreamResume{&stream, reason};
    engine.dispatch(idle);
    assert(!stream.m_paused);
  }
  void sample() {
    // Submit the same known physical lead through the production delay equation.
    packet.timestamp = stream.clock.value + engine.m_stats.delay * 1000 + rawError;
    packet.pkt_start_offset = 0;
    engine.Sample(&stream);
  }
  void resetPacket() {packet.pkt->nb_samples = 960; packet.pkt->pause_burst_ms = 0;}
  Buffers& buffers() {return stream.buffers;}
  void acquire(double measuredError) {
    rawError = measuredError / scale;
    assert(engine.syncNow(&stream) == nullptr);
    assert(stream.m_syncState == CAESyncInfo::SYNC_MUTE);
    resetPacket();
    nowMs += 101;
    sample();
  }
  void step(bool checkUnits = true) {
    engine.pool.reset();
    CSampleBuffer* out=nullptr;
    if (engine.m_mode==CActiveAE::MODE_RAW) {
      engine.m_stats.queued=0;
      engine.rawStep(&stream);
      auto& queued=engine.sinkBuffers.m_inputSamples;
      if (!engine.pool.available) {
        assert(queued.empty() && engine.m_stats.queued==0);
        assert(buffers().m_outputSamples.size()==1 && buffers().m_outputSamples.front()==&packet);
        assert(packet.pkt->nb_samples==960 && packet.pkt->pause_burst_ms==0);
        assert(stream.m_syncState==CAESyncInfo::SYNC_ADJUST);
        return;
      }
      assert(!queued.empty() && queued.size()<=3 && int(queued.size())==engine.m_stats.queued);
      if (queued.front()==&packet)
        stream.buffers.m_outputSamples.push_back(&packet);
      else
        out=queued.front();
      for (size_t i=1;i<queued.size();++i) {
        assert(out && queued[i]!=out && queued[i]!=&packet && queued[i]!=queued[i-1]);
        assert(queued[i]->pkt->pause_burst_ms==20 && !queued[i]->pkt->nb_samples);
        assert(stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
        rawError-=20;
        pauseMs+=20;
      }
      queued.clear();
    } else out=engine.syncNow(&stream);
    if (out) {
      double elapsed = engine.m_mode == CActiveAE::MODE_RAW ? out->pkt->pause_burst_ms :
                       out->pkt->nb_samples * 1000.0 / out->pkt->config.sample_rate;
      rawError -= elapsed;
      pauseMs += elapsed;
    }
    else if (packet.pkt->nb_samples < 960 && stream.m_syncState != CAESyncInfo::SYNC_MUTE) {
      double elapsed = engine.m_mode == CActiveAE::MODE_RAW ? 20 :
                       (960 - packet.pkt->nb_samples) * 1000.0 / packet.pkt->config.sample_rate;
      rawError += elapsed;
      droppedMs += elapsed;
    }
    if (checkUnits && stream.m_syncState == CAESyncInfo::SYNC_ADJUST) {
      unsigned int time;
      near(stream.m_syncError.GetLastError(time), scale * rawError);
    }
    resetPacket();
  }
  void settle(bool checkUnits = true) {
    for (int i = 0; i < 100; ++i) {
      step(checkUnits);
      if (stream.m_syncState == CAESyncInfo::SYNC_INSYNC) return;
    }
    assert(false && "adjustment did not converge");
  }
  void nextWindow() {
    nowMs += 1001;
    sample();
    step();
  }
};
// Start and seek adjustments are single-use. After acquisition, neither later SyncStream calls,
// a reacquisition without a resume message (ReleasePausedSinkSamples, epoch fallback) nor an
// ordinary flushed or held pause/resume may reuse the reason for extra pauses.
void staleReason() {
  using Reason=AEStreamResume;
  struct Case {Reason reason; double initial; int pause, extra;};
  for (auto c : {Case{Reason::TRUEHD_START,155,280,40}, Case{Reason::TRUEHD_SEEK,41,40,20}})
  for (bool idle : {false,true}) for (int next : {0,1,2}) {
    Replay r;
    r.resume(c.reason,idle);
    r.acquire(c.initial);
    r.settle();
    assert(r.pauseMs==c.pause+c.extra && !r.droppedMs);
    for (int i=0;i<3;++i) {
      r.nextWindow();
      assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
      assert(r.pauseMs==c.pause+c.extra && !r.droppedMs && "stale reason: repeated in sync");
    }
    const int before=r.pauseMs;
    if (next==0) {
      r.stream.m_syncState=CAESyncInfo::SYNC_START;
    } else if (next==1) {
      r.resume(Reason::NORMAL,idle);
    } else {
      r.stream.m_paused=true;
      r.engine.m_trueHDPauseHeld=true;
      r.dispatchResume(idle,Reason::NORMAL);
      assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
      r.nextWindow();
      assert(r.pauseMs==before && "stale reason: held resume");
      r.stream.m_syncState=CAESyncInfo::SYNC_START;
    }
    r.acquire(c.initial);
    r.settle();
    assert(r.pauseMs-before==c.pause && "stale reason: reacquisition reused start/seek pauses");
    assert(r.stream.m_resumeReason==Reason::NORMAL);
  }
}
void startupAdjustment() {
  using Reason=AEStreamResume;
  // Initial scaled error, original startup silence and later scaled error.
  // The two lower residuals on affected switches overlap clean starts.
  // Leave their original clock correction in place.
  struct Capture {double initial; int pause; double later;};
  for (bool idle : {false,true}) {
    for (auto c : {Capture{133.672633,240,29.561865}, Capture{155.149781,280,24.724809}}) {
      Replay r;
      r.resume(Reason::TRUEHD_START,idle);
      r.acquire(c.initial);
      r.settle();
      assert(r.pauseMs==c.pause+40 && !r.droppedMs);
      assert(r.stream.m_resumeReason==Reason::NORMAL);
      r.rawError+=(c.later-c.initial)/r.scale+c.pause;
      r.nextWindow();
      unsigned int t;
      double feedback=r.stream.m_syncError.GetLastError(t);
      near(feedback,c.later-18);
      assert(feedback>0 && feedback<20);
      for (double raw : {-220.,-61.,-59.,0.,44.,45.,70.,220.}) {
        r.rawError=raw;
        r.nextWindow();
        near(r.stream.m_syncError.GetLastError(t),raw*r.scale);
        assert(r.pauseMs==c.pause+40 && !r.droppedMs);
      }
      r.rawError=245.;
      r.nextWindow();
      r.settle();
      assert(r.pauseMs==c.pause+40+180); // unchanged drift recovery
    }
    // Confirmed lead but no pair for ambiguous feedback. The last two
    // captures were clean switches despite a >260 ms resync mismatch.
    for (auto c : {Capture{168.017168,320,28.803768}, Capture{158.213183,300,32.808821},
                   Capture{148.965002,280,0}, Capture{149.127326,280,0}}) {
      Replay r;
      r.resume(Reason::TRUEHD_START,idle);
      r.acquire(c.initial);
      r.settle();
      assert(r.pauseMs==c.pause && !r.droppedMs && r.stream.m_resumeReason==Reason::NORMAL);
      if (c.later) {
        r.rawError+=(c.later-c.initial)/r.scale+c.pause;
        r.nextWindow();
        unsigned int t;
        near(r.stream.m_syncError.GetLastError(t),c.later);
      }
    }
    for (auto c : {Capture{129.097794,240,13.132},Capture{97.210663,160,16.875},
                   Capture{115.995776,200,16.106},Capture{104.433555,180,16.552},
                   Capture{101.258415,160,17.518},Capture{129.206361,240,15.369},
                   Capture{132.735030,240,17.417}}) {
      Replay r;
      r.resume(Reason::NORMAL,idle);
      r.acquire(c.initial);
      r.settle();
      assert(r.pauseMs==c.pause && !r.droppedMs);
      r.rawError+=(c.later-c.initial)/r.scale+c.pause;
      r.nextWindow();
      unsigned int t;
      near(r.stream.m_syncError.GetLastError(t),c.later);
    }
  }
  // No partial pair or deferred retry on pool pressure. Never turn
  // a seek, a small error, or a negative correction into a startup pair.
  struct Boundary {double initial; bool pair;};
  const Boundary boundaries[]={{-135,false},{0,false},{41,false},{99,false},{100,false},
                               {101,true},{105,false},{106.01,true},{155,true},{200,true}};
  for (size_t spares : {0,1,2}) for (auto [initial,pair] : boundaries) {
    Replay normal;
    normal.acquire(initial);
    normal.settle();
    Replay r;
    r.resume(Reason::TRUEHD_START);
    r.engine.pool.spares=spares;
    r.acquire(initial);
    r.settle();
    assert(r.pauseMs==normal.pauseMs+(spares==2 && pair ? 40 : 0));
    assert(r.droppedMs==normal.droppedMs && r.stream.m_resumeReason==Reason::NORMAL);
  }
  // A later average cannot inherit the initial large error after a stall.
  {
    Replay r;
    r.resume(Reason::TRUEHD_START);
    r.acquire(155);
    r.engine.pool.available=false;
    r.step();
    r.engine.pool.available=true;
    nowMs+=101;
    r.sample();
    r.settle();
    assert(r.pauseMs==280 && r.stream.m_resumeReason==Reason::NORMAL);
  }
  // Exactly 25 ms left after nine ordinary packets must stay untouched.
  {
    Replay r;
    r.resume(Reason::TRUEHD_START);
    r.acquire(106);
    r.stream.m_syncError.Flush(0ms);
    r.stream.m_syncError.Add(106);
    r.settle();
    assert(r.pauseMs==180);
  }
  for (bool flush : {false,true}) {
    Replay r;
    r.resume(Reason::TRUEHD_START);
    r.acquire(155);
    r.step();
    if (flush) r.engine.flush(&r.stream); else r.resume(false);
    r.acquire(155);
    r.settle();
    assert(r.pauseMs==20+280 && r.stream.m_resumeReason==Reason::NORMAL);
  }
  enum Control {AC3, PCM, OTHER_PERIOD, RESAMPLE};
  for (auto mode : {AC3,PCM,OTHER_PERIOD,RESAMPLE}) {
    int baseline=0;
    for (auto reason : {Reason::NORMAL,Reason::TRUEHD_START}) {
      Replay r(mode!=AC3,mode==PCM);
      if (mode==OTHER_PERIOD) r.stream.m_format.m_streamInfo.duration=3840./176400*1000;
      if (mode==RESAMPLE) r.stream.m_resampleMode=true;
      r.resume(reason);
      r.acquire(155);
      r.settle();
      if (reason==Reason::NORMAL) baseline=r.pauseMs;
      else assert(r.pauseMs==baseline);
    }
  }
}
void seekAdjustment() {
  // Two runs of four playing seeks on 0753. Only the correction-triggering
  // averages were logged. The other seeks are controls for acquisition.
  struct Capture {double initial; int pause; double later;};
  const Capture seeks[] = {
    {41.206234,40,24.954888}, {58.517128,80,0}, {43.211698,40,0}, {52.639058,60,23.030590},
    {40.094238,40,20.579136}, {58.463784,80,0}, {43.007381,40,0}, {47.032458,40,20.959084}
  };
  for (bool idle : {false,true}) for (bool seek : {false,true}) for (auto c : seeks) {
    Replay r;
    r.resume(seek,idle);
    r.acquire(c.initial);
    r.settle();
    assert(r.pauseMs == c.pause + (seek ? 20 : 0) && r.droppedMs == 0);
    assert(r.stream.m_resumeReason==AEStreamResume::NORMAL);
    // Replay the observed change in sink/clock conditions after acquisition.
    // This projects the impact on feedback, not physical receiver timing.
    unsigned int time;
    if (c.later) {
      r.rawError += (c.later - c.initial) / r.scale + c.pause;
      r.nextWindow();
      double feedback=r.stream.m_syncError.GetLastError(time);
      near(feedback,c.later-(seek ? 9 : 0));
      assert((feedback>20)==!seek);
    }
    // From here, identical sink offsets must produce identical feedback,
    // including errors on either side of the player's correction gates.
    for (double raw : {-61.,-59.,0.,44.,45.,70.,-220.,220.}) {
      r.rawError=raw;
      r.nextWindow();
      near(r.stream.m_syncError.GetLastError(time),raw*r.scale);
      assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
      assert(r.pauseMs==c.pause+(seek ? 20 : 0) && r.droppedMs==0);
    }
    int before=r.pauseMs;
    r.rawError=245.;
    r.nextWindow();
    r.settle();
    assert(r.pauseMs-before==180); // normal >100 ms drift recovery
  }
  // The upper end can still exceed +20 ms after the extra burst.
  // Never iterate to a tighter target, never change the negative path.
  {
    Replay r;
    r.resume(true);
    r.acquire(29);
    // Avoid round-off in the fake sink subtraction at the exact +20 ms boundary.
    r.stream.m_syncError.Flush(0ms);
    r.stream.m_syncError.Add(29);
    r.step();
    assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC && r.pauseMs==20);
  }
  for (double error : {-179.,-42.,-29.,0.,19.,29.,29.001,38.999,39.,100.,101.,179.}) {
    Replay plain,seek;
    plain.acquire(error);
    plain.settle();
    seek.resume(true);
    seek.acquire(error);
    seek.settle();
    int extra=(error>29 && error<=100) ? 20 : 0;
    assert(seek.pauseMs==plain.pauseMs+extra && seek.droppedMs==plain.droppedMs);
    assert(seek.stream.m_resumeReason==AEStreamResume::NORMAL);
  }
  for (bool flush : {false,true}) {
    Replay r;
    r.resume(true);
    r.acquire(41);
    r.step();
    if (flush) r.engine.flush(&r.stream); else r.resume(false);
    assert(r.stream.m_resumeReason==AEStreamResume::NORMAL);
    r.acquire(41);
    r.settle();
    assert(r.pauseMs==60); // one before interruption, two on ordinary restart
  }
  // A delayed callback must already be using the normal 1-second average.
  {
    Replay r;
    r.resume(true);
    r.acquire(41);
    r.step(); r.step();
    assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC && r.pauseMs==60);
    nowMs+=101;
    r.rawError=180;
    r.sample();
    r.step();
    assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC && r.pauseMs==60);
  }
  // If the pool has only the ordinary pause, proceed without the extra one.
  {
    Replay r;
    r.resume(true);
    r.acquire(41);
    r.engine.pool.spares=0;
    r.settle();
    assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC && r.pauseMs==40);
    near(r.rawError,41/.45-40);
  }
  // Even a wrongly flagged stream cannot change other formats or resampling.
  enum Control { AC3, PCM, OTHER_PERIOD, RESAMPLE };
  for (auto mode : {AC3, PCM, OTHER_PERIOD, RESAMPLE}) {
    int baseline=0;
    for (bool seek : {false,true}) {
      Replay r(mode!=AC3,mode==PCM);
      if (mode==OTHER_PERIOD) r.stream.m_format.m_streamInfo.duration=3840./176400*1000;
      if (mode==RESAMPLE) r.stream.m_resampleMode=true;
      r.resume(seek);
      r.acquire(65);
      r.settle();
      if (!seek) baseline=r.pauseMs;
      else assert(r.pauseMs==baseline);
    }
  }
}
int main(int argc, char**) {
  const bool describeOriginal = argc > 1;
  // Clock-feedback (non-resample) audio runs at the requested tempo, quantized to
  // 0.01, from acquisition through steady state. The clock trim never reaches it,
  // so 0.99x and 1.01x are not mistaken for trim, and trim alone stays at 1x.
  // Fast-forward speeds and resample mode keep 1.0.
  for(double speed:{1.0,0.99,1.01,1.15,0.8,1.5,2.0})for(double trim:{-0.015,0.0,0.015})for(bool resample:{false,true}){
    Replay r(false,true);
    r.stream.clock.playSpeed=speed;
    r.stream.clock.trim=trim;
    r.stream.m_resampleMode=resample;
    const double expected=(resample||speed>=2.0)?1.0:1.0/(std::round(speed*100)/100);
    r.acquire(0);
    near(r.buffers().rr,expected);
    for(int i=0;i<12;++i){nowMs+=101;r.resetPacket();r.sample();r.step();
      if(!resample&&r.stream.m_syncState!=CAESyncInfo::SYNC_ADJUST)near(r.buffers().rr,expected);}
  }
  // A new play speed is followed at once, not at the next error check. Resample mode leaves it to
  // CalcResampleRatio.
  for(double speed:{0.99,1.01,1.15,0.8,1.5})for(bool resample:{false,true}){
    Replay r(false,true);
    r.stream.m_resampleMode=resample;
    r.acquire(0);
    r.stream.m_syncState=CAESyncInfo::SYNC_INSYNC;
    r.stream.m_syncError.Flush(1000ms);
    for(double next:{speed,1.0}){
      const double before=r.buffers().rr;
      r.stream.clock.playSpeed=next;
      r.resetPacket();r.step();
      near(r.buffers().rr,resample?before:1.0/next);
      assert(r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
    }
  }
  // Acquisition must remain inaudible, before either sign of correction.
  for(bool pcm:{false,true})for(bool truehd:{false,true}){
    Replay replay(truehd,pcm);
    std::memset(replay.packet.pkt->storage,0x5a,sizeof(replay.packet.pkt->storage));
    assert(replay.engine.syncNow(&replay.stream)==nullptr);
    assert(replay.stream.m_syncState==CAESyncInfo::SYNC_MUTE);
    if(pcm){
      for(auto value:replay.packet.pkt->storage)assert(value==0);
    }else{
      assert(replay.packet.pkt->nb_samples==0&&replay.packet.pkt->pause_burst_ms==20);
      for(auto value:replay.packet.pkt->storage)assert(value==0x5a);
    }
    replay.resetPacket();
    assert(replay.engine.syncNow(&replay.stream)==nullptr);
    if(!pcm)assert(replay.packet.pkt->nb_samples==0);
  }
  // Reported good/earlier-bad/newer-bad. Original correction counts are archived.
  const double errors[]{171.458574, 194.959359, 179.284037};
  const double nextErrors[]{91.195204, 106.850631, 105.593104};
  const int correctedMs[]{320, 380, 340}, originalMs[]{160, 180, 160};
  for (int i = 0; i < 3; ++i) {
    Replay replay;
    replay.acquire(errors[i]);
    replay.settle(!describeOriginal);
    if (describeOriginal) {
      assert(replay.pauseMs == originalMs[i]);
      std::cout << "original cycle " << i << ": pause=" << replay.pauseMs
                << "ms physical residual=" << replay.rawError
                << "ms next scaled=" << 0.45 * replay.rawError << "ms\n";
      continue;
    }
    assert(replay.pauseMs == correctedMs[i]);
    assert(std::abs(replay.scale * replay.rawError) < 30);
    // Preserve the observed change between windows, beyond the physical pause
    // correction. Individual clock/delay samples were not logged in these cases.
    replay.rawError += (nextErrors[i] - (errors[i] - 0.45 * originalMs[i])) / 0.45;
    replay.nextWindow();
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
    assert(replay.pauseMs == correctedMs[i]);
  }
  if (describeOriginal) return 0;
  {
    PLAYBACK_DIAGNOSTICS::SyncTrace trace;
    Replay plain;
    plain.resume(true);
    plain.acquire(36);
    plain.settle();
    PLAYBACK_DIAGNOSTICS::SetEnabled(true);
    Replay traced;
    traced.stream.clock.trace = &trace;
    traced.resume(true);
    traced.acquire(36);
    assert(trace.audio.Count()==1);
    trace.audio.Visit([&](const auto& a){
      near(a.rawErrorMs,36/.45);
      near(a.delayMs,traced.engine.m_stats.delay*1000);
      near(a.ptsMs,traced.packet.timestamp);
      assert(a.state==CAESyncInfo::SYNC_MUTE);
    });
    traced.settle();
    near(plain.rawError,traced.rawError);
    assert(plain.pauseMs==traced.pauseMs && plain.droppedMs==traced.droppedMs);
    PLAYBACK_DIAGNOSTICS::SetEnabled(false);
    const auto count=trace.audio.Count();
    traced.sample();
    assert(trace.audio.Count()==count);
  }
  staleReason();
  startupAdjustment();
  seekAdjustment();
  // Negative error must use the same units; both signs retain packet granularity.
  for (bool truehd : {true, false}) for (double error : {-179.284037, 179.284037}) {
    Replay replay(truehd);
    replay.acquire(error);
    replay.settle();
    assert(std::abs(replay.scale * replay.rawError) < 30);
    assert((error > 0 ? replay.pauseMs : replay.droppedMs) == (truehd ? 340 : 160));
    replay.nextWindow();
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
  }
  // Jitter damping and the original steady-state gate remain, for both signs.
  for (double raw : {-220.0, 220.0}) {
    Replay replay;
    replay.stream.m_syncState = CAESyncInfo::SYNC_INSYNC;
    replay.rawError = raw;
    nowMs = 1001;
    replay.sample();
    replay.step();
    assert(replay.pauseMs == 0 && replay.droppedMs == 0);
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
  }
  // PCM uses undamped milliseconds; no raw packet duration leaks into it.
  for (double error : {-90.0, 90.0}) {
    Replay replay(false, true);
    replay.acquire(error);
    replay.settle();
    assert(std::abs(replay.rawError) < 30);
  }
  // A large initial average retains the extra mute/re-measure recovery window.
  {
    Replay replay;
    replay.resume(AEStreamResume::TRUEHD_START);
    replay.acquire(205);
    for (int i = 0; i < 100; ++i) {
      replay.step();
      if (replay.stream.m_syncState == CAESyncInfo::SYNC_MUTE) break;
    }
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_MUTE);
    assert(replay.pauseMs == 400 && replay.stream.m_resumeReason==AEStreamResume::NORMAL);
    nowMs += 101;
    replay.sample();
    replay.settle();
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
  }
  // Clockless streams and exhausted pause-buffer pools do not fabricate correction.
  {
    Replay replay;
    replay.stream.m_pClock = nullptr;
    assert(replay.engine.syncNow(&replay.stream) == nullptr);
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_START);
  }
  {
    Replay replay;
    replay.acquire(179.284037);
    replay.engine.pool.available = false;
    for (int i=0;i<3;i++) replay.step();
    assert(replay.pauseMs == 0 && replay.stream.m_syncState == CAESyncInfo::SYNC_ADJUST);
    unsigned int time;
    near(replay.stream.m_syncError.GetLastError(time),179.284037);
    replay.engine.pool.available = true;
    replay.step();
    assert(replay.pauseMs==20 && replay.buffers().m_outputSamples.front()==&replay.packet);
    replay.settle();
  }
  // Even a small positive error must wait for its first pause. The normal
  // below-threshold completion path is valid only after allocation succeeds.
  for (bool pcm : {false,true}) {
    Replay r(false,pcm);
    r.acquire(20);
    r.engine.pool.available=false;
    CSampleBuffer* out=nullptr;
    if (pcm) {
      assert(!r.engine.mixStep(&r.stream,out) && !out);
      assert(r.stream.m_syncState==CAESyncInfo::SYNC_ADJUST);
    } else r.step();
    r.engine.pool.available=true;
    r.step();
    assert(r.pauseMs==20 && r.stream.m_syncState==CAESyncInfo::SYNC_INSYNC);
  }
  // An existing mix already supplies the output time. Release the extra
  // silence buffer instead of losing one pool entry on every adjustment.
  {
    Replay r(false,true);
    r.acquire(40);
    r.engine.pool.reset();
    CSampleBuffer other;
    CSampleBuffer* out=&other;
    assert(!r.engine.mixStep(&r.stream,out) && out==&other);
    assert(r.engine.pool.buffer.returned==1);
  }
  // An ordinary resume and a stream flush start a new 100 ms acquisition; a TrueHD resume
  // held by an unflushed pause preserves synchronized content, even with a start/seek reason.
  for (bool idle : {false, true}) for (int resume : {0, 1, 2})
      for (auto reason : {AEStreamResume::NORMAL, AEStreamResume::TRUEHD_SEEK,
                          AEStreamResume::TRUEHD_START}) {
    Replay replay;
    replay.acquire(179.284037);
    replay.settle();
    if (resume == 2) {
      replay.stream.m_paused = true;
      replay.engine.m_trueHDPauseHeld = true;
      replay.stream.m_syncError.Add(1000);
      replay.dispatchResume(idle, reason);
      assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
      assert(replay.stream.m_resumeReason == AEStreamResume::NORMAL);
      int paused = replay.pauseMs, dropped = replay.droppedMs;
      replay.rawError = 0;
      replay.sample();
      replay.step();
      assert(replay.pauseMs == paused && replay.droppedMs == dropped);
    } else {
      if (resume) replay.resume(reason, idle); else replay.engine.flush(&replay.stream);
      assert(replay.stream.m_resumeReason == (resume ? reason : AEStreamResume::NORMAL));
      replay.acquire(171.458574);
      replay.settle();
    }
    replay.nextWindow();
    assert(replay.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
  }
  // Initial starts, unsynchronized TrueHD, TrueHD not held by an unflushed pause (multi-stream
  // pause, or a flush while paused) and other formats retain acquisition.
  for (bool idle : {false, true}) for (bool truehd : {false, true})
      for (bool pcm : {false, true}) for (bool held : {false, true}) {
    Replay replay(truehd, pcm);
    for (auto state : {CAESyncInfo::SYNC_START, CAESyncInfo::SYNC_ADJUST,
                       CAESyncInfo::SYNC_INSYNC}) {
      replay.stream.m_paused = true;
      replay.stream.m_syncState = state;
      replay.engine.m_trueHDPauseHeld = held;
      replay.dispatchResume(idle);
      const bool preserve = held && truehd && !pcm && state == CAESyncInfo::SYNC_INSYNC;
      assert(replay.stream.m_syncState ==
             (preserve ? CAESyncInfo::SYNC_INSYNC : CAESyncInfo::SYNC_START));
      assert(!replay.engine.m_trueHDPauseHeld);
    }
  }
  // Preserved non-TrueHD pauses open the resume epoch, or release held audio to reacquire.
  for (bool idle : {false, true}) for (bool pcm : {false, true}) for (bool insync : {false, true}) {
    Replay replay(false, pcm);
    CSampleBuffer held;
    replay.engine.m_pausePreserved = true;
    replay.engine.m_pausedSinkSamples.push_back(&held);
    replay.stream.m_paused = true;
    replay.stream.m_syncState = insync ? CAESyncInfo::SYNC_INSYNC : CAESyncInfo::SYNC_ADJUST;
    replay.dispatchResume(idle);
    assert(!replay.engine.m_pausePreserved && replay.engine.m_resumeEpoch == insync);
    assert(replay.stream.m_syncState ==
           (insync ? CAESyncInfo::SYNC_INSYNC : CAESyncInfo::SYNC_START));
    assert(replay.engine.m_sink.m_dataPort.sent.size() == (insync ? 0u : 1u));
    assert(replay.engine.m_pausedSinkSamples.size() == (insync ? 1u : 0u));
    assert(!insync || !replay.engine.m_resumeEpochTimer.IsTimePast());
  }
  // Resuming a stream that is not paused keeps its sync error.
  {
    Replay replay;
    replay.stream.m_syncState = CAESyncInfo::SYNC_INSYNC;
    replay.stream.m_paused = false;
    replay.stream.m_syncError.Correction(27);
    replay.dispatchResume(false);
    unsigned int time;
    near(replay.stream.m_syncError.GetLastError(time), 27);
  }
  std::cout << "production TrueHD sync: bounded starts and playing seeks, captured errors, both signs, jitter, RAW/PCM, "
               "recovery, resume/flush, pause preservation and unavailable boundaries PASS\n";
}
'''.replace("@REASON@", reason).replace("@SYNC_ERROR@", block(header, "class CSyncError")).replace(
        "@CONSTANTS@", constants).replace("@PREDICATE@", predicate).replace(
        "@SAMPLE@", sample).replace("@SYNC_STREAM@", sync).replace("@RAW@", raw).replace("@MIX@", mix).replace(
        "@RESUME_MESSAGE@", block((AE/'ActiveAE.h').read_text(), 'struct MsgStreamResume')).replace(
        "@IDLE@", idle).replace("@PLAY@", play).replace("@CONTROL@", control).replace("@FLUSH@", flush).replace(
        "@SEND_PAUSED@", send_paused).replace("@RESUME_SYNC@", resume_sync).replace(
        "@STARTUP@", block((AE / "ActiveAESink.h").read_text(), "struct StartupRequest"))


def run(source, directory, name, original=False, fail=False, expect=None):
    cpp, binary = directory / (name + ".cpp"), directory / name
    cpp.write_text(source)
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I"+str(ROOT/"xbmc"), "-fsanitize=address,undefined", "-fno-pie", "-no-pie", str(cpp), "-o", str(binary)], check=True)
    env = dict(os.environ)
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    result = subprocess.run([str(binary)] + (["original"] if original else []), env=env,
                            capture_output=True, text=True)
    if fail:
        assert result.returncode != 0, name + " unexpectedly passed"
        assert "expected " in result.stderr or "Assertion" in result.stderr, result.stderr
        assert expect is None or expect in result.stderr, result.stderr
        print(name + ": rejected")
    else:
        print(result.stdout, end="")
        if result.returncode:
            print(result.stderr, end="")
        assert result.returncode == 0, name + " failed"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--describe-original", action="store_true")
    parser.add_argument("--negative-control", action="store_true")
    parser.add_argument("--engine-source", type=Path, default=AE / "ActiveAE.cpp")
    args = parser.parse_args()
    engine = args.engine_source.read_text()
    with tempfile.TemporaryDirectory(prefix="activeae-truehd-sync-") as temp:
        directory = Path(temp)
        run(harness(engine), directory, "production", original=args.describe_original)
        if args.negative_control:
            mutations = {
                "scaled-trace-error": engine.replace("pts, delay, error, (*it)->m_syncState",
                                                     "pts, delay, error * 0.45, (*it)->m_syncState"),
                "forced-resume-mute": engine.replace(
                    "if (trueHD && held && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC)",
                    "if (false && trueHD && held && stream->m_syncState == CAESyncInfo::AESyncState::SYNC_INSYNC)"),
                "unheld-truehd-keeps-sync": engine.replace(
                    "if (trueHD && held && stream->m_syncState",
                    "if (trueHD && (held || true) && stream->m_syncState"),
                "unscaled-pause": engine.replace("ret->pkt->pause_burst_ms * syncErrorScale;",
                                                 "ret->pkt->pause_burst_ms;"),
                "unscaled-drop": engine.replace("stream->m_format.m_streamInfo.GetDuration() * syncErrorScale;",
                                                "stream->m_format.m_streamInfo.GetDuration();"),
                "wrong-nontruehd-scale": engine.replace("? TRUEHD_SYNC_ERROR_SCALE : 1.0;", "? TRUEHD_SYNC_ERROR_SCALE : 0.45;"),
                "undamped-sampling": engine.replace("error *= TRUEHD_SYNC_ERROR_SCALE;", "error *= 1.0;"),
                "relaxed-residual": engine.replace("if (fabs(error) < 30)", "if (fabs(error) < 120)"),
                "wrong-local-residual": engine.replace("error -= correction;", "error -= ret->pkt->pause_burst_ms;"),
                "missing-seek": engine.replace("stream->m_resumeReason = reason;",
                                               "(void)reason; stream->m_resumeReason = AEStreamResume::NORMAL;"),
                "repeat-seek-pause": engine.replace("stream->m_resumeReason = AEStreamResume::NORMAL;", "(void)0;"),
                "stale-reason-after-acquisition": engine.replace(
                    "      stream->m_resumeReason = AEStreamResume::NORMAL;\n\n"
                    "      if (stream->m_lastSyncError > threshold * 2)",
                    "      if (stream->m_lastSyncError > threshold * 2)"),
                "consume-while-waiting": engine.replace("waitForSilence = true;", "waitForSilence = false;"),
                "uncounted-pause": engine.replace("(extraPauses[1] != nullptr)", "0"),
                "stale-start": engine.replace("if (newerror && stream->m_syncState == CAESyncInfo::SYNC_ADJUST &&",
                                              "if (false && stream->m_syncState == CAESyncInfo::SYNC_ADJUST &&"),
                "no-start-margin": engine.replace("&& error > 25 &&", "&& error > 20 &&"),
                "one-start-pause": engine.replace("start ? 2 :", "start ? 1 :"),
                "ungated-start": engine.replace("stream->m_lastSyncError > threshold &&", "true &&"),
                "inclusive-seek-gate": engine.replace("== 20 && error > 20", "== 20 && error >= 20"),
                "audible-raw-acquisition": engine.replace(
                    "buf->pkt->pause_burst_ms = stream->m_processingBuffers->m_inputFormat.m_streamInfo.GetDuration();",
                    "buf->pkt->nb_samples = 960;"),
                "trimmed-tempo": engine.replace("stream->m_pClock->GetPlaySpeed()",
                                                "stream->m_pClock->GetClockSpeed()"),
                "small-tempo-guard": engine.replace("if (q > 0.5 && q < 2.0)",
                                                    "if (q > 0.5 && q < 2.0 && std::fabs(q - 1.0) > 0.02)"),
                "unit-rate-insync": engine.replace(
                    "stream->m_processingBuffers->SetRR(baseRR, m_settings.atempoThreshold);\n  }\n\n  stream->m_syncError.SetErrorInterval",
                    "stream->m_processingBuffers->SetRR(1.0, m_settings.atempoThreshold);\n  }\n\n  stream->m_syncError.SetErrorInterval"),
                "late-play-speed": engine.replace("GetRR() / baseRR - 1.0) > 0.001", "GetRR() / baseRR - 1.0) > 1e9"),
                "audible-pcm-acquisition": engine.replace(
                    "memset(buf->pkt->data[i], 0, buf->pkt->linesize);",
                    "memset(buf->pkt->data[i], 0x5a, buf->pkt->linesize);"),
            }
            for name, mutant in mutations.items():
                assert mutant != engine, name + " did not change production"
                run(harness(mutant), directory, name, fail=True,
                    expect="stale reason" if name.startswith("stale-reason") else None)


if __name__ == "__main__":
    main()
