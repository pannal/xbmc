#!/usr/bin/env python3
"""Production recovery admission, target conversion and queue guards with boundary doubles.

Reuses actual message queue and flush/receipt continuations from the lifecycle
fixture. Demux I/O, display, input/menu objects and thread scheduling are modeled.
This is a host decision/continuation test, not full VideoPlayer or target proof.
"""
import importlib.util
import os
import runpy
from pathlib import Path
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('lifecycle', ROOT / 'tools/test-player-lifecycle.py')
f = importlib.util.module_from_spec(spec)
spec.loader.exec_module(f)
parent = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayer.cpp').read_text()
messages = (ROOT / 'xbmc/cores/VideoPlayer/DVDMessage.h').read_text()
source = f.harness(ROOT).split('static std::shared_ptr<CDVDMsg> message(')[0]
source = source.replace('PLAYER_SEEK, PLAYER_VIDEO_RECOVERY',
                        'PLAYER_SEEK, PLAYER_SEEK_CHAPTER, PLAYER_VIDEO_RECOVERY')
source = source.replace('  void Flush(bool sync);\n  bool Recover', '  bool opens=true; bool OpenStream(int) {return opens;}\n  void Flush(bool sync);\n  bool Recover')
source = source.replace('struct CVideoPlayerAudio {',
                        ('' if 'class CDVDMsgPlayerSeek :' in source else f.block(messages, 'class CDVDMsgPlayerSeek :') + ';\n') +
                        f.block(messages, 'class CDVDMsgPlayerSeekChapter :') + ';\nstruct CVideoPlayerAudio {')
source = source.replace('struct CCurrentStream {', 'using IDVDStreamPlayerVideo=CVideoPlayerVideo;\nstruct CCurrentStream {')
source = source.replace('struct CCurrentStream {', '''
constexpr int CACHESTATE_FULL=6,DVDSTATE_NORMAL=0;
namespace StreamFlags {constexpr unsigned FLAG_STILL_IMAGES=1;}
struct CDVDInputStream {struct IMenus {virtual ~IMenus()=default;virtual bool IsTimeSearchAllowed() const=0;};};
struct CCurrentStream {''')
source = source.replace('struct {std::shared_ptr<const void> subtitleProbeSource; int codec=0;} hint;',
                        'struct {std::shared_ptr<const void> subtitleProbeSource; int codec=0;unsigned flags=0;} hint;')
source = source.replace('struct ProcessInfo { double', 'struct ProcessInfo {float speed=1; float GetNewSpeed() const {return speed;} void SetStateSeeking(bool) {} double')
source = source.replace('struct Input {bool realtime=false,bluray=false; bool IsRealtime() const {return realtime;} bool IsStreamType(int) const {return bluray;} } input;\n  Input* m_pInputStream=&input;', '''
struct Input: CDVDInputStream::IMenus {
  bool realtime=false, timeSearch=true, posTime=false;
  bool IsRealtime() const {return realtime;}
  bool IsStreamType(int) const {return false;}
  bool IsTimeSearchAllowed() const override {return timeSearch;}
  void* GetIPosTime() const {return posTime ? (void*)this : nullptr;}
};
std::shared_ptr<Input> m_pInputStream=std::make_shared<Input>();
Input& input=*m_pInputStream;''')
source = source.replace('struct {bool streamsReady=false; double time_offset=0;} m_State;',
                        'struct {bool streamsReady=false,canseek=true; double time=0,time_offset=0;} m_State;')
source = source.replace('  CDVDMessageQueue queue;\n  bool m_bAbortRequest', '''
  CDVDMessageQueue queue; CDVDMessageQueue& m_messenger=queue;
  CCriticalSection m_StateSection;
  std::shared_ptr<CDVDMsgPlayerSeek> m_pendingLargeSkip;
  std::optional<bool> m_rewindResync;
  bool m_waitingForVideoFlush=false,m_displayLost=false,inMenu=false;
  int m_streamPlayerSpeed=DVD_PLAYSPEED_NORMAL,m_caching=CACHESTATE_DONE;
  struct {int state=DVDSTATE_NORMAL;} m_dvd;
  bool IsInMenuInternal() const {return inMenu;}
  double m_demuxSeekBasePts=DVD_NOPTS_VALUE;
  struct Edl {
    int cut=0; bool HasCuts() const {return cut>0;}
    int GetTimeWithoutCuts(int time) const {return time-cut;}
    double GetTimeAfterRestoringCuts(double time) const {return time+cut;}
  } m_Edl;
  std::vector<double> targets; std::vector<int> chapters;
  std::optional<double> GetVideoRecoveryStartupPosition() const;
  std::chrono::milliseconds GetVideoRecoveryPosition() const;
  void ExecuteRecovery(CDVDMsgPlayerSeek msg);
  CVideoSeekQueueState GetVideoSeekQueueState();
  CVideoRecoveryGate::Conditions GetVideoRecoveryConditions(uint64_t);
  bool AdmitVideoStream();
  void EnterEndOfStream();
  void DrainControls();
  bool m_bAbortRequest''')
# This fixture models menus itself; drop the lifecycle fixture's menu-less default.
source = source.replace('  bool IsInMenuInternal() const {return false;}\n', '', 1)
source += f.seek_queue_state_locked(parent)
source += '\n'.join(f.block(parent, marker).replace('CVideoPlayer::', 'Parent::') for marker in (
    'std::optional<double> CVideoPlayer::GetVideoRecoveryStartupPosition() const',
    'std::chrono::milliseconds CVideoPlayer::GetVideoRecoveryPosition() const',
    'CVideoSeekQueueState CVideoPlayer::GetVideoSeekQueueState()',
    'CVideoRecoveryGate::Conditions CVideoPlayer::GetVideoRecoveryConditions('))

stream = parent[parent.index('    // The codec-change message carries this token'):]
stream = stream[:stream.index('    SyncDisplayPause(*player);')]
probe = stream.index('    // Only hints that reach the video thread')
stream = stream[:probe] + stream[stream.index('    if (!videoPlayer->OpenStream(hint))', probe):]
source += 'bool Parent::AdmitVideoStream() { auto* player=m_VideoPlayerVideo; int hint=0;\n' + stream + 'return true; }\n'

eof = parent[parent.index('      // End of input: a recovery requested'):]
eof = eof[:eof.index('      // The audio counterpart.')]
source += 'void Parent::EnterEndOfStream() {\n' + eof + '}\n'

request = f.body(parent, 'else if (pMsg->IsType(CDVDMsg::PLAYER_VIDEO_RECOVERY))')
seek = f.body(parent, 'else if (pMsg->IsType(CDVDMsg::PLAYER_SEEK) ||')
# The startup restart clock guard names the production player type.
seek = seek.replace('        CVideoPlayer* player;', '        Parent* player;')
admission = seek[:seek.index('      if (!m_State.canseek)')]
execute = seek[seek.index('      if (msg.IsVideoRecovery())\n        m_videoRecoveryGate.OnExecute('):seek.index('      const ECacheState cacheStateBeforeSeek')]
# The rewind resync owed by an executing seek is used outside these slices.
if 'owedResync' in execute:
    execute += '      (void)owedResync;\n'
source += 'void Parent::ExecuteRecovery(CDVDMsgPlayerSeek msg) {\n' + execute + '}\n'
conversion = seek[seek.index('      double time = msg.GetTime();'):seek.index('      CLog::Log(LOGDEBUG, "demuxer seek to:')]
chapter = f.body(parent, 'else if (pMsg->IsType(CDVDMsg::PLAYER_SEEK_CHAPTER))')
chapter_guard = chapter[:chapter.index('      m_processInfo->SeekFinished(0);')]
if 'owedResync' in chapter_guard:
    chapter_guard += '      (void)owedResync;\n'
source += '''
void Parent::DrainControls() {
  std::shared_ptr<CDVDMsg> pMsg;int priority=0;
  while(m_messenger.Get(pMsg,0ms,priority,(m_waitingForVideoFlush || ParentLifecyclePending()) ? 2 : 0)==MSGQ_OK) {
    priority=0;
    if(pMsg->IsType(CDVDMsg::PLAYER_VIDEO_RECOVERY)) { @REQUEST@ }
    else if(pMsg->IsType(CDVDMsg::PLAYER_SEEK) || pMsg->IsType(CDVDMsg::PLAYER_VIDEO_RECOVERY_SEEK)) {
      @ADMISSION@
      ExecuteRecovery(msg);
      @CONVERSION@
      targets.push_back(time);
      FlushBuffers(time*1000,msg.GetAccurate(),msg.GetSync());
    }
    else if(pMsg->IsType(CDVDMsg::PLAYER_SEEK_CHAPTER)) {
      @CHAPTER@
      chapters.push_back(std::static_pointer_cast<CDVDMsgPlayerSeekChapter>(pMsg)->GetChapter());
      FlushBuffers(90000000,true,true);
    }
  }
}
'''.replace('@REQUEST@', request).replace('@ADMISSION@', admission).replace('@CONVERSION@', conversion).replace('@CHAPTER@', chapter_guard)
source = '#include <cmath>\n' + source
source += r'''
static CVideoRecoveryGate::Conditions ready() {
  CVideoRecoveryGate::Conditions c;
  c.generationMatches=c.canSeek=c.normalPlayback=c.streamPlaying=c.cacheReady=c.displayAvailable=c.sourceEligible=true;
  return c;
}
static void pending(Parent& p) {
  assert(p.m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(),ready()));
  CDVDMsgPlayerSeek::CMode mode;mode.videoRecovery=true;mode.recovery=true;
  mode.videoRecoveryGeneration=10;mode.trickplay=true;mode.relative=true;mode.restore=false;
  p.queue.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
}
static void spent(Parent& p) {
  const auto start=CVideoRecoveryGate::TimePoint{};
  auto c=ready();c.position=20min;
  for(int n=0;n<2;++n) {
    assert(p.m_videoRecoveryGate.TryBegin(start+n*60s,c));
    p.m_videoRecoveryGate.OnExecute(c.position);p.m_videoRecoveryGate.OnFlush();
  }
}
int main() {
  // Admission and executed bookkeeping share the pending seek, not the paused clock.
  for(bool backwards:{false,true}) {
    CVideoPlayerVideo video;Parent p(video);spent(p);video.accepts=false;
    p.m_CurrentAudio.id=-1;p.m_streamPlayerSpeed=0;p.m_caching=CACHESTATE_INIT;
    p.m_State.time=backwards?35*60000:20*60000;
    p.m_videoRecoveryStartPts=(backwards?20:35)*60000000.0;
    auto c=p.GetVideoRecoveryConditions(10);
    const auto now=CVideoRecoveryGate::TimePoint{}+180s;
    assert(p.m_videoRecoveryGate.TryBegin(now,c)==!backwards);
    if(backwards)continue;
    CDVDMsgPlayerSeek::CMode mode;mode.videoRecovery=true;
    p.ExecuteRecovery(CDVDMsgPlayerSeek(mode));p.m_videoRecoveryGate.OnFlush();
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_INSYNC;p.m_State.time=35*60000;
    c=p.GetVideoRecoveryConditions(10);c.streamPlaying=c.cacheReady=true;
    assert(p.m_videoRecoveryGate.TryBegin(now+60s,c));
    p.ExecuteRecovery(CDVDMsgPlayerSeek(mode));p.m_videoRecoveryGate.OnFlush();
    assert(!p.m_videoRecoveryGate.TryBegin(now+120s,c));
  }
  // Pending coordinates cover both pre-sync states and every existing seek domain.
  for(auto sync:{IDVDStreamPlayer::SYNC_STARTING,IDVDStreamPlayer::SYNC_WAITSYNC}) {
    for(int domain:{0,1,2}) {
      CVideoPlayerVideo video;Parent p(video);p.m_CurrentVideo.syncState=sync;
      p.m_State.time=1200000;p.m_State.time_offset=5000000;
      p.m_videoRecoveryStartPts=2100000000;p.m_videoRecoveryStartTime=2110000;
      if(domain==1)p.m_demuxSeekBasePts=100000000;
      if(domain==2)p.input.posTime=true;
      const double expected=domain==2?2110000:domain==1?2000000:2105000;
      assert(p.GetVideoRecoveryStartupPosition()==expected);
      assert(p.GetVideoRecoveryConditions(10).position==std::chrono::milliseconds((int)expected));
    }
  }
  // INSYNC, absent input and invalid startup PTS use the clock.
  for(int invalid:{0,1,2}) {
    CVideoPlayerVideo video;Parent p(video);p.m_State.time=1200000;
    p.m_videoRecoveryStartPts=2100000000;
    if(invalid==0)p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_INSYNC;
    if(invalid==1)p.m_videoRecoveryStartPts=DVD_NOPTS_VALUE;
    if(invalid==2)p.m_pInputStream.reset();
    assert(!p.GetVideoRecoveryStartupPosition());assert(p.GetVideoRecoveryPosition()==20min);
  }
  // EDL removal keeps the same exhausted section across startup and clock re-anchoring.
  {
    CVideoPlayerVideo video;Parent p(video);spent(p);p.m_Edl.cut=15*60000;
    p.m_State.time=20*60000;p.m_videoRecoveryStartPts=35*60000000.0;
    assert(p.GetVideoRecoveryStartupPosition()==35*60000);
    assert(p.GetVideoRecoveryPosition()==20min);
    auto c=p.GetVideoRecoveryConditions(10);
    assert(!p.m_videoRecoveryGate.TryBegin(CVideoRecoveryGate::TimePoint{}+180s,c));
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_INSYNC;
    assert(p.GetVideoRecoveryPosition()==20min);
  }
  // Full-queue video-only startup may recover while child speed is paused.
  for(int excluded=0;excluded<10;++excluded) {
    CVideoPlayerVideo video;Parent p(video);
    p.m_CurrentAudio.id=-1;p.m_streamPlayerSpeed=0;p.m_caching=CACHESTATE_INIT;
    video.accepts=false;
    if(excluded==1)p.info.speed=0;
    if(excluded==2)video.accepts=true;
    if(excluded==3)p.m_displayLost=true;
    if(excluded==4)p.input.realtime=true;
    if(excluded==5)p.inMenu=true;
    if(excluded==6)p.input.timeSearch=false;
    if(excluded==7)p.m_CurrentVideo.hint.flags=StreamFlags::FLAG_STILL_IMAGES;
    if(excluded==8)p.m_bAbortRequest=true;
    if(excluded==9)p.m_waitingForVideoFlush=true;
    CVideoRecoveryGate gate;
    assert(gate.TryBegin(std::chrono::steady_clock::now(),p.GetVideoRecoveryConditions(10))==(excluded==0));
  }
  // Preserve the originally synchronized target despite demux read-ahead and changed offsets.
  for(int domain:{0,1,2}) {
    CVideoPlayerVideo video;Parent p(video);video.accepts=false;
    p.m_streamPlayerSpeed=0;p.m_caching=CACHESTATE_INIT;
    p.m_videoRecoveryStartPts=70000000;p.m_videoRecoveryStartTime=75000;
    p.m_CurrentVideo.dts=99000000;p.m_State.time_offset=11000000;
    if(domain==1)p.m_demuxSeekBasePts=20000000;
    if(domain==2)p.input.posTime=true;
    p.queue.Put(std::make_shared<CDVDMsgVideoRecoveryRequest>(10));p.DrainControls();
    assert(p.targets.size()==1 && p.targets[0]==(domain==2 ? 75000 : 70000));
    assert(p.ParentLifecyclePending());
    assert(!p.GetVideoRecoveryConditions(p.m_videoRecoveryGeneration).generationMatches);
  }
  // Revalidate after acceptance, including changed source restrictions and generation.
  for(int excluded:{0,1,2,3}) {
    CVideoPlayerVideo video;Parent p(video);pending(p);
    if(excluded==0)p.input.timeSearch=false;
    if(excluded==1)p.info.speed=0;
    if(excluded==2)++p.m_videoRecoveryGeneration;
    if(excluded==3)p.m_displayLost=true;
    p.DrainControls();assert(p.targets.empty());
    assert(!p.m_videoRecoveryGate.CanExecute(ready()));
  }
  // End of input cancels an admitted recovery before its seek runs, and rejects
  // requests published afterwards (e.g. once a deferred local reset completes).
  for(bool admitted:{true,false}) {
    CVideoPlayerVideo video;Parent p(video);p.m_CurrentVideo.inited=true;
    if(admitted)pending(p);
    p.EnterEndOfStream();
    assert(!p.m_CurrentVideo.inited || video.m_messageQueue.GetPacketCount(CDVDMsg::VIDEO_DRAIN)==1);
    if(!admitted)p.queue.Put(std::make_shared<CDVDMsgVideoRecoveryRequest>(10));
    p.DrainControls();
    assert(p.targets.empty() && !p.m_videoRecoveryGate.CanExecute(ready()));
    assert(!p.GetVideoRecoveryConditions(10).generationMatches ||
           p.GetVideoRecoveryConditions(10).endOfStream);
    // A seek out of the tail makes the stream eligible again.
    p.FlushBuffers(30000000,true,true);
    assert(!p.GetVideoRecoveryConditions(p.m_videoRecoveryGeneration).endOfStream);
  }
  // Changed hints on the same stream keep the cooldown; a different stream resets it.
  for(bool same:{true,false}) {
    CVideoPlayerVideo video;Parent p(video);
    assert(p.m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(),ready()));
    p.m_videoRecoveryGate.OnFlush();
    p.m_videoRecoverySameStream=same;
    assert(p.AdmitVideoStream());
    assert(p.m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(),ready())==!same);
  }
  // A codec open refused before anything reached the video thread keeps the old identity.
  {
    CVideoPlayerVideo video;Parent p(video);video.SetRecoveryGeneration(10);
    video.opens=false;
    assert(!p.AdmitVideoStream());
    assert(p.m_videoRecoveryGeneration==10 && video.m_nextRecoveryGeneration.load()==10);
    assert(p.GetVideoRecoveryConditions(10).generationMatches);
  }
  // After the first frame but before A/V sync (WAITSYNC) the clock is still pre-seek.
  {
    CVideoPlayerVideo video;Parent p(video);
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
    p.m_videoRecoveryStartPts=70000000;p.m_videoRecoveryStartTime=75000;
    p.queue.Put(std::make_shared<CDVDMsgVideoRecoveryRequest>(10));p.DrainControls();
    assert(p.targets.size()==1 && p.targets[0]==70000);
  }
  // A user seek queued before execution wins; recovery cannot coalesce it away.
  for(bool chapter:{false,true}) {
    CVideoPlayerVideo video;Parent p(video);pending(p);
    if(chapter)p.queue.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(4));
    else {CDVDMsgPlayerSeek::CMode mode;mode.time=12345;p.queue.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));}
    p.DrainControls();assert(!p.m_videoRecoveryGate.CanExecute(ready()));
    if(chapter)assert(p.targets.empty() && p.chapters==std::vector<int>{4});
    else assert(p.targets==std::vector<double>{12345} && p.chapters.empty());
  }
  // A codec change discovered in post-seek packets cannot erase the pending target.
  {
    CVideoPlayerVideo video;Parent p(video);p.m_State.time_offset=5000000;
    p.FlushBuffers(70000000,true,true);
    auto before=p.m_videoRecoveryGeneration;
    assert(p.m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(),ready()));
    p.m_videoRecoveryGate.OnFlush();
    assert(p.AdmitVideoStream());
    assert(p.m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(),ready()));
    assert(p.m_videoRecoveryGeneration==before+1);
    assert(p.m_videoRecoveryStartPts==70000000 && p.m_videoRecoveryStartTime==75000);
  }
  // Deferred flush admission must not advance identity or replace the active target early.
  CVideoPlayerVideo video;Parent p(video);p.m_State.time_offset=5000000;
  p.FlushBuffers(70000000,true,true);
  auto generation=p.m_videoRecoveryGeneration;
  p.FlushBuffers(90000000,true,true);
  assert(p.m_videoRecoveryGeneration==generation && p.m_videoRecoveryStartPts==70000000);
  assert(p.m_videoRecoveryStartTime==75000);
  for(int i=0;video.IsFlushPending() && i<8;++i) {video.Step();video.m_pVideoCodec->ready=true;}
  p.ContinueParentLifecycle();
  assert(p.m_videoRecoveryGeneration==generation+1 && p.m_videoRecoveryStartPts==90000000);
}
'''
os.environ.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
# Combine the real input policy, queue and AcceptsData with the parent's
# watchdog. Display callbacks run between samples, as they do when Process
# skips HandlePlaySpeed for the entire duration of an HDMI mode change.
adaptive = runpy.run_path(str(ROOT / 'tools/test-adaptive-read-ahead.py'))
queue = adaptive['harness']().split('int main()')[0]
queue = queue.replace('PLAYER_ABORT, PLAYER_SEEK,', 'PLAYER_DISPLAY_RESET, PLAYER_ABORT, PLAYER_SEEK,')
guard_start = parent.index('  // Do not count intentional holds')
wedge_guard = parent[guard_start:parent.index('  if (m_caching == CACHESTATE_DONE)', guard_start)]
wedge = f.block(parent, '      // Video feed/drain WEDGE recovery.')
header = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayer.h').read_text()
fields = header[header.index('  std::atomic<unsigned int> m_displayResetGeneration'):
                header.index('  // HandlePlaySpeed: bounded wait')]
wedge_source = r'''
struct FakeClock {
  static inline std::chrono::steady_clock::time_point now{};
  static auto Now() {return now;}
  bool paused=false;
  bool IsPaused() const {return paused;}
  void Pause(bool value) {paused=value;}
};
struct IDVDStreamPlayer {static constexpr int SYNC_INSYNC=1;};
struct Watchdog {
  CVideoPlayer player;
  CDVDMessageQueue& q=player.video;
  bool& m_inputTimeBound=player.m_inputTimeBound;
  FakeClock m_clock;
  int m_playSpeed=DVD_PLAYSPEED_NORMAL,m_caching=CACHESTATE_DONE;
  bool tolerateStall=false;
  std::mutex m_displayPauseMutex;
  std::atomic<bool> m_displayLost{false};
@FIELDS@
  struct {int id=1,syncState=1;bool inited=true;unsigned int packets=0;} m_CurrentVideo;
  struct Video : CVideoPlayerVideo {
    void SendMessage(std::shared_ptr<CDVDMsg>, int) {}
  } video{{q}};
  Video* m_VideoPlayerVideo=&video;
  Video* m_VideoPlayerAudio=&video;
  struct {double pts=39033000;double GetFramePts() const {return pts;}} m_renderManager;
  struct {
    int seeks=0;
    void Put(std::shared_ptr<CDVDMsgPlayerSeek> seek) {
      assert(seek->GetTime()==39926 && !seek->GetBackward());
      assert(seek->GetAccurate() && seek->GetSync());
      ++seeks;
    }
  } m_messenger;
  int resets=0;
  int GetUpdatedTime() const {return 39926;}
  template<class F> void FlushBuffers(double pts,bool accurate,bool sync,F complete,bool preserve) {
    assert(pts==DVD_NOPTS_VALUE && accurate && sync && preserve);
    ++resets;
    complete();
  }
  explicit Watchdog(const char* addon="inputstream.sabr") {
    FakeClock::now={};
    if(addon)
      player.m_pInputStream=std::make_shared<CInputStreamAddon>(addon,true);
    else
      player.m_pInputStream=std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_FILE);
    player.ConfigureQueueReadAhead();
    q.Init();
    q.SetMaxDataSize(256*1024*1024);
    for(int i=0;i<=16;++i)Feed(39.033+i);
  }
  ~Watchdog(){q.End();}
  void Feed(double t) {
    assert(q.Put(packet(t,500000))==MSGQ_OK);
    ++m_CurrentVideo.packets;
  }
  @LOST@
  @RESET@
  void Tick() {
@GUARD@
  @WEDGE@
  }
  void ExpectRecovery() {
    FakeClock::now+=2s;Tick();assert(resets==0);
    FakeClock::now+=1ms;Tick();assert(resets==1 && m_messenger.seeks==1);
    Tick();assert(resets==1);
  }
};
int main() {
  for(int hold=0;hold<4;++hold) {
    Watchdog w;w.Tick();
    FakeClock::now+=1s;
    if(hold==0)w.m_playSpeed=0;
    if(hold==1)w.m_clock.paused=true;
    if(hold==2)w.m_caching=1;
    if(hold==3)w.tolerateStall=true;
    w.Tick();FakeClock::now+=10s;w.Tick();assert(w.resets==0);
    w.m_playSpeed=DVD_PLAYSPEED_NORMAL;w.m_clock.paused=false;
    w.m_caching=CACHESTATE_DONE;w.tolerateStall=false;w.Tick();
    assert(w.resets==0);
    w.ExpectRecovery();
  }
  // Both RC2 incidents fired 5 ms after display reset. No intervening
  // watchdog sample saw the paused clock or lost display.
  for(auto duration:{2508ms,2510ms}) {
    Watchdog w;
    assert(!w.video.AcceptsData() && w.q.GetLevel(true)==3);
    w.Tick();
    w.OnLostDisplay();
    FakeClock::now+=duration;
    w.OnResetDisplay();
    FakeClock::now+=5ms;w.Tick();assert(w.resets==0);
    w.ExpectRecovery(); // genuine deadlock after a switch, time limit only
  }
  {
    Watchdog w("inputstream.adaptive");
    w.Tick();
    FakeClock::now+=3s;
    pop(w.q);w.Feed(56.033);assert(!w.video.AcceptsData());
    w.Tick();assert(w.resets==0); // refilled between samples
    FakeClock::now+=3s;w.m_renderManager.pts+=16667;w.Tick();assert(w.resets==0);
    FakeClock::now+=3s;pop(w.q);w.Tick();assert(w.resets==0);
    FakeClock::now+=3s;w.Feed(57.033);w.Tick();assert(w.resets==0);
    w.ExpectRecovery();
  }
  {
    Watchdog w(nullptr); // file remains byte-limited
    w.Tick();FakeClock::now+=3s;w.Tick();assert(w.resets==0 && w.video.AcceptsData());
    w.q.Put(packet(56,w.q.GetMaxDataSize()-w.q.GetDataSize()));
    assert(!w.video.AcceptsData());w.Tick();assert(w.resets==0);
    w.ExpectRecovery();
  }
}
'''
def reset_display(body):
    # The startup re-prime path needs player state this fixture does not model, and the
    # fixture never owns a startup prime; keep the production non-reprime path only.
    if 'bool reprime = false;' not in body:
        return body
    start = body.index('  if (!reprime)\n  {\n') + len('  if (!reprime)\n  {\n')
    end = body.index('    return;\n  }\n', start)
    inner = ''.join(line[2:] + '\n' for line in body[start:end].splitlines())
    return body[:body.index('  // Eligibility')] + inner + '}\n'


def reset_display_reprime_tail(body):
    # The re-prime path's shared tail, as reached when no restart is queued: the clock
    # runs again first, then the same resume and reset-generation bump as above.
    tail = body.rindex('  m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE')
    return body[:body.index('  // Eligibility')] + '  m_clock.Pause(false);\n' + body[tail:]


reset_body = f.block(parent, 'void CVideoPlayer::OnResetDisplay()')
reprime_tail = None
if 'bool reprime = false;' in reset_body:
    reprime_tail = reset_display_reprime_tail(reset_body).replace('CVideoPlayer::', '')
    nonreprime = reset_display(reset_body).replace('CVideoPlayer::', '')
for marker, body in (
    ('@FIELDS@', fields), ('@GUARD@', wedge_guard), ('@WEDGE@', wedge),
    ('@LOST@', f.block(parent, 'void CVideoPlayer::OnLostDisplay()').replace('CVideoPlayer::', '')),
    ('@RESET@', reset_display(f.block(parent, 'void CVideoPlayer::OnResetDisplay()')).replace('CVideoPlayer::', '')),
):
    wedge_source = wedge_source.replace(marker, body)
if 'g_startupReprimeMutex' in wedge_source:
    # OnLostDisplay's startup re-prime hooks; the fixture never owns a prime.
    wedge_source = wedge_source.replace('struct Watchdog {', '''struct Watchdog {
  int64_t GetTime() const {return 39926;}''', 1).replace(
        '    void SendMessage(std::shared_ptr<CDVDMsg>, int) {}\n',
        '    void SendMessage(std::shared_ptr<CDVDMsg>, int) {}\n    void NoteDisplayPause() {}\n    void WakeForMessages() {}\n', 1)
wedge_source = queue + wedge_source.replace('std::chrono::steady_clock::now()', 'FakeClock::Now()')
with tempfile.TemporaryDirectory(prefix='video-timeout-recovery-') as tmp:
    f.run(wedge_source, Path(tmp), 'video-output-watchdog')
    for label, old, new in (
        ('count-paused-time-as-wedge', 'if (!watchVideoOutput)', 'if (false)'),
        ('count-display-loss-as-wedge', '++m_displayResetGeneration;', ''),
        ('ignore-feed-progress', 'm_CurrentVideo.packets != m_videoWedgePackets', 'false'),
        ('miss-time-bound-deadlock', '!m_VideoPlayerVideo->AcceptsData()', 'q.GetLevel(true)==100'),
    ):
        assert old in wedge_source, label
        f.run(wedge_source.replace(old, new, 1), Path(tmp), label, expect_failure=True)
    if reprime_tail is not None:
        assert nonreprime in wedge_source
        tail_source = wedge_source.replace(nonreprime, reprime_tail, 1)
        f.run(tail_source, Path(tmp), 'video-output-watchdog-reprime-tail')
        assert tail_source.count('++m_displayResetGeneration;') == 1
        f.run(tail_source.replace('++m_displayResetGeneration;', '', 1), Path(tmp),
              'count-reprime-display-loss-as-wedge', expect_failure=True)
    f.run(source, Path(tmp), 'video-timeout-recovery')
    # Each mutant removes a specific safety/lifecycle side effect.
    for label, old, new in (
        ('erase-post-seek-target', 'if (m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_STARTING)', 'if (true)'),
        ('skip-menu-time-search', '(!menus || menus->IsTimeSearchAllowed()) &&', ''),
        ('skip-parent-lifecycle', '!m_bStop && !m_waitingForVideoFlush && !ParentLifecyclePending()', '!m_bStop && !m_waitingForVideoFlush'),
        ('inherit-stream-cooldown', 'm_videoRecoveryGate.Reset();', 'm_videoRecoveryGate.OnFlush();'),
        ('recover-into-drain', 'conditions.endOfStream = m_videoRecoveryEndOfStream;', ''),
        ('reset-budget-on-same-stream', 'if (m_videoRecoverySameStream)', 'if (false)'),
        ('strand-generation-on-refused-open', '      m_videoRecoveryGeneration = previousGeneration;\n', ''),
        ('waitsync-uses-stale-clock', 'm_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC ||', 'm_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_STARTING ||'),
        ('admit-at-stale-clock', 'conditions.position = GetVideoRecoveryPosition();', 'conditions.position = std::chrono::milliseconds(llrint(m_State.time));'),
        ('record-stale-clock', 'm_videoRecoveryGate.OnExecute(GetVideoRecoveryPosition());', 'm_videoRecoveryGate.OnExecute(std::chrono::milliseconds(llrint(m_State.time)));'),
        ('mix-edl-coordinates', 'if (m_Edl.HasCuts())', 'if (false)'),
        ('keep-admitted-at-eof', 'm_videoRecoveryEndOfStream = true;\n      m_videoRecoveryGate.CancelPending();', 'm_videoRecoveryGate.CancelPending();'),
        ('stay-ineligible-after-seek', '  m_videoRecoveryEndOfStream = false;\n  m_videoRecoveryStartPts = sync', '  m_videoRecoveryStartPts = sync'),
    ):
        assert old in source, label
        f.run(source.replace(old, new, 1), Path(tmp), label, expect_failure=True)
