#!/usr/bin/env python3
"""Host tests of extracted BD-menu player policy methods.

Uses deterministic clock/player stubs and the actual production method bodies.
Checks navigation policy and ownership decisions, not decoder, HDMI or thread
behavior. Requires Python 3 and g++; ASan/UBSan run by default.
"""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    player = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayer.cpp').read_text()
    video = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayerVideo.cpp').read_text()
    video_header = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayerVideo.h').read_text()
    queue = (ROOT / 'xbmc/cores/VideoPlayer/DVDMessageQueue.h').read_text()
    constants = player[player.index('constexpr double MENU_DOMAIN_RAMP_RATE'):
                       player.index('\n}', player.index('constexpr double MENU_DOMAIN_RAMP_RATE'))]
    methods = '\n'.join(function(player, 'void CVideoPlayer::' + name)
                        for name in ('CheckBetterStream(', 'UpdateMenuDomainQueueDepth(',
                                     'DrainStreamsAtBoundary('))
    methods += '\n' + function(player, 'bool CVideoPlayer::HoldBoundaryForVideoStart(')
    # The hold relies on the loop handling messages and start-up sync on every
    # pass before it, and on it running before the input moves to the next clip.
    process = function(player, 'void CVideoPlayer::Process(')
    # Keep the first-packet choice separate from the packet passed to ProcessPacket.
    start = process.index(';', process.index('CheckBetterStream(m_CurrentAudio,')) + 1
    end = process.index('CheckBetterStream(m_CurrentSubtitle,', start)
    methods += ('\nvoid CVideoPlayer::SelectVideo(CDemuxStream* pStream, DemuxPacket* pPacket) {'
                + process[start:end] + '\n}\n')
    order = [process.index(call) for call in ('HandleMessages();', 'HandlePlaySpeed();',
                                               'if (HoldBoundaryForVideoStart())',
                                               'm_pInputStream->NextStream();')]
    assert order == sorted(order), 'Process() call order changed around the boundary hold'
    retry = process.index('if(next == CDVDInputStream::NEXTSTREAM_RETRY)')
    assert retry > order[-1]
    methods += ('\nvoid CVideoPlayer::Retry() {\n#define HAS_LIBAMCODEC 1\n' +
                process[process.index('{', retry)+1:process.index('CThread::Sleep', retry)] +
                '\n#undef HAS_LIBAMCODEC\n}\n')
    still = player[player.index('    case BD_EVENT_STILL_TIME:', player.index('int CVideoPlayer::OnDiscNavResult')):]
    still = still[:still.index('    case BD_EVENT_MENU_ERROR:')]
    methods += '\nvoid CVideoPlayer::HandleStill(int iMessage, int* pData) { switch(iMessage) {\n' + still + '\n} }\n'
    # The window keymap and player dispatch are separate decisions. A key
    # can be mapped to Select yet never reach the resume prompt.
    action = function(player, 'bool CVideoPlayer::OnAction(')
    start = action.index('    bool menuInput = ')
    end = action.index('    if (menuInput)', start)
    methods += ('\nbool CVideoPlayer::RouteMenuInput() { auto pMenus = m_pInputStream;\n'
                + action[start:end] + 'return menuInput; }\n')
    nav = function(player, 'int CVideoPlayer::OnDiscNavResult(')
    popup = nav[nav.index('    if (iMessage == BD_EVENT_STILL)'):nav.index('    switch (iMessage)')]
    methods += function(player, 'void CVideoPlayer::SetBdjPopupPause(')
    methods += '\nint CVideoPlayer::Popup(int iMessage, void* pData) {\n' + popup + '\nreturn 1;\n}\n'
    methods += function(video, 'OVERLAY::CRenderer::OverlayBatch CVideoPlayerVideo::ProcessOverlays(')
    overlay = player[player.index('    case BD_EVENT_MENU_OVERLAY:', player.index('int CVideoPlayer::OnDiscNavResult')):]
    overlay = overlay[:overlay.index('    case BD_EVENT_MENU:')]
    methods += ('\nstruct MenuDelivery {\n  double m_offset_pts=0; OverlayContainer m_overlayContainer;\n'
                '  void OnDiscNavResult(void* pData, int iMessage) { switch (iMessage) {\n' + overlay + '\n  default: break; } }\n};\n')
    container = (ROOT / 'xbmc/cores/VideoPlayer/DVDOverlayContainer.cpp').read_text()
    renderer = (ROOT / 'xbmc/cores/VideoPlayer/VideoRenderers/RenderManager.cpp').read_text()
    methods += '\n' + function(renderer, 'static OVERLAY::CRenderer::OverlayBatch SelectMenuStill(')
    for name in ('void CDVDOverlayContainer::SetMenuStill(',
                 'void CDVDOverlayContainer::UpdateMenuStill(',
                 'bool CDVDOverlayContainer::IsDiscMenuDue(',
                 'std::shared_ptr<CDVDOverlay> CDVDOverlayContainer::GetDueDiscMenu(',
                 'void CDVDOverlayContainer::ProcessAndAddOverlayIfValid(',
                 'size_t CDVDOverlayContainer::GetSize(',
                 'double CDVDOverlayContainer::GetNewestDiscMenuStart('):
        methods += '\n' + function(container, name).replace('CDVDOverlayContainer::', 'OverlayContainer::')
    methods = methods.replace('std::chrono::steady_clock', 'TestClock')
    methods += ('\nstruct QueueFullness {\n  int dataLevel=0, timeLevel=0; bool m_timeBound=false;\n'
                '  int GetLevel(bool data_level) const {return data_level ? dataLevel : timeLevel;}\n  '
                + function(queue, 'bool IsFull() const') + '\n};\n')
    header = (ROOT / 'xbmc/cores/VideoPlayer/VideoRenderers/OverlayRenderer.h').read_text()
    prelude = PRELUDE.replace('@ELEMENT@', function(header, 'struct SElement') + ';')
    drain = video[video.index('      const bool drainStep ='):video.index('      if (ret == MSGQ_TIMEOUT && !iPriority')]
    decode = video[video.index('  CDVDVideoCodec::VCReturn decoderState ='):video.index('  // Sampled here, on the video thread')]
    poll = (POLL.replace('@KIND@', function(video_header, 'enum class DrainKind'))
            .replace('@DRAIN@', function(video_header, 'struct SDrain'))
            .replace('@DECODE@', decode).replace('@WAIT@', drain))
    source = prelude + constants + '\n' + methods + poll + TESTS
    with tempfile.TemporaryDirectory(prefix='bd-menu-player-') as temporary:
        cpp = pathlib.Path(temporary) / 'test.cpp'
        binary = pathlib.Path(temporary) / 'test'
        cpp.write_text(source)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-I', str(ROOT / 'xbmc'), str(cpp), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print('BD menu player policy: PASS (ASan/UBSan; deterministic host stubs)')


PRELUDE = r'''
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayMenuStill.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>
using namespace std::chrono_literals;
#define HAVE_LIBBLURAY 1
#define STREAM_SOURCE_MASK(x) (x)
constexpr int STREAM_VIDEO=1, STREAM_AUDIO=2, STREAM_SUBTITLE=3, STREAM_SOURCE_DEMUX=1;
constexpr int DVDSTREAM_TYPE_BLURAY=1, LOGDEBUG=0, LOGWARNING=1, DVDSTATE_NORMAL=0, DVDSTATE_STILL=1;
constexpr int BD_EVENT_STILL_TIME=1, BD_EVENT_STILL=2;
constexpr int BD_EVENT_MENU=3, BD_EVENT_MENU_ERROR=4, BD_EVENT_PLAYLIST_STOP=5;
constexpr int AV_CODEC_ID_HEVC=173;
struct TestClock {
  using duration=std::chrono::nanoseconds;
  using rep=duration::rep; using period=duration::period;
  using time_point=std::chrono::time_point<TestClock>;
  static constexpr bool is_steady=true;
  static inline duration ticks=1s;
  static time_point now() { return time_point(ticks); }
};
void advance(std::chrono::milliseconds elapsed) { TestClock::ticks+=elapsed; }
std::function<void()> onSleep;
struct CThread { static void Sleep(std::chrono::milliseconds elapsed) { advance(elapsed); if(onSleep) onSleep(); } };
namespace XbmcThreads {
template<class T=void> struct EndTime {
  TestClock::time_point start,end;
  EndTime() = default;
  explicit EndTime(std::chrono::milliseconds duration) { Set(duration); }
  void Set(std::chrono::milliseconds duration) { start=TestClock::now();end=start+duration; }
  TestClock::time_point GetStartTime() const { return start; }
  bool IsTimePast() const { return TestClock::now()>=end; }
};
}
struct CLog {
  bool debug=true;
  bool IsLogLevelLogged(int) const {return debug;}
  static inline std::string drainExit;
  template<class... T> static void Log(int,const char* format,const T&... args) {
    if(std::string(format).find("DrainStreamsAtBoundary - ended:")==std::string::npos)return;
    std::ostringstream fields;
    ((fields<<args<<' '),...);
    drainExit=fields.str();
  }
} logging;
struct Advanced { float m_videoMenuDomainQueueTimeSize=1.0f; bool m_videoBdBoundaryDrain=true; } advanced;
struct SettingsComponent { Advanced* GetAdvancedSettings() {return &advanced;} } settings;
struct CServiceBroker {
  static SettingsComponent* GetSettingsComponent() {return &settings;}
  static CLog& GetLogging(){return logging;}
};
struct CDVDInputStream {
  bool bd=false;
  bool menu=false;
  bool IsInMenu() const {return menu;}
  virtual ~CDVDInputStream()=default;
  bool IsStreamType(int) const {return bd;}
};
struct CDVDInputStreamBluray : CDVDInputStream {
  bool domain=true, data=true, naturalBoundary=false;
  CDVDInputStreamBluray() {bd=true;}
  bool HasNaturalChainBoundary() const {return naturalBoundary;}
  bool terminal=false;
  bool ConsumeTerminalMenuStill() {bool was=terminal;terminal=false;return was;}
  bool IsMenuDomainSegment() const {return domain;}
  bool IsReadInDataPhase() const {return data;}
  bool featurePopup=false;
  bool stillMenu=false;
  bool HasBdjStillMenu() const {return stillMenu;}
  bool IsBdjFeaturePopup() const {return featurePopup;}
  int resumed=0;
  void ResumePopupPlayback() {++resumed;}
};
struct CDVDMsg { enum Message {VIDEO_DRAIN, PLAYER_AVCHANGE, PLAYER_STARTED, GENERAL_GUI_ACTION}; explicit CDVDMsg(int) {} };
struct CDVDMsgBool : CDVDMsg { CDVDMsgBool(int message,bool value):CDVDMsg(message),m_value(value) {} bool m_value; };
struct IDVDStreamPlayer {
  enum { SYNC_STARTING, SYNC_WAITSYNC, SYNC_INSYNC };
  bool stalled=true;
  bool IsStalled() const {return stalled;}
};
struct TestStream : IDVDStreamPlayer {
  double queue=0, limit=16, pts=0, sink=0, outputDelay=0;
  int limitWrites=0, drainMessages=0;
  bool drainEndsInput=true;
  bool data=false, eos=true, accepts=true, timeBound=false;
  void SetMaxTimeSize(double value, bool bound=false) {limit=value; timeBound=bound; ++limitWrites;}
  double GetQueueTimeSize() const {return queue;}
  double GetCurrentPts() const {return pts;}
  double GetSinkDelay() const {return sink;}
  double GetOutputDelay() const {return outputDelay;}
  bool HasData() const {return data;}
  bool IsEOS() const {return eos;}
  bool AcceptsData() const {return accepts;}
  void SendMessage(std::shared_ptr<CDVDMsg> msg,int priority) {assert(priority==0);++drainMessages; drainEndsInput=std::static_pointer_cast<CDVDMsgBool>(msg)->m_value;}
};
struct CCurrentStream {
  bool inited=false;
  int packets=0;
  struct {int codec=AV_CODEC_ID_HEVC;} hint;
  int type=STREAM_VIDEO,id=1,source=STREAM_SOURCE_DEMUX,player=0;
  int syncState=IDVDStreamPlayer::SYNC_INSYNC;
  int64_t demuxerId=10;
  void* stream=nullptr;
};
struct CDemuxStream {
  int type=STREAM_VIDEO,source=STREAM_SOURCE_DEMUX,uniqueId=1,dvdNavId=-1;
  int64_t demuxerId=20;
  bool disabled=false;
};
struct CDemuxStreamVideo : CDemuxStream {bool is_dual_track=true;};
struct DemuxPacket {bool isELPackage=false;};
struct Demuxer {
  CDemuxStreamVideo base;
  bool available=true;
  int lookups=0;
  Demuxer(){base.uniqueId=0;}
  CDemuxStream* GetStream(int64_t demux,int id) {
    ++lookups;assert(demux==20 && id==0);return available?&base:nullptr;
  }
};
struct SelectionStream { int id=1; int64_t demuxerId=20; };
struct PredicateAudioFilter { PredicateAudioFilter(int,bool) {} };
struct SelectionStreams {
  std::vector<SelectionStream> preferred{{1,20}};
  std::vector<SelectionStream> Get(int,PredicateAudioFilter) const {return preferred;}
};
struct VideoSettings {int m_AudioStream=0;};
struct ProcessInfo {
  bool hardware=true;
  bool IsVideoHwDecoder() const {return hardware;}
  VideoSettings GetVideoSettings() const {return {};}
};
struct Messenger {
  std::vector<CDVDMsg::Message> queued;
  bool HasMessages() const {return !queued.empty();}
  bool HasMessagesExcept(std::initializer_list<CDVDMsg::Message> ignored) const {
    return std::any_of(queued.begin(), queued.end(), [&](CDVDMsg::Message type) {
      return std::find(ignored.begin(), ignored.end(), type) == ignored.end(); });
  }
};
struct RenderManager {
  int queued=0;
  void GetStats(int&,double&,int& value,int&) {value=queued;}
};
using CCriticalSection=std::recursive_mutex;
struct CDVDOverlayLibass : CDVDOverlay {
  CDVDOverlayLibass():CDVDOverlay(DVDOVERLAY_TYPE_SSA){}
  bool active=true; CDVDOverlayLibass* GetLibassHandler() {return this;}
  bool EventActive(double) const {return active;}
};
struct OverlayContainer : CCriticalSection {
  std::shared_ptr<CDVDOverlayMenuStill> m_menuStill;
  void SetMenuStill(bool);
  void UpdateMenuStill(const std::shared_ptr<CDVDOverlay>&);
  const auto& GetMenuStill() const {return m_menuStill;}
  VecOverlays items; VecOverlays& m_overlays=items;
  void CleanUp(double) {}
  VecOverlays* GetOverlays() {return &items;}
  void ProcessAndAddOverlayIfValid(const std::shared_ptr<CDVDOverlay>& pOverlay);
  std::shared_ptr<CDVDOverlay> GetDueDiscMenu(double pts);
  static bool IsDiscMenuDue(const CDVDOverlay& overlay, double pts);
  size_t GetSize();
  double GetNewestDiscMenuStart();
};
struct CVideoPlayer {
  OverlayContainer m_overlayContainer;
  bool m_bdAudioReuse=false,m_bdVideoReuse=false,m_bAbortRequest=false,m_HasVideo=true;
  int m_playSpeed=DVD_PLAYSPEED_NORMAL;
  std::atomic_bool m_bdjPopupPaused{false};
  struct {int paused=0,resumed=0;
    void OnPlayBackPaused(){++paused;}
    void OnPlayBackResumed(){++resumed;}
  } m_callback;
  void SetPlaySpeed(int speed){m_playSpeed=speed;}
  void SetBdjPopupPause(bool pause);
  int Popup(int,void*);
  bool RouteMenuInput();
  CCurrentStream m_CurrentVideo, m_CurrentAudio;
  struct {bool videoOnly=false,preferStereo=false;} m_playerOptions;
  struct {int iSelectedAudioStream=-1,state=DVDSTATE_NORMAL;
    std::chrono::milliseconds iDVDStillTime{0}; TestClock::time_point iDVDStillStartTime{};} m_dvd;
  bool m_bdTimedStill=false;
  TestStream audio, video;
  TestStream* m_VideoPlayerAudio=&audio;
  TestStream* m_VideoPlayerVideo=&video;
  std::shared_ptr<CDVDInputStream> m_pInputStream=std::make_shared<CDVDInputStream>();
  SelectionStreams m_SelectionStreams;
  ProcessInfo info; ProcessInfo* m_processInfo=&info;
  Messenger m_messenger; RenderManager m_renderManager;
  double m_messageQueueTimeSize=16,m_menuDomainRampCap=0;
  bool m_menuDomainLowLatency=false,m_menuDomainClampPending=false,m_inputTimeBound=false;
  bool m_displayLost=false;
  bool m_boundaryStartWait=false; XbmcThreads::EndTime<> m_boundaryStartTimer;
  bool m_menuDomainSegment=false,m_menuDomainFillPending=false;
  TestClock::time_point m_menuDomainRampLast{},m_menuDomainEvalLast{},m_menuDomainStarveStart{};
  bool valid=false,better=true; int opens=0,closes=0,validChecks=0;
  CVideoPlayer() {m_CurrentAudio.type=STREAM_AUDIO;}
  IDVDStreamPlayer* GetStreamPlayer(int) {return &video;}
  bool IsValidStream(const CCurrentStream&) {++validChecks;return valid;}
  bool IsBetterStream(const CCurrentStream&,CDemuxStream*) {return better;}
  void CloseStream(CCurrentStream& current,bool) {++closes;current.id=-1;}
  bool OpenStream(CCurrentStream& current,int64_t demux,int id,int source) {
    ++opens;current.id=id;current.demuxerId=demux;current.source=source;
    if(current.type==STREAM_AUDIO)m_bdAudioReuse=false;else m_bdVideoReuse=false;
    return true;
  }
  void CheckBetterStream(CCurrentStream&,CDemuxStream*);
  Demuxer demuxer;
  Demuxer* m_pDemuxer=&demuxer;
  void SelectVideo(CDemuxStream*,DemuxPacket*);
  void UpdateMenuDomainQueueDepth(bool);
  void DrainStreamsAtBoundary();
  bool HoldBoundaryForVideoStart();
  void HandleStill(int,int*);
  void Retry();
};
constexpr int BD_EVENT_MENU_OVERLAY=-1, BD_EVENT_MENU_OVERLAY_REPOST=-2;
struct VideoPicture {int m_3dSubtitleDepth=7;};
namespace OVERLAY {
struct CRenderer {
  @ELEMENT@
  using OverlayBatch=std::vector<SElement>;
};
}
struct CVideoPlayerVideo {
  double m_iSubtitleDelay=0; bool m_bRenderSubs=true;
  int m_syncState=IDVDStreamPlayer::SYNC_INSYNC;
  OverlayContainer container; OverlayContainer* m_pOverlayContainer=&container;
  OVERLAY::CRenderer::OverlayBatch ProcessOverlays(const VideoPicture*,double);
};
'''

POLL = r'''
namespace PLAYBACK_DIAGNOSTICS { int NowUs(){return 0;} }
struct DrainPoll {
  struct CDVDVideoCodec {
    enum VCReturn {VC_NONE, VC_PICTURE, VC_EOF};
    VCReturn next=VC_NONE;
    VCReturn GetPicture(int*){return next;}
  } codec;
  CDVDVideoCodec* m_pVideoCodec=&codec;
  int m_picture=0;
  @KIND@;
  @DRAIN@;
  SDrain m_drain;
  bool m_retryOutput=false, ready=true;
  bool CanOutputPicture() const {return ready;}
  struct Serial {int load(){return 0;}} m_inputSerial;
  struct CDVDMessageQueue {
    static constexpr int PRIORITY_CONTROLS=3;
    std::chrono::milliseconds Get(int, std::chrono::milliseconds wait, int priority, int) {
      assert(priority==1);return wait;
    }
  } m_messageQueue;
  void Decode(CDVDVideoCodec::VCReturn result){
    codec.next=result;
    @DECODE@
    assert(decoderState==result);
  }
  auto Wait(bool lifecyclePending=false){
    bool diagnostics=false;int pMsg=0,iPriority=1;
    auto timeout=400ms,ret=0ms;
    @WAIT@
    (void)inputStart;(void)inputSerial;
    return ret;
  }
};
'''

TESTS = r'''
int main() {
  for(auto kind:{DrainPoll::DrainKind::INPUT,DrainPoll::DrainKind::STREAM_CHANGE,DrainPoll::DrainKind::STILL}){
    DrainPoll p;p.m_drain.kind=kind;
    assert(p.Wait()==0ms);
    for(int i=0;i<1000;++i){
      p.Decode(DrainPoll::CDVDVideoCodec::VC_NONE);
      assert(p.Wait()==1ms && "pending_decoder_yields_to_controls");
    }
    assert(p.Wait(true)==10ms);
    p.m_retryOutput=true;assert(p.Wait()==10ms);p.m_retryOutput=false;
    p.ready=false;assert(p.Wait()==400ms);p.ready=true;
    p.Decode(DrainPoll::CDVDVideoCodec::VC_PICTURE);assert(p.Wait()==0ms);
    p.Decode(DrainPoll::CDVDVideoCodec::VC_NONE);
    p.m_drain={};p.m_drain.kind=kind;assert(p.Wait()==0ms);
  }
  // Avatar can resume mid-playlist with EL arriving before its base picture.
  for(bool retained:{false,true}) {
    CVideoPlayer p;CDemuxStreamVideo el;DemuxPacket packet{true};
    p.m_CurrentVideo.id=retained?0:-1;p.m_bdVideoReuse=retained;
    p.SelectVideo(&el,&packet);
    assert(p.opens==1 && p.m_CurrentVideo.id==0 && p.m_CurrentVideo.demuxerId==20);
    assert(!p.m_bdVideoReuse && packet.isELPackage && el.uniqueId==1);
    p.SelectVideo(&el,&packet);
    assert(p.opens==1 && p.demuxer.lookups==1);
  }
  for(int invalid=0;invalid<6;++invalid) {
    CVideoPlayer p;CDemuxStreamVideo el;DemuxPacket packet{true};
    p.m_CurrentVideo.id=-1;
    auto& base=p.demuxer.base;
    if(invalid==0)p.demuxer.available=false;
    if(invalid==1)base.disabled=true;
    if(invalid==2)base.type=STREAM_AUDIO;
    if(invalid==3)base.demuxerId=21;
    if(invalid==4)base.source=0;
    if(invalid==5)base.is_dual_track=false;
    p.SelectVideo(&el,&packet);
    assert(p.opens==0 && p.m_CurrentVideo.id==-1);
  }
  { CVideoPlayer p;CDemuxStreamVideo standalone;DemuxPacket packet;
    p.m_CurrentVideo.id=-1;standalone.is_dual_track=false;
    p.SelectVideo(&standalone,&packet);
    assert(p.opens==1 && p.m_CurrentVideo.id==1 && p.demuxer.lookups==0);
  }
  // A retained player must survive unrelated packets and rebind before old-ID validation.
  { CVideoPlayer p; p.m_bdAudioReuse=true; CDemuxStream s;
    p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==0 && p.closes==0 && p.m_bdAudioReuse);
    s.type=STREAM_AUDIO;s.dvdNavId=100;p.m_dvd.iSelectedAudioStream=101;
    p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==0 && p.closes==0 && p.m_bdAudioReuse);
    s.dvdNavId=101;p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==1 && p.closes==0 && p.validChecks==0);
    assert(p.m_CurrentAudio.demuxerId==20 && !p.m_bdAudioReuse);
  }
  // Without a navigator PID the saved/default candidate wins over first packet order.
  { CVideoPlayer p;p.m_bdAudioReuse=true;p.m_SelectionStreams.preferred={{9,20}};
    CDemuxStream s;s.type=STREAM_AUDIO;s.uniqueId=3;
    p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==0 && p.closes==0 && p.m_bdAudioReuse);
    s.uniqueId=9;p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==1 && p.m_CurrentAudio.id==9 && p.closes==0);
  }
  { CVideoPlayer p;p.m_bdVideoReuse=true;CDemuxStream s;
    p.CheckBetterStream(p.m_CurrentVideo,&s);assert(p.opens==1 && p.closes==0);
    assert(p.m_CurrentVideo.demuxerId==20 && !p.m_bdVideoReuse);
  }
  { CVideoPlayer p;p.m_bdAudioReuse=true;p.m_playerOptions.videoOnly=true;
    CDemuxStream s;s.type=STREAM_AUDIO;p.CheckBetterStream(p.m_CurrentAudio,&s);
    assert(p.opens==0 && p.closes==0);
  }
  { CVideoPlayer p;p.m_bdVideoReuse=true;CDemuxStream s;s.disabled=true;
    p.CheckBetterStream(p.m_CurrentVideo,&s);assert(p.opens==0 && p.closes==0);
    s.disabled=false;s.source=0;p.CheckBetterStream(p.m_CurrentVideo,&s);
    assert(p.opens==0 && p.closes==0);
  }
  // No reuse token preserves ordinary invalid-stream close and selection behavior.
  { CVideoPlayer p;CDemuxStream s;p.CheckBetterStream(p.m_CurrentVideo,&s);
    assert(p.closes==1 && p.opens==1 && p.validChecks==1);
  }
  { CVideoPlayer p;p.valid=true;p.better=false;CDemuxStream s;
    p.CheckBetterStream(p.m_CurrentVideo,&s);assert(p.closes==0 && p.opens==0);
  }
  // Ordinary playback never changes queue targets.
  { CVideoPlayer p;p.UpdateMenuDomainQueueDepth(false);
    assert(p.audio.limitWrites==0 && p.video.limitWrites==0);
  }
  { CVideoPlayer p;p.m_pInputStream=std::make_shared<CDVDInputStreamBluray>();
    advanced.m_videoMenuDomainQueueTimeSize=0;p.UpdateMenuDomainQueueDepth(true);
    assert(p.audio.limitWrites==0 && p.video.limitWrites==0);
    advanced.m_videoMenuDomainQueueTimeSize=1;
  }
  // Startup waits for stream sync and adequate queue fill, then clamps only the menu.
  { CVideoPlayer p;auto bd=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=bd;
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
    p.UpdateMenuDomainQueueDepth(true);assert(!p.m_menuDomainLowLatency);
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_INSYNC;
    p.UpdateMenuDomainQueueDepth(false);assert(p.m_menuDomainFillPending && p.video.limit==16);
    p.video.queue=1.2;advance(250ms);p.UpdateMenuDomainQueueDepth(false);
    assert(!p.m_menuDomainFillPending && p.video.limit==1 && p.audio.limit==1);
    assert(p.video.timeBound && p.audio.timeBound); // the menu cap must limit read-ahead
    bd->domain=false;p.UpdateMenuDomainQueueDepth(false);
    assert(!p.m_menuDomainLowLatency && p.video.limit==16 && p.audio.limit==16);
    assert(!p.video.timeBound && !p.audio.timeBound);
  }
  // Leaving the menu domain on a disc restores the disc's own time bound, not data-only.
  { CVideoPlayer p;auto bd=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=bd;
    p.m_inputTimeBound=true;p.video.queue=1.2;p.UpdateMenuDomainQueueDepth(true);
    assert(p.m_menuDomainLowLatency && p.video.limit==1 && p.video.timeBound);
    bd->domain=false;p.UpdateMenuDomainQueueDepth(false);
    assert(!p.m_menuDomainLowLatency && p.video.limit==16 && p.video.timeBound && p.audio.timeBound);
  }
  // Existing read-ahead ramps down; sustained starvation releases until next segment.
  { CVideoPlayer p;p.m_pInputStream=std::make_shared<CDVDInputStreamBluray>();
    p.video.queue=4;p.UpdateMenuDomainQueueDepth(true);assert(p.video.limit==4.5 && p.video.timeBound);
    advance(1000ms);p.UpdateMenuDomainQueueDepth(false);assert(p.video.limit==3.75);
    p.video.queue=0;advance(1000ms);p.UpdateMenuDomainQueueDepth(false);assert(p.video.limit==1);
    advance(250ms);p.UpdateMenuDomainQueueDepth(false);assert(p.m_menuDomainLowLatency);
    advance(500ms);p.UpdateMenuDomainQueueDepth(false);
    assert(!p.m_menuDomainLowLatency && p.video.limit==16 && !p.video.timeBound);
    advance(500ms);p.UpdateMenuDomainQueueDepth(false);assert(!p.m_menuDomainLowLatency);
  }
  // Queue fullness: bytes always count; the time level counts only for a time-bound queue.
  { QueueFullness q;assert(!q.IsFull());
    q.dataLevel=100;assert(q.IsFull());q.m_timeBound=true;assert(q.IsFull());
    q.dataLevel=40;q.timeLevel=100;q.m_timeBound=false;assert(!q.IsFull());
    q.m_timeBound=true;assert(q.IsFull());q.timeLevel=99;assert(!q.IsFull());
  }
  // #184: the exit log must describe the queues at abort, including progress
  // since the last poll. Losing a timestamp must not print the no-PTS sentinel.
  { CVideoPlayer p;p.video.data=p.audio.data=true;
    p.video.queue=11.4;p.audio.queue=12.159;
    p.video.pts=DVD_SEC_TO_TIME(10);p.audio.pts=DVD_NOPTS_VALUE;
    auto start=TestClock::now();
    onSleep=[&] {
      if(TestClock::now()-start==25ms){p.video.pts=DVD_MSEC_TO_TIME(10025);return;}
      p.video.queue=11.35;p.audio.queue=12.109;
      p.video.pts=DVD_NOPTS_VALUE;p.audio.pts=DVD_MSEC_TO_TIME(10100);
      p.m_bAbortRequest=true;
    };
    p.DrainStreamsAtBoundary();onSleep={};
    assert(CLog::drainExit.find("abort 50 11.35 12.109 10000 10025 n/a 10100 ")==0);
  }
  { CVideoPlayer p;p.m_CurrentAudio.id=-1;p.audio.queue=11;p.audio.pts=DVD_SEC_TO_TIME(40);
    p.video.data=true;p.video.queue=1;p.video.pts=DVD_SEC_TO_TIME(5);
    p.DrainStreamsAtBoundary();
    assert(CLog::drainExit.find("stalled 1500 1 0 5000 5000 n/a n/a ")==0);
  }
  // Draining must include decoder, renderer and sink output despite empty input queues.
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=false;p.audio.sink=DVD_MSEC_TO_TIME(200);p.m_renderManager.queued=1;
    auto start=TestClock::now();onSleep=[&] {
      auto elapsed=TestClock::now()-start;
      if(elapsed>=50ms)p.video.eos=true;
      if(elapsed>=150ms)p.audio.sink=0;
      if(elapsed>=200ms)p.m_renderManager.queued=0;
    };
    p.DrainStreamsAtBoundary();onSleep={};
    // The next clip continues in the same decoder: the input does not end
    assert(p.video.drainMessages==1 && !p.video.drainEndsInput && TestClock::now()-start>=275ms);
  }
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=false;auto start=TestClock::now();
    p.DrainStreamsAtBoundary();assert(TestClock::now()-start<=1525ms); // stalled decoder is bounded
  }
  // A decoder that never reports EOF (Amlogic: stale buffer level) is played
  // out once the stream player switches to still-frame output: the drain ends
  // on "quiet", not on the stall timer.
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=false;auto start=TestClock::now();
    onSleep=[&] { if(TestClock::now()-start>=300ms)p.video.stalled=true; };
    p.DrainStreamsAtBoundary();onSleep={};auto elapsed=TestClock::now()-start;
    assert(elapsed>=350ms && elapsed<=450ms); // 100 ms quiet after the last busy check, not 1.5 s
  }
  // Still-frame output doesn't end it while packets or rendered pictures remain, or audio plays.
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=true;p.video.data=true;auto start=TestClock::now();
    onSleep=[&] { if(TestClock::now()-start>=200ms)p.video.data=false; };
    p.DrainStreamsAtBoundary();onSleep={};assert(TestClock::now()-start>=250ms); // not before the blocker cleared (200 ms)
  }
  // Still-frame output re-feeds the last picture, so one stays queued: that doesn't hold the drain.
  { CVideoPlayer p;p.video.eos=true;p.video.stalled=true;p.m_renderManager.queued=1;auto start=TestClock::now();
    p.DrainStreamsAtBoundary();assert(TestClock::now()-start<=150ms);
  }
  // More than the one re-fed picture is real content still to be shown.
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=true;p.m_renderManager.queued=2;auto start=TestClock::now();
    onSleep=[&] { if(TestClock::now()-start>=200ms)p.m_renderManager.queued=1; };
    p.DrainStreamsAtBoundary();onSleep={};assert(TestClock::now()-start>=250ms); // not before the blocker cleared (200 ms)
  }
  // Outside still-frame output a queued picture is real content and holds it.
  { CVideoPlayer p;p.video.eos=true;p.video.stalled=false;p.m_renderManager.queued=1;auto start=TestClock::now();
    onSleep=[&] { if(TestClock::now()-start>=200ms)p.m_renderManager.queued=0; };
    p.DrainStreamsAtBoundary();onSleep={};assert(TestClock::now()-start>=250ms); // not before the blocker cleared (200 ms)
  }
  // Passthrough: the sink delay stays constant (432 ms on an AVR chain). Once audio ran
  // out of packets, the delay held at that point plays out and the drain ends, not at 1.5 s.
  { CVideoPlayer p;p.audio.stalled=true;p.audio.sink=DVD_MSEC_TO_TIME(432);auto start=TestClock::now();
    p.DrainStreamsAtBoundary();auto elapsed=TestClock::now()-start;
    assert(elapsed>=432ms && elapsed<=575ms);
  }
  // The play-out wait starts only when audio runs out, and restarts if data returns.
  { CVideoPlayer p;p.audio.stalled=false;p.audio.sink=DVD_MSEC_TO_TIME(432);p.audio.data=true;auto start=TestClock::now();
    onSleep=[&] { auto t=TestClock::now()-start;
      if(t>=300ms){p.audio.data=false;p.audio.stalled=true;p.audio.pts+=1;} // last packets consumed by 300 ms
      else p.audio.pts+=1; };
    p.DrainStreamsAtBoundary();onSleep={};auto elapsed=TestClock::now()-start;
    assert(elapsed>=732ms && elapsed<=875ms);
  }
  // A display reset pauses the sink with real audio in it: the play-out wait
  // doesn't run through it, it is measured again once the display is back.
  { CVideoPlayer p;p.audio.stalled=true;p.audio.sink=DVD_MSEC_TO_TIME(432);p.m_displayLost=true;
    auto start=TestClock::now();onSleep=[&] { if(TestClock::now()-start>=1000ms)p.m_displayLost=false; };
    p.DrainStreamsAtBoundary();onSleep={};auto elapsed=TestClock::now()-start;
    assert(elapsed>=1432ms && elapsed<=1575ms);
  }
  // Data returning before the wait ran out disarms it; it starts again when audio runs out again.
  { CVideoPlayer p;p.audio.stalled=true;p.audio.sink=DVD_MSEC_TO_TIME(432);auto start=TestClock::now();
    onSleep=[&] { auto t=TestClock::now()-start;
      p.audio.data=(t>=200ms && t<400ms);if(p.audio.data)p.audio.pts+=1; };
    p.DrainStreamsAtBoundary();onSleep={};auto elapsed=TestClock::now()-start;
    assert(elapsed>=832ms && elapsed<=975ms);
  }
  // Out of packets but not yet stalled (the stream player still expects data): the
  // passthrough delay alone doesn't end it; the stall timer bounds it as before.
  { CVideoPlayer p;p.audio.stalled=false;p.audio.sink=DVD_MSEC_TO_TIME(432);auto start=TestClock::now();
    p.DrainStreamsAtBoundary();auto elapsed=TestClock::now()-start;
    assert(elapsed>=1500ms && elapsed<=1525ms);
  }
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=true;p.audio.sink=DVD_MSEC_TO_TIME(200);
    auto start=TestClock::now();onSleep=[&] { if(TestClock::now()-start>=200ms)p.audio.sink=0; };
    p.DrainStreamsAtBoundary();onSleep={};assert(TestClock::now()-start>=250ms); // not before the blocker cleared (200 ms)
  }
  // A display reset pauses the clock on purpose: hold through it, then stall-time normally.
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=false;p.m_displayLost=true;auto start=TestClock::now();
    onSleep=[&] { if(TestClock::now()-start>=3000ms)p.m_displayLost=false; };
    p.DrainStreamsAtBoundary();onSleep={};auto elapsed=TestClock::now()-start;
    assert(elapsed>3000ms && elapsed<=4550ms);
  }
  { CVideoPlayer p;p.video.eos=false;p.video.stalled=false;p.m_displayLost=true;auto start=TestClock::now();
    p.DrainStreamsAtBoundary();auto elapsed=TestClock::now()-start;
    assert(elapsed>=8000ms && elapsed<=8025ms); // a display that never returns is bounded by the ceiling
  }
  { CVideoPlayer p;p.m_messenger.queued={CDVDMsg::GENERAL_GUI_ACTION};auto start=TestClock::now();
    p.DrainStreamsAtBoundary();assert(TestClock::now()==start); // user/control work remains responsive
  }
  // An A/V change note queued during the play-out does not end it.
  { CVideoPlayer p;p.m_messenger.queued={CDVDMsg::PLAYER_AVCHANGE};p.video.eos=false;p.video.stalled=false;
    auto start=TestClock::now();onSleep=[&] { if(TestClock::now()-start>=400ms)p.video.eos=true; };
    p.DrainStreamsAtBoundary();onSleep={};assert(TestClock::now()-start>=400ms);
  }
  // A start note ends it at once: its sender waits in SYNC_WAITSYNC and makes no
  // progress until the player thread handles the note and resyncs it.
  { CVideoPlayer p;p.m_messenger.queued={CDVDMsg::PLAYER_AVCHANGE,CDVDMsg::PLAYER_STARTED};
    p.video.eos=false;p.video.stalled=false;p.video.data=true;auto start=TestClock::now();int passes=0;
    onSleep=[&] { ++passes; }; // no response arrives, so neither stream progresses
    p.DrainStreamsAtBoundary();onSleep={};
    assert(TestClock::now()==start && passes==0 && p.video.drainMessages==1);
  }
  { CVideoPlayer p;p.m_playSpeed=0;p.DrainStreamsAtBoundary();assert(p.video.drainMessages==0);
    p.m_playSpeed=DVD_PLAYSPEED_NORMAL;p.m_bAbortRequest=true;p.DrainStreamsAtBoundary();
    assert(p.video.drainMessages==0);
  }
  { CVideoPlayer p;p.m_CurrentVideo.id=-1;p.m_CurrentAudio.id=-1;
    auto start=TestClock::now();p.DrainStreamsAtBoundary();
    assert(p.video.drainMessages==0 && TestClock::now()==start);
  }
  // A natural boundary waits for the ending video to start, then goes on at once.
  { CVideoPlayer p;auto bd=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=bd;
    bd->naturalBoundary=true;p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
    auto start=TestClock::now();int passes=0;
    while(p.HoldBoundaryForVideoStart()) { // one Process() pass: messages, start-up sync, sleep
      ++passes;auto elapsed=TestClock::now()-start;
      if(elapsed>=300ms)p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
      if(elapsed>=320ms)p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_INSYNC;
      advance(10ms);
    }
    assert(TestClock::now()-start==330ms && passes==33 && !p.m_boundaryStartWait);
  }
  // A video that never starts is bounded at 5 s; the next boundary gets its own 5 s.
  { CVideoPlayer p;auto bd=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=bd;
    bd->naturalBoundary=true;p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
    auto start=TestClock::now();
    while(p.HoldBoundaryForVideoStart())advance(10ms);
    assert(TestClock::now()-start==5000ms && !p.m_boundaryStartWait);
    start=TestClock::now();assert(p.HoldBoundaryForVideoStart());advance(4990ms);
    assert(p.HoldBoundaryForVideoStart());advance(10ms);assert(!p.HoldBoundaryForVideoStart());
  }
  // The wait ends and resets when the boundary goes away, the video stream closes or
  // the drain is switched off; a later boundary starts a fresh 5 s.
  { CVideoPlayer p;auto bd=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=bd;
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
    auto interrupt=[&](const std::function<void()>& cut,const std::function<void()>& restore) {
      bd->naturalBoundary=true;assert(p.HoldBoundaryForVideoStart());advance(4000ms);
      assert(p.HoldBoundaryForVideoStart());cut();
      assert(!p.HoldBoundaryForVideoStart() && !p.m_boundaryStartWait);restore();
      advance(4000ms);assert(p.HoldBoundaryForVideoStart()); // fresh timer, not the old one
      advance(990ms);assert(p.HoldBoundaryForVideoStart());
      bd->naturalBoundary=false;assert(!p.HoldBoundaryForVideoStart());
    };
    interrupt([&] {bd->naturalBoundary=false;},[&] {bd->naturalBoundary=true;});
    interrupt([&] {p.m_CurrentVideo.id=-1;},[&] {p.m_CurrentVideo.id=1;});
    interrupt([&] {advanced.m_videoBdBoundaryDrain=false;},[&] {advanced.m_videoBdBoundaryDrain=true;});
    p.m_pInputStream=std::make_shared<CDVDInputStream>();assert(!p.HoldBoundaryForVideoStart());
  }
  // An animated menu can reach the indefinite wait before its first picture.
  { CVideoPlayer p;auto disc=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=disc;
    p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
    p.m_CurrentVideo.packets=120;disc->terminal=true;p.Retry();
    p.m_CurrentVideo.inited=true;p.Retry();assert(!p.video.drainMessages);
    p.m_CurrentVideo.packets=1;disc->terminal=true;p.Retry();assert(!p.video.drainMessages);
    p.m_CurrentVideo.packets=120;p.m_CurrentVideo.hint.codec=0;
    disc->terminal=true;p.Retry();assert(!p.video.drainMessages);
    p.m_CurrentVideo.hint.codec=AV_CODEC_ID_HEVC;
    p.info.hardware=false;disc->terminal=true;p.Retry();assert(!p.video.drainMessages);
    assert(!p.m_overlayContainer.GetMenuStill());
    p.info.hardware=true;
    disc->terminal=true;p.Retry();p.Retry();
    assert(p.video.drainMessages==1&&p.video.drainEndsInput&&!p.audio.drainMessages);
    assert(p.m_overlayContainer.GetMenuStill());
    p.m_dvd.state=DVDSTATE_STILL;int off=0;p.HandleStill(BD_EVENT_STILL,&off);
    assert(!p.m_overlayContainer.GetMenuStill());
  }
  // A timed still after a generic still initializes once; duplicates cannot extend it.
  { CVideoPlayer p;int on=1,seconds=3,off=0;p.HandleStill(BD_EVENT_STILL,&on);
    assert(p.m_dvd.state==DVDSTATE_STILL && !p.m_bdTimedStill);
    p.m_CurrentVideo.stream=&p;p.video.outputDelay=DVD_MSEC_TO_TIME(250);
    p.HandleStill(BD_EVENT_STILL_TIME,&seconds);auto start=p.m_dvd.iDVDStillStartTime;
    assert(p.m_bdTimedStill && p.m_dvd.iDVDStillTime==3250ms);
    advance(1000ms);p.HandleStill(BD_EVENT_STILL_TIME,&seconds);
    assert(p.m_dvd.iDVDStillStartTime==start && p.m_dvd.iDVDStillTime==3250ms);
    p.HandleStill(BD_EVENT_STILL,&off);assert(!p.m_bdTimedStill && p.m_dvd.state==DVDSTATE_NORMAL);
    seconds=0;p.HandleStill(BD_EVENT_STILL_TIME,&seconds);
    assert(p.m_bdTimedStill && p.m_dvd.iDVDStillTime==0ms);
  }
  // Only a playing feature popup may acquire pause. Duplicates are
  // idempotent and an authored resume must not echo the rate to Java.
  { CVideoPlayer p;auto disc=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=disc;
    int on=1,off=0;
    assert(p.Popup(BD_EVENT_STILL,&on)==1 && !p.m_bdjPopupPaused);
    disc->featurePopup=true;p.m_playSpeed=DVD_PLAYSPEED_PAUSE;
    assert(p.Popup(BD_EVENT_STILL,&on)==1 && p.Popup(BD_EVENT_STILL,&off)==1);
    assert(!p.m_bdjPopupPaused && !p.m_callback.resumed);
    p.m_playSpeed=DVD_PLAYSPEED_NORMAL;p.m_dvd.state=DVDSTATE_STILL;
    assert(p.Popup(BD_EVENT_STILL,&on)==1 && !p.m_bdjPopupPaused);
    p.m_dvd.state=DVDSTATE_NORMAL;
    assert(!p.Popup(BD_EVENT_STILL,&on) && !p.Popup(BD_EVENT_STILL,&on));
    assert(p.m_playSpeed==DVD_PLAYSPEED_PAUSE && p.m_callback.paused==1);
    assert(!p.Popup(BD_EVENT_STILL,&off) && p.m_callback.resumed==1 && !disc->resumed);
    assert(!p.Popup(BD_EVENT_STILL,&on));uint32_t close=0;
    assert(p.Popup(BD_EVENT_MENU,&close)==1 && disc->resumed==1 && !p.m_bdjPopupPaused);
    assert(p.m_playSpeed==DVD_PLAYSPEED_NORMAL && p.m_callback.resumed==2);
  }
  { CVideoPlayer p;auto disc=std::make_shared<CDVDInputStreamBluray>();p.m_pInputStream=disc;
    int zero=0;
    disc->stillMenu=true;assert(!p.RouteMenuInput());
    p.HandleStill(BD_EVENT_STILL_TIME,&zero);assert(p.RouteMenuInput());
    disc->stillMenu=false;assert(!p.RouteMenuInput());
    p.HandleStill(BD_EVENT_STILL,&zero);assert(!p.RouteMenuInput());
    disc->menu=true;assert(p.RouteMenuInput());
    p.m_pInputStream=std::make_shared<CDVDInputStream>();p.m_dvd.state=DVDSTATE_STILL;
    assert(!p.RouteMenuInput());
  }
  // Menu compositions remain visible with subtitles disabled and negative clip timestamps.
  { CVideoPlayerVideo v;v.m_bRenderSubs=false;VideoPicture picture;
    auto group=std::make_shared<CDVDOverlayGroup>();group->SetDiscMenuOverlay(true);
    group->iPTSStartTime=DVD_NOPTS_VALUE;auto image=std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);image->SetDiscMenuOverlay(true);
    group->m_overlays={image};v.container.items={group};auto batch=v.ProcessOverlays(&picture,-500000);
    assert(batch.size()==1 && batch[0].overlay_dvd==image->GetPublishedRenderContent() && batch[0].subtitleDepth==0);
  }
  // Ordinary and forced subtitles still honor visibility and authored intervals.
  { CVideoPlayerVideo v;VideoPicture picture;auto sub=std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);
    sub->iPTSStartTime=100;sub->iPTSStopTime=200;v.container.items={sub};
    assert(v.ProcessOverlays(&picture,99).empty());
    assert(v.ProcessOverlays(&picture,100).size()==1);
    assert(v.ProcessOverlays(&picture,200).empty());
    v.m_bRenderSubs=false;assert(v.ProcessOverlays(&picture,150).empty());
    sub->bForced=true;assert(v.ProcessOverlays(&picture,150).size()==1);
  }
  // HDMV pages flushed at the display set's pts wait for their picture; the
  // composition on screen stays until then.
  { CVideoPlayerVideo v;VideoPicture picture;
    auto page=[](double start){auto g=std::make_shared<CDVDOverlayGroup>();g->bForced=true;g->SetDiscMenuOverlay(true);
      g->iPTSStartTime=start;auto i=std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);i->SetDiscMenuOverlay(true);
      g->m_overlays={i};return std::make_pair(std::shared_ptr<CDVDOverlay>(g),i);};
    // Re-select the very same queued batch without publishing another picture.
    { CVideoPlayerVideo live;
      const auto intro=live.ProcessOverlays(&picture,10);
      live.container.SetMenuStill(true);
      const auto blank=live.ProcessOverlays(&picture,11);
      assert(SelectMenuStill(blank).empty());
      auto [left,li]=page(DVD_NOPTS_VALUE);
      live.container.ProcessAndAddOverlayIfValid(left);
      assert(SelectMenuStill(intro).empty());
      const auto drawn=SelectMenuStill(blank);
      assert(drawn.size()==1 && drawn[0].overlay_dvd==li->GetPublishedRenderContent());
      // A PG image is picture-timed even when packaged alongside the highlight.
      auto pg=std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);
      auto [right,ri]=page(DVD_NOPTS_VALUE);
      std::static_pointer_cast<CDVDOverlayGroup>(right)->m_overlays.push_back(pg);
      live.container.ProcessAndAddOverlayIfValid(right);
      const auto moved=SelectMenuStill(blank);
      assert(moved.size()==1 && moved[0].overlay_dvd==ri->GetPublishedRenderContent());
      assert(moved[0].pts==11 && moved[0].subtitleDepth==0);
      assert(drawn[0].overlay_dvd==li->GetPublishedRenderContent());
      const auto held=live.ProcessOverlays(&picture,12);
      const auto current=SelectMenuStill(held);
      assert(current.size()==2 && current[0].overlay_dvd==pg->GetPublishedRenderContent());
      auto [clear,unused]=page(DVD_NOPTS_VALUE);
      std::static_pointer_cast<CDVDOverlayGroup>(clear)->m_overlays.clear();
      live.container.ProcessAndAddOverlayIfValid(clear);
      // The paused feature already has a submitted picture, with no
      // terminal-still marker. Only its interactive plane may change.
      const auto paused=SelectMenuStill(current,
          std::static_pointer_cast<const CDVDOverlayGroup>(left->GetPublishedRenderContent()));
      assert(paused.size()==2 && paused[0].overlay_dvd==current[0].overlay_dvd);
      assert(paused[1].overlay_dvd==li->GetPublishedRenderContent() && paused[1].pts==12);
      assert(current[1].overlay_dvd==ri->GetPublishedRenderContent());
      const auto hidden=SelectMenuStill(current,
          std::static_pointer_cast<const CDVDOverlayGroup>(clear->GetPublishedRenderContent()));
      assert(hidden.size()==1 && hidden[0].overlay_dvd==current[0].overlay_dvd);
      assert(SelectMenuStill(current)[1].overlay_dvd==ri->GetPublishedRenderContent());
      assert(SelectMenuStill(blank).empty());
      assert(SelectMenuStill(held).size()==1 && SelectMenuStill(held)[0].overlay_dvd==current[0].overlay_dvd);
      live.container.SetMenuStill(false);
      live.container.ProcessAndAddOverlayIfValid(left);
      assert(SelectMenuStill(blank).empty()); // old playlist stays closed
      live.container.SetMenuStill(true);
      const auto retained=live.ProcessOverlays(&picture,20);
      assert(SelectMenuStill(retained)[0].overlay_dvd==li->GetPublishedRenderContent());
      auto [timed,ti]=page(40);
      live.container.ProcessAndAddOverlayIfValid(timed);
      assert(!live.container.GetMenuStill());
      live.container.SetMenuStill(true);
      assert(!live.container.GetMenuStill()); // a page is still pending
      assert(SelectMenuStill(live.ProcessOverlays(&picture,39))[0].overlay_dvd==li->GetPublishedRenderContent());
      assert(SelectMenuStill(live.ProcessOverlays(&picture,40))[0].overlay_dvd==ti->GetPublishedRenderContent());
      assert(SelectMenuStill(retained)[0].overlay_dvd==li->GetPublishedRenderContent());
    }
    auto shown=[&](double pts){auto b=v.ProcessOverlays(&picture,pts);assert(b.size()<=1);
      return b.empty()?std::shared_ptr<const CDVDOverlay>():b[0].overlay_dvd;};
    auto [first,firstImage]=page(DVD_SEC_TO_TIME(600.0));
    v.container.ProcessAndAddOverlayIfValid(first);
    assert(!shown(DVD_SEC_TO_TIME(598.0)));                               // read ahead: nothing yet
    assert(!shown(DVD_SEC_TO_TIME(600.0)-1));
    assert(shown(DVD_SEC_TO_TIME(600.0))==firstImage->GetPublishedRenderContent());
    // Animation frames follow on the same timeline; the earlier frame stays until each is due.
    auto [second,secondImage]=page(DVD_SEC_TO_TIME(600.5));
    auto [third,thirdImage]=page(DVD_SEC_TO_TIME(601.0));
    v.container.ProcessAndAddOverlayIfValid(second);v.container.ProcessAndAddOverlayIfValid(third);
    assert(shown(DVD_SEC_TO_TIME(600.2))==firstImage->GetPublishedRenderContent());
    assert(shown(DVD_SEC_TO_TIME(600.7))==secondImage->GetPublishedRenderContent());
    assert(v.container.items.size()==2);                                   // the first is superseded
    assert(shown(DVD_SEC_TO_TIME(601.0))==thirdImage->GetPublishedRenderContent());
    assert(v.container.items.size()==1);
    // A re-anchored display set due earlier supersedes pending pages once it is due.
    auto [late,lateImage]=page(DVD_SEC_TO_TIME(605.0));
    auto [early,earlyImage]=page(DVD_SEC_TO_TIME(603.0));
    v.container.ProcessAndAddOverlayIfValid(late);v.container.ProcessAndAddOverlayIfValid(early);
    assert(shown(DVD_SEC_TO_TIME(602.0))==thirdImage->GetPublishedRenderContent());
    assert(shown(DVD_SEC_TO_TIME(603.0))==earlyImage->GetPublishedRenderContent());
    assert(v.container.items.size()==1);
    assert(shown(DVD_SEC_TO_TIME(606.0))==earlyImage->GetPublishedRenderContent());
    // User input is untimed and replaces pending pages at once.
    auto [pending,pendingImage]=page(DVD_SEC_TO_TIME(609.0));
    auto [key,keyImage]=page(DVD_NOPTS_VALUE);
    v.container.ProcessAndAddOverlayIfValid(pending);v.container.ProcessAndAddOverlayIfValid(key);
    assert(v.container.items.size()==1);
    assert(shown(DVD_SEC_TO_TIME(607.0))==keyImage->GetPublishedRenderContent());
    // A timed page after an untimed one waits; the untimed one stays until then.
    auto [next,nextImage]=page(DVD_SEC_TO_TIME(608.0));
    v.container.ProcessAndAddOverlayIfValid(next);
    assert(shown(DVD_SEC_TO_TIME(607.5))==keyImage->GetPublishedRenderContent());
    assert(shown(DVD_SEC_TO_TIME(608.0))==nextImage->GetPublishedRenderContent());
    // A start further ahead than read-ahead is not on this clock: shown at once.
    auto [far,farImage]=page(DVD_SEC_TO_TIME(608.0+30.5));
    v.container.ProcessAndAddOverlayIfValid(far);
    assert(shown(DVD_SEC_TO_TIME(608.1))==farImage->GetPublishedRenderContent());
    // A later page cannot remove the one on screen before it is due itself.
    auto [near,nearImage]=page(DVD_SEC_TO_TIME(608.0+30.5));
    v.container.ProcessAndAddOverlayIfValid(near);
    assert(shown(DVD_SEC_TO_TIME(609.0))==farImage->GetPublishedRenderContent());
    // A picture without a timestamp cannot hold a page.
    assert(shown(DVD_NOPTS_VALUE)==nearImage->GetPublishedRenderContent());
    // 16 s of read-ahead still holds.
    auto [ahead,aheadImage]=page(DVD_SEC_TO_TIME(609.0+16.5));
    v.container.ProcessAndAddOverlayIfValid(ahead);
    assert(shown(DVD_SEC_TO_TIME(609.0))==nearImage->GetPublishedRenderContent());
    assert(shown(DVD_SEC_TO_TIME(609.0+16.5))==aheadImage->GetPublishedRenderContent());
    // Pending pages count once toward the subtitle reader's limit.
    auto [p1,p1Image]=page(DVD_SEC_TO_TIME(630.0));auto [p2,p2Image]=page(DVD_SEC_TO_TIME(631.0));
    v.container.ProcessAndAddOverlayIfValid(p1);v.container.ProcessAndAddOverlayIfValid(p2);
    assert(v.container.items.size()==3&&v.container.GetSize()==1);
    assert(shown(DVD_SEC_TO_TIME(631.0))==p2Image->GetPublishedRenderContent());
    // Player delivery: a timed page gets the continuity correction demux packets get
    // (UpdateCorrection subtracts it); a repost takes the start of the newest queued page.
    { MenuDelivery d;d.m_offset_pts=DVD_SEC_TO_TIME(2.0);
      auto [t,tImage]=page(DVD_SEC_TO_TIME(650.0));d.OnDiscNavResult(&t,BD_EVENT_MENU_OVERLAY);
      assert(t->iPTSStartTime==DVD_SEC_TO_TIME(648.0));
      auto [u,uImage]=page(DVD_NOPTS_VALUE);auto [pend,pendImage]=page(DVD_SEC_TO_TIME(660.0));
      d.OnDiscNavResult(&u,BD_EVENT_MENU_OVERLAY);assert(u->iPTSStartTime==DVD_NOPTS_VALUE);
      d.OnDiscNavResult(&pend,BD_EVENT_MENU_OVERLAY);
      auto [rp,rpImage]=page(DVD_NOPTS_VALUE);d.OnDiscNavResult(&rp,BD_EVENT_MENU_OVERLAY_REPOST);
      assert(rp->iPTSStartTime==DVD_SEC_TO_TIME(658.0));                 // pending: keeps its time
      assert(d.m_overlayContainer.GetDueDiscMenu(DVD_SEC_TO_TIME(650.0))==u); // the page on screen stays
      assert(d.m_overlayContainer.GetDueDiscMenu(DVD_SEC_TO_TIME(658.0))==rp);
      auto [rp2,rp2Image]=page(DVD_SEC_TO_TIME(1.0));d.OnDiscNavResult(&rp2,BD_EVENT_MENU_OVERLAY_REPOST);
      assert(rp2->iPTSStartTime==DVD_NOPTS_VALUE);                         // shown: stays shown
      MenuDelivery empty;auto [rp3,rp3Image]=page(DVD_SEC_TO_TIME(1.0));
      empty.OnDiscNavResult(&rp3,BD_EVENT_MENU_OVERLAY_REPOST);assert(rp3->iPTSStartTime==DVD_NOPTS_VALUE);
    }
    // Subtitles keep their own timing next to a held page.
    auto sub=std::make_shared<CDVDOverlay>(DVDOVERLAY_TYPE_IMAGE);sub->bForced=true;
    sub->iPTSStartTime=DVD_SEC_TO_TIME(620.0);sub->iPTSStopTime=DVD_SEC_TO_TIME(630.0);
    v.container.ProcessAndAddOverlayIfValid(sub);
    auto [held,heldImage]=page(DVD_SEC_TO_TIME(625.0));
    v.container.ProcessAndAddOverlayIfValid(held);
    auto b=v.ProcessOverlays(&picture,DVD_SEC_TO_TIME(621.0));
    assert(b.size()==2);                                                   // subtitle + page on screen
    assert(std::none_of(b.begin(),b.end(),[&](const auto& e){return e.overlay_dvd==heldImage->GetPublishedRenderContent();}));
    b=v.ProcessOverlays(&picture,DVD_SEC_TO_TIME(625.0));
    assert(b.size()==2 && std::any_of(b.begin(),b.end(),[&](const auto& e){return e.overlay_dvd==heldImage->GetPublishedRenderContent();}));
  }
}
'''

if __name__ == '__main__':
    main()
