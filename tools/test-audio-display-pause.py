#!/usr/bin/env python3
"""Exercise the actual display message sender and AddPackets against a blocked stream."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VIDEO = ROOT / "xbmc/cores/VideoPlayer"
extract = runpy.run_path(str(ROOT / "tools/test-render-slot-publication.py"))["function"]
audio = (VIDEO / "AudioSinkAE.cpp").read_text()
methods = "\n".join(extract(audio, name) for name in (
    "unsigned int CAudioSinkAE::AddPackets(", "double CAudioSinkAE::GetDelay(",
    "void CAudioSinkAE::AbortAddPackets("))
if "bool CAudioSinkAE::WantsStartupSync(" in audio:
    # Startup prime is off, so the real startup-sync query stays false.
    methods += "\n" + "\n".join(extract(audio, name) for name in (
        "bool CAudioSinkAE::IsStartupSyncPending(", "bool CAudioSinkAE::WantsStartupSync("))
sender = extract((VIDEO / "VideoPlayerAudio.h").read_text(), "void SendMessage(")
# Drive a three-second modeset deterministically without sleeping in the test.
methods = methods.replace("std::chrono::steady_clock::now()", "wallTime")
code = r"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <unistd.h>
using namespace std::chrono_literals;
using CCriticalSection = std::recursive_mutex;
std::chrono::steady_clock::time_point wallTime;
constexpr double DVD_TIME_BASE=1000000.;
constexpr double DVD_NOPTS_VALUE=-4503599627370496.0;
struct DVDAudioFrame {
  unsigned nb_frames=100, framesOut=0;
  double pts=1000000, duration=40000;
  bool hasTimestamp=true;
  bool hasDownmix=false;
  float centerMixLevel=0,surroundMixLevel=0;
  const unsigned char* const* data=nullptr;
};
struct CAESyncInfo {
  enum {SYNC_INSYNC=1};
  int state=0;
  unsigned errortime=0;
  double error=0,rr=0;
};
struct IAEStream {
  struct ExtData {double pts=-1; bool hasDownmix=false; float centerMixLevel=0,surroundMixLevel=0;};
};
struct Clock {double GetAbsoluteClock(){return 42;} bool IsStartupHeld(uint64_t){return false;}};
int errors=0;
constexpr int LOGERROR=1;
struct CLog {static void Log(int,const char*){++errors;}};
struct Stream {
  unsigned submitted=0, calls=0, capacity=0;
  std::function<void()> duringWrite;
  CAESyncInfo GetSyncInfo(){return {};}
  double GetDelay(){return 0.4;}
  unsigned AddData(const unsigned char* const*,unsigned offset,unsigned n,IAEStream::ExtData* ext){
    assert(++calls < 30 && offset==submitted && offset+n==100);
    assert(ext->pts==(offset==0 ? 1000 : -1));
    wallTime+=200ms;
    if(duringWrite) duringWrite();
    const unsigned accepted=std::min(n,capacity-submitted);
    submitted+=accepted;
    return accepted;
  }
};
struct CAudioSinkAE {
  CCriticalSection m_critSection;
  std::atomic_bool m_bAbort{false};
  Stream stream, *m_pAudioStream=&stream;
  Clock clock, *m_pClock=&clock;
  double m_timeOfPts=-1, m_syncError=0, m_resampleRatio=0, m_playingPts=-2, m_playingFramePts=-3;
  unsigned m_syncErrorTime=0,m_addPacketUnlockTime=0;
  mutable std::atomic_bool m_startupSync{false}, m_startupResync{false};
  mutable std::mutex m_startupMutex;
  uint64_t m_startupHoldGeneration{0};
  std::atomic<double> m_firstSourcePts{DVD_NOPTS_VALUE};
  bool IsStartupSyncPending() const;
  bool WantsStartupSync() const;
  double GetDelay();
  void AbortAddPackets();
  unsigned int AddPackets(const DVDAudioFrame&);
};
@IMPL@
constexpr int MSGQ_OK=0;
struct CDVDMsg {
  enum Type {GENERAL_PAUSE,GENERAL_EOF} type;
  bool IsType(Type value) const {return type==value;}
};
struct CDVDMsgBool:CDVDMsg {
  bool m_value;
  explicit CDVDMsgBool(bool paused):CDVDMsg{GENERAL_PAUSE},m_value(paused){}
};
struct Player {
  CAudioSinkAE m_audioSink;
  bool m_eofPending=false;
  struct Queue {
    unsigned messages=0;
    int Put(std::shared_ptr<CDVDMsg>,int priority){assert(priority==1);++messages;return MSGQ_OK;}
  } m_messageQueue;
  @SENDER@
  void display(bool lost){SendMessage(std::make_shared<CDVDMsgBool>(lost),1);}
};
int main(){
  for (int when : {0,1,2,13}) {
    Player player;
    auto& sink=player.m_audioSink;
    auto& stream=sink.stream;
    DVDAudioFrame frame;
    if(when==0) player.display(true); // pause before entering the write
    if(when==2) stream.capacity=25;
    stream.duringWrite=[&] {
      if(int(stream.calls)==when) player.display(true); // includes crossing the deadline
    };
    frame.framesOut+=sink.AddPackets(frame);
    assert(int(stream.calls)==when && player.m_messageQueue.messages==1 && errors==0);
    assert(frame.framesOut==stream.capacity && stream.submitted==frame.framesOut);
    if(when==2)
      assert(sink.m_playingFramePts==1010000 && sink.m_playingPts==610000 && sink.m_timeOfPts==42);
    else
      assert(sink.m_playingFramePts==-3 && sink.m_playingPts==-2 && sink.m_timeOfPts==-1);
    wallTime+=3s;
    player.display(false);
    stream.capacity=100;
    stream.duringWrite={};
    frame.framesOut+=sink.AddPackets(frame);
    assert(frame.framesOut==100 && stream.submitted==100 && errors==0);
    assert(sink.m_playingFramePts==1040000 && sink.m_playingPts==640000);
  }
  // With the display available, a genuinely blocked sink still has its deadline.
  Player stuck;
  DVDAudioFrame frame;
  assert(stuck.m_audioSink.AddPackets(frame)==0 && errors==1);
  assert(stuck.m_audioSink.stream.calls==13 && stuck.m_audioSink.m_timeOfPts==-1);
}
"""
code = code.replace("@IMPL@", methods).replace("@SENDER@", sender.replace(" override", ""))
with tempfile.TemporaryDirectory(prefix="audio-display-pause-") as temp:
    source = Path(temp) / "test.cpp"
    binary = Path(temp) / "test"
    source.write_text(code)
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra",
                    "-Werror", "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                    str(source), "-o", str(binary)], check=True)
    env = os.environ.copy()
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    subprocess.run([str(binary)], check=True, env=env, timeout=10)
print("PASS: display loss before and during writes, partial resume, clock accounting and real timeout")
