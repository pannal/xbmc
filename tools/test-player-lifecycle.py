#!/usr/bin/env python3
"""Run production queue filtering and player reset/flush continuations under ASan/UBSan.

Extracts whole DVDMessageQueue Put/Get/Flush/End methods, the production decode-loop
lifecycle selection, GENERAL_RESET/FLUSH and VC_FLUSHED/REOPEN/EOF handlers,
Flush and receipt queries, CloseStream's cancellation fragment, and the parent's
pending flush, file replacement, HDR cache reset, startup handlers and clock/resync policy.
Queue metadata, threading/event primitives, demuxers, decoder metadata publication,
renderer and unrelated message handlers are recording stubs.
The single-step executor models decode scheduling, not actual player threads,
full Process or hardware. Parent startup delivery, clock selection and actual
GENERAL_RESYNC generation are exercised with recording clock/player stubs.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def block(source, marker):
    start = source.index(marker)
    begin = source.index('{', start)
    level = 1
    end = begin + 1
    while level:
        level += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def body(source, marker):
    result = block(source, marker)
    return result[result.index('{') + 1:-1]


def speed_helpers(root=ROOT):
    # The production speed classes, so fixtures cannot drift from them. Only the
    # helpers: fixtures keep their own DVD_PLAYSPEED_* and timing constants.
    timing = (root / 'xbmc/cores/VideoPlayer/Interface/TimingConstants.h').read_text()
    return '\n'.join(block(timing, 'constexpr bool ' + name + '(') for name in (
        'DVD_IsTempoSpeed', 'DVD_IsNormalSpeed', 'DVD_IsFastForward'))


PREFIX = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <utility>
#include <string>
#include <vector>
std::vector<bool> subtitleInvalidations;
void aml_subtitle_active_area_invalidate(bool preserve, bool restart) { assert(restart); subtitleInvalidations.push_back(preserve); }
std::vector<std::shared_ptr<const void>> startupCompletions;
void aml_subtitle_active_area_startup_complete(const std::shared_ptr<const void>& source) {startupCompletions.push_back(source);}
std::shared_ptr<const void> aml_subtitle_active_area_source(){static auto source=std::make_shared<int>(0);return source;}
@RECOVERY_HEADER@
using namespace std::chrono_literals;
using CCriticalSection = std::mutex;
constexpr int LOGFATAL=0, LOGWARNING=1, LOGDEBUG=2, LOGERROR=3, LOGAUDIO=4, LOGVIDEO=5, LOGINFO=6;
constexpr double DVD_NOPTS_VALUE=-1;
constexpr int DVD_PLAYSPEED_NORMAL=1000, DVD_PLAYSPEED_PAUSE=0;
@SPEED_HELPERS@
constexpr int SYNCSOURCE_AUDIO=1,SYNCSOURCE_VIDEO=2,CACHESTATE_FLUSH=3,CACHESTATE_DONE=4,CACHESTATE_INIT=5;
constexpr int VideoPlayer_AUDIO=1, VideoPlayer_VIDEO=2, TMSG_SWITCHTOFULLSCREEN=3;
constexpr double DVD_TIME_BASE=1000000;
constexpr double DVD_TIME_TO_MSEC(double pts) {return pts/1000;}
constexpr double DVD_SEC_TO_TIME(double value) { return value*DVD_TIME_BASE; }
constexpr double DVD_MSEC_TO_TIME(double value) { return value*1000; }
struct CLog { template<class... T> static void Log(T&&...) {} };
@STARTUP_HELPERS@
namespace AEStartupPrime { constexpr bool IsPrimeCodec(int) { return false; } } // Setting off.
// The fixture's inputs have no menus (see the IMenus substitution in harness()).
struct FixtureNoMenus { bool IsTimeSearchAllowed() const { return true; } };
FixtureNoMenus* fixtureMenus=nullptr;
namespace PLAYBACK_DIAGNOSTICS { inline int64_t NowUs() { return 0; } }
struct Event { void Set() {} void Reset() {} bool Wait(std::chrono::milliseconds) { return false; } };
struct CDVDMsg {
  enum Message { DEMUXER_PACKET, GENERAL_RESYNC, GENERAL_PAUSE, GENERAL_RESET,
    GENERAL_FLUSH, GENERAL_SYNCHRONIZE, GENERAL_STREAMCHANGE, VIDEO_DRAIN, VIDEO_RESYNC_NO_PTS,
    PLAYER_STARTED, PLAYER_REQUEST_STATE, PLAYER_REPORT_STATE,
    PLAYER_ABORT, PLAYER_SEEK, PLAYER_VIDEO_RECOVERY, PLAYER_VIDEO_RECOVERY_SEEK, GENERAL_EOF, NONE };
  explicit CDVDMsg(Message type): type(type) {}
  virtual ~CDVDMsg()=default;
  bool IsType(Message candidate) const { return type==candidate; }
  Message type;
};
template<class T> struct CDVDMsgType : CDVDMsg {
  CDVDMsgType(Message type, T value): CDVDMsg(type), m_value(value) {}
  T m_value;
};
using CDVDMsgBool=CDVDMsgType<bool>;
using CDVDMsgDouble=CDVDMsgType<double>;
@TIME_SEEK_MESSAGE@
struct CDVDMsgGeneralSynchronize : CDVDMsg {
  CDVDMsgGeneralSynchronize(std::chrono::milliseconds,int):CDVDMsg(GENERAL_SYNCHRONIZE) {}
  bool Wait(std::chrono::milliseconds duration,int) { assert(duration==0ms); ++waits; return ready; }
  bool ready=true; // Models either both arrivals or the existing media timeout.
  static inline int waits=0;
};
@FLUSH_RECEIPT@
@STREAM_FLUSH_MESSAGE@
@FLUSH_MESSAGE@
@RECOVERY_MESSAGE@
struct DemuxPacket { int iSize=7; };
struct CDVDMsgDemuxerPacket : CDVDMsg {
  explicit CDVDMsgDemuxerPacket(int id): CDVDMsg(DEMUXER_PACKET), id(id) {}
  DemuxPacket* GetPacket() { return &packet; }
  DemuxPacket packet; int id;
};
struct DVDMessageListItem {
  DVDMessageListItem(std::shared_ptr<CDVDMsg> message, int priority): message(std::move(message)), priority(priority) {}
  std::shared_ptr<CDVDMsg> message; int priority;
};
enum MsgQueueReturnCode { MSGQ_OK=1, MSGQ_TIMEOUT=0, MSGQ_ABORT=-1,
  MSGQ_NOT_INITIALIZED=-2, MSGQ_INVALID_MSG=-3 };
struct CDVDMessageQueue {
  static constexpr int PRIORITY_CONTROLS = 3;
  MsgQueueReturnCode Put(const std::shared_ptr<CDVDMsg>& msg, int priority=0) { return Put(msg,priority,true); }
  MsgQueueReturnCode PutBack(const std::shared_ptr<CDVDMsg>& msg, int priority=0) { return Put(msg,priority,false); }
  MsgQueueReturnCode Put(const std::shared_ptr<CDVDMsg>&, int, bool);
  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>&, std::chrono::milliseconds, int&, int=0);
  void UpdateTimeBack() { ++updates; }
  void UpdateTimeFront() { ++updates; }
  bool IsInited() const { return m_bInitialized; }
  unsigned GetPacketCount(CDVDMsg::Message);
  unsigned GetPacketCount(CDVDMsg::Message, const void*);
  @USER_TIME_SEEK_COUNT@
  int GetDataSize() const { return m_iDataSize; }
  bool IsFull() const { return full; } bool full=true;
  void Flush(CDVDMsg::Message type=CDVDMsg::DEMUXER_PACKET);
  void FlushLocked(CDVDMsg::Message, std::list<DVDMessageListItem>&);
  void End();
  bool m_bInitialized=true, m_bAbortRequest=false, m_drain=false;
  mutable CCriticalSection m_section; Event m_hEvent; std::string m_owner="fixture";
  std::list<DVDMessageListItem> m_messages,m_prioMessages;
  int m_iDataSize=0, updates=0; double m_TimeBack=0,m_TimeFront=0;
};
@PUT@
@GET@
@QUEUE_FLUSH@
@QUEUE_FLUSH_LOCKED@
@QUEUE_END@
@PACKET_COUNT@
struct CVideoPlayerAudio {
  CDVDMessageQueue m_messageQueue;
  bool m_eofPending=true;
  uint64_t m_syncRequest=40;
  struct Sink { int aborts=0; void AbortAddPackets() { ++aborts; } } m_audioSink;
  void Flush(bool sync, bool isSeek);
  @AUDIO_FLUSH_MESSAGES@
};
@AUDIO_FLUSH@
struct CDVDVideoCodec { enum VCReturn { VC_FLUSHED, VC_FLUSHED_TIMEOUT, VC_REOPEN, VC_EOF }; };
struct FakeCodec {
  bool pending=false, ready=false, failed=false, asynchronous=true; int resets=0, aborts=0, reopens=0;
  double prerollTarget=DVD_NOPTS_VALUE;
  void SetPrerollTarget(double target) { prerollTarget=target; }
  void Reset() { ++resets; pending=asynchronous; ready=!asynchronous; }
  void Reopen() { ++reopens; pending=true; ready=false; }
  void Abort() { ++aborts; }
  bool LifecycleFailed() const { return failed; }
  bool LifecyclePending() const { return pending; }
  bool ContinueLifecycle() { if (pending && ready) pending=false; return !pending; }
};
struct VideoBuffer { int releases=0; void Release() { ++releases; } };
struct Stats { int resets=0; void Reset() { ++resets; } void Flush() { ++resets; } };
struct Renderer { int discards=0, hides=0; void DiscardBuffer() { ++discards; } void ShowVideo(bool show) { if(!show) ++hides; } };
struct IDVDStreamPlayer { enum ESyncState { SYNC_STARTING, SYNC_WAITSYNC, SYNC_INSYNC }; };
@START_MSG@
@STATE_MSG@
struct CVideoPlayerVideo {
  struct Diagnostics {
    struct Counter { void Add(int64_t) {} } lifecycle, input;
    uint64_t modes=0, messagesTimedOut=0, inputEmpty=0;
  } m_diagnostics;
  bool m_waitForDiscPts=false;
  void LogSyncTransition(const char*, double) {}
  std::atomic<uint64_t> m_syncRequest{0}; uint64_t m_syncEpoch=0;
  uint64_t GetSyncEpoch() const { return m_syncRequest.load(); }
  std::shared_ptr<CVideoFlushRequest> GetFlushRequest() const { return std::atomic_load(&m_flushRequest); }
  void SetRecoveryGeneration(uint64_t generation) { m_nextRecoveryGeneration.store(generation); }
  bool IsInited() const { return m_messageQueue.IsInited(); }
  bool AcceptsData() const { return accepts; } bool IsStalled() const { return m_stalled; }
  int GetLevel() const { return level; } bool accepts=true; int level=20;
  void Flush(bool sync);
  bool Recover(CDVDVideoCodec::VCReturn decoderState) {
    [[maybe_unused]] double frametime=DVD_TIME_BASE/m_fFrameRate;
    if (decoderState == CDVDVideoCodec::VC_FLUSHED || decoderState == CDVDVideoCodec::VC_FLUSHED_TIMEOUT) { @VC_FLUSHED@ }
    if (decoderState == CDVDVideoCodec::VC_REOPEN) { @VC_REOPEN@ }
    if (decoderState == CDVDVideoCodec::VC_EOF) {
      struct { std::shared_ptr<const void> subtitleProbeSource; } m_hints;
      struct { void Drain() {} } m_mpeg2Cadence;
      const auto DVD_MSEC_TO_TIME = [](double value) { return value*1000; };
      @VC_EOF@
    }
    return false;
  }
  bool IsFlushPending() const { @IS_PENDING@ }
  bool FlushFailed() const { @FLUSH_FAILED@ }
  void RetireSession() { @RETIRE_SESSION@ }
  std::atomic<uint64_t> m_inputSerial{1}, m_exhaustedSerial{0};
  @INPUT_EXHAUSTED@
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg,int priority=0) { @SEND_VIDEO@ }
  void FlushMessages() { m_messageQueue.Flush(); }
  void ResetFrameRateCalc() { ++frameRateResets; }
  // This fixture models non-MPEG playback; cadence has its own regression suite.
  void ResetMPEG2Cadence() {}
  void Step() {
    [[maybe_unused]] int vfmtCheckCount=0;
    [[maybe_unused]] double pts=17;
    [[maybe_unused]] double frametime=DVD_TIME_BASE/m_fFrameRate;
    for(int once=0; once<1; ++once) {
      int iPriority=0; auto timeout=0ms; bool onlyPrioMsgs=false;
      const bool diagnostics=false; // Normal logging: lifecycle policy remains exercised.
      @PRIORITY@
      @SELECTION@
      (void)onlyPrioMsgs;
      if(ret==MSGQ_ABORT) { aborted=true; return; }
      if(ret!=MSGQ_OK) return;
      if(beforeDispatch)beforeDispatch();
      if(pMsg->IsType(CDVDMsg::GENERAL_RESET)) { @RESET@ }
      else if(pMsg->IsType(CDVDMsg::GENERAL_FLUSH)) { @FLUSH_HANDLER@ }
      else if(pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE)) { @REQUEST_STATE@ }
      @RESYNC_HANDLER@
      else if(pMsg->IsType(CDVDMsg::GENERAL_PAUSE)) ++pauses;
      else if(pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE)) ++synchronizes;
      else if(pMsg->IsType(CDVDMsg::DEMUXER_PACKET)) {
        @PAUSE_ADMISSION@
        delivered.push_back(std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->id);
      }
    }
  }
  CDecoderFlushRecovery m_decoderFlushRecovery;
  CVideoRecoveryGeneration m_recoveryGeneration;
  std::atomic<uint64_t> m_nextRecoveryGeneration{0};
  std::optional<uint64_t> m_pendingNoOutputRecovery;
  uint64_t m_pendingNoOutputEpoch=0; bool m_bStop=false;
  int m_speed=DVD_PLAYSPEED_NORMAL; bool m_paused=false;
  struct {float GetNewSpeed() const {return speed;} float speed=1;bool advance=false;bool IsFrameAdvance() const{return advance;}
          bool IsVideoHwDecoder() const {return true;}} m_processInfo;
  std::function<void()> beforeDispatch;
  void SendMessageBack(const std::shared_ptr<CDVDMsg>& pMsg,int priority=0){@SEND_BACK@}
  void PublishNoOutputRecovery();
  std::shared_ptr<FakeCodec> m_pVideoCodec=std::make_shared<FakeCodec>();
  Renderer m_renderManager; CDVDMessageQueue m_messageQueue,m_messageParent;
  std::shared_ptr<CDVDMsg> m_pendingResetMessage;
  // The drain steps have their own suite; a flush or a reset only ends the drain here.
  enum class DrainKind {NONE,STILL,INPUT,STREAM_CHANGE};
  struct {DrainKind kind=DrainKind::NONE;bool decoderPending=false;} m_drain; std::atomic_bool m_draining{false};
  void AbortDrain() { m_drain={}; m_draining=false; }
  bool CanOutputPicture() const {@CAN_OUTPUT@}
  bool m_pendingRecoveryDiscard=false,m_isEOS=false,m_inputEnded=false,m_rewindStalled=true,m_stalled=false,m_bAbortOutput=false;
  bool aborted=false; IDVDStreamPlayer::ESyncState m_syncState=IDVDStreamPlayer::SYNC_INSYNC;
  std::optional<double> m_retryOutput;
  struct { VideoBuffer* videoBuffer=nullptr; } m_picture;
  std::list<DVDMessageListItem> m_packets; Stats m_droppingStats,m_ptsTracker;
  std::shared_ptr<CVideoFlushRequest> m_flushRequest;
  int frameRateResets=0,resyncs=0,pauses=0,synchronizes=0;
  double m_fFrameRate=25.0;
  std::vector<int> delivered;
};
@FLUSH@
@PUBLISH_RECOVERY@
struct Settings {
  bool GetBool(int) const {return false;} int GetInt(int) const {return algorithm;}
  Settings* GetSettings() {return this;} int algorithm=0;
};
struct CSettings { enum {SETTING_COREELEC_RESET_PTS_ON_SEEK,SETTING_COREELEC_AMLOGIC_DV_AUDIO_SEAMLESSBRANCH,SETTING_COREELEC_AUDIO_STARTUP_PRIME}; };
struct AVDOVIDecoderConfigurationRecord { uint8_t dv_profile=0; };
@HDR_TYPES@
struct CDataCacheCore {
  struct VideoActivePicture {};
  enum AVColorSpace { AVCOL_SPC_UNSPECIFIED };
  enum AVColorRange { AVCOL_RANGE_UNSPECIFIED };
  enum AVColorPrimaries { AVCOL_PRI_UNSPECIFIED };
  enum AVColorTransferCharacteristic { AVCOL_TRC_UNSPECIFIED };
  CCriticalSection m_videoPlayerSection;
  @VIDEO_INFO@ m_playerVideoInfo{};
  void ResetVideoHdrMetadata();
};
@HDR_RESET@
struct CServiceBroker {
  static CDataCacheCore& GetDataCacheCore() {static CDataCacheCore cache; return cache;}
  static Settings* GetSettingsComponent() {static Settings settings; return &settings;}
  static CServiceBroker* GetAppMessenger() {static CServiceBroker messenger; return &messenger;}
  void PostMsg(int) {}
};
struct CRenderLifecycle {
  enum class Status {PENDING,EXECUTING,COMPLETED,CANCELLED};
  struct Request {std::atomic<Status> status{Status::PENDING};};
};
struct CCurrentStream {
  enum {AV_SYNC_NONE,AV_SYNC_CONT,AV_SYNC_FORCE};
  int id=0,syncState=IDVDStreamPlayer::SYNC_STARTING,avsync=AV_SYNC_FORCE;
  bool replaying=false;
  void ResetReplayHistory() { replaying=false; }
  bool inited=false; unsigned packets=0;
  struct {std::shared_ptr<const void> subtitleProbeSource; int codec=0;} hint;
  double dts=0,startpts=0,lastdts=0,starttime=DVD_NOPTS_VALUE,cachetime=0,cachetotal=0;
};
struct IPlayerCallback { int starts=0; void OnAVStarted(int) {++starts;} };
using CFileItem=int;
struct Parent {
  static constexpr int DVDSTREAM_TYPE_BLURAY=1;
  explicit Parent(CVideoPlayerVideo& video):m_VideoPlayerVideo(&video) {}
  struct Audio {
    uint64_t epoch=0; bool accepts=true; int level=20;
    std::vector<std::shared_ptr<CDVDMsg>> sent;
    void SendMessage(const std::shared_ptr<CDVDMsg>& msg,int) {sent.push_back(msg);}
    bool seek=false;
    void Flush(bool sync, bool isSeek) {++epoch; seek=sync && isSeek;}
    uint64_t GetSyncEpoch() const {return epoch;}
    bool AcceptsData() const {return accepts;} int GetLevel() const {return level;}
    int startupArms=0;
    double GetFirstSourcePts() const {return DVD_NOPTS_VALUE;}
    bool ArmStartupSync(bool=false) {++startupArms; return false;}
  } audio;
  struct Other {int flushes=0; void Flush() {++flushes;} } otherPlayer;
  Other *m_VideoPlayerSubtitle=&otherPlayer,*m_VideoPlayerTeletext=&otherPlayer,
        *m_VideoPlayerRadioRDS=&otherPlayer,*m_VideoPlayerAudioID3=&otherPlayer;
  struct ProcessInfo { double MinTempoPlatform() const { return 0.5; } double MaxTempoPlatform() const { return 1.5; } } info;
  CCurrentStream m_CurrentAudio,m_CurrentVideo,m_CurrentSubtitle,m_CurrentTeletext,m_CurrentRadioRDS,m_CurrentAudioID3;
  Audio* m_VideoPlayerAudio=&audio;
  ProcessInfo* m_processInfo=&info;
  struct Input {bool realtime=false,bluray=false; bool IsRealtime() const {return realtime;} bool IsStreamType(int) const {return bluray;} } input;
  Input* m_pInputStream=&input;
  struct Demux {int speed=0; void SetSpeed(int v) {speed=v;} } demux;
  Demux* m_pDemuxer=&demux; bool m_pSubtitleDemuxer=false;
  struct Speed {int resets=0; void Reset(double) {++resets;} } m_SpeedState;
  struct Clock {
    double value=0; int anchors=0,startupHoldCancels=0; bool paused=false;
    double GetClock() const {return value;}
    void Discontinuity(double v) {value=v;++anchors;}
    void CancelStartupHold() {++startupHoldCancels;}
    void Pause(bool pause) {paused=pause;}
    bool presentationHeld=false; // the startup prime setting is off in this fixture
    void HoldStartupPresentation(double) {presentationHeld=true;}
    void ReleaseStartupPresentation() {presentationHeld=false;}
    bool IsStartupPresentationHeld() const {return presentationHeld;}
  } m_clock;
  struct Timer {void Set(std::chrono::milliseconds) {} } m_syncTimer;
  int m_playlistAnchor=-1;
  struct {bool streamsReady=false; double time_offset=0;} m_State;
  struct {bool fullscreen=false;} m_playerOptions;
  IPlayerCallback m_callback; int m_item=0;
  struct Events {void Submit(std::function<void()> call) {call();} } events;
  Events* m_outboundEvents=&events;
  bool m_avStartedPending=false;
  void NotifyAVStarted() {
    m_avStartedPending=false;
    IPlayerCallback* cb=&m_callback; CFileItem fileItem=m_item;
    m_outboundEvents->Submit([=]() {cb->OnAVStarted(fileItem);});
  }
  CVideoRecoveryGate m_videoRecoveryGate;
  uint64_t m_videoRecoveryGeneration=10;
  double m_videoRecoveryStartPts=DVD_NOPTS_VALUE,m_videoRecoveryStartTime=DVD_NOPTS_VALUE;
  bool m_videoRecoveryEndOfStream=false,m_videoRecoverySameStream=false;
  double m_offset_pts=0,m_videoPrerollTarget=DVD_NOPTS_VALUE;
  std::chrono::steady_clock::time_point m_syncStartPtsWait{};
  int m_playSpeed=DVD_PLAYSPEED_NORMAL, cacheChanges=0,m_demuxerSpeed=0,updates=0,replacements=0;
  void SetCaching(int value) {assert(value==CACHESTATE_FLUSH || value==CACHESTATE_DONE); ++cacheChanges;}
  void UpdatePlayState(int) {++updates;}
  std::function<void()> onPrepare;
  void Prepare() {++replacements; if(onPrepare) onPrepare();}
  // Other suites extend the raw input and demux stand-ins above. Only the
  // replacement path needs owning pointers for the old file's teardown.
  struct Replacement {
    explicit Replacement(Parent& owner) : parent(owner) {}
    Parent& parent;
    std::shared_ptr<int> m_pInputStream=std::make_shared<int>();
    std::unique_ptr<int> m_pDemuxer, m_pSubtitleDemuxer, m_pCCDemuxer;
    std::vector<int> m_subtitleDemuxerMap;
    void ClearSubtitleSeekCache() {}
    enum { STREAM_NONE, STREAM_SOURCE_NONE };
    struct { void Clear(int,int) {} } m_SelectionStreams;
    struct { bool cleared=false; void Clear() {cleared=true;} } m_overlayContainer;
    void Prepare() {assert(m_overlayContainer.cleared);parent.Prepare();}
    // Startup state belongs to the replacing player, not this teardown helper.
    bool& m_startupSyncPending=parent.m_startupSyncPending;
    void ResetStartupWindow(const void*) {resetStartupWindow(&parent);}
    void CompleteFileReplacement() { @REPLACE_FILE@ }
  };
  void CompleteFileReplacement() {Replacement(*this).CompleteFileReplacement();}
  bool m_startupSyncPending=false;
  bool IsPassthrough() const {return false;} bool CanSeek() const {return true;}
  bool IsInMenuInternal() const {return false;}
  @PENDING_FIELDS@
  struct { void Suspend() {} } m_vs10Action;
  void FlushBuffers(double pts, bool accurate, bool sync, std::function<void()> complete={},bool preserveSubtitleGeometry=false);
  void CancelParentLifecycle(); bool ContinueParentLifecycle(); void SynchronizeStreams(bool);
  void ClearSeekTarget() {}
  std::shared_ptr<CDVDMsg> m_pendingSeek;
  bool m_activeAreaVideoReady=false;
  bool WaitForActiveAreaDetection(){return false;}
  void HandleMessages() {
    std::shared_ptr<CDVDMsg> pMsg; int priority=0;
    while(queue.Get(pMsg,0ms,priority,ParentLifecyclePending() ? 2 : 0)==MSGQ_OK) {
      priority=0;
      if(pMsg->IsType(CDVDMsg::PLAYER_STARTED)) { @START_HANDLER@ }
      else if(pMsg->IsType(CDVDMsg::PLAYER_REPORT_STATE)) { @STATE_HANDLER@ }
      else if(pMsg->IsType(CDVDMsg::PLAYER_ABORT)) m_bAbortRequest=true;
      else ++other;
    }
  }
  CVideoPlayerVideo* m_VideoPlayerVideo;
  CDVDMessageQueue queue;
  bool m_bAbortRequest=false,m_bStop=false;
  int other=0;
};
@PARENT_METHODS@
'''

TESTS = r'''
static std::shared_ptr<CDVDMsg> message(CDVDMsg::Message kind) { return std::make_shared<CDVDMsg>(kind); }
static int receive(CDVDMessageQueue& queue,int mode,int wanted=0) {
  std::shared_ptr<CDVDMsg> msg; int priority=wanted;
  int result=queue.Get(msg,0ms,priority,mode);
  return result==MSGQ_OK ? 100+msg->type : result;
}
static void queues() {
  CDVDMessageQueue q;
  q.Put(std::make_shared<CDVDMsgDemuxerPacket>(1),10);
  q.Put(std::make_shared<CDVDMsgDemuxerPacket>(2),10);
  q.Put(message(CDVDMsg::GENERAL_SYNCHRONIZE),1);
  q.Put(message(CDVDMsg::GENERAL_RESYNC),1);
  q.Put(message(CDVDMsg::GENERAL_PAUSE),1);
  assert(receive(q,1)==100+CDVDMsg::GENERAL_RESYNC);
  assert(receive(q,1)==100+CDVDMsg::GENERAL_PAUSE);
  assert(receive(q,1)==MSGQ_TIMEOUT);
  for(int id:{1,2}) {
    std::shared_ptr<CDVDMsg> msg; int priority=0;
    assert(q.Get(msg,0ms,priority)==MSGQ_OK);
    assert(priority==10 && std::static_pointer_cast<CDVDMsgDemuxerPacket>(msg)->id==id);
  }
  assert(receive(q,0)==100+CDVDMsg::GENERAL_SYNCHRONIZE);
  q.Put(std::make_shared<CDVDMsgDemuxerPacket>(3));
  assert(q.m_iDataSize==7);
  assert(receive(q,1)==MSGQ_TIMEOUT && q.m_iDataSize==7);
  assert(receive(q,0)==100+CDVDMsg::DEMUXER_PACKET && q.m_iDataSize==0);
  q.Put(message(CDVDMsg::GENERAL_RESYNC));
  q.m_bAbortRequest=true;
  assert(receive(q,1)==MSGQ_ABORT && q.m_messages.size()==1);
  q.m_bAbortRequest=false; q.m_bInitialized=false;
  assert(receive(q,1)==MSGQ_NOT_INITIALIZED);

  CDVDMessageQueue control;
  control.Put(std::make_shared<CDVDMsgDemuxerPacket>(4),10);
  control.Put(message(CDVDMsg::GENERAL_PAUSE));
  assert(receive(control,1,1)==100+CDVDMsg::GENERAL_PAUSE);
  assert(receive(control,1,1)==MSGQ_TIMEOUT);
  assert(receive(control,0)==100+CDVDMsg::DEMUXER_PACKET);

  CDVDMessageQueue parent;
  parent.Put(message(CDVDMsg::PLAYER_SEEK),1);
  parent.Put(message(CDVDMsg::PLAYER_STARTED));
  parent.Put(message(CDVDMsg::PLAYER_ABORT));
  assert(receive(parent,2)==100+CDVDMsg::PLAYER_STARTED);
  assert(receive(parent,2)==100+CDVDMsg::PLAYER_ABORT);
  assert(receive(parent,2)==MSGQ_TIMEOUT);
  assert(receive(parent,0)==100+CDVDMsg::PLAYER_SEEK);
}
static void audio_seek_eof() {
  for (bool sync : {false, true}) for (bool seek : {false, true}) {
    CVideoPlayerAudio audio;
    auto& q=audio.m_messageQueue;
    q.Put(std::make_shared<CDVDMsgDemuxerPacket>(1));
    q.Put(message(CDVDMsg::GENERAL_EOF));
    audio.Flush(sync,seek);
    assert(!audio.m_eofPending && audio.m_audioSink.aborts==1);
    std::shared_ptr<CDVDMsg> msg; int priority=0;
    assert(q.Get(msg,0ms,priority)==MSGQ_OK);
    auto flush=std::dynamic_pointer_cast<CDVDMsgStreamFlush>(msg);
    assert(flush && flush->epoch==41 && flush->m_value==sync && flush->isSeek==seek);
    assert(receive(q,0)==MSGQ_TIMEOUT);
    q.Put(std::make_shared<CDVDMsgDemuxerPacket>(2));
    q.Put(message(CDVDMsg::GENERAL_EOF));
    assert(receive(q,0)==100+CDVDMsg::DEMUXER_PACKET);
    assert(receive(q,0)==100+CDVDMsg::GENERAL_EOF);
    q.Put(message(CDVDMsg::GENERAL_EOF));
    q.Put(std::make_shared<CDVDMsgDemuxerPacket>(3));
    audio.m_eofPending=true;
    audio.FlushMessages();
    assert(!audio.m_eofPending && receive(q,0)==MSGQ_TIMEOUT);
  }
}
static void continuation() {
  CVideoPlayerVideo video; VideoBuffer buffer;
  video.m_picture.videoBuffer=&buffer;
  video.m_retryOutput=41708;
  video.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(6),10);
  video.SendMessage(message(CDVDMsg::PLAYER_REQUEST_STATE),1);
  video.Step(); video.Step();
  assert(video.m_retryOutput && video.delivered.empty());
  video.m_packets.emplace_back(std::make_shared<CDVDMsgDemuxerPacket>(1),0);
  video.m_packets.emplace_back(std::make_shared<CDVDMsgDemuxerPacket>(2),0);
  video.Flush(true);
  assert(video.IsFlushPending() && video.m_pVideoCodec->aborts==1);
  video.Step();
  assert(!video.m_retryOutput && video.m_pendingResetMessage && video.m_pVideoCodec->resets==1);
  assert(video.IsFlushPending() && buffer.releases==0 && video.m_packets.size()==2);
  assert(video.m_renderManager.discards==0 && video.frameRateResets==0);
  video.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(7),10);
  video.SendMessage(std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC,0.),1);
  video.SendMessage(message(CDVDMsg::GENERAL_PAUSE),1);
  video.SendMessage(message(CDVDMsg::GENERAL_SYNCHRONIZE),1);
  video.Step(); video.Step(); video.Step();
  assert(video.resyncs==1 && video.pauses==1 && video.synchronizes==0);
  assert(video.IsFlushPending() && video.delivered.empty());
  // A timeout/general A/V event has no authority to complete this request.
  for(int i=0;i<5;++i) video.Step();
  assert(video.IsFlushPending() && video.m_pVideoCodec->resets==1);
  video.m_pVideoCodec->ready=true;
  video.Step();
  assert(!video.IsFlushPending() && !video.m_pendingResetMessage);
  assert(video.m_pVideoCodec->resets==1 && buffer.releases==1);
  assert(video.m_packets.empty() && video.m_renderManager.discards==1);
  assert(video.m_syncState==IDVDStreamPlayer::SYNC_STARTING && video.m_renderManager.hides==1);
  video.Step(); assert(video.synchronizes==1);

  // A later request cannot inherit an earlier completion.
  auto oldReceipt=video.m_flushRequest;
  video.Flush(false); video.Step();
  assert(video.IsFlushPending() && video.m_flushRequest!=oldReceipt);
  assert(oldReceipt->state==CVideoFlushRequest::State::COMPLETED);
  video.Step(); assert(video.IsFlushPending());
  video.m_pVideoCodec->ready=true; video.Step();
  assert(!video.IsFlushPending() && video.m_pVideoCodec->resets==2);
  assert(video.m_renderManager.hides==1); // original sync=false preserved

  CVideoPlayerVideo reset;
  reset.SendMessage(message(CDVDMsg::GENERAL_RESET),0);
  reset.Step(); assert(reset.m_pendingResetMessage && reset.m_pVideoCodec->resets==1);
  reset.m_pVideoCodec->ready=true; reset.Step();
  assert(!reset.m_pendingResetMessage && reset.m_pVideoCodec->resets==1);
  assert(reset.m_syncState==IDVDStreamPlayer::SYNC_STARTING);

  for(auto state:{CDVDVideoCodec::VC_FLUSHED,CDVDVideoCodec::VC_REOPEN}) {
    CVideoPlayerVideo recovery;
    recovery.m_packets.emplace_back(std::make_shared<CDVDMsgDemuxerPacket>(1),0);
    recovery.m_packets.emplace_back(std::make_shared<CDVDMsgDemuxerPacket>(2),0);
    assert(!recovery.Recover(state));
    assert(recovery.m_packets.empty() && recovery.m_pendingRecoveryDiscard);
    assert(recovery.m_pVideoCodec->resets+recovery.m_pVideoCodec->reopens==1);
    recovery.Step(); assert(recovery.delivered.empty() && recovery.m_renderManager.discards==0);
    recovery.m_pVideoCodec->ready=true; recovery.Step(); recovery.Step();
    assert((recovery.delivered==std::vector<int>{1,2}) && recovery.m_renderManager.discards==1);
  }
}
static void multiple_flushes() {
  CVideoPlayerVideo video;
  video.Flush(false); auto first=video.m_flushRequest;
  video.Flush(true); auto second=video.m_flushRequest;
  assert(first!=second);
  video.Step(); assert(video.m_pVideoCodec->resets==1);
  video.m_pVideoCodec->ready=true; video.Step();
  assert(first->state==CVideoFlushRequest::State::COMPLETED);
  assert(second->state==CVideoFlushRequest::State::PENDING && video.IsFlushPending());
  assert(video.m_renderManager.hides==0);
  video.Step(); assert(video.m_pVideoCodec->resets==2 && video.IsFlushPending());
  video.m_pVideoCodec->ready=true; video.Step();
  assert(second->state==CVideoFlushRequest::State::COMPLETED && !video.IsFlushPending());
  assert(video.m_renderManager.hides==1 && video.m_renderManager.discards==2);
  video.m_messageQueue.Flush(CDVDMsg::NONE);
  assert(first->state==CVideoFlushRequest::State::COMPLETED);

  CVideoPlayerVideo abandoned;
  abandoned.Flush(false); auto old=abandoned.m_flushRequest;
  abandoned.Flush(true); auto latest=abandoned.m_flushRequest;
  abandoned.m_messageQueue.Flush(CDVDMsg::NONE);
  assert(old->state==CVideoFlushRequest::State::CANCELLED);
  assert(latest->state==CVideoFlushRequest::State::CANCELLED);
  assert(!abandoned.IsFlushPending() && abandoned.FlushFailed());
}
static void failed_lifecycle() {
  CVideoPlayerVideo video;
  video.Flush(true); video.Step();
  video.m_pVideoCodec->failed=true;
  video.Step();
  assert(video.IsFlushPending() && video.m_pendingResetMessage);
  assert(receive(video.m_messageParent,0)==100+CDVDMsg::PLAYER_ABORT);
  assert(video.m_renderManager.discards==0 && video.m_pVideoCodec->resets==1);
  CVideoPlayerVideo timeout;
  timeout.m_recoveryGeneration.AdvanceTo(17);
  timeout.m_decoderFlushRecovery.OnNoOutputTimeout();
  timeout.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
  timeout.m_pVideoCodec->failed=true;timeout.Step();
  assert(!timeout.m_pendingNoOutputRecovery);
}
static void cancelled_session() {
  CVideoPlayerVideo video;
  video.Flush(true); video.Step();
  auto oldReceipt=video.m_flushRequest;
  video.m_pendingRecoveryDiscard=true;
  video.RetireSession();
  assert(oldReceipt->state==CVideoFlushRequest::State::CANCELLED);
  assert(!video.m_pendingResetMessage && !video.m_pendingRecoveryDiscard);
  assert(!video.IsFlushPending() && video.FlushFailed());
  video.m_pVideoCodec=std::make_shared<FakeCodec>();
  video.Step();
  assert(video.m_pVideoCodec->resets==0 && video.m_renderManager.discards==0);
  video.Flush(false); video.Step();
  auto fresh=video.m_flushRequest;
  assert(fresh!=oldReceipt && video.IsFlushPending());
  video.m_pVideoCodec->ready=true; video.Step();
  assert(!video.IsFlushPending() && !video.FlushFailed());
  assert(oldReceipt->state==CVideoFlushRequest::State::CANCELLED);
}
static void start(Parent& parent,int player,uint64_t epoch,double timestamp) {
  SStartMsg msg{}; msg.player=player;msg.epoch=epoch;msg.timestamp=timestamp;
  msg.cachetime=100000;msg.cachetotal=200000;
  parent.queue.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED,msg));
}
static void complete(CVideoPlayerVideo& video) {
  for(int step=0;video.IsFlushPending() && step<8;++step) {
    video.Step();video.m_pVideoCodec->ready=true;
  }
  assert(!video.IsFlushPending() && !video.FlushFailed());
}
static void parent_wait() {
  for(int speed:{1000,0,1250,2000,-1000}) {
    CVideoPlayerVideo video; Parent parent(video); parent.m_playSpeed=speed;
    int callbacks=0;
    parent.FlushBuffers(123,true,true,[&]{++callbacks;});
    const bool standard=speed==1000 || speed==0 || speed==1250;
    assert(parent.audio.seek==standard);
    assert(bool(parent.m_pendingFlush->streams)==standard);
    auto original=parent.m_pendingFlush->video;
    parent.queue.Put(message(CDVDMsg::PLAYER_SEEK),1);
    start(parent,VideoPlayer_VIDEO,video.GetSyncEpoch()-1,3000000);
    start(parent,VideoPlayer_VIDEO,video.GetSyncEpoch(),5000000);
    start(parent,VideoPlayer_AUDIO,parent.audio.GetSyncEpoch(),5200000);
    for(int tick=0;tick<3;++tick) {
      parent.HandleMessages();
      assert(!parent.ContinueParentLifecycle());
      parent.SynchronizeStreams(false);
      assert(callbacks==0 && parent.other==0 && parent.m_clock.anchors==0);
      assert(parent.m_pendingFlush->video==original);
      assert(parent.m_CurrentVideo.starttime==5000000);
      video.Step();
    }
    video.m_pVideoCodec->ready=true;video.Step();
    if(standard) {
      parent.m_pendingFlush->streams->ready=false;
      assert(!parent.ContinueParentLifecycle() && callbacks==0);
      parent.m_pendingFlush->streams->ready=true;
    }
    assert(parent.ContinueParentLifecycle());
    assert(parent.ContinueParentLifecycle() && callbacks==1);
    assert(parent.cacheChanges==(standard ? 1 : 0));
    assert(parent.otherPlayer.flushes==4 && parent.m_SpeedState.resets==1);
    assert(receive(parent.queue,0)==100+CDVDMsg::PLAYER_SEEK);
    parent.m_CurrentVideo.packets=parent.m_CurrentAudio.packets=1;
    parent.SynchronizeStreams(false);
    const double expected=speed==0 ? 5000000 : 4800000;
    assert(parent.m_clock.anchors==1 && parent.m_clock.value==expected);
    assert(parent.m_CurrentVideo.syncState==IDVDStreamPlayer::SYNC_INSYNC);
    assert(parent.m_CurrentAudio.syncState==IDVDStreamPlayer::SYNC_INSYNC);
    assert(parent.m_callback.starts==1);
    auto resync=std::static_pointer_cast<CDVDMsgDouble>(parent.audio.sent.back());
    assert(resync->IsType(CDVDMsg::GENERAL_RESYNC) && resync->m_value==expected);
    video.Step();
    if (standard) video.Step(); // The preceding general-sync event retains queue order.
    assert(video.resyncs==1);
    parent.SynchronizeStreams(false);assert(parent.m_clock.anchors==1);
  }
  for(int cause:{0,1,2,3}) {
    CVideoPlayerVideo video;Parent parent(video);int callbacks=0;
    parent.FlushBuffers(0,false,true,[&]{++callbacks;});
    auto old=parent.m_pendingFlush->video;
    if(cause==0) parent.queue.Put(message(CDVDMsg::PLAYER_ABORT));
    if(cause==1) old->state=CVideoFlushRequest::State::CANCELLED;
    if(cause==2) video.Flush(true);
    if(cause==3) parent.m_bStop=true;
    parent.HandleMessages();assert(!parent.ContinueParentLifecycle());
    assert(!parent.ParentLifecyclePending() && callbacks==0);
  }
}
static void nested_and_renderer() {
  CVideoPlayerVideo video;Parent parent(video);std::vector<int> order;
  parent.FlushBuffers(1,false,false,[&]{order.push_back(1);});
  assert(!parent.audio.seek);
  auto first=parent.m_pendingFlush->video;
  parent.FlushBuffers(2,true,true,[&]{order.push_back(2);});
  assert(parent.m_pendingFlush->video==first && parent.m_SpeedState.resets==1);
  complete(video);assert(!parent.ContinueParentLifecycle());
  assert(order==std::vector<int>{1} && parent.m_SpeedState.resets==2);
  assert(parent.audio.seek);
  assert(parent.m_pendingFlush->video!=first);
  complete(video);assert(parent.ContinueParentLifecycle());
  assert((order==std::vector<int>{1,2}));
  parent.FlushBuffers(DVD_NOPTS_VALUE,true,true,[&]{parent.m_rendererRetirement=std::make_shared<CRenderLifecycle::Request>();});
  assert(!parent.audio.seek);
  complete(video);assert(!parent.ContinueParentLifecycle());
  auto retirement=parent.m_rendererRetirement;
  for(auto status:{CRenderLifecycle::Status::PENDING,CRenderLifecycle::Status::EXECUTING}) {
    retirement->status=status;assert(!parent.ContinueParentLifecycle());
    assert(parent.m_rendererRetirement==retirement && parent.replacements==0);
  }
  retirement->status=CRenderLifecycle::Status::COMPLETED;
  assert(parent.ContinueParentLifecycle() && parent.replacements==1);
  assert(parent.ContinueParentLifecycle() && parent.replacements==1);
  parent.m_rendererRetirement=std::make_shared<CRenderLifecycle::Request>();
  parent.m_rendererRetirement->status=CRenderLifecycle::Status::CANCELLED;
  assert(!parent.ContinueParentLifecycle() && parent.replacements==1 && parent.m_bAbortRequest);
}
static void replacement_hdr() {
  using Hdr = StreamHdrType;
  auto& v = CServiceBroker::GetDataCacheCore().m_playerVideoInfo;
  for (auto next : {Hdr::HDR_TYPE_NONE, Hdr::HDR_TYPE_HDR10, Hdr::HDR_TYPE_DOLBYVISION}) {
    CVideoPlayerVideo video;
    Parent parent(video);
    const bool fel = next != Hdr::HDR_TYPE_HDR10;
    v.width = 3840;
    v.hdrType = v.sourceHdrType = Hdr::HDR_TYPE_DOLBYVISION;
    v.sourceAdditionalHdrType = Hdr::HDR_TYPE_HDR10PLUS;
    v.doviStreamInfo.has_config = v.doviStreamInfo.has_header = true;
    v.doviStreamInfo.dovi.dv_profile = fel ? 7 : 5;
    v.doviStreamInfo.dovi_el_type = fel ? TYPE_FEL : TYPE_NONE;
    v.sourceDoViStreamInfo = v.doviStreamInfo;
    v.doviCodecFourCC = "dvhe";
    v.doviStreamMetadata.has_level5_metadata = true;
    v.doviFrameMetadataMap.insert(42, DOVIFrameMetadata{42});
    v.hdrStaticMetadataInfo.has_cll_metadata = true;

    // A seek and a pending renderer retirement still belong to the old file.
    parent.FlushBuffers(42,true,true);
    complete(video);
    assert(parent.ContinueParentLifecycle() && v.doviStreamInfo.has_config);
    parent.m_rendererRetirement = std::make_shared<CRenderLifecycle::Request>();
    assert(!parent.ContinueParentLifecycle() && v.doviStreamInfo.has_config);
    parent.onPrepare = [&] {
      assert(v.width == 3840);
      assert(v.sourceHdrType == Hdr::HDR_TYPE_NONE && v.hdrType == Hdr::HDR_TYPE_NONE);
      assert(v.sourceAdditionalHdrType == Hdr::HDR_TYPE_NONE);
      for (const auto& info : {v.doviStreamInfo, v.sourceDoViStreamInfo}) {
        assert(!info.has_config && !info.has_header && !info.dovi.dv_profile);
        assert(info.dovi_el_type == TYPE_NONE);
      }
      assert(v.doviCodecFourCC.empty() && !v.doviStreamMetadata.has_level5_metadata);
      assert(v.doviFrameMetadataMap.find(42) == v.doviFrameMetadataMap.end());
      assert(!v.hdrStaticMetadataInfo.has_cll_metadata);
      // VC-1 publishes only the active HDR type. HEVC publishes the source too.
      v.hdrType = next;
      if (next != Hdr::HDR_TYPE_NONE)
        v.sourceHdrType = next;
      if (next == Hdr::HDR_TYPE_DOLBYVISION) {
        v.doviStreamInfo.dovi.dv_profile = 8;
        v.doviStreamInfo.has_config = true;
      }
    };
    parent.m_rendererRetirement->status = CRenderLifecycle::Status::COMPLETED;
    assert(parent.ContinueParentLifecycle() && parent.replacements == 1);
    assert(v.hdrType == next && v.sourceHdrType == next);
    const int profile = next == Hdr::HDR_TYPE_DOLBYVISION ? 8 : 0;
    assert(v.doviStreamInfo.dovi.dv_profile == profile);
    parent.m_rendererRetirement = std::make_shared<CRenderLifecycle::Request>();
    parent.m_rendererRetirement->status = CRenderLifecycle::Status::CANCELLED;
    assert(!parent.ContinueParentLifecycle() && parent.replacements == 1);
    assert(v.hdrType == next && v.doviStreamInfo.dovi.dv_profile == profile);
  }
}
static void late_disc_clock() {
  for(int scenario=0;scenario<8;++scenario) {
    CVideoPlayerVideo video; Parent parent(video);
    parent.input.bluray=scenario!=1;
    parent.m_CurrentAudio.id=-1;
    parent.m_CurrentVideo.packets=8;
    start(parent,VideoPlayer_VIDEO,video.GetSyncEpoch(),DVD_NOPTS_VALUE);
    parent.HandleMessages();
    parent.SynchronizeStreams(false); assert(!parent.m_clock.anchors);
    parent.m_syncStartPtsWait=std::chrono::steady_clock::now()-3s;
    parent.SynchronizeStreams(false);
    assert(parent.m_clock.anchors==1 && parent.m_clock.value==0);
    if(scenario==1) {
      assert(video.m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_RESYNC)==1);
      video.m_waitForDiscPts=true;
      video.Step();
      assert(!video.m_waitForDiscPts);
      continue;
    }
    assert(video.m_messageQueue.GetPacketCount(CDVDMsg::VIDEO_RESYNC_NO_PTS)==1);
    video.Step();
    assert(video.m_waitForDiscPts && video.m_syncState==IDVDStreamPlayer::SYNC_INSYNC);
    SStartMsg picture{};
    picture.lateVideoPts=true; picture.player=VideoPlayer_VIDEO;
    picture.epoch=video.GetSyncEpoch(); picture.timestamp=600041708; picture.cachetotal=100000;
    if(scenario==2) ++picture.epoch;
    if(scenario==3) parent.m_CurrentAudio.starttime=900000;
    if(scenario==4) picture.subtitleProbeSource=std::make_shared<int>(1);
    if(scenario==5) picture.timestamp=41708;
    if(scenario==6) parent.m_playSpeed=DVD_PLAYSPEED_PAUSE;
    if(scenario==7) parent.m_bAbortRequest=true;
    for(int repeat=0;repeat<2;++repeat) {
      parent.queue.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED,picture));
      parent.HandleMessages(); parent.SynchronizeStreams(false);
      assert(parent.m_clock.anchors==(scenario==0||scenario==6?2:1));
      assert(parent.m_clock.value==(scenario==0?599941708:scenario==6?600041708:0));
      assert(parent.m_callback.starts==1 && parent.m_CurrentVideo.syncState==IDVDStreamPlayer::SYNC_INSYNC);
    }
  }
}
static void stale_and_clock_policy() {
  for(int scenario=0;scenario<6;++scenario) {
    CVideoPlayerVideo video;Parent parent(video);
    parent.FlushBuffers(0,true,true);complete(video);assert(parent.ContinueParentLifecycle());
    start(parent,VideoPlayer_AUDIO,parent.audio.GetSyncEpoch(),10000000);
    start(parent,VideoPlayer_VIDEO,video.GetSyncEpoch(),scenario==0 ? 15000000 : 5000000);
    parent.HandleMessages();
    start(parent,VideoPlayer_VIDEO,video.GetSyncEpoch()-1,99000000);
    SStateMsg stale{};stale.player=VideoPlayer_VIDEO;stale.epoch=video.GetSyncEpoch()-1;
    stale.syncState=IDVDStreamPlayer::SYNC_STARTING;
    parent.queue.Put(std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE,stale));
    parent.HandleMessages();assert(parent.m_CurrentVideo.syncState==IDVDStreamPlayer::SYNC_WAITSYNC);
    parent.m_CurrentVideo.packets=parent.m_CurrentAudio.packets=1;
    if(scenario==1)parent.input.realtime=true;
    if(scenario==3) {parent.m_CurrentVideo.avsync=CCurrentStream::AV_SYNC_CONT; parent.m_clock.value=77;}
    if(scenario==4) {
      parent.m_CurrentVideo.starttime=parent.m_CurrentAudio.starttime=DVD_NOPTS_VALUE;
      parent.SynchronizeStreams(false);assert(parent.m_clock.anchors==0);
      parent.m_syncStartPtsWait=std::chrono::steady_clock::now()-3s;
    }
    if(scenario==5) {
      CServiceBroker::GetSettingsComponent()->algorithm=5;
      parent.m_CurrentVideo.starttime=DVD_NOPTS_VALUE;
    }
    parent.SynchronizeStreams(false);
    if(scenario==0)assert(parent.m_clock.value==14800000);
    if(scenario==1)assert(parent.m_clock.value==9400000); // live policy: cachetotal + 400 ms reserve
    if(scenario==2)assert(parent.m_clock.value==9900000); // >2s pullback cap
    if(scenario==3)assert(parent.m_clock.value==77 && parent.m_clock.anchors==0);
    if(scenario==4)assert(parent.m_clock.value==0 && parent.m_clock.anchors==1);
    if(scenario==5) {
      assert(parent.m_CurrentAudio.syncState==IDVDStreamPlayer::SYNC_WAITSYNC);
      assert(!parent.audio.sent.back()->IsType(CDVDMsg::GENERAL_RESYNC));
      parent.SynchronizeStreams(false); // existing audio catch-up once video is in sync
      assert(parent.audio.sent.back()->IsType(CDVDMsg::GENERAL_RESYNC));
    }
    CServiceBroker::GetSettingsComponent()->algorithm=0;
  }
}

static void replacement_waits_for_new_video() {
  for (int algorithm : {0, 1, 3, 4, 5}) {
    CVideoPlayerVideo video;
    Parent parent(video);
    auto* settings = CServiceBroker::GetSettingsComponent();
    const int saved = std::exchange(settings->algorithm, algorithm);
    video.Flush(true);
    complete(video);
    assert(video.m_syncState == IDVDStreamPlayer::SYNC_STARTING);
    // Both codecs share the flush epoch. Audio can start during the old codec's drain.
    parent.m_CurrentVideo.packets = 9;
    parent.m_CurrentAudio.packets = 677;
    start(parent, VideoPlayer_AUDIO, parent.audio.GetSyncEpoch(), 300000);
    video.m_drain.kind = CVideoPlayerVideo::DrainKind::STREAM_CHANGE;
    assert(!video.Recover(CDVDVideoCodec::VC_EOF));
    assert(video.m_isEOS && video.m_syncState == IDVDStreamPlayer::SYNC_STARTING);
    assert(receive(video.m_messageParent, 0) == MSGQ_TIMEOUT);
    parent.HandleMessages();
    parent.SynchronizeStreams(false);
    assert(parent.m_clock.anchors == 0);
    assert(video.m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_RESYNC) == 0);

    video.m_drain = {};
    // The first accepted picture on the AM6B+ reports 11 us with 100 ms cache.
    SStartMsg picture{};
    picture.player = VideoPlayer_VIDEO;
    picture.epoch = video.GetSyncEpoch();
    picture.timestamp = 11;
    picture.cachetime = 50000;
    picture.cachetotal = 100000;
    parent.queue.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, picture));
    parent.HandleMessages();
    parent.SynchronizeStreams(false);
    assert(parent.m_clock.anchors == 1 && parent.m_clock.value == -99989);
    int priority = 0;
    std::shared_ptr<CDVDMsg> sync;
    assert(video.m_messageQueue.Get(sync, 0ms, priority) == MSGQ_OK);
    assert(sync->IsType(CDVDMsg::GENERAL_RESYNC));
    assert(std::static_pointer_cast<CDVDMsgDouble>(sync)->m_value == -99989);
    assert(!parent.audio.sent.empty());
    assert(parent.audio.sent.back()->IsType(CDVDMsg::GENERAL_RESYNC));
    assert(std::static_pointer_cast<CDVDMsgDouble>(parent.audio.sent.back())->m_value == -99989);
    settings->algorithm = saved;
  }
}

static void audio_resync_after_startup_eof(bool inputEnded) {
  CVideoPlayerVideo video;
  Parent parent(video);
  auto* settings = CServiceBroker::GetSettingsComponent();
  const int savedAlgorithm = std::exchange(settings->algorithm, 5); // LAV Full.
  parent.m_CurrentVideo.packets = parent.m_CurrentAudio.packets = 16;
  start(parent, VideoPlayer_AUDIO, parent.audio.GetSyncEpoch(), 10000000);

  video.m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  video.m_inputEnded = inputEnded;
  if (inputEnded)
    video.m_drain.kind = CVideoPlayerVideo::DrainKind::INPUT;
  video.Recover(CDVDVideoCodec::VC_EOF);
  std::shared_ptr<CDVDMsg> started;
  int priority = 0;
  assert(video.m_messageParent.Get(started, 0ms, priority) == MSGQ_OK);
  assert(started->IsType(CDVDMsg::PLAYER_STARTED));
  parent.queue.Put(started);
  parent.HandleMessages();

  // Capture the report before video consumes its resync, then deliver it late.
  video.SendMessage(message(CDVDMsg::PLAYER_REQUEST_STATE), 1);
  video.Step();
  std::shared_ptr<CDVDMsg> report;
  priority = 0;
  assert(video.m_messageParent.Get(report, 0ms, priority) == MSGQ_OK);
  assert(report->IsType(CDVDMsg::PLAYER_REPORT_STATE));
  const auto audioResyncs = [&parent] {
    return std::count_if(parent.audio.sent.begin(), parent.audio.sent.end(),
                         [](const auto& msg) { return msg->IsType(CDVDMsg::GENERAL_RESYNC); });
  };
  parent.SynchronizeStreams(false);
  assert(video.m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_RESYNC) == 1);
  assert(audioResyncs() == 0);

  parent.queue.Put(report);
  parent.HandleMessages();
  parent.SynchronizeStreams(false);
  parent.SynchronizeStreams(false);
  assert(audioResyncs() == 1 && "late startup EOF report blocked deferred audio resync");
  settings->algorithm = savedAlgorithm;
}

static void subtitle_geometry_intent() {
  for(bool first:{false,true})for(bool second:{false,true}) {
    subtitleInvalidations.clear();CVideoPlayerVideo video;Parent parent(video);
    parent.FlushBuffers(1,false,false,{},first);
    parent.FlushBuffers(2,true,true,{},second);
    assert((subtitleInvalidations==std::vector<bool>{first,second}));
    complete(video);assert(!parent.ContinueParentLifecycle());
    assert((subtitleInvalidations==std::vector<bool>{first,second,second}));
    complete(video);assert(parent.ContinueParentLifecycle());
  }
  subtitleInvalidations.clear();CVideoPlayerVideo video;Parent parent(video);
  parent.FlushBuffers(1,false,false);
  assert(subtitleInvalidations==std::vector<bool>{false});
}


static void startup_timeout_wait() {
  // The first picture was admitted, but audio has not supplied its start note.
  // GetPicture may exhaust the native buffers while the presenter holds them.
  // Repeated five-second no-output reports must not destroy those pictures.
  for(bool async:{false,true}) for(int speed:{DVD_PLAYSPEED_PAUSE,DVD_PLAYSPEED_NORMAL}) {
    CVideoPlayerVideo video; video.m_pVideoCodec->asynchronous=async;
    video.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC; video.m_speed=speed;
    video.m_recoveryGeneration.AdvanceTo(17);
    video.m_decoderFlushRecovery.OnNoOutputTimeout();
    for(int interval=0;interval<3;++interval) {
      video.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
      assert(video.m_pVideoCodec->resets==0);
      assert(video.m_renderManager.discards==0 && !video.m_pendingRecoveryDiscard);
      assert(!video.m_pendingNoOutputRecovery && !video.m_pVideoCodec->LifecyclePending());
      assert(receive(video.m_messageParent,0)==MSGQ_TIMEOUT);
    }
    // Audio eventually starts and the parent resynchronizes video. A genuine
    // subsequent stall still resets locally, then escalates on the second one.
    video.m_syncState=IDVDStreamPlayer::SYNC_INSYNC; video.m_speed=DVD_PLAYSPEED_NORMAL;
    for(int attempt=1;attempt<=2;++attempt) {
      video.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
      if(async) {video.m_pVideoCodec->ready=true;video.Step();}
      assert(video.m_pVideoCodec->resets==attempt && video.m_renderManager.discards==attempt);
      assert(receive(video.m_messageParent,0)==
             (attempt==1?MSGQ_TIMEOUT:100+CDVDMsg::PLAYER_VIDEO_RECOVERY));
    }
  }
  // Do not conceal a native dequeue error merely because startup is waiting.
  for(bool async:{false,true}) {
    CVideoPlayerVideo video; video.m_pVideoCodec->asynchronous=async;
    video.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC; video.m_speed=DVD_PLAYSPEED_PAUSE;
    video.Recover(CDVDVideoCodec::VC_FLUSHED);
    if(async) {video.m_pVideoCodec->ready=true;video.Step();}
    assert(video.m_pVideoCodec->resets==1 && video.m_renderManager.discards==1);
  }
  // Before the first picture, paused startup can be a real decoder stall.
  CVideoPlayerVideo starting; starting.m_syncState=IDVDStreamPlayer::SYNC_STARTING;
  starting.m_speed=DVD_PLAYSPEED_PAUSE; starting.m_pVideoCodec->asynchronous=false;
  starting.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
  assert(starting.m_pVideoCodec->resets==1 && starting.m_renderManager.discards==1);
}

static void timeout_recovery() {
  for(bool async:{false,true}) {
    CVideoPlayerVideo video; video.m_pVideoCodec->asynchronous=async;
    video.m_recoveryGeneration.AdvanceTo(17);
    video.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
    if(async) {video.m_pVideoCodec->ready=true;video.Step();}
    assert(receive(video.m_messageParent,0)==MSGQ_TIMEOUT);
    video.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
    if(async) {
      assert(receive(video.m_messageParent,0)==MSGQ_TIMEOUT);
      video.m_pVideoCodec->ready=true;video.Step();
    }
    std::shared_ptr<CDVDMsg> msg;int priority=0;
    assert(video.m_messageParent.Get(msg,0ms,priority)==MSGQ_OK);
    auto request=std::dynamic_pointer_cast<CDVDMsgVideoRecoveryRequest>(msg);
    assert(request && request->GetGeneration()==17);
    video.Step();assert(receive(video.m_messageParent,0)==MSGQ_TIMEOUT);
  }
  CVideoPlayerVideo video;
  video.m_recoveryGeneration.AdvanceTo(17);
  video.m_decoderFlushRecovery.OnNoOutputTimeout();
  video.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
  video.SetRecoveryGeneration(18);video.Flush(true);
  video.m_pVideoCodec->ready=true;video.Step();
  assert(receive(video.m_messageParent,0)==MSGQ_TIMEOUT);
  // The receipt and sync epoch survive addition of the recovery token.
  video.m_pVideoCodec->ready=true;video.Step();
  assert(video.m_recoveryGeneration.Get()==18);
  assert(video.m_flushRequest->state==CVideoFlushRequest::State::COMPLETED);
  // GENERAL_RESET (demuxer reopen) adopts the generation the parent set before queueing it.
  CVideoPlayerVideo reset; reset.m_recoveryGeneration.AdvanceTo(17);
  reset.SetRecoveryGeneration(19);
  reset.SendMessage(message(CDVDMsg::GENERAL_RESET),0);
  reset.Step(); reset.m_pVideoCodec->ready=true; reset.Step();
  assert(reset.m_recoveryGeneration.Get()==19);
  // End of input reaches the video queue while the second timeout's reset is deferred.
  CVideoPlayerVideo drain; drain.m_pVideoCodec->asynchronous=true;
  drain.m_recoveryGeneration.AdvanceTo(17);
  drain.m_decoderFlushRecovery.OnNoOutputTimeout();
  drain.Recover(CDVDVideoCodec::VC_FLUSHED_TIMEOUT);
  assert(drain.m_pendingNoOutputRecovery);
  drain.SendMessage(message(CDVDMsg::VIDEO_DRAIN),0);
  drain.m_pVideoCodec->ready=true;drain.Step();
  assert(receive(drain.m_messageParent,0)==MSGQ_TIMEOUT && !drain.m_pendingNoOutputRecovery);
}

void paused_input() {
 CVideoPlayerVideo video;
 auto first=std::make_shared<CDVDMsgDemuxerPacket>(1);
 auto second=std::make_shared<CDVDMsgDemuxerPacket>(2);
 video.SendMessage(first);video.SendMessage(second);
 video.m_processInfo.speed=0;video.Step();
 assert(video.delivered.empty() && video.m_messageQueue.updates==2 && "requested pause blocks queued input");
 video.SendMessage(message(CDVDMsg::GENERAL_PAUSE),1);video.Step();assert(video.pauses==1);
 video.m_speed=0;video.m_processInfo.advance=true;video.Step();
 assert(video.delivered==std::vector<int>({1}));
 video.m_processInfo.advance=false;video.m_syncState=IDVDStreamPlayer::SYNC_STARTING;video.Step();
 assert(video.delivered==std::vector<int>({1,2}) && "paused landing accepts input");
 video.m_syncState=IDVDStreamPlayer::SYNC_INSYNC;video.m_speed=1000;video.m_processInfo.speed=1;
 video.SendMessage(first);video.SendMessage(second);
 video.beforeDispatch=[&]{video.m_processInfo.speed=0;};video.Step();video.beforeDispatch={};
 assert(video.delivered.size()==2 && "pause after queue selection requeues packet");
 // A priority replay must also return to the normal queue, retaining identity.
 video.m_messageQueue.Flush();video.SendMessage(first,10);video.SendMessage(second);
 video.Step();assert(video.delivered.size()==2);
 assert(video.m_messageQueue.m_prioMessages.empty());
 video.Step();assert(video.delivered.size()==2);
 assert(video.m_messageQueue.m_messages.back().message==first);
 video.m_processInfo.speed=1;video.Step();video.Step();
 assert(video.delivered==std::vector<int>({1,2,1,2}));
}
void startup_input(bool knownAudioPts)
{
  CVideoPlayerVideo video;
  Parent p(video);
  p.m_CurrentAudio.id=1; p.m_CurrentVideo.id=0;
  p.m_CurrentAudio.syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
  p.m_CurrentVideo.syncState=IDVDStreamPlayer::SYNC_STARTING;
  p.m_CurrentAudio.starttime=knownAudioPts ? 0 : DVD_NOPTS_VALUE;
  p.m_CurrentVideo.packets=40;
  p.audio.accepts=false; video.m_stalled=true;
  // Idle before startup. A new burst invalidates this timeout.
  video.Step();
  assert(video.IsInputExhausted());
  for(int i=0;i<40;++i)
    video.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(i));
  p.SynchronizeStreams(true);
  assert(!p.m_pendingFlush && video.m_messageQueue.GetDataSize()==40*7);
  video.beforeDispatch=[&]{
    p.SynchronizeStreams(true);
    assert(!p.m_pendingFlush); // Includes last packet between dequeue and dispatch.
  };
  for(int i=0;i<40;++i) video.Step();
  video.beforeDispatch={};
  assert(video.delivered.size()==40 && !video.IsInputExhausted());
  video.m_syncState=IDVDStreamPlayer::SYNC_WAITSYNC;
  video.Step();
  assert(!video.IsInputExhausted()); // Priority-only wait.
  video.m_syncState=IDVDStreamPlayer::SYNC_STARTING;
  video.Step();
  assert(video.IsInputExhausted());
  video.SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(40),10);
  assert(!video.IsInputExhausted()); // Priority replay is still input.
  video.Step(); video.Step();
  video.level=0;
  if (knownAudioPts)
  {
    p.SynchronizeStreams(true);
    assert(!p.m_pendingFlush && p.m_clock.anchors==1);
    return;
  }
  p.SynchronizeStreams(false);
  assert(!p.m_pendingFlush);
  p.SynchronizeStreams(true);
  assert(p.m_pendingFlush); // No keyframe even after consuming all input.
  complete(video);
}
int main() {
  startup_input(true);
  startup_input(false);
  paused_input(); startup_timeout_wait(); timeout_recovery(); subtitle_geometry_intent();
  audio_seek_eof(); queues(); continuation(); multiple_flushes(); failed_lifecycle();
  cancelled_session(); parent_wait(); nested_and_renderer(); replacement_hdr(); stale_and_clock_policy(); late_disc_clock();
  replacement_waits_for_new_video();
  audio_resync_after_startup_eof(false);
  audio_resync_after_startup_eof(true);
}
'''


def strip_presentation_hold(source):
    """The startup presentation hold only arms with the startup prime setting on, which
    these fixtures keep off; drop the setting-gated helper and its calls."""
    hold = 'void HoldStartupPresentation(CDVDClock& clock)\n'
    if hold in source:
        start = source.rindex('\n\n', 0, source.index(hold)) + 2
        source = source[:start] + source[source.index('\n}\n', start) + 3:]
        source = source.replace('  HoldStartupPresentation(m_clock);\n', '')
    return source


def startup_helpers(root, parent):
    """Real file-local startup restart bookkeeping from VideoPlayer.cpp, when present."""
    if 'constexpr auto STARTUP_REPRIME_WINDOW' not in parent:
        return 'void (*const resetStartupWindow)(const void*)=nullptr;'
    helpers = parent[parent.index('constexpr auto STARTUP_REPRIME_WINDOW'):
                     parent.index('// Requires g_startupReprimeMutex.')]
    helpers = strip_presentation_hold(helpers)
    # Extracted without the anonymous namespace (no unused-function warnings for helpers
    # a fixture never calls); the clock is each fixture's recording stand-in.
    helpers = helpers.replace('void ReleaseStartupRestartClock(const void* owner, CDVDClock& clock)',
                              'template<class Clock>\nvoid ReleaseStartupRestartClock(const void* owner, Clock& clock)')
    return ('#include "' + str(root / 'xbmc/cores/VideoPlayer/StartupRestartSeek.h') + '"\n' + helpers +
            'void (*const resetStartupWindow)(const void*)=ResetStartupWindow;\n')


def seek_queue_state_locked(parent):
    """Production SeekQueueStateLocked for fixtures that extract GetVideoSeekQueueState."""
    marker = 'CVideoSeekQueueState SeekQueueStateLocked('
    return block(parent, marker) if marker in parent else ''


def harness(root=ROOT):
    queue = (root / 'xbmc/cores/VideoPlayer/DVDMessageQueue.cpp').read_text()
    queue_header = (root / 'xbmc/cores/VideoPlayer/DVDMessageQueue.h').read_text()
    video = (root / 'xbmc/cores/VideoPlayer/VideoPlayerVideo.cpp').read_text()
    parent = (root / 'xbmc/cores/VideoPlayer/VideoPlayer.cpp').read_text()
    parent = strip_presentation_hold(parent)
    cache = (root / 'xbmc/cores/DataCacheCore.cpp').read_text()
    cache_header = (root / 'xbmc/cores/DataCacheCore.h').read_text()
    stream = (root / 'xbmc/cores/VideoPlayer/DVDStreamInfo.h').read_text()
    stream_interface = (root / 'xbmc/cores/VideoPlayer/Interface/StreamInfo.h').read_text()
    messages = (root / 'xbmc/cores/VideoPlayer/DVDMessage.h').read_text()
    selection = video[video.index('    const auto lifecycleStart ='):]
    selection = selection[:selection.index('    onlyPrioMsgs = false;') + len('    onlyPrioMsgs = false;')]
    header = (root / 'xbmc/cores/VideoPlayer/VideoPlayer.h').read_text()
    interface = (root / 'xbmc/cores/VideoPlayer/IVideoPlayer.h').read_text()
    fields = header[header.index('  struct PendingFlush'):header.index('  bool ContinueParentLifecycle();')]
    methods = '\n'.join(block(parent, signature).replace('CVideoPlayer::', 'Parent::') for signature in (
        'void CVideoPlayer::FlushBuffers(', 'void CVideoPlayer::CancelParentLifecycle(',
        'bool CVideoPlayer::ContinueParentLifecycle(', 'void CVideoPlayer::SynchronizeStreams('))
    # Enable only the parent's Amlogic invalidation hook for the recording API.
    # Native decoder internals retain their separate production-helper suites.
    methods = methods.replace('#if defined(HAS_LIBAMCODEC)', '#if 1')
    # The fixture's input stream is a raw stand-in without menus; the startup handoff
    # that queries it is unreachable with the prime setting off.
    methods = methods.replace('std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream)',
                              'fixtureMenus')
    close = block(video, 'void CVideoPlayerVideo::CloseStream(')
    retirement = close[close.index('  if (auto request ='):close.index('  m_pVideoCodec.reset();')]
    audio = (root / 'xbmc/cores/VideoPlayer/VideoPlayerAudio.cpp').read_text()
    audio_header = (root / 'xbmc/cores/VideoPlayer/VideoPlayerAudio.h').read_text()
    replacements = {
        '@STARTUP_HELPERS@': startup_helpers(root, parent),
        '@INPUT_EXHAUSTED@': block((root / 'xbmc/cores/VideoPlayer/VideoPlayerVideo.h').read_text(),
                                   'bool IsInputExhausted()').replace(' override', ''),
        '@SEND_VIDEO@': body(video, 'inline void CVideoPlayerVideo::SendMessage('),
        '@REPLACE_FILE@': body(parent, 'void CVideoPlayer::CompleteFileReplacement('),
        '@HDR_TYPES@': ('#include "' + str(root / 'xbmc/utils/AgedMap.h') + '"\n' +
                        block(stream_interface, 'enum class StreamHdrType') + ';\n' +
                        stream[stream.index('enum DOVIELType'):stream.index('class CDVDStreamInfo')]),
        '@VIDEO_INFO@': block(cache_header, 'struct SPlayerVideoInfo'),
        '@HDR_RESET@': block(cache, 'void CDataCacheCore::ResetVideoHdrMetadata()'),
        '@AUDIO_FLUSH@': block(audio, 'void CVideoPlayerAudio::Flush(bool sync, bool isSeek)'),
        '@AUDIO_FLUSH_MESSAGES@': block(audio_header, 'void FlushMessages()').replace(' override', ''),
        '@PUT@': block(queue, 'MsgQueueReturnCode CDVDMessageQueue::Put(const std::shared_ptr<CDVDMsg>& pMsg,\n'),
        '@PACKET_COUNT@': '\n'.join(block(queue, signature) for signature in (
            'unsigned CDVDMessageQueue::GetPacketCount(CDVDMsg::Message type)\n',
            'unsigned CDVDMessageQueue::GetPacketCount(CDVDMsg::Message type, const void* excluded)')
            if signature in queue),
        '@USER_TIME_SEEK_COUNT@': block(queue_header, '  unsigned GetUserTimeSeekCount('),
        '@TIME_SEEK_MESSAGE@': block(messages, 'class CDVDMsgPlayerSeek :') + ';',
        '@QUEUE_FLUSH@': block(queue, 'void CDVDMessageQueue::Flush('),
        '@QUEUE_FLUSH_LOCKED@': block(queue, 'void CDVDMessageQueue::FlushLocked('),
        '@QUEUE_END@': block(queue, 'void CDVDMessageQueue::End('),
        '@GET@': block(queue, 'MsgQueueReturnCode CDVDMessageQueue::Get('),
        '@VC_FLUSHED@': body(video, 'if (decoderState == CDVDVideoCodec::VC_FLUSHED ||'),
        '@SPEED_HELPERS@': speed_helpers(root),
        '@RECOVERY_HEADER@': '#include "' + str(root / 'xbmc/cores/VideoPlayer/DecoderFlushRecovery.h') + '"',
        '@RECOVERY_MESSAGE@': block(messages, 'class CDVDMsgVideoRecoveryRequest') + ';',
        '@PUBLISH_RECOVERY@': (block(video, 'void CVideoPlayerVideo::PublishNoOutputRecovery()') if 'void CVideoPlayerVideo::PublishNoOutputRecovery()' in video else 'void CVideoPlayerVideo::PublishNoOutputRecovery() {}'),
        '@VC_REOPEN@': body(video, 'if (decoderState == CDVDVideoCodec::VC_REOPEN)'),
        '@VC_EOF@': body(video, 'if (decoderState == CDVDVideoCodec::VC_EOF)\n  {'),
        '@FLUSH@': block(video, 'void CVideoPlayerVideo::Flush(bool sync)'),
        '@FLUSH_RECEIPT@': block(messages, 'struct CVideoFlushRequest') + ';',
        '@FLUSH_FAILED@': body(video, 'bool CVideoPlayerVideo::FlushFailed() const'),
        '@RETIRE_SESSION@': retirement,
        '@FLUSH_MESSAGE@': block(messages, 'class CDVDMsgVideoFlush') + ';',
        '@IS_PENDING@': body(video, 'bool CVideoPlayerVideo::IsFlushPending() const'),
        '@SELECTION@': selection,
        '@RESYNC_HANDLER@': block(video, 'else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC)').replace('{', '{ ++resyncs;', 1),
        '@PRIORITY@': video[video.index('    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)', video.index('void CVideoPlayerVideo::Process()')):video.index('    const auto lifecycleStart =')],
        '@CAN_OUTPUT@': body(video,'bool CVideoPlayerVideo::CanOutputPicture() const'),
        '@PAUSE_ADMISSION@': block(body(video,'else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))'),'if (!CanOutputPicture())'),
        '@SEND_BACK@': body(video,'inline void CVideoPlayerVideo::SendMessageBack('),
        '@RESET@': body(video, 'else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))'),
        '@FLUSH_HANDLER@': body(video, 'else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))'),
        '@REQUEST_STATE@': body(video, 'else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))'),
        '@STREAM_FLUSH_MESSAGE@': block(messages, 'class CDVDMsgStreamFlush') + ';',
        '@START_MSG@': block(interface, 'struct SStartMsg') + ';',
        '@STATE_MSG@': block(interface, 'struct SStateMsg') + ';',
        '@START_HANDLER@': body(parent, 'else if (pMsg->IsType(CDVDMsg::PLAYER_STARTED))'),
        '@STATE_HANDLER@': body(parent, 'else if (pMsg->IsType(CDVDMsg::PLAYER_REPORT_STATE))'),
        '@PENDING_FIELDS@': fields,
        '@PARENT_METHODS@': methods,
    }
    source = PREFIX + TESTS
    for key, value in replacements.items():
        source = source.replace(key, value)
    return source


def run(source, directory, label, expect_failure=False):
    cpp = directory / (label + '.cpp')
    exe = directory / label
    cpp.write_text(source)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-no-pie',
                    str(cpp), '-o', str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True)
    if expect_failure:
        if result.returncode == 0:
            raise AssertionError(label + ': broken production accepted')
        print('REJECTED:', label)
    elif result.returncode:
        raise AssertionError(result.stderr)
    else:
        print('PASS:', label)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    source = harness(args.root)
    with tempfile.TemporaryDirectory(prefix='player-lifecycle-') as tmp:
        directory = Path(tmp)
        run(source, directory, 'player-lifecycle')
        if args.negative_controls:
            mutants = {
                'flush-unread-startup': ('m_VideoPlayerVideo->IsInputExhausted()', 'true'),
                'disable-starved-recovery': ('m_VideoPlayerVideo->IsInputExhausted()', 'false'),
                'retain-hdr-on-replacement': ('CServiceBroker::GetDataCacheCore().ResetVideoHdrMetadata();', ''),
                'feed-during-pause': ('if (!CanOutputPicture())\n      iPriority = 1;', 'if (false)\n      iPriority = 1;'),
                'admit-priority-replay-during-pause': ('if (!CanOutputPicture())\n      {\n        SendMessageBack(pMsg);', 'if (false)\n      {\n        SendMessageBack(pMsg);'),
                'reset-during-startup-wait': ('m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)\n    {', 'false)\n    {'),
                'ignore-real-error-during-wait': ('if (decoderState == CDVDVideoCodec::VC_FLUSHED_TIMEOUT &&\n        m_syncState ==', 'if (m_syncState =='),
                'ignore-timeout-before-first-picture': ('m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)\n    {', 'm_syncState != IDVDStreamPlayer::SYNC_INSYNC)\n    {'),
                'carry-wait-timeout-into-playback': ('      m_decoderFlushRecovery.OnStreamFlush();\n      m_pendingNoOutputRecovery.reset();\n      return false;', '      m_pendingNoOutputRecovery.reset();\n      return false;'),
                'startup-eof-leaves-stale-state': ('m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;\n      SStartMsg msg;', 'SStartMsg msg;'),
                'subtitle-deferred-forces-retention': ('deferred.preserveSubtitleGeometry);', 'true);'),
                'subtitle-deferred-discards-geometry': ('deferred.preserveSubtitleGeometry);', 'false);'),
                'subtitle-default-retains-geometry': ('bool preserveSubtitleGeometry=false);', 'bool preserveSubtitleGeometry=true);'),
                'lose-deferred-timeout': ('frametime = DVD_TIME_BASE / m_fFrameRate;\n      PublishNoOutputRecovery();', 'frametime = DVD_TIME_BASE / m_fFrameRate;'),
                'reset-keeps-old-generation': ('      m_recoveryGeneration.AdvanceTo(m_nextRecoveryGeneration.load());\n', ''),
                'publish-into-drain': ('m_messageQueue.GetPacketCount(CDVDMsg::GENERAL_STREAMCHANGE) > 0 ||\n      m_messageQueue.GetPacketCount(CDVDMsg::VIDEO_DRAIN) > 0)', 'm_messageQueue.GetPacketCount(CDVDMsg::GENERAL_STREAMCHANGE) > 0)'),
                'audio-stale-eof': ('  m_messageQueue.Flush(CDVDMsg::GENERAL_EOF);', ''),
                'audio-loses-epoch': ('std::make_shared<CDVDMsgStreamFlush>(sync, ++m_syncRequest, isSeek)', 'std::make_shared<CDVDMsgStreamFlush>(sync, m_syncRequest, isSeek)'),
                'admit-replay-while-pending': ('if (lifecyclePending)', 'if (false && lifecyclePending)'),
                'repeat-reset-on-continuation': ('m_pVideoCodec && !continuingReset', 'm_pVideoCodec && (continuingReset || !continuingReset)'),
                'receipt-false-completion': ('return request && request->state == CVideoFlushRequest::State::PENDING;', 'return request && false;'),
                'abandoned-receipt-not-cancelled': ('request->state.compare_exchange_strong(pending, CVideoFlushRequest::State::CANCELLED)', 'request->state.compare_exchange_strong(pending, CVideoFlushRequest::State::PENDING)'),
                'trickplay-skips-receipt': ('if (request && request->state == CVideoFlushRequest::State::PENDING)', 'if (m_playSpeed != 2000 && request && request->state == CVideoFlushRequest::State::PENDING)'),
                'parent-skips-receipt': ('if (request && request->state == CVideoFlushRequest::State::PENDING)', 'if (false && request && request->state == CVideoFlushRequest::State::PENDING)'),
            }
            mutants.update({
                'accept-stale-start': ('msg.epoch != m_VideoPlayerVideo->GetSyncEpoch()', 'false'),
                'skip-renderer-retirement': ('status == CRenderLifecycle::Status::PENDING || status == CRenderLifecycle::Status::EXECUTING', 'false'),
                'ignore-late-disc-pts': ('if (clock - m_clock.GetClock() > DVD_TIME_BASE)', 'if (false)'),
                'anchor-while-pending': ('!m_pInputStream || ParentLifecyclePending() ||', '!m_pInputStream ||'),
                'lose-current-start': ('if (m_pendingFlush->streams)\n      SetCaching', 'm_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_STARTING;\n    if (m_pendingFlush->streams)\n      SetCaching'),
            })
            for label, (old, new) in mutants.items():
                if old not in source:
                    raise AssertionError('negative control marker missing: ' + label)
                result = run(source.replace(old, new, 1), directory, label, expect_failure=True)
                if label.startswith('subtitle-') or label == 'retain-hdr-on-replacement':
                    assert result.returncode == -6 and 'Assertion' in result.stderr, result.stderr
                    assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr, result.stderr


if __name__ == '__main__':
    main()
