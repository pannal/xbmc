#!/usr/bin/env python3
"""Exercise production sink states/timers through long PCM and passthrough pauses.

Clock, actor delivery and transport are controlled host boundaries. This tests
transport ownership and power management, not receiver lock or MAT validity.
"""
import argparse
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


def harness(sink, engine):
    header = (AE / "ActiveAESink.h").read_text()
    control = block(header, "class CSinkControlProtocol")
    data = block(header, "class CSinkDataProtocol")
    # The control enums need their class scope, unlike the sink state enum.
    enums = block(sink, "enum SINK_STATES") + ";\nstruct CSinkControlProtocol {\n" + (
        block(control, "enum OutSignal") + ";\n" +
        block(control, "enum InSignal") + ";\n};\nstruct CSinkDataProtocol {\n" +
        block(data, "enum OutSignal") + ";\n" +
        block(data, "enum InSignal") + ";\n};")
    parents = re.search(r"int SINK_parentStates\[\].*?;", sink, re.S).group()
    pause = re.search(r"case CActiveAEControlProtocol::PAUSESTREAM:(.*?)"
                      r"case CActiveAEControlProtocol::RESUMESTREAM:", engine, re.S).group(1)
    pause = pause.split("stream = *(CActiveAEStream**)msg->data;", 1)[1]
    resume = re.findall(r"case CActiveAEControlProtocol::RESUMESTREAM:(.*?)"
                        r"case CActiveAEControlProtocol::FLUSHSTREAM:", engine, re.S)[1]
    resume = resume.split("auto* stream = resume.stream;", 1)[1]
    resume = resume[:resume.index("m_state =")]
    discard = block(engine, "void CActiveAE::DiscardStream(")
    free = block(discard, "  if (m_streams.empty())")
    return r'''
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>
using namespace std::chrono_literals;
constexpr unsigned int MAX_IEC61937_PACKET = 65536;
static std::chrono::milliseconds now{0};
namespace XbmcThreads {
template<class T = std::chrono::milliseconds> struct EndTime {
  std::chrono::milliseconds expires{0};
  static T Max() {return T::max();}
  void Set(std::chrono::milliseconds value) {
    expires=value==std::chrono::milliseconds::max()?value:now+value;
  }
  bool IsTimePast() const {return now >= expires;}
  std::chrono::milliseconds GetTimeLeft() const {return expires > now ? expires - now : 0ms;}
};
}
@ENUMS@
@PARENTS@
constexpr int LOGWARNING=0, LOGERROR=1, LOGINFO=2, AE_FMT_RAW=1, AE_FMT_FLOAT=2;
struct CLog {template<class... T> static void Log(int,T...) {}};
struct CThread {static void Sleep(std::chrono::milliseconds) {}};
// Startup prime is off: the sink never holds a startup handoff, so it never reports one.
struct Protocol {std::string portName="test";void SendInMessage(int,void*,size_t){assert(false);}};
// Early prime payloads travel in a CPayloadWrap; no test sends EARLYPRIME, so payloadObj stays empty.
struct CPayloadWrapBase {virtual ~CPayloadWrapBase()=default;};
template<class T> struct CPayloadWrap : CPayloadWrapBase {T* GetPlayload(){return nullptr;}};
struct Message {
  void* data=nullptr;
  std::unique_ptr<CPayloadWrapBase> payloadObj;
  int reply=-1, returns=0;
  void Reply(int value) {reply=value;}
  void Reply(int value, void*, size_t) {reply=value;++returns;}
};
struct CAEStreamInfo {
  enum {STREAM_TYPE_TRUEHD, STREAM_TYPE_AC3};
  int m_type=STREAM_TYPE_TRUEHD;
  unsigned int m_sampleRate=48000, m_channels=8;
  bool m_hasAtmos=false, m_dtsX=false;
  // The early prime reads the duration; a display-switch bridge the reset kept rearms with it too.
  double GetDuration() const {return 20;}
};
// A reconfigure checks whether saved bridge silence still fits; without prime there is none.
struct CAEBitstreamPacker {
  struct Map {unsigned int Count() const {return 8;}};
  static unsigned int GetOutputRate(const CAEStreamInfo&) {return 192000;}
  static Map GetOutputChannelMap(const CAEStreamInfo&) {return {};}
};
struct Format {
  int m_dataFormat=AE_FMT_RAW, m_frames=61440;
  unsigned int m_sampleRate=192000;
  CAEStreamInfo m_streamInfo;
};
struct Stats {};
struct AEDelayStatus {double delay=0;};
@STARTUP@
static bool g_startupPrimePending=false;
struct SinkConfig {Format format;Stats* stats;std::string* device;};
struct SinkReply {Format format;double cacheTotal,latency;bool hasVolume;};
struct EarlyPrimeData {
  Format format;std::string device,file,source;std::vector<std::vector<uint8_t>> silence;
};
struct Packet {
  int nb_samples=0, pause_burst_ms=0;
  struct {int sample_rate=192000;} config;
};
struct CSampleBuffer {std::unique_ptr<Packet> pkt=std::make_unique<Packet>();};
struct TransportStats {int opens=1, drains=0, closes=0, silence=0, audio=0;};
struct Transport {
  TransportStats* stats;
  void Drain(){++stats->drains;}
  void Deinitialize(){++stats->closes;}
  // Startup prime is off, so no STARTUPDELAY request asks for the native queue position.
  bool GetStartupDelay(AEDelayStatus&){assert(false);return false;}
  unsigned int GetRunningMs(){assert(false);return 0;}
  double GetCacheTotal(){return .1;}
  double GetLatency(){return 0;}
  bool HasVolume(){return false;}
  void SetVolume(float){}
};
// Startup prime is off, so no STARTUPDELAY request reaches the skip decision.
namespace AEStartupPrime {
constexpr bool BitstreamChanged(bool,bool,bool,bool){return true;}
inline bool CanSkipPrime(bool,bool,bool,unsigned int,unsigned int){assert(false);return false;}
}
struct CActiveAESink {
  Protocol m_controlPort,m_dataPort;
  int m_state=S_TOP_CONFIGURED_PLAY,m_sinkLatency=0;
  bool m_extError=false,m_extStreaming=true,m_extPaused=false,m_extAppFocused=true;
  bool m_pauseBridge=false;
  bool m_startupHold=false;
  StartupRequest m_startupRequest{};
  XbmcThreads::EndTime<> m_startupDeadline;
  void FailStartupHandoff();
  // Startup prime is off, so no early prime starts: it is never active or awaiting a match.
  bool m_earlyActive=false,m_earlyUnconfirmed=false;
  unsigned int m_earlyCreditMs=0;
  uint64_t m_earlyFrames=0;
  std::chrono::steady_clock::time_point m_earlyStart{};
  std::string m_earlyFile,m_earlyMatchedFile;
  std::vector<std::vector<uint8_t>> m_earlySilence;
  Format m_lastConfigFormat;
  // Production returns at once when no early prime is active.
  void StopEarlyPrime(const char*){assert(!m_earlyActive);}
  static bool SameEarlyInfo(const CAEStreamInfo&,const CAEStreamInfo&){assert(false);return false;}
  void DropEarlyFile(){assert(false);}
  bool StartEarlyPrime(){assert(false);return false;}
  bool WriteEarlyBurst(){assert(false);return false;}
  bool NeedIECPacking(){assert(false);return true;}
  // TrueHD pause state is reset per stream; that is tested in test-activeae-prime-off-pause.
  void ResetStreamState(){}
  // Startup prime is off, so no display-switch bridge starts, is kept or credits a prime.
  bool m_sinkFallback=false,m_bridgeActive=false,m_bridgeKept=false;
  std::chrono::steady_clock::time_point m_bridgeKeptAt;
  uint64_t m_bridgeFrames=0,m_bridgeFramesAtKeep=0;
  unsigned int m_bridgeCreditMs=0;
  bool StartBridge(unsigned int){assert(false);return false;}
  bool WriteBridgeBurst(){assert(false);return false;}
  void CloseUnkeptBridge(const char*){assert(false);}
  void StopBridge(const char*){assert(!m_bridgeActive);}
  void ClearBridgeSource(){}
  static bool SameBridgeInfo(const CAEStreamInfo&,const CAEStreamInfo&){assert(false);return false;}
  void ReturnKeptBridgeEmpty(Message*,CSampleBuffer*){assert(false);}
  SinkReply MakeConfigureReply();
  bool m_streamNoise=false,m_needIecPack=true,m_bStateMachineSelfTrigger=false;
  bool m_pcmPrimeOutput=true;
  std::chrono::milliseconds m_extTimeout{0},m_extSilenceTimeout{0};
  std::chrono::minutes m_silenceTimeOut{1};
  XbmcThreads::EndTime<> m_extSilenceTimer;
  Format m_requestedFormat,m_sinkFormat;
  std::string m_device;
  Stats* m_stats=nullptr;
  float m_volume=0;
  CSampleBuffer m_sampleOfSilence;
  TransportStats transport;
  std::unique_ptr<Transport> m_sink=std::make_unique<Transport>(Transport{&transport});
  struct Packer {int silenceResets=0;void ResetSilence(){++silenceResets;}};
  std::unique_ptr<Packer> m_packer=std::make_unique<Packer>();
  bool openFails=false,writeFails=false;
  void OpenSink() {
    if(openFails){m_extError=true;return;}
    ++transport.opens;
    m_sink=std::make_unique<Transport>(Transport{&transport});
  }
  void ReturnBuffers(bool=false){}
  void GenerateNoise(){}
  unsigned int OutputSamples(CSampleBuffer* sample) {
    assert(m_sink);
    if(writeFails)m_extError=true;
    else if(sample==&m_sampleOfSilence)++transport.silence;
    else ++transport.audio;
    return 20;
  }
  void SetSilenceTimer();
  void SetPaused(bool);
  void StateMachine(int,Protocol*,Message*);
  void Control(int signal,bool value) {
    Message msg;msg.data=&value;StateMachine(signal,&m_controlPort,&msg);
  }
  void Tick(std::chrono::milliseconds time) {
    now=time;Message msg;StateMachine(CSinkControlProtocol::TIMEOUT,nullptr,&msg);
  }
  void Sample() {
    CSampleBuffer sample;CSampleBuffer* pointer=&sample;
    Message msg;msg.data=&pointer;
    StateMachine(CSinkDataProtocol::SAMPLE,&m_dataPort,&msg);
    if(m_bStateMachineSelfTrigger){
      m_bStateMachineSelfTrigger=false;
      StateMachine(CSinkDataProtocol::SAMPLE,&m_dataPort,&msg);
    }
    assert(msg.returns==1);
  }
};
@TIMER@
@CONFIGURE_REPLY@
@FAIL_STARTUP@
@SET_PAUSED@
@STATES@
struct CAESyncInfo {enum AESyncState {SYNC_START,SYNC_INSYNC,SYNC_STARTUP};};
@REASON@;
struct CActiveAEStream {
  bool m_paused=false,m_drain=false;
  AEStreamResume m_resumeReason{AEStreamResume::NORMAL};
  CAESyncInfo::AESyncState m_syncState=CAESyncInfo::SYNC_INSYNC;
};
struct CActiveAE {
  enum {MODE_RAW,MODE_PCM};
  int m_mode=MODE_RAW;
  Format m_sinkFormat;
  std::vector<int> m_streams{1};
  CActiveAESink sink;
  struct {
    struct Port {
      CActiveAESink* sink;
      void SendOutMessage(int signal,void* data,size_t) {
        sink->Control(signal,*static_cast<bool*>(data));
      }
    } m_controlPort;
    bool NeedIecPack() const {return m_controlPort.sink->m_needIecPack;}
  } m_sink{{&sink}};
  void SPreservePausedPackets(CActiveAEStream*){}
  // Startup prime is off: no stream reaches SYNC_STARTUP, so production's cancel is a no-op.
  void CancelStartupSync(CActiveAEStream* s, bool = true){assert(s->m_syncState!=CAESyncInfo::SYNC_STARTUP);}
  void FlushEngine(){}
  // SPreservePausedPackets is a no-op here, so there is never preserved audio to release.
  void ReleasePausedSinkSamples(){}
  void SResumeStream(CActiveAEStream* stream,AEStreamResume){stream->m_paused=false;}
  void Pause(CActiveAEStream* stream) {bool streaming;@PAUSE@}
  void ResumeIdle(CActiveAEStream* stream) {
    bool streaming;struct {AEStreamResume reason=AEStreamResume::NORMAL;} resume;@RESUME@}
  void FreeStream() {m_streams.clear();@FREE@}
};
static bool configured(const CActiveAESink& sink) {
  return sink.m_state==S_TOP_CONFIGURED_PLAY || sink.m_state==S_TOP_CONFIGURED_SILENCE;
}
// Formats: 0 IEC TrueHD, 1 IEC AC3, 2 PCM, 3 AudioTrack RAW TrueHD, 4 AudioTrack RAW AC3.
static void Setup(CActiveAE& engine,int format,bool keepalive){
  if(format==2){engine.m_mode=CActiveAE::MODE_PCM;engine.sink.m_requestedFormat.m_dataFormat=AE_FMT_FLOAT;}
  if(format==1||format==4){engine.m_sinkFormat.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_AC3;
                           engine.sink.m_sinkFormat.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_AC3;}
  if(format>=3)engine.sink.m_needIecPack=false;
  if(!keepalive)engine.sink.m_silenceTimeOut=0min;
}
int main(){
  // A paused PCM or IEC-packed stream keeps its transport for the whole pause.
  for(int format=0;format<3;++format)
  for(auto paused:{65001ms,75000ms,3600000ms}){
    now=0ms;CActiveAE engine;CActiveAEStream stream;Setup(engine,format,true);
    engine.Pause(&stream);
    auto& sink=engine.sink;
    assert(sink.m_pauseBridge);
    sink.Tick(paused);sink.Tick(paused+1ms);
    assert(configured(sink) && sink.transport.closes==0 && sink.transport.drains==0);
    engine.ResumeIdle(&stream);
    assert(sink.m_extStreaming && !sink.m_extPaused);
    // Padding ahead of the first resumed packet is still bridged.
    assert(sink.m_pauseBridge && sink.m_packer->silenceResets==0);
    sink.Sample();
    assert(sink.transport.opens==1 && sink.transport.audio==1);
    engine.Pause(&stream);
    engine.FreeStream();
    assert(!sink.m_pauseBridge && sink.m_packer->silenceResets==1);
    sink.Tick(paused+60002ms);sink.Tick(paused+60003ms);sink.Tick(paused+70003ms);
    assert(sink.transport.drains==1 && sink.transport.closes==1);
  }
  // AudioTrack RAW and disabled keepalive retain their silence policy.
  for(int format=0;format<5;++format)
  for(bool keepalive:{false,true}){
    if(keepalive && format<3)continue;
    now=0ms;CActiveAE engine;CActiveAEStream stream;Setup(engine,format,keepalive);
    engine.Pause(&stream);
    engine.sink.Tick(75000ms);engine.sink.Tick(75001ms);engine.sink.Tick(85001ms);
    assert(engine.sink.transport.drains==1 && engine.sink.transport.closes==1);
    engine.ResumeIdle(&stream);engine.sink.Sample();
    assert(engine.sink.transport.opens==2 && engine.sink.transport.audio==1);
  }
  {
    now=0ms;CActiveAE engine;CActiveAEStream stream;engine.Pause(&stream);
    engine.sink.Control(CSinkControlProtocol::APPFOCUSED,false);
    engine.sink.Tick(0ms);engine.sink.Tick(0ms);engine.sink.Tick(0ms);
    assert(engine.sink.transport.closes==1);
  }
  {
    now=0ms;CActiveAE engine;CActiveAEStream stream;engine.Pause(&stream);
    int timeout=0;Message msg;msg.data=&timeout;
    engine.sink.StateMachine(CSinkControlProtocol::SETSILENCETIMEOUT,
                            &engine.sink.m_controlPort,&msg);
    engine.sink.Tick(0ms);engine.sink.Tick(0ms);engine.sink.Tick(10000ms);
    assert(engine.sink.transport.closes==1);
  }
  // A settings reconfigure while paused and idle keeps the idle close grace, and a
  // keep-alive enabled again while idle takes the paused transport back.
  for(int minutes:{0,1}){
    now=0ms;CActiveAE engine;CActiveAEStream stream;Setup(engine,1,false);engine.Pause(&stream);
    engine.sink.Tick(1000ms);
    assert(engine.sink.m_state==S_TOP_CONFIGURED_IDLE && engine.sink.transport.drains==1);
    Message msg;msg.data=&minutes;
    engine.sink.StateMachine(CSinkControlProtocol::SETSILENCETIMEOUT,
                            &engine.sink.m_controlPort,&msg);
    assert(engine.sink.transport.closes==0);
    if(minutes){
      assert(engine.sink.m_state==S_TOP_CONFIGURED_PLAY && engine.sink.m_extTimeout==0ms);
      engine.sink.Tick(1002ms);
      assert(engine.sink.m_state==S_TOP_CONFIGURED_SILENCE && engine.sink.transport.closes==0);
    }
    else
      assert(engine.sink.m_state==S_TOP_CONFIGURED_IDLE && engine.sink.m_extTimeout==10s);
  }
  {
    now=0ms;CActiveAE engine;CActiveAEStream stream;engine.Pause(&stream);
    Message msg;engine.sink.StateMachine(CSinkControlProtocol::UNCONFIGURE,
                                        &engine.sink.m_controlPort,&msg);
    assert(!engine.sink.m_extPaused && engine.sink.transport.closes==1);
    assert(!engine.sink.m_pauseBridge && engine.sink.m_packer->silenceResets==1);
  }
  {
    now=0ms;CActiveAE engine;CActiveAEStream stream;engine.Pause(&stream);
    engine.sink.writeFails=true;engine.sink.Tick(75000ms);
    assert(engine.sink.m_extError && engine.sink.m_state==S_TOP_CONFIGURED_SUSPEND);
    engine.ResumeIdle(&stream);engine.sink.openFails=true;
    CSampleBuffer sample;CSampleBuffer* pointer=&sample;Message msg;msg.data=&pointer;
    engine.sink.StateMachine(CSinkDataProtocol::SAMPLE,&engine.sink.m_dataPort,&msg);
    assert(engine.sink.m_extError && engine.sink.m_state==S_TOP_UNCONFIGURED);
    engine.FreeStream();
    assert(!engine.sink.m_extPaused && !engine.sink.m_sink);
  }
  {
    now=0ms;CActiveAE engine;CActiveAEStream stream;engine.Pause(&stream);
    Stats stats;std::string device;SinkConfig config{Format{},&stats,&device};
    Message msg;msg.data=&config;
    engine.sink.StateMachine(CSinkControlProtocol::CONFIGURE,&engine.sink.m_controlPort,&msg);
    assert(!engine.sink.m_extPaused && !engine.sink.m_extStreaming);
    assert(!engine.sink.m_pauseBridge && engine.sink.m_packer->silenceResets==1);
    assert(msg.reply==CSinkControlProtocol::ACC);
  }
  std::cout<<"production long-pause transport ownership, resume and power management passed\n";
}
'''.replace("@ENUMS@", enums).replace("@PARENTS@", parents).replace(
        "@STATES@", block(sink, "void CActiveAESink::StateMachine(")).replace(
        "@STARTUP@", block(header, "struct StartupRequest") + ";").replace(
        "@FAIL_STARTUP@", block(sink, "void CActiveAESink::FailStartupHandoff(")).replace(
        "@TIMER@", block(sink, "void CActiveAESink::SetSilenceTimer(")).replace(
        "@CONFIGURE_REPLY@", block(sink, "SinkReply CActiveAESink::MakeConfigureReply(")
        if "SinkReply CActiveAESink::MakeConfigureReply(" in sink else "").replace(
        "@SET_PAUSED@", block(sink, "void CActiveAESink::SetPaused(")).replace(
        "@PAUSE@", pause).replace("@RESUME@", resume).replace("@FREE@", free).replace(
        "@REASON@", block((AE.parents[1] / "Interfaces/AEStream.h").read_text(),
                          "enum class AEStreamResume"))


def with_queued_audio(source, sink):
    # The keep-alive drain change tracks queued real audio in the sink state machine and gets
    # the written delay from OutputSamples; give the stub the real header-only tracker.
    if "m_queuedAudio" not in sink:
        return source
    tracker = (ROOT / "xbmc/cores/AudioEngine/Utils/AEQueuedAudioTracker.h").read_text()
    stub = "struct CActiveAESink {\n"
    output = "  unsigned int OutputSamples(CSampleBuffer* sample) {\n"
    assert stub in source and output in source
    source = source.replace(stub, tracker.replace("#pragma once", "") + stub +
                            "  CAEQueuedAudioTracker m_queuedAudio;\n", 1)
    return source.replace(output, "  unsigned int OutputSamples(CSampleBuffer* sample, "
                          "double* delaySeconds = nullptr) {\n    if(delaySeconds)*delaySeconds=.02;\n", 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--negative-control", action="store_true")
    args = parser.parse_args()
    sink = (AE / "ActiveAESink.cpp").read_text()
    engine = (AE / "ActiveAE.cpp").read_text()
    variants = [("production", sink, engine)]
    if args.negative_control:
        variants.extend((
            ("idle-during-pause", sink.replace("m_extPaused && m_silenceTimeOut", "false && m_silenceTimeOut"), engine),
            ("missing-pause-ownership", sink, engine.replace("bool paused = true;", "bool paused = false;")),
            ("idle-resume-not-streaming", sink, engine.replace(
                "streaming = true;", "streaming = false;")),
            ("stop-leaks-transport", sink, engine.replace("bool paused = false;", "bool paused = true;")),
            ("pcm-releases-transport", sink.replace(
                "(m_requestedFormat.m_dataFormat != AE_FMT_RAW || m_needIecPack)",
                "m_requestedFormat.m_dataFormat == AE_FMT_RAW && m_needIecPack"), engine),
            ("only-truehd-keeps-transport", sink.replace(
                "(m_requestedFormat.m_dataFormat != AE_FMT_RAW || m_needIecPack)",
                "m_needIecPack && m_requestedFormat.m_dataFormat == AE_FMT_RAW &&\n"
                "        m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD"), engine),
            ("audiotrack-raw-keeps-transport", sink.replace(
                "(m_requestedFormat.m_dataFormat != AE_FMT_RAW || m_needIecPack)", "true"), engine),
            ("disabled-keepalive-ignored", sink.replace(
                "m_silenceTimeOut > std::chrono::minutes::zero() &&", ""), engine),
            ("live-keepalive-disable-ignored", sink.replace(
                "if (m_extPaused)\n          {", "if (false)\n          {"), engine),
            ("idle-reconfigure-closes-at-once", sink.replace(
                "if (m_state == S_TOP_CONFIGURED_PLAY || m_state == S_TOP_CONFIGURED_SILENCE)",
                "if (true)"), engine),
            ("focus-leaks-transport", sink.replace("else if (m_extAppFocused)", "else if (true)"), engine),
            ("bridge-survives-unpause", sink.replace(
                "m_pauseBridge = paused;", "m_pauseBridge = m_pauseBridge || paused;"), engine),
            ("unpause-keeps-silence-source", sink.replace(
                "if (!paused && m_packer)", "if (paused && m_packer)"), engine),
        ))
    with tempfile.TemporaryDirectory(prefix="ae-long-pause-") as directory:
        root = Path(directory)
        for name, impl, ae_impl in variants:
            if name != "production":
                assert impl != sink or ae_impl != engine, name
            source, binary = root / (name + ".cpp"), root / name
            source.write_text(with_queued_audio(harness(impl, ae_impl), impl))
            subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-pie", "-no-pie",
                            str(source), "-o", str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if name == "production":
                print(result.stdout, end="")
                if result.returncode:
                    print(result.stderr, end="")
                result.check_returncode()
            else:
                assert result.returncode != 0 and "Assertion" in result.stderr, (name, result.stderr)
                print(name + ": rejected")


if __name__ == "__main__":
    main()
