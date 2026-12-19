#!/usr/bin/env python3
"""Query ActiveAE statistics while a replacement sink is opening.

The fake sink pauses at CONFIGURE, after the production flush. Run the same
delay queries a player can make after NEWSTREAM has already replied.
"""
import os
from pathlib import Path
import subprocess
import tempfile

AE = Path(__file__).resolve().parents[1] / "xbmc/cores/AudioEngine"


def block(text, signature):
    start = text.index(signature)
    return text[start:text.index("\n}", start) + 2]


def harness():
    base = AE / "Engines/ActiveAE"
    engine = (base / "ActiveAE.cpp").read_text()
    header = (base / "ActiveAE.h").read_text()
    sink = (base / "ActiveAESink.h").read_text()
    utils = AE / "Utils"
    stream = (utils / "AEStreamInfo.h").read_text()
    duration = (utils / "AEStreamInfo.cpp").read_text()
    stats = engine[engine.index("void CEngineStats::"):engine.index("CActiveAE::CActiveAE()")]
    # No stream processing buffers are attached during the sink handshake.
    stats = stats.replace(block(stats, "void CEngineStats::UpdateStream("),
                          "void CEngineStats::UpdateStream(CActiveAEStream*) { assert(false); }")
    return STUBS + "\n".join([
        block(stream, "class CAEStreamInfo\n") + ";",
        block(duration, "double CAEStreamInfo::GetDuration()"),
        TYPES,
        block(sink, "struct SinkConfig\n") + ";",
        block(sink, "struct SinkReply\n") + ";",
        block(header, "class CEngineStats\n") + ";",
        stats,
        SINK,
        block(engine, "bool CActiveAE::FlushEngine()"),
        block(engine, "bool CActiveAE::InitSink()"),
        TEST,
    ])


STUBS = r"""
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <functional>
#include <list>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
using namespace std::chrono_literals;
using CCriticalSection = std::mutex;
constexpr int LOGERROR = 1;
constexpr float MAX_CACHE_LEVEL = .4f, MAX_WATER_LEVEL = .2f;
struct CLog {
  static inline int invalid = 0;
  template<class... T> static void Log(int, const std::string& msg, T...) {
    if (msg.find("invalid stream type") != std::string::npos) ++invalid;
  }
};
"""

TYPES = r"""
class CEngineStats;
enum { AE_FMT_INVALID, AE_FMT_RAW, AE_FMT_S16NE };
struct AEAudioFormat {
  int m_dataFormat = AE_FMT_INVALID;
  unsigned m_sampleRate = 0;
  CAEStreamInfo m_streamInfo;
};
struct AEDelayStatus {
  double delay = 0;
  void SetDelay(double d) { delay = d; }
  double GetDelay() const { return delay; }
};
struct CAESyncInfo {
  enum AESyncState { SYNC_OFF } state;
  double delay, error, rr;
  unsigned errortime;
};
struct CActiveAEStream {
  unsigned m_id = 1;
  double m_bufferedTime = 0;
  CCriticalSection m_statsLock;
};
"""

SINK = r"""
struct CSinkControlProtocol {
  enum { FLUSH, CONFIGURE, SETNOISETYPE, SETSILENCETIMEOUT, ACC, ERR };
};
struct CSinkDataProtocol {
  enum { RETURNSAMPLE, PAUSEDSAMPLE, ACC };
};
struct CSampleBuffer { void Return() {} };
struct Message {
  int signal;
  uint8_t* data;
  void Release() {}
};
struct Port : CSinkControlProtocol {
  SinkReply sink{};
  Message msg{};
  enum Result { OK, REJECT, TIMEOUT, EMPTY } result = OK;
  std::function<void()> pending;
  void SendOutMessage(int, void*, size_t) {}
  bool SendOutMessageSync(int op, Message** reply, std::chrono::seconds,
                          void* = nullptr, size_t = 0) {
    *reply = &msg;
    msg = {ACC, nullptr};
    if (op == FLUSH) return true;
    assert(op == CONFIGURE);
    pending();
    if (result == TIMEOUT) return false;
    if (result == REJECT) msg.signal = ERR;
    if (result == OK) msg.data = reinterpret_cast<uint8_t*>(&sink);
    return true;
  }
};
std::atomic<unsigned int> g_startupPrimeCancel{0};
struct CActiveAE {
  enum Mode { MODE_PCM, MODE_RAW, MODE_TRANSCODE } m_mode = MODE_PCM;
  struct Buffer { void Flush() {} } *m_sinkBuffers = nullptr, *m_vizBuffers = nullptr;
  struct { std::string device, passthroughdevice; bool streamNoise; int silenceTimeoutMinutes; } m_settings;
  struct {
    Port m_controlPort;
    // No sink returns are pending during the handshake.
    struct { bool ReceiveInMessage(Message**) { return false; } } m_dataPort;
    bool NeedIecPack() { return true; }
  } m_sink;
  struct { void Reset() {} } m_inMsgEvent;
  bool m_sinkHasVolume = false, m_extError = false, m_sinkFlushPending = false;
  void ReleasePausedSinkSamples() {}
  AEAudioFormat m_sinkRequestFormat, m_sinkFormat;
  CEngineStats m_stats;
  // Startup-prime hooks: every flush cancels a pending startup sync and prime.
  std::list<CActiveAEStream*> m_streams;
  int startupCancels = 0;
  void CancelStartupSync(CActiveAEStream*, bool = true) { ++startupCancels; }
  bool FlushEngine();
  bool InitSink();
};
"""

TEST = r"""
int main() {
  CActiveAE ae{};
  ae.m_sinkFormat.m_sampleRate = 48000;
  auto& stats = ae.m_stats;
  auto& port = ae.m_sink.m_controlPort;
  CActiveAEStream stream;
  stats.AddStream(stream.m_id);
  ae.m_streams.push_back(&stream);
  auto near = [](double x, double expected) { assert(std::abs(x - expected) < 1e-6); };
  auto check = [&](double buffered, double latency) {
    AEDelayStatus d;
    CAESyncInfo info{};
    stats.GetDelay(d);
    near(d.delay, buffered);
    stats.GetDelay(d, &stream);
    near(d.delay, buffered + latency);
    stats.GetSyncInfo(info, &stream);
    near(info.delay, buffered + latency);
    assert(info.state == CAESyncInfo::SYNC_OFF && info.errortime == 0);
    near(stats.GetWaterLevel(), buffered);
    assert(CLog::invalid == 0);
  };
  using Info = CAEStreamInfo;
  double previousLatency = 0;
  auto open = [&](CActiveAE::Mode mode, Info::DataType type, unsigned rate,
                  int samples, double seconds, Port::Result result = Port::OK) {
    auto before = stats.GetCurrentSinkFormat();
    port.pending = [&] {
      check(0, previousLatency);
      assert(stats.GetCurrentSinkFormat().m_streamInfo.m_type == before.m_streamInfo.m_type);
    };
    ae.m_mode = mode;
    ae.m_sinkRequestFormat.m_dataFormat = mode == CActiveAE::MODE_PCM ? AE_FMT_S16NE : AE_FMT_RAW;
    port.result = result;
    // IEC packing can return a PCM carrier even when engine accounting uses bursts.
    port.sink.format.m_dataFormat = AE_FMT_S16NE;
    port.sink.format.m_sampleRate = rate;
    port.sink.format.m_streamInfo.m_type = type;
    port.sink.format.m_streamInfo.m_sampleRate = 48000;
    port.sink.latency = .012f;
    port.sink.cacheTotal = .050f;
    const auto cancels = ae.startupCancels;
    const unsigned primeCancels = g_startupPrimeCancel;
    assert(ae.FlushEngine() && !ae.m_sinkFlushPending);
    assert(ae.startupCancels == cancels + 1 && g_startupPrimeCancel > primeCancels);
    assert(ae.InitSink() == (result == Port::OK));
    if (result != Port::OK) {
      previousLatency = 0;
      check(0, 0);
      assert(stats.GetCurrentSinkFormat().m_dataFormat == AE_FMT_INVALID);
      near(stats.GetMaxDelay(), .6);
      return;
    }
    previousLatency = .012;
    near(stats.GetMaxDelay(), .65);
    stats.AddSamples(samples, {});
    check(seconds, previousLatency);
    assert(ae.FlushEngine() && !ae.m_sinkFlushPending);
    check(0, previousLatency);
    stats.AddSamples(samples, {});
    check(seconds, previousLatency);
  };
  open(CActiveAE::MODE_PCM, Info::STREAM_TYPE_NULL, 48000, 480, .010);
  open(CActiveAE::MODE_RAW, Info::STREAM_TYPE_TRUEHD, 192000, 2, .040);
  open(CActiveAE::MODE_RAW, Info::STREAM_TYPE_DTS_512, 48000, 3, .032);
  open(CActiveAE::MODE_PCM, Info::STREAM_TYPE_NULL, 96000, 480, .005);
  open(CActiveAE::MODE_TRANSCODE, Info::STREAM_TYPE_AC3, 48000, 1, .032);
  for (auto result : {Port::REJECT, Port::TIMEOUT, Port::EMPTY}) {
    open(CActiveAE::MODE_RAW, Info::STREAM_TYPE_EAC3, 192000, 2, .064, result);
    open(CActiveAE::MODE_RAW, Info::STREAM_TYPE_TRUEHD, 192000, 1, .020);
  }
}
"""


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "transition.cpp"
        source.write_text(harness())
        binary = source.with_suffix("")
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
                        "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        "-no-pie", str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=10)
        print("PASS ActiveAE delay queries during PCM, passthrough, transcode and failed sink opens")
