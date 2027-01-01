#!/usr/bin/env python3
"""Replay production passthrough and decoded PCM timing across coordinated resync.

Uses the GENERAL_FLUSH and GENERAL_RESYNC handlers, codec-recreation gate, codec GetData,
reset/resync methods and FloatingAverage. Parser output, clocks and audio sink
are controlled host boundaries; this does not verify encoded media or hardware.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PLAYER = 'xbmc/cores/VideoPlayer/VideoPlayerAudio.cpp'
CODEC = 'xbmc/cores/VideoPlayer/DVDCodecs/Audio/DVDAudioCodecPassthrough.cpp'
extract = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

PREFIX = r'''
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/DVDCodecs/Audio/FloatingAverage.h"
using namespace std::chrono_literals;
constexpr int LOGDEBUG=0, LOGAUDIO=1, LOGERROR=2;
constexpr int AV_CODEC_ID_DTS=1, AV_CODEC_ID_TRUEHD=2, AV_CODEC_ID_AC3=3, AV_CODEC_ID_EAC3=4;
constexpr double LOCAL_NOPTS=-1.0, MAX_REASONABLE_PTS=86400000000.0;
bool IsValidPts(double pts) {return pts >= 0 && pts <= MAX_REASONABLE_PTS;}
struct CLog {template<class... T> static void Log(T...) {}};
@STREAM_INFO@
struct Format {CAEStreamInfo m_streamInfo; int m_sampleRate=48000;};
struct DVDAudioFrame {
  uint8_t* data[1]{}; int nb_frames=0, framesOut=0, planes=0, bits_per_sample=0;
  bool hasDiscontinuity=false, passthrough=false;
  bool hasTimestamp=true;
  double discontinuityCorrection=0, duration=0, pts=DVD_NOPTS_VALUE;
  Format format;
};
struct Parser {int resets=0; void Reset() {++resets;}};
struct Packer {int GetSamplesOffset() {return 0;} void Reset() {}};
struct Cache {double pts=0; void SetAudioPts(double value) {pts=value;}};
Cache cache;
struct CServiceBroker {static Cache& GetDataCacheCore() {return cache;}};
class CDVDAudioCodec {
public:
  Cache& m_dataCacheCore=cache;
  virtual ~CDVDAudioCodec()=default;
  virtual void Reset()=0;
  virtual bool NeedPassthrough() const {return true;}
};
class CDVDAudioCodecPassthrough : public CDVDAudioCodec {
public:
  CDVDAudioCodecPassthrough() {
    m_format.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
    m_format.m_streamInfo.m_sampleRate=48000;
  }
  bool m_lavStyleSyncEnabled=true, m_needsResync=true, m_truehd_ptsCacheValid=false;
  double m_currentPts=LOCAL_NOPTS, m_nextPts=LOCAL_NOPTS, m_lastOutputPts=LOCAL_NOPTS;
  double m_internalClock=LOCAL_NOPTS, m_truehd_ptsCache=LOCAL_NOPTS;
  double m_jitterThreshold=100000;
  unsigned int m_trueHDoffset=0, m_dataSize=0, m_bufferSize=0, m_backlogSize=0;
  Format m_format;
  Parser m_parser;
  std::unique_ptr<Packer> m_packerMAT;
  AudioSync::CFloatingAverage<double,256> m_jitterTracker;
  bool IsLavStyleSyncEnabled() const {return m_lavStyleSyncEnabled;}
  int GetData(uint8_t**) {int size=m_dataSize; m_dataSize=0; return size;}
  void GetData(DVDAudioFrame&);
  void ResetLavSyncState();
  bool HasTrueHDMatClock() const;
  void SyncToResyncPts(double);
  void Reset();
  void Queue(double pts) {m_currentPts=pts; m_dataSize=128;}
};
@RESUME@
struct Sink {
  double delay=309333.333333; int flushes=0, resumes=0, seekResumes=0, starts=0;
  double cacheTime=0.32;
  double GetCacheTime() const {return cacheTime;}
  void Pause() {}
  double GetDelay() const {return delay;}
  void Flush() {++flushes;}
  void Resume(AEStreamResume reason=AEStreamResume::NORMAL) {
    ++resumes;
    seekResumes+=reason==AEStreamResume::TRUEHD_SEEK;
    starts+=reason==AEStreamResume::TRUEHD_START;
  }
  void Resume(bool seek) {++resumes; seekResumes+=seek;} // historical --baseline
  bool ConsumeStartupResync() {return false;} // Startup prime is off.
};
struct CDVDMsgDouble {double m_value; explicit CDVDMsgDouble(double pts):m_value(pts){}};
struct CDVDMsgBool {bool m_value;};
struct CDVDMsgStreamFlush : CDVDMsgBool {uint64_t epoch; bool isSeek;};
struct IDVDStreamPlayer {enum {SYNC_STARTING, SYNC_WAITSYNC, SYNC_INSYNC};};
struct Timer {void Set(std::chrono::milliseconds) {}};
struct Queue {int GetLevel() {return 10;}};
struct Clock {double value=0; double GetClock() {return value;}};
class Player {
public:
  std::unique_ptr<CDVDAudioCodec> m_pAudioCodec=std::make_unique<CDVDAudioCodecPassthrough>();
  Sink m_audioSink;
  Queue m_messageQueue;
  Timer m_syncTimer;
  struct ReferenceClock {
    bool running=true;
    double rate=23.976;
    bool GetClockInfo(int&,double&,double& refresh) {refresh=rate; return running;}
  } reference, *m_pClock=&reference;
  struct {
    double fps=23.976;
    bool live=false;
    double GetVideoFps() const {return fps;}
    bool IsRealtimeStream() const {return live;}
  } m_processInfo;
  bool IsTrueHDStartupLead(double pts,double delay) const;
  enum {SYNC_DISCON,SYNC_RESAMPLE};
  int m_synctype=SYNC_DISCON;
  bool m_trueHDStartPending=false, m_lavFullSyncEnabled=true;
  void OpenTrueHD() {
    m_streaminfo.codec=AV_CODEC_ID_TRUEHD;
    @START_HINT@
  }
  int m_syncState=IDVDStreamPlayer::SYNC_STARTING, m_speed=DVD_PLAYSPEED_NORMAL;
  double m_audioClock=0, m_pcmOutputClock=LOCAL_NOPTS;
  bool m_paused=false, m_lavStylePcmSyncEnabled=false, m_pcmResyncTimestamp=false;
  bool m_hasAudioTimestamp=false;
  bool m_seekResyncPending=false, m_stalled=false, m_eofDraining=false;
  uint64_t m_syncEpoch=0;
  struct {void SetAudioDialNorm() {}} m_dataCacheCore;
  void Flush(bool sync, bool isSeek);
  double StartPts(const DVDAudioFrame& audioframe) const;
  bool m_awaitingReseekResync=true;
  struct {int codec=AV_CODEC_ID_DTS;} m_streaminfo;
  @PCM_POLICY@
  void TrackPcm(DVDAudioFrame& audioframe);
  void Advance(DVDAudioFrame& audioframe,int framesOutput);
  auto& Codec() {return *static_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get());}
  DVDAudioFrame m_pendingFrame{}; // partly written frame retained across messages
  void Resync(double coordinated);
  void AssignMissingPts(DVDAudioFrame& audioframe);
};
void near(double actual,double expected,const char* name) {
  if(!std::isfinite(actual) || std::abs(actual-expected)>0.001) {
    std::cerr<<name<<": expected "<<expected<<", got "<<actual<<'\n'; std::exit(1);
  }
}
void check(bool value,const char* name) {if(!value) {std::cerr<<name<<'\n'; std::exit(1);}}
'''

TESTS = r'''
void pcmClocks() {
  // Decoded codecs converge on the same sample clock. Split each submission
  // to exercise the retained tail of a frame interrupted by a display change.
  for (int rate : {32000,44100,48000,88200,96000,176400,192000})
    for (int samples : {256,960,1024,1152,1536,4096}) {
      Player player;
      player.m_pAudioCodec.reset();
      player.m_lavStylePcmSyncEnabled=true;
      const double period=1e6*samples/rate;
      for (double base : {1000000.,300000000.}) {
        player.Resync(base-player.m_audioSink.delay);
        check(player.m_pcmResyncTimestamp,"PCM must await a new source PTS");
        for (int i=0; i<128; ++i) {
          DVDAudioFrame frame;
          frame.nb_frames=samples;
          frame.duration=period;
          const double pts=base+i*period;
          frame.pts=pts+(i%2 ? 300. : 0.);
          player.TrackPcm(frame);
          near(frame.pts,pts,"PCM jitter leaked into output PTS");
          check(!frame.hasDiscontinuity,"ordinary jitter reset the PCM clock");
          player.Advance(frame,samples/4);
          near(player.m_pcmOutputClock,pts+period/4,"partial PCM clock");
          player.Advance(frame,samples-frame.framesOut);
          near(player.m_pcmOutputClock,pts+period,"retained PCM tail");
          near(player.m_audioClock,pts+period,"audio clock drift");
        }
      }
    }
}

void formatClocks() {
  using Info = CAEStreamInfo;
  struct Case { Info::DataType type; int codec; unsigned rate; double period; };
  const Case formats[] = {
    {Info::STREAM_TYPE_AC3, AV_CODEC_ID_AC3, 48000, 32000},
    {Info::STREAM_TYPE_EAC3, AV_CODEC_ID_EAC3, 48000, 32000},
    {Info::STREAM_TYPE_TRUEHD, AV_CODEC_ID_TRUEHD, 48000, 20000},
    {Info::STREAM_TYPE_TRUEHD, AV_CODEC_ID_TRUEHD, 96000, 20000},
    {Info::STREAM_TYPE_TRUEHD, AV_CODEC_ID_TRUEHD, 192000, 20000},
    {Info::STREAM_TYPE_TRUEHD, AV_CODEC_ID_TRUEHD, 44100, 3840e6/176400},
    {Info::STREAM_TYPE_DTS_512, AV_CODEC_ID_DTS, 44100, 512e6/44100},
    {Info::STREAM_TYPE_DTS_1024, AV_CODEC_ID_DTS, 48000, 1024e6/48000},
    {Info::STREAM_TYPE_DTS_2048, AV_CODEC_ID_DTS, 48000, 2048e6/48000},
    {Info::STREAM_TYPE_DTSHD_CORE, AV_CODEC_ID_DTS, 48000, 512e6/48000},
    {Info::STREAM_TYPE_DTSHD, AV_CODEC_ID_DTS, 48000, 512e6/48000},
    {Info::STREAM_TYPE_DTSHD_MA, AV_CODEC_ID_DTS, 96000, 512e6/48000},
  };
  for (const auto& test : formats) for (bool lav : {false,true}) {
    Player player;
    player.m_streaminfo.codec=test.codec;
    auto& codec=player.Codec();
    codec.m_lavStyleSyncEnabled=lav;
    codec.m_format.m_sampleRate=test.rate;
    auto& info=codec.m_format.m_streamInfo;
    info.m_type=test.type;
    info.m_sampleRate=test.rate;
    if (test.type==Info::STREAM_TYPE_DTSHD_MA)
      info.m_dtsPeriod=8192; // 96 kHz XLL, 48 kHz core
    for (double base : {1000000., 300000000.}) {
      codec.Reset();
      player.Resync(base-player.m_audioSink.delay);
      for (int i=0; i<512; ++i) {
        const double input=base+i*test.period;
        codec.Queue(input);
        DVDAudioFrame frame;
        codec.GetData(frame);
        near(frame.duration,test.period,"passthrough period");
        near(frame.pts,input,"PTS drift after resync");
        check(!frame.hasDiscontinuity,"false discontinuity on continuous input");
      }
    }
  }
}

void truehdStart() {
  // Captured resync clock and sink delay, in microseconds. The last MAT
  // packet in the initial queue ends at 320 ms. Replay its actual PTS.
  struct Capture {double clock, delay; bool eligible;};
  const Capture cases[] = {
    {-58281,155000,true}, {-58281,80000,true}, {-99989,152000,true}, {-99989,144000,true},
    {-99989,380000,false}, {-99989,393000,false}, {-99989,385000,false}, {-99989,384000,false},
    {-99989,382000,false}, {-99989,320000,false}, {-99989,158000,true}, {-99989,157000,true},
    {-100000,220000,false}, {-100000,219999,true}, {0,120000,false}, {1,80000,false},
    {-100001,80000,false}, {-99989,0,false}
  };
  auto prepare=[](Player& p) {
    p.m_streaminfo.codec=AV_CODEC_ID_TRUEHD;
    auto& c=p.Codec();
    c.m_format.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_TRUEHD;
    c.m_packerMAT=std::make_unique<Packer>();
    DVDAudioFrame frame;
    for(int i=0;i<16;++i) {
      c.Queue(i*20000);
      c.GetData(frame);
      near(frame.pts,i*20000,"initial MAT timeline");
    }
    p.m_audioClock=frame.pts+frame.duration;
    p.m_hasAudioTimestamp=true;
    p.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    p.m_audioSink.delay=152000;
  };
  for (auto test : cases) {
    Player p;
    p.OpenTrueHD();
    prepare(p);
    p.m_audioSink.delay=test.delay;
    p.Resync(test.clock);
    check(p.m_audioSink.starts==test.eligible && !p.m_audioSink.seekResumes,"TrueHD startup admission");
    check(!p.m_trueHDStartPending && p.m_audioSink.resumes==1,"start marker consumed");
    near(p.m_audioClock,test.clock+test.delay,"player clock changed");
    if (test.eligible) {
      auto& c=p.Codec();
      near(c.m_internalClock,test.clock+test.delay,"startup must keep ordinary RESYNC seed");
      DVDAudioFrame frame;
      for(int i=16;i<1516;++i) {
        c.Queue(i*20000);
        c.GetData(frame);
        near(frame.pts,i*20000,"startup jitter recovery or steady MAT PTS changed");
      }
    }
    p.m_audioClock=320000;
    p.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    p.m_audioSink.delay=152000;
    p.Resync(-99989);
    check(p.m_audioSink.starts==test.eligible,"repeated resync adjusted twice");
  }
  enum Control {SEEK,FLUSH,PAUSED,DISPLAY_LOST,FAST,NO_CLOCK,HIGH_RATE,OTHER_FPS,RESAMPLE,LIVE,
                NO_LAV,NO_MAT,NO_CACHE,NO_PTS,EARLY,OTHER_CODEC,LATE};
  for (auto control : {SEEK,FLUSH,PAUSED,DISPLAY_LOST,FAST,NO_CLOCK,HIGH_RATE,OTHER_FPS,RESAMPLE,LIVE,
                       NO_LAV,NO_MAT,NO_CACHE,NO_PTS,EARLY,OTHER_CODEC,LATE}) {
    Player p;
    p.OpenTrueHD();
    if (control==SEEK || control==FLUSH) p.Flush(true,control==SEEK);
    prepare(p);
    if (control==PAUSED) p.m_speed=DVD_PLAYSPEED_PAUSE;
    if (control==DISPLAY_LOST) p.m_paused=true;
    if (control==FAST) p.m_speed=2*DVD_PLAYSPEED_NORMAL;
    if (control==NO_CLOCK) p.reference.running=false;
    if (control==HIGH_RATE) p.reference.rate=60;
    if (control==OTHER_FPS) p.m_processInfo.fps=25;
    if (control==RESAMPLE) p.m_synctype=Player::SYNC_RESAMPLE;
    if (control==LIVE) p.m_processInfo.live=true;
    if (control==NO_LAV) p.Codec().m_lavStyleSyncEnabled=false;
    if (control==NO_MAT) p.Codec().m_packerMAT.reset();
    if (control==NO_CACHE) p.m_audioSink.cacheTime=0;
    if (control==NO_PTS) p.m_hasAudioTimestamp=false;
    if (control==EARLY) p.m_syncState=IDVDStreamPlayer::SYNC_STARTING;
    if (control==OTHER_CODEC) p.m_streaminfo.codec=AV_CODEC_ID_DTS;
    if (control==LATE) p.m_audioClock=500001;
    p.Resync(-99989);
    check(!p.m_audioSink.starts && !p.m_trueHDStartPending,"ineligible start marked");
    check(p.m_audioSink.seekResumes==(control==SEEK),"seek to start changed");
  }
}
void truehdSeek() {
  // First major unit PTS, shared clock and observed sink delay, in microseconds.
  struct Seek {double major, clock, delay;};
  const Seek seeks[]={{299627000,299449000,377520},{1799893000,1799698000,392410},
                      {299842000,299700000,389000},{1799208000,1799031000,389080}};
  Player player;
  auto& codec=player.Codec();
  player.m_streaminfo.codec=AV_CODEC_ID_TRUEHD;
  codec.m_format.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_TRUEHD;
  codec.m_packerMAT=std::make_unique<Packer>();
  DVDAudioFrame frame;
  for (int rate : {48000,96000,192000}) for (auto seek : seeks) {
    codec.m_format.m_sampleRate=codec.m_format.m_streamInfo.m_sampleRate=rate;
    player.Flush(true,true);
    check(!codec.HasTrueHDMatClock(),"TrueHD stale clock after seek");
    for (int i=0;i<16;++i) {
      codec.Queue(seek.major+i*20000);
      codec.GetData(frame);
      near(frame.pts,seek.major+i*20000,"TrueHD prebuffer PTS");
    }
    player.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    player.m_audioClock=frame.pts+frame.duration;
    player.m_hasAudioTimestamp=true;
    player.m_audioSink.delay=seek.delay;
    const int flushes=player.m_audioSink.flushes, resumes=player.m_audioSink.resumes;
    const int seekResumes=player.m_audioSink.seekResumes;
    player.Resync(seek.clock);
    near(player.m_audioClock,seek.clock+seek.delay,"TrueHD player coordination changed");
    check(player.m_audioSink.flushes==flushes && player.m_audioSink.resumes==resumes+1,
          "TrueHD sink coordination changed");
    check(player.m_audioSink.seekResumes==seekResumes+1,"TrueHD playing seek lost resume marker");
    const double next=seek.major+320000;
    near(codec.m_internalClock,next,"TrueHD resync overwrote content clock");
    for (int i=0;i<1500;++i) {
      codec.Queue(i==20 ? LOCAL_NOPTS : next+i*20000+(i%2)*500);
      codec.GetData(frame);
      near(frame.pts,next+i*20000,"TrueHD steady-state PTS");
      check(!frame.hasDiscontinuity,"TrueHD false discontinuity");
    }
    // The existing jitter detector must still recover a real branch.
    const double branch=codec.m_internalClock+500000;
    for(int i=0;i<300;++i) {
      codec.Queue(branch+i*20000);
      codec.GetData(frame);
    }
    near(frame.pts,branch+299*20000,"TrueHD discontinuity ignored");
    check(!player.m_seekResyncPending,"TrueHD seek exemption persisted");
    player.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    player.Resync(seek.clock);
    check(player.m_audioSink.seekResumes==seekResumes+1,"TrueHD marker repeated without seek");
  }

  enum Control { NON_SEEK, UNSYNCED, EMPTY, INVALID, RAW, NO_PTS, EARLY, FORWARD };
  for (auto control : {NON_SEEK, UNSYNCED, EMPTY, INVALID, RAW, NO_PTS, EARLY, FORWARD}) {
    Player p;
    p.m_streaminfo.codec=AV_CODEC_ID_TRUEHD;
    auto& c=p.Codec();
    c.m_format.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_TRUEHD;
    if(control!=RAW) c.m_packerMAT=std::make_unique<Packer>();
    p.Flush(control!=UNSYNCED,control!=NON_SEEK);
    c.Queue(control==INVALID ? LOCAL_NOPTS : 1000000);
    c.GetData(frame);
    p.m_hasAudioTimestamp=control!=NO_PTS;
    if(control!=EARLY) p.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    if(control==EMPTY) p.m_audioSink.cacheTime=0;
    p.m_audioClock=1020000;
    const double pts=control==FORWARD ? 3000000 : 650000;
    p.Resync(pts);
    check(!p.m_audioSink.seekResumes,"TrueHD fallback armed seek adjustment");
    near(c.m_internalClock,pts+p.m_audioSink.delay,"TrueHD coordinated fallback lost");
    check(p.m_audioSink.flushes==(control==FORWARD ? 2 : 1),"TrueHD forward flush changed");
  }
  enum ResumeControl { DISPLAY_PAUSED, PAUSED, FAST, NO_LAV, OTHER_CODEC };
  for (auto mode : {DISPLAY_PAUSED, PAUSED, FAST, NO_LAV, OTHER_CODEC}) {
    Player p;
    auto& c=p.Codec();
    p.m_streaminfo.codec=mode==OTHER_CODEC ? AV_CODEC_ID_DTS : AV_CODEC_ID_TRUEHD;
    c.m_format.m_streamInfo.m_type=CAEStreamInfo::STREAM_TYPE_TRUEHD;
    c.m_packerMAT=std::make_unique<Packer>();
    p.Flush(true,true);
    c.Queue(1000000);
    c.GetData(frame);
    check(c.HasTrueHDMatClock(),"TrueHD test needs a valid buffered clock");
    p.m_hasAudioTimestamp=true;
    p.m_audioClock=1020000;
    p.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    if(mode==DISPLAY_PAUSED) p.m_paused=true;
    if(mode==PAUSED) p.m_speed=DVD_PLAYSPEED_PAUSE;
    if(mode==FAST) p.m_speed=2*DVD_PLAYSPEED_NORMAL;
    if(mode==NO_LAV) c.m_lavStyleSyncEnabled=false;
    p.Resync(650000);
    check(!p.m_audioSink.seekResumes && !p.m_seekResyncPending,"TrueHD ineligible resume marked");
    check(p.m_audioSink.resumes==(mode!=DISPLAY_PAUSED && mode!=PAUSED),"TrueHD pause behavior changed");
  }
}

int main() {
  pcmClocks();
  formatClocks();
  // Both sides of the captured 100ms tolerance boundary must retain truthful
  // labels, including a parser frame already buffered when RESYNC arrives.
  for(double pullback : {99000.0,101670.0,-99000.0}) {
    Player player; auto& codec=player.Codec();
    constexpr double content=353119000;
    codec.m_internalClock=content; codec.m_needsResync=false;
    codec.Queue(content);
    player.m_audioClock=content;
    const double coordinated=content-pullback-player.m_audioSink.delay;
    player.Resync(coordinated);
    check(codec.m_dataSize==128 && codec.m_parser.resets==0,"resync must retain buffered content");
    near(player.m_audioClock,coordinated+player.m_audioSink.delay,"shared clock coordination retained");
    check(player.m_audioSink.flushes==0 && player.m_audioSink.resumes==1,"ordinary sink resume retained");
    check(!player.m_awaitingReseekResync,"reseek correction hold released");
    for(int i=0;i<1500;++i) {
      const double input=content+i*512000000.0/48000.0;
      if(i) codec.Queue(input);
      DVDAudioFrame frame; codec.GetData(frame);
      near(frame.pts,input,"DTS content label changed by coordinated resync");
      check(!frame.hasDiscontinuity,"resync invented a source discontinuity");
    }
  }
  // Empty/reset codecs acquire actual source PTS, never a playback-clock guess.
  Player fresh; fresh.Resync(352711000);
  check(fresh.Codec().m_needsResync,"fresh DTS must await source timestamp");
  DVDAudioFrame frame;
  fresh.Codec().Queue(LOCAL_NOPTS); fresh.Codec().GetData(frame);
  check(frame.pts==DVD_NOPTS_VALUE,"unanchored codec invented source PTS");
  fresh.AssignMissingPts(frame);
  near(frame.pts,fresh.m_audioClock,"unanchored player clock fallback retained");
  check(!frame.hasTimestamp && fresh.Codec().m_needsResync,"fallback became a source anchor");
  check(fresh.StartPts(frame)==DVD_NOPTS_VALUE,"unanchored fallback started the clock");
  fresh.Codec().Queue(352811000);
  fresh.Codec().GetData(frame);
  near(frame.pts,352811000,"initial source anchor");
  fresh.AssignMissingPts(frame);
  near(fresh.StartPts(frame),352811000,"explicit audio start PTS");
  fresh.m_hasAudioTimestamp=true;
  fresh.m_audioClock=frame.pts+frame.duration;
  frame.pts=DVD_NOPTS_VALUE;
  fresh.AssignMissingPts(frame);
  near(fresh.StartPts(frame),352811000+512e6/48000,"interpolated audio start PTS");
  fresh.Codec().Reset();
  check(fresh.Codec().m_parser.resets==1 && fresh.Codec().m_dataSize==0,"real reset clears parser");
  fresh.Resync(371855000); fresh.Codec().Queue(371957000); fresh.Codec().GetData(frame);
  near(frame.pts,371957000,"seek source anchor");
  // Missing PTS and ordinary jitter still use the duration chain; a genuine
  // large source discontinuity still escapes after the floating window fills.
  const double next=fresh.Codec().m_internalClock;
  fresh.Codec().Queue(LOCAL_NOPTS); fresh.Codec().GetData(frame);
  near(frame.pts,next,"missing PTS continues valid timeline");
  double jump=fresh.Codec().m_internalClock+500000;
  bool corrected=false;
  for(int i=0;i<300;++i) {
    fresh.Codec().Queue(jump+i*512000000.0/48000.0); fresh.Codec().GetData(frame);
    corrected |= frame.hasDiscontinuity;
  }
  check(corrected,"real source discontinuity recovery removed");
  near(frame.pts,jump+299*512000000.0/48000.0,"real source discontinuity recovered");
  // Preserve non-DTS LAV behavior, disabled Full, pause and forward-flush guards.
  for(int id : {AV_CODEC_ID_TRUEHD,AV_CODEC_ID_AC3,AV_CODEC_ID_EAC3}) {
    Player other; other.m_streaminfo.codec=id;
    other.Codec().m_internalClock=1000000; other.Codec().m_needsResync=false;
    other.Resync(500000);
    near(other.Codec().m_internalClock,500000+other.m_audioSink.delay,"non-DTS coordinated seed retained");
  }
  Player disabled; disabled.Codec().m_lavStyleSyncEnabled=false;
  disabled.Resync(1000000);
  check(disabled.Codec().m_needsResync,"disabled Full clock untouched");
  Player paused; paused.m_paused=true; paused.Resync(1000000);
  check(paused.m_audioSink.resumes==0,"paused sink resumed");
  Player forward; forward.Resync(10000000);
  check(forward.m_audioSink.flushes==1,"forward sink flush removed");
  // A flushing RESYNC drops the partly written frame; one that keeps the sink keeps it.
  Player partial; partial.m_pendingFrame.nb_frames=1536; partial.m_pendingFrame.framesOut=512;
  partial.Resync(10000000);
  check(partial.m_audioSink.flushes==1 && partial.m_pendingFrame.nb_frames==0 &&
        partial.m_pendingFrame.framesOut==0,"DTS flushing RESYNC kept the flushed frame");
  Player kept; kept.m_pendingFrame.nb_frames=1536; kept.m_pendingFrame.framesOut=512;
  kept.Resync(0);
  check(kept.m_audioSink.flushes==0 && kept.m_pendingFrame.nb_frames==1536 &&
        kept.m_pendingFrame.framesOut==512,"DTS non-flushing RESYNC dropped the pending frame");
  // The companion codec-recreation gate must not pre-seed fresh DTS labels.
  Sink sink; Clock clock; clock.value=500000;
  CDVDAudioCodecPassthrough recreated;
  Recreate(true,IDVDStreamPlayer::SYNC_INSYNC,&clock,sink,&recreated,AV_CODEC_ID_DTS);
  check(recreated.m_needsResync,"DTS recreation acquired playback-clock estimate");
  recreated.Queue(1000000); recreated.GetData(frame);
  near(frame.pts,1000000,"DTS recreation source anchor");
  for(int id : {AV_CODEC_ID_TRUEHD,AV_CODEC_ID_AC3,AV_CODEC_ID_EAC3}) {
    CDVDAudioCodecPassthrough other;
    Recreate(true,IDVDStreamPlayer::SYNC_INSYNC,&clock,sink,&other,id);
    near(other.m_internalClock,clock.value+sink.delay,"non-DTS recreation seed retained");
  }
  truehdSeek();
  truehdStart();
  std::cout<<"PASS: PCM and passthrough clocks, TrueHD startup, seek and steady timing, DTS buffered/initial/seek/recreation timestamps, both threshold sides, "
              "missing PTS, discontinuity recovery, non-DTS and sink guards\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', help='Git revision that must fail the corrected assertions')
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    audio = (ROOT / PLAYER).read_text()
    if args.baseline:
        audio = subprocess.check_output(['git', 'show', args.baseline + ':' + PLAYER], cwd=ROOT, text=True)
    opened = extract(audio, "void CVideoPlayerAudio::OpenStream(CDVDStreamInfo& hints")
    start_hint = next((line for line in opened.splitlines() if 'm_trueHDStartPending =' in line), '')
    codec = (ROOT / CODEC).read_text()
    stream = ROOT / 'xbmc/cores/AudioEngine/Utils/AEStreamInfo'
    info = extract(stream.with_suffix('.h').read_text(), 'class CAEStreamInfo\n') + ';\n'
    info += extract(stream.with_suffix('.cpp').read_text(), 'double CAEStreamInfo::GetDuration()')
    resume = extract((ROOT / "xbmc/cores/AudioEngine/Interfaces/AEStream.h").read_text(),
                     "enum class AEStreamResume") + ";"
    header = (ROOT / PLAYER).with_suffix('.h').read_text()
    policy = header[header.index('static constexpr size_t PCM_JITTER_WINDOW_SIZE'):
                    header.index('m_pcmJitterTracker;') + len('m_pcmJitterTracker;')]
    track = extract(audio, 'if (m_lavStylePcmSyncEnabled && !audioframe.passthrough && audioframe.hasTimestamp)')
    end = 'audioframe.framesOut += framesOutput;'
    advance = audio[audio.index('m_audioClock += audioframe.duration'):audio.index(end)+len(end)]
    start = audio.index('msg.timestamp =', audio.index(end))
    start_pts = audio[start:audio.index(';', start)+1]
    resync = extract(audio, 'else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))')
    resync = resync[resync.index('{'):]
    flush = extract(audio, 'else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))')
    flush = flush[flush.index('{'):]
    recreate = extract(audio, 'if (enableLavFull &&')
    missing = extract(audio, 'if (audioframe.pts == DVD_NOPTS_VALUE)')
    methods = '\n'.join(extract(codec, name) for name in [
        'void CDVDAudioCodecPassthrough::GetData(DVDAudioFrame &frame)',
        'void CDVDAudioCodecPassthrough::Reset()',
        'void CDVDAudioCodecPassthrough::ResetLavSyncState()',
        'bool CDVDAudioCodecPassthrough::HasTrueHDMatClock() const',
        'void CDVDAudioCodecPassthrough::SyncToResyncPts(double pts)'])
    methods += ('\nvoid Player::TrackPcm(DVDAudioFrame& audioframe) {\n' + track + '\n}\n'
                'double Player::StartPts(const DVDAudioFrame& audioframe) const {\n'
                'struct { double timestamp; } msg;\n' + start_pts + '\nreturn msg.timestamp;\n}\n'
                'void Player::Advance(DVDAudioFrame& audioframe,int framesOutput) {\n' + advance + '\n}\n')
    body = ('void Player::AssignMissingPts(DVDAudioFrame& audioframe) {audioframe.hasTimestamp=true;\n' + missing + '\n}\n'
            'void Player::Flush(bool sync,bool seek) { DVDAudioFrame audioframe;\n'
            'auto pMsg=std::make_shared<CDVDMsgStreamFlush>(); pMsg->epoch=m_syncEpoch+1;\n'
            'pMsg->m_value=sync; pMsg->isSeek=seek;\n' + flush + '\n}\n'
            'void Player::Resync(double coordinated) {auto pMsg=std::make_shared<CDVDMsgDouble>(coordinated);\n'
            '[[maybe_unused]] DVDAudioFrame& audioframe=m_pendingFrame;\n' + resync + '\n}\n'
            'void Recreate(bool enableLavFull,int m_syncState,Clock* m_pClock,Sink& m_audioSink,\n'
            'CDVDAudioCodecPassthrough* passthroughCodec,int codecId) {\n'
            'struct {int codec;} hints{codecId}; (void)hints;\n' + recreate + '\n}\n')

    if 'bool CVideoPlayerAudio::IsTrueHDStartupLead(' in audio:
        body += extract(audio, 'bool CVideoPlayerAudio::IsTrueHDStartupLead(').replace(
            'CVideoPlayerAudio::', 'Player::') + '\n'

    def run(actual, reject=False):
        with tempfile.TemporaryDirectory(prefix='dts-resync-') as temp:
            cpp, binary = Path(temp) / 'test.cpp', Path(temp) / 'test'
            cpp.write_text(PREFIX.replace('@RESUME@', resume).replace('@START_HINT@', start_hint)
                           .replace('@STREAM_INFO@', info).replace('@PCM_POLICY@', policy) +
                           methods + actual + TESTS)
            subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-g', '-O1', '-fno-pie', '-no-pie', '-fsanitize=address,undefined',
                            '-I' + str(ROOT / 'xbmc'), str(cpp), '-o', str(binary)], check=True)
            env = dict(os.environ, ASAN_OPTIONS=os.environ.get('ASAN_OPTIONS', 'detect_leaks=0:halt_on_error=1'),
                       UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
            result = subprocess.run([str(binary)], env=env, capture_output=True, text=True, timeout=30)
            assert 'Sanitizer' not in result.stderr and 'runtime error:' not in result.stderr, result.stderr
            if reject:
                assert result.returncode == 1 and any(s in result.stderr for s in ('DTS ', 'TrueHD ')), result.stderr
                print('REJECTED:', result.stderr.strip())
            else:
                assert result.returncode == 0, result.stderr
                print(result.stdout, end='')

    run(body, reject=bool(args.baseline))
    if args.negative_controls:
        guard = '&& !trueHDSeek'
        assert body.count(guard) == 1
        run(body.replace(guard, ''), reject=True)
        run(body.replace('if (trueHDSeek &&', 'if (false &&'), reject=True)
        run(body.replace('> DVD_MSEC_TO_TIME(200)', '> DVD_MSEC_TO_TIME(0)'), reject=True)
        run(body.replace('reason = AEStreamResume::TRUEHD_START;', 'reason = AEStreamResume::NORMAL;'),
            reject=True)
        for name, target in [('resync rewrites DTS', resync), ('recreation pre-seeds DTS', recreate)]:
            guard = ' && m_streaminfo.codec != AV_CODEC_ID_DTS' if target == resync else ' && hints.codec != AV_CODEC_ID_DTS'
            assert target.count(guard) == 1, name
            run(body.replace(target, target.replace(guard, '', 1), 1), reject=True)
            print('Rejected negative control:', name)


if __name__ == '__main__':
    main()
