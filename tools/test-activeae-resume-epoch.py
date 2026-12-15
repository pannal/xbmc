#!/usr/bin/env python3
"""Exercise the production resume epoch: one re-anchor of preserved pause audio.

The resume and preservation methods, format comparison and packet duration
calculation come from production. The harness controls the clock, delay stats,
buffer pools and sink ports. It checks padding units, pool reuse, FIFO order
and fallbacks using a fixed delay sample.
"""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location(
    "paused", ROOT / "tools/test-activeae-paused-packets.py")
paused = importlib.util.module_from_spec(spec)
spec.loader.exec_module(paused)
AE = ROOT / "xbmc/cores/AudioEngine/Engines/ActiveAE"


def harness(engine):
    utils = AE.parents[1] / "Utils"
    stream_info = paused.block((utils / "AEStreamInfo.h").read_text(), "class CAEStreamInfo\n")
    duration = paused.block((utils / "AEStreamInfo.cpp").read_text(),
                            "double CAEStreamInfo::GetDuration() const")
    methods = "\n".join(paused.block(engine, marker) for marker in (
        "bool CActiveAE::CompareFormat(",
        "void CActiveAE::ReleasePausedSinkSamples(", "void CActiveAE::AbandonPausePreservation(",
        "void CActiveAE::SendPausedSinkSamples(", "bool CActiveAE::RunResumeEpoch(",
        "void CActiveAE::SResumeStream(", "bool CActiveAE::FlushEngine("))
    start = engine.index("        case CActiveAEControlProtocol::VOLUME:")
    end = engine.index("        case CActiveAEControlProtocol::KEEPCONFIG:")
    gain = ("void CActiveAE::HandleGain(int signal, Message* msg)\n{\n  switch (signal)\n  {\n" +
            engine[start:end] + "        default:\n          return;\n  }\n}\n")
    reason = paused.block((AE.parents[1] / "Interfaces/AEStream.h").read_text(),
                          "enum class AEStreamResume")
    prefix = PREFIX.replace("@STREAM_INFO@", stream_info + ";\n" + duration)
    return prefix.replace("@REASON@", reason) + methods + gain + TESTS


PREFIX = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iostream>
#include <list>
#include <memory>
#include <vector>
using namespace std::chrono_literals;
// Production bumps this before synchronous sink commands to stop a running startup prime.
std::atomic<unsigned int> g_startupPrimeCancel{0};
static long nowMs = 0;
namespace XbmcThreads {
template<class T = void> struct EndTime {
  long expires = 0;
  void Set(std::chrono::milliseconds value) {expires = nowMs + value.count();}
  bool IsTimePast() const {return nowMs >= expires;}
};
}
constexpr int LOGERROR = 1, LOGINFO = 2;
struct CLog {
  static inline int errors = 0;
  template<class... T> static void Log(int level, T...) {
    if (level == LOGERROR) ++errors;
  }
};
struct CAESyncInfo {enum AESyncState {SYNC_START, SYNC_INSYNC, SYNC_STARTUP};};
@STREAM_INFO@
enum AEDataFormat {AE_FMT_S16NE, AE_FMT_RAW};
struct AEAudioFormat {
  AEDataFormat m_dataFormat = AE_FMT_S16NE;
  int m_channelLayout = 2;
  unsigned int m_sampleRate = 48000, m_frames = 1024;
  CAEStreamInfo m_streamInfo;
};
struct Packet {
  struct {int sample_rate = 48000;} config;
  int nb_samples = 0, max_nb_samples = 1024, pause_burst_ms = 0, planes = 1, linesize = 16;
  unsigned char storage[16];
  unsigned char* data[1]{storage};
};
struct CSampleBuffer {
  int returns = 0;
  Packet packet;
  Packet* pkt = &packet;
  double timestamp = 0;
  int pkt_start_offset = 0;
  void Return() {++returns;}
};
struct CActiveAEBufferPool {
  AEAudioFormat m_format;
  std::vector<std::unique_ptr<CSampleBuffer>> all;
  size_t used = 0;
  // Sized as the production pool: RAW pools hold packets, others hold m_frames each.
  explicit CActiveAEBufferPool(const AEAudioFormat& format) : m_format(format) {
    if (m_format.m_dataFormat == AE_FMT_RAW) m_format.m_frames = 61440;
  }
  bool Create(unsigned int totaltime) {
    unsigned int buffertime = m_format.m_frames * 1000 / m_format.m_sampleRate;
    if (m_format.m_dataFormat == AE_FMT_RAW)
      buffertime = m_format.m_streamInfo.GetDuration();
    assert(buffertime > 0);
    for (unsigned int i = 0, time = 0; time < totaltime || i < 5; i++, time += buffertime) {
      all.push_back(std::make_unique<CSampleBuffer>());
      all.back()->pkt->max_nb_samples = m_format.m_frames;
      std::memset(all.back()->pkt->storage, 0x5a, sizeof(Packet::storage));
    }
    return true;
  }
  CSampleBuffer* GetFreeBuffer() {return used < all.size() ? all[used++].get() : nullptr;}
};
struct SinkBuffers {
  std::deque<CSampleBuffer*> m_inputSamples, m_outputSamples;
  void Flush() {
    for (auto* q : {&m_inputSamples, &m_outputSamples}) {for (auto* b : *q) b->Return(); q->clear();}
  }
};
@REASON@;
struct CActiveAEStream {
  struct Clock {double value = 1000; double GetClock() const {return value;}} clock;
  Clock* m_pClock = &clock;
  struct Buffers {std::deque<CSampleBuffer*> m_outputSamples;} buffers;
  Buffers* m_processingBuffers = &buffers;
  bool m_paused = true;
  AEStreamResume m_resumeReason{AEStreamResume::NORMAL};
  CAESyncInfo::AESyncState m_syncState = CAESyncInfo::SYNC_INSYNC;
  struct {int flushes = 0; void Flush(std::chrono::milliseconds) {++flushes;}} m_syncError;
  std::chrono::milliseconds GetErrorInterval() const {return 1000ms;}
};
struct AEDelayStatus {
  double delay = 0;
  std::chrono::steady_clock::time_point startTime{};
  double GetDelay() const {return delay;}
};
struct Stats {
  double delay = .1;
  bool stale = false;
  int added = 0, updates = 0, resets = 0;
  void GetDelay(AEDelayStatus& status) {
    status.delay = delay;
    status.startTime = std::chrono::steady_clock::now() - (stale ? 300ms : 0ms);
  }
  void AddSamples(int samples, const std::list<CActiveAEStream*>&) {added += samples;}
  void UpdateStream(CActiveAEStream*) {++updates;}
  void Flush() {++resets;}
};
struct CSinkDataProtocol {enum {SAMPLE, RETURNSAMPLE, PAUSEDSAMPLE, ACC};};
struct CSinkControlProtocol {enum {FLUSH, VOLUME, ACC};};
struct CActiveAEControlProtocol {enum {VOLUME, MUTE};};
struct CAEUtil {
  static float PercentToGain(float value) {return value;}
  static float GainToScale(float value) {return value;}
};
struct Message {int signal = CSinkControlProtocol::ACC; unsigned char* data = nullptr; void Release() {}};
struct CActiveAE {
  enum Mode {MODE_RAW, MODE_PCM};
  Mode m_mode = MODE_RAW;
  AEAudioFormat m_sinkFormat;
  std::list<CActiveAEStream*> m_streams;
  Stats m_stats;
  SinkBuffers sinkBuffers;
  SinkBuffers* m_sinkBuffers = &sinkBuffers;
  SinkBuffers* m_vizBuffers = nullptr;
  std::unique_ptr<CActiveAEBufferPool> m_silenceBuffers, m_resumePadBuffers;
  AEAudioFormat m_resumePadFormat;
  std::vector<std::unique_ptr<CActiveAEBufferPool>> m_discardBufferPools;
  std::deque<CSampleBuffer*> m_pausedSinkSamples;
  bool m_pausePreserved = false, m_resumeEpoch = false, m_trueHDPauseHeld = false,
       m_sinkFlushPending = false, m_extError = false;
  float m_volume = 1.0f, m_volumeScaled = 1.0f;
  bool m_muted = false, m_sinkHasVolume = false;
  XbmcThreads::EndTime<> m_resumeEpochTimer;
  struct {
    struct {
      int flushes = 0;
      Message reply;
      bool SendOutMessageSync(int signal, Message** result, std::chrono::seconds) {
        assert(signal == CSinkControlProtocol::FLUSH);
        ++flushes; *result = &reply; return true;
      }
      int volumes = 0;
      void SendOutMessage(int signal, void*, size_t) {
        assert(signal == CSinkControlProtocol::VOLUME);
        ++volumes;
      }
    } m_controlPort;
    struct {
      std::vector<CSampleBuffer*> sent;
      void SendOutMessage(int signal, void* data, size_t) {
        assert(signal == CSinkDataProtocol::SAMPLE);
        sent.push_back(*static_cast<CSampleBuffer**>(data));
      }
      bool ReceiveInMessage(Message**) {return false;}
    } m_dataPort;
  } m_sink;
  CActiveAE() {
    m_silenceBuffers = std::make_unique<CActiveAEBufferPool>(m_sinkFormat);
    m_silenceBuffers->Create(0);
  }
  bool CompareFormat(const AEAudioFormat& lhs, const AEAudioFormat& rhs);
  void ReleasePausedSinkSamples();
  void AbandonPausePreservation();
  void SendPausedSinkSamples();
  bool RunResumeEpoch();
  void SResumeStream(CActiveAEStream* stream, AEStreamResume reason = AEStreamResume::NORMAL);
  bool FlushEngine();
  // Startup prime is off: no stream reaches SYNC_STARTUP, so production's cancel is a no-op.
  void CancelStartupSync(CActiveAEStream* s, bool = true) {assert(s->m_syncState != CAESyncInfo::SYNC_STARTUP);}
  void HandleGain(int signal, Message* msg);
};
'''

TESTS = r'''
struct Fixture {
  CActiveAE engine;
  CActiveAEStream stream;
  std::deque<std::unique_ptr<CSampleBuffer>> owned;
  explicit Fixture(bool pcm) {
    nowMs = 0;
    engine.m_streams.push_back(&stream);
    if (pcm) engine.m_mode = CActiveAE::MODE_PCM;
    // IEC passthrough: the sink reports its PCM carrier format with 61440-frame packets.
    else {
      engine.m_sinkFormat.m_frames = 61440;
      engine.m_sinkFormat.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
      engine.m_sinkFormat.m_streamInfo.m_sampleRate = 48000;
    }
  }
  CSampleBuffer* make(int frames) {
    owned.push_back(std::make_unique<CSampleBuffer>());
    owned.back()->pkt->nb_samples = frames;
    return owned.back().get();
  }
  // Clock 1000 ms and delay 100 ms: a packet stamped 1100 + error has that error.
  CSampleBuffer* add(double timestamp, int offset = 0, int frames = 1536) {
    auto* buffer = make(frames);
    buffer->timestamp = timestamp; buffer->pkt_start_offset = offset;
    stream.buffers.m_outputSamples.push_back(buffer);
    return buffer;
  }
  CSampleBuffer* hold(int frames) {
    auto* buffer = make(frames);
    engine.m_pausedSinkSamples.push_back(buffer);
    return buffer;
  }
  void open() {
    engine.m_pausePreserved = true;
    engine.SResumeStream(&stream);
    assert(engine.m_resumeEpoch && !engine.m_pausePreserved && !stream.m_paused);
  }
  void done() {
    assert(!engine.m_resumeEpoch && !engine.m_pausePreserved && engine.m_pausedSinkSamples.empty());
    assert(engine.m_sink.m_controlPort.flushes == 0 && stream.m_syncError.flushes == 1);
    assert(stream.m_syncState == CAESyncInfo::SYNC_INSYNC && engine.m_stats.updates == 1);
  }
  void fallback() {
    assert(engine.RunResumeEpoch());
    assert(!engine.m_resumeEpoch && !engine.m_pausePreserved && engine.m_pausedSinkSamples.empty());
    assert(engine.m_sink.m_controlPort.flushes == 1 && engine.m_stats.resets == 1);
    assert(engine.m_sink.m_dataPort.sent.empty() && engine.sinkBuffers.m_inputSamples.empty());
    assert(stream.m_syncState == CAESyncInfo::SYNC_START && stream.m_syncError.flushes == 0);
    assert(engine.m_stats.updates == 1 && engine.m_stats.added <= 0);
  }
};
int main() {
  // RAW: whole packet-duration pause bursts ahead of the preserved packets.
  // The pad has its own pool: GUI-sound silence buffers may all be in use.
  for (auto [error, bursts] : {std::pair{100.0, 3}, {-29.0, 0}, {499.0, 16}}) {
    Fixture f(false);
    f.engine.m_silenceBuffers->used = f.engine.m_silenceBuffers->all.size();
    auto* packet = f.add(1100 + error);
    f.open();
    assert(f.engine.RunResumeEpoch());
    f.done();
    auto& input = f.engine.sinkBuffers.m_inputSamples;
    assert(static_cast<int>(input.size()) == bursts && f.engine.m_stats.added == bursts);
    for (auto* burst : input)
      assert(burst->pkt->nb_samples == 0 && burst->pkt->pause_burst_ms == 32 && burst->timestamp == 0);
    assert(f.engine.m_sink.m_dataPort.sent.empty());
    assert(f.stream.buffers.m_outputSamples.size() == 1 && f.stream.buffers.m_outputSamples[0] == packet);
  }
  // Leading untimed RAW pause bursts are already ahead of the timed packet.
  {
    Fixture f(false);
    f.add(0, 0, 0)->pkt->pause_burst_ms = 32; f.add(0, 0, 0)->pkt->pause_burst_ms = 32;
    f.add(1100 + 64 + 2 * 32);
    f.open();
    assert(f.engine.RunResumeEpoch());
    f.done();
    assert(f.engine.sinkBuffers.m_inputSamples.size() == 2 && f.engine.m_stats.added == 2);
  }
  // A partial leading burst counts by its own length, not as a whole packet: 37 - 5 ms
  // leaves one 32 ms burst to insert.
  {
    Fixture f(false);
    f.add(0, 0, 0)->pkt->pause_burst_ms = 5;
    f.add(1100 + 37);
    f.open();
    assert(f.engine.RunResumeEpoch());
    f.done();
    assert(f.engine.sinkBuffers.m_inputSamples.size() == 1 && f.engine.m_stats.added == 1);
  }
  // PCM: zeroed sink-format pad frames, then held samples in their original order.
  for (auto [error, frames] : {std::pair{50.0, 2400}, {-29.0, 0}}) {
    Fixture f(true);
    f.add(1110 + error, 480, 1024);  // 480 frames at 48 kHz already played: 10 ms
    auto* a = f.hold(480);
    auto* b = f.hold(480);
    f.open();
    assert(f.engine.RunResumeEpoch());
    f.done();
    auto& sent = f.engine.m_sink.m_dataPort.sent;
    assert(sent.size() >= 2 && sent[sent.size() - 2] == a && sent.back() == b);
    int padded = 0;
    for (size_t i = 0; i + 2 < sent.size(); i++) {
      auto* pad = sent[i]->pkt;
      assert(pad->nb_samples > 0 && pad->nb_samples <= 1024 && pad->pause_burst_ms == 0);
      assert(sent[i]->timestamp == 0);
      for (auto byte : pad->storage) assert(byte == 0);
      padded += pad->nb_samples;
    }
    assert(padded == frames && f.engine.m_stats.added == frames);
    assert(a->returns == 0 && b->returns == 0 && f.engine.sinkBuffers.m_inputSamples.empty());
  }
  // Two PCM resumes with the same format must reuse the pool without querying
  // a compressed packet duration. A different frame capacity still needs a new pool.
  {
    Fixture f(true);
    auto* packet = f.add(1150);
    auto& e = f.engine;
    for (int i = 0; i < 3; ++i) {
      f.stream.m_paused = true;
      if (i == 2) e.m_sinkFormat.m_frames = 512;
      auto* held = f.hold(480);
      auto& sent = e.m_sink.m_dataPort.sent;
      sent.clear();
      f.open();
      assert(e.RunResumeEpoch());
      assert(CLog::errors == 0);
      assert(e.m_discardBufferPools.size() == (i == 2 ? 1u : 0u));
      assert(!sent.empty() && sent.back() == held);
      int padded = 0;
      for (size_t j = 0; j + 1 < sent.size(); ++j) {
        assert(sent[j]->pkt->max_nb_samples == static_cast<int>(e.m_sinkFormat.m_frames));
        padded += sent[j]->pkt->nb_samples;
      }
      assert(padded == 2400);
      assert(e.m_stats.added == (i + 1) * 2400);
      assert(packet->timestamp == 1150 && f.stream.clock.value == 1000);
      assert(!e.m_resumeEpoch && f.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
    }
  }
  // DTS-HD MA packet duration can change even when the carrier format stays the same.
  {
    Fixture f(false);
    auto& e = f.engine;
    auto& info = e.m_sinkFormat.m_streamInfo;
    info.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
    info.m_dtsPeriod = 8192;
    f.add(1164);  // 64 ms of padding
    f.open();
    assert(e.RunResumeEpoch());
    assert(e.sinkBuffers.m_inputSamples.size() == 6);
    e.sinkBuffers.m_inputSamples.clear();
    f.stream.m_paused = true;
    info.m_dtsPeriod = 16384;
    f.open();
    assert(e.RunResumeEpoch());
    assert(e.m_discardBufferPools.size() == 1);
    assert(e.sinkBuffers.m_inputSamples.size() == 3 && e.m_stats.added == 9);
    assert(e.m_resumePadFormat.m_streamInfo.m_dtsPeriod == info.m_dtsPeriod);
  }
  // Outside the window, or with a stale sink delay: flush and reacquire, never pad.
  for (bool pcm : {false, true}) for (int which = 0; which < 3; which++) {
    Fixture f(pcm);
    f.add(1100 + (which == 0 ? -31.0 : which == 1 ? 501.0 : 50.0));
    auto* held = pcm ? f.hold(480) : nullptr;
    f.engine.m_stats.stale = which == 2;
    f.open();
    f.fallback();
    assert(!held || held->returns == 1);
  }
  // No timed audio yet: keep waiting until the epoch timer expires, then reacquire.
  {
    Fixture f(false);
    f.add(0, 0, 0); f.add(0, 0, 0);
    f.open();
    nowMs = 999;
    assert(!f.engine.RunResumeEpoch() && f.engine.m_resumeEpoch);
    assert(f.engine.m_sink.m_controlPort.flushes == 0 && f.engine.sinkBuffers.m_inputSamples.empty());
    assert(f.stream.m_syncState == CAESyncInfo::SYNC_INSYNC && f.engine.m_stats.updates == 0);
    nowMs = 1000;
    f.fallback();
  }
  {
    // Untimed PCM ahead of the frontier (the rest of a split frame) plays before it: the
    // epoch anchors on the next timed buffer at once, then releases the held audio intact
    // and never falls back to the flush when the epoch timer would have expired.
    Fixture f(true);
    f.add(0, 0, 480); f.add(1150);  // 480 frames at 48 kHz: 10 ms ahead of 1150
    auto* a = f.hold(480);
    auto* b = f.hold(480);
    f.open();
    assert(f.engine.RunResumeEpoch() && !f.engine.m_resumeEpoch);
    f.done();
    auto& sent = f.engine.m_sink.m_dataPort.sent;
    assert(sent.size() >= 2 && sent[sent.size() - 2] == a && sent.back() == b);
    assert(f.engine.m_stats.added == 40 * 48);  // 1150 - 10 - 100 delay - 1000 clock
    nowMs = 1000;
    assert(f.engine.m_sink.m_controlPort.flushes == 0 && a->returns == 0 && b->returns == 0);
    assert(f.engine.m_stats.resets == 0 && f.stream.m_syncState == CAESyncInfo::SYNC_INSYNC);
  }
  // Preserved PCM carries the gain applied before pause: a software volume or mute change
  // drops it and reacquires muted; sink-side volume and RAW passthrough keep it.
  for (int which = 0; which < 5; which++) {
    Fixture f(which != 4);
    f.add(1150);
    auto* held = f.hold(480);
    f.engine.m_pausePreserved = true;
    f.engine.m_sinkHasVolume = which == 2;
    float volume = which == 1 ? 1.0f : .5f;
    bool muted = true;
    const bool mute = which >= 3;
    Message msg;
    msg.data = mute ? reinterpret_cast<unsigned char*>(&muted)
                    : reinterpret_cast<unsigned char*>(&volume);
    f.engine.HandleGain(mute ? CActiveAEControlProtocol::MUTE : CActiveAEControlProtocol::VOLUME,
                        &msg);
    const bool dropped = which == 0 || which == 3;
    assert(f.engine.m_pausePreserved == !dropped && f.engine.m_pausedSinkSamples.empty() == dropped);
    assert(f.engine.m_sink.m_controlPort.flushes == (dropped ? 1 : 0));
    assert(held->returns == (dropped ? 1 : 0));
    assert(f.stream.m_syncState ==
           (dropped ? CAESyncInfo::SYNC_START : CAESyncInfo::SYNC_INSYNC));
    assert(mute ? f.engine.m_muted : f.engine.m_volume == volume);
    assert(f.engine.m_sink.m_controlPort.volumes == (which == 2 ? 1 : 0));
  }
  std::cout << "PASS production resume epoch: RAW bursts, leading untimed and partial bursts, "
               "PCM pad/FIFO, pool reuse and resizing, leading untimed PCM, window/stale fallbacks, "
               "timed-audio wait and gain changes while preserved\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    engine = (AE / "ActiveAE.cpp").read_text()
    variants = [("production", engine)]
    if args.negative_controls:
        for label, old, new in (
            ("wider-negative-window", "error < -30.0", "error < -40.0"),
            ("counted-leading-bursts", "pts -= leadingMs;", ""),
            ("whole-packet-bursts", ": buf->pkt->pause_burst_ms;", ": duration;"),
            ("pcm-stops-at-untimed",
             "leadingMs += buf->pkt->nb_samples * 1000.0 / buf->pkt->config.sample_rate;",
             "break;"),
            ("padded-negative-error", "std::max(error, 0.0)", "std::abs(error)"),
            ("stale-sink-trusted", "std::chrono::milliseconds(250)", "std::chrono::milliseconds(500)"),
            ("raw-pad-shares-silence-pool",
             "CSampleBuffer* buf = m_resumePadBuffers->GetFreeBuffer();\n      if (!buf)\n"
             "        break;\n      buf->pkt->nb_samples = 0;",
             "CSampleBuffer* buf = m_silenceBuffers->GetFreeBuffer();\n      if (!buf)\n"
             "        break;\n      buf->pkt->nb_samples = 0;"),
            ("raw-pad-in-carrier-format",
             "  if (raw)\n    padFormat.m_dataFormat = AE_FMT_RAW;\n", ""),
            ("pcm-queries-packet-duration",
             "raw && m_resumePadFormat.m_streamInfo.GetDuration() != duration",
             "m_resumePadFormat.m_streamInfo.GetDuration() != duration"),
            ("raw-ignores-duration-change",
             "raw && m_resumePadFormat.m_streamInfo.GetDuration() != duration", "false"),
            ("mute-keeps-stale-gain", "if (m_mode == MODE_PCM && muted != m_muted)", "if (false)"),
            ("volume-keeps-stale-gain",
             "if (m_mode == MODE_PCM && !m_sinkHasVolume && volume != m_volume)", "if (false)"),
            ("sink-volume-drops-pause",
             "if (m_mode == MODE_PCM && !m_sinkHasVolume && volume != m_volume)",
             "if (m_mode == MODE_PCM && volume != m_volume)"),
        ):
            assert engine.count(old) == 1, label
            variants.append((label, engine.replace(old, new)))
    with tempfile.TemporaryDirectory(prefix="ae-resume-epoch-") as temp:
        for label, impl in variants:
            cpp, exe = Path(temp) / (label + ".cpp"), Path(temp) / label
            cpp.write_text(harness(impl))
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            str(cpp), "-o", str(exe)], check=True)
            result = subprocess.run([str(exe)], capture_output=True, text=True)
            if label == "production":
                print(result.stdout, end="")
                if result.returncode:
                    print(result.stderr, end="")
                result.check_returncode()
            else:
                assert result.returncode and "Assertion" in result.stderr, (label, result.stderr)
                print("REJECTED:", label)


if __name__ == "__main__":
    main()
