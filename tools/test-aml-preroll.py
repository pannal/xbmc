#!/usr/bin/env python3
"""Run entire actual CAMLCodec::GetPicture with recording hardware/hold boundaries.

Default assertions describe corrected behavior and deliberately fail original
source. --baseline replays a Git revision's complete method against those same
assertions. --observe-original proves the original bad flags/hold observations.
Full OutputPicture and PLAYER_STARTED gate use recording renderer/clock boundaries.
No actual QBUF, DV library, device or lifecycle concurrency is exercised.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CODEC = 'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.cpp'
DEFAULT = ROOT / CODEC


def decoder_pts_base(source):
    """The production decoder pts base block, if the source has one."""
    start = source.find('namespace\n{\n// The decoder takes 0 as no pts')
    if start < 0:
        return ''
    end = source.index('} // namespace\n', start) + len('} // namespace\n')
    # A fixture may not call every helper.
    return source[start:end].replace('\ndouble ', '\n[[maybe_unused]] double ') + '\n'


def method(source):
    return decoder_pts_base(source) + get_picture(source)


def get_picture(source):
    marker = 'CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(VideoPicture& videoPicture)'
    start = source.index(marker)
    begin = source.index('{', start)
    depth = 0
    for end in range(begin, len(source)):
        if source[end] == '{':
            depth += 1
        elif source[end] == '}':
            depth -= 1
            if depth == 0:
                return source[start:end + 1]
    raise RuntimeError('unterminated actual method')


PREFIX = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include "cores/VideoPlayer/VideoRenderers/RenderLifecycle.h"
#include <cerrno>
#include <chrono>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "utils/AMLDecoderPts.h"
constexpr int UNIT_FREQ = 96000;
constexpr int STREAM_TYPE_STREAM = 1;
constexpr int AV_CODEC_ID_HEVC = 1, AV_CODEC_ID_VC1 = 2, AV_CODEC_ID_WMV3 = 3, AV_CODEC_ID_H264 = 4;
constexpr int DVP_FLAG_DROPPED = 1, DVP_FLAG_INTERLACED = 2, DVP_FLAG_STREAM_CORRUPTION = 4;
constexpr int MIN_DECODER_VIDEO_RATE = 1, MAX_DECODER_VIDEO_RATE = 96000;
constexpr int LOGERROR = 1, LOGWARNING = 2, LOGDEBUG = 3, LOGVIDEO = 4;
int errors=0;
struct CLog { template<typename... T> static void Log(int level,T&&...) {if(level==LOGERROR) ++errors;} };
#include "cores/VideoPlayer/MPEG2Cadence.h"
struct VideoPicture
{
  int iFlags = 0, amlFrameL5 = 0;
  MPEG2OutputMode mpeg2OutputMode = MPEG2OutputMode::UNKNOWN;
  double iDuration = 0, iRepeatPicture = 0, dts = DVD_NOPTS_VALUE, pts = DVD_NOPTS_VALUE;
  std::shared_ptr<const void> amlDVSession;
  std::string stereoMode;
};
struct CDVDVideoCodec
{
  enum VCReturn { VC_NONE, VC_ERROR, VC_PICTURE, VC_EOF, VC_FLUSHED,
                  VC_FLUSHED_TIMEOUT, VC_BUFFER };
};
struct vdec_info { int frame_dur = 4004; int ratio_control = 0; };
struct Private
{
  struct { int dec_mode = 0; } gcodec;
  int vcodec = 0;
  std::atomic<int> video_rate{4004};
};
struct Dll
{
  int codec_get_vdec_info(int*, vdec_info* info) { *info = {}; return 0; }
};
struct Cache
{
  void GetPlayTimes(time_t& start, int64_t& current, int64_t& min, int64_t& max)
  { start = 0; current = min = max = 0; }
};
struct ProcessInfo
{
  struct { bool m_StereoInvert = false; } settings;
  void SetVideoDAR(double) {}
  auto& GetVideoSettings() { return settings; }
};
void aml_dv_backend_sample(std::shared_ptr<const void>&, uint64_t&, uint64_t&) {}
void aml_dv_tonemap_sample(int64_t&) {}
bool activeAreaPending=false,activeAreaHeld=false;
bool aml_subtitle_active_area_startup_held(const std::shared_ptr<const void>&){return activeAreaHeld;}
void aml_subtitle_active_area_startup_admitted(const std::shared_ptr<const void>&){activeAreaPending=false;}
void aml_subtitle_active_area_startup_complete(const std::shared_ptr<const void>&){activeAreaPending=false;activeAreaHeld=false;}
struct Session { bool AcquireDecoder() { return true; } };
class CAMLCodec
{
public:
  struct Frame { uint64_t pts; uint32_t index; bool interlaced; int liveL5=0; };
  std::deque<Frame> incoming, m_reorderQueue;
  Private storage;
  Private* am_private = &storage;
  Dll dll;
  Dll* m_dll = &dll;
  Cache m_dataCacheCore;
  ProcessInfo m_processInfo;
  Session m_session;
  struct { bool stills = false; int codec = AV_CODEC_ID_HEVC;
           double aspect = 1.78; std::string stereo_mode;
           std::shared_ptr<const void> subtitleProbeSource; } m_hints;
  @STILL_FRAME_DRAIN@
  bool m_opened = true, m_dvBackendPaused = false, m_stream_eof = false;
  bool m_drain = false, m_no_data_since_reset = false, m_buffer_level_ready = true;
  bool m_abort = false, m_inputEnded = false;
  bool m_keepMPEG2Progressive = false, m_repairTimestamps = false;
  float m_minimum_buffer_level = 10.0f, m_dataLevel = 0.0f;
  int m_speed = DVD_PLAYSPEED_NORMAL, m_decoder_drain_timeout = 5, m_decoder_timeout = 5;
  std::shared_ptr<const void> m_dvSession;
  uint64_t m_dvBackendEpoch = 0, m_dvBackendSampleTime = 0;
  int64_t m_tonemapSampleTime = 0;
  uint64_t m_prev_last_pts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  uint64_t m_last_pts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  uint64_t m_cur_pts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  uint32_t m_bufferIndex = 0;
  std::array<uint64_t, 8> m_outPtsRing{};
  size_t m_outPtsRingPos = 0, m_outPtsRingCount = 0, m_repairExcursionRun = 0;
  int m_vc1Interlace = -1;
  uint32_t m_vc1SkipConfirm = 0;
  bool m_vc1SkipRevert = false;
  int8_t m_vc1SkipHalf = 0;
  uint32_t m_repairStartPictures = 0, m_repairStartAnchorRun = 0;
  uint64_t m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  bool m_repairStartAnchored = false, m_repairCatchup = false;
  bool m_repairStartBehind = false;
  uint32_t m_repairStartVerifyRun = 0;
  bool m_vc1HasPts = false, m_vc1DtsOnly = false;
  uint64_t m_vc1DtsShifted = 0;
  uint32_t m_vc1DtsAlignFrames = 0, m_vc1DtsLeadCount = 0;
  struct Vc1DtsLead { uint64_t lead = 0; uint32_t frame = 0; };
  std::array<Vc1DtsLead, 16> m_vc1DtsLeads{};
  uint32_t m_vc1DtsVerifyRemaining = 0;
  uint32_t m_vc1DtsVerifyFrames = 0;
  uint8_t m_vc1DtsRecoveryRemaining = 0;
  unsigned m_vc1DtsOutputs = 0;
  uint64_t m_vc1PendingAnchor = UINT64_MAX;
  double m_repairFrameDuration = 0.0;
  double m_vc1DtsRemainder = 0.0;
  struct Vc1SkipSlot { uint64_t pts; uint64_t index; bool reordered; uint64_t inputTime = 0; };
  std::mutex m_vc1SkipMutex;
  std::deque<Vc1SkipSlot> m_vc1SkipSlots;
  void ClearVc1SkipSlots()
  {
    std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
    m_vc1SkipSlots.clear();
    m_vc1DtsOutputs = 0;
    m_vc1PendingAnchor = UINT64_MAX;
    m_vc1DtsRemainder = 0.0;
  }
  // Decoder-owned target; device and hold calls below are recording stubs.
  double m_prerollTarget = DVD_NOPTS_VALUE;
  std::chrono::system_clock::time_point m_tp_last_frame = std::chrono::system_clock::now();
  std::chrono::system_clock::time_point m_tp_drain_start = m_tp_last_frame;
  std::chrono::system_clock::time_point m_tp_input_ended = m_tp_last_frame;
  std::vector<uint64_t> holdDecodedPts;
  int holdPolls = 0, dequeues = 0;
  bool LifecyclePending() { return false; }
  bool ContinueLifecycle() { return true; }
  int bufferedBytes = 3145728;
  float GetBufferLevel() { return 100.0f * bufferedBytes / 15728640; }
  float GetBufferLevel(int chunk, int& data, int& free) {
    assert(!chunk);
    data = bufferedBytes;
    free = 15728640 - data;
    return GetBufferLevel();
  }
  void CheckVideoHold() { ++holdPolls; }
  // Recording stub: observes whether production admits this output to the
  // decoded-hold boundary. It does not implement route/provider/hold policy.
  void VideoHoldDecoded() { holdDecodedPts.push_back(m_cur_pts); }
  bool DrainHevcStill(float) { return false; }
  int DequeueBuffer()
  {
    if (incoming.empty()) return EAGAIN;
    m_reorderQueue.push_back(incoming.front());
    incoming.pop_front();
    ++dequeues;
    return 0;
  }
  void SetPrerollTarget(double target);
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture&);
};
void require(bool condition, const char* assertion)
{
  if (!condition)
  {
    std::cerr << "ASSERTION: " << assertion << '\n';
    std::exit(1);
  }
}
'''

HEADER = DEFAULT.with_suffix('.h').read_text()
PREFIX = PREFIX.replace('@STILL_FRAME_DRAIN@',
                        HEADER[HEADER.index('  struct StillFrameDrain'):HEADER.index('  // Green-flash mask state')])

ADMISSION = r'''
using namespace std::chrono_literals;
constexpr int VideoPlayer_VIDEO=2, CODEC_INTERLACED=1;
namespace MathUtils {bool FloatEquals(double a,double b,double t){return std::abs(a-b)<t;}}
namespace PLAYBACK_DIAGNOSTICS {bool Enabled(){return false;}int64_t NowUs(){return 0;}}
enum class EINTERLACEMETHOD {VS_INTERLACEMETHOD_NONE};
struct SStartMsg {bool lateVideoPts=false;std::shared_ptr<const void> subtitleProbeSource;uint64_t epoch=0;int player=0;double cachetime=0,cachetotal=0,timestamp=0;};
struct CDVDMsg {enum {PLAYER_AVCHANGE,PLAYER_STARTED};explicit CDVDMsg(int){}virtual ~CDVDMsg()=default;};
template<class T>struct CDVDMsgType:CDVDMsg {T value;CDVDMsgType(int t,T v):CDVDMsg(t),value(v){}};
struct CSysfsPath {
  static inline bool deinterlacer=false;
  explicit CSysfsPath(const char*){}
  bool Exists(){return deinterlacer;}
};
struct IDVDStreamPlayer {enum ESyncState {SYNC_STARTING,SYNC_WAITSYNC,SYNC_INSYNC};};
struct CRenderManager {
  struct BufferReservation {};
  int published=0,waits=0,capacity=1;
  CRenderLifecycle::Status status=CRenderLifecycle::Status::COMPLETED;
  auto Configure(const VideoPicture&,float,int,int,unsigned){return status;}
  int WaitForBuffer(BufferReservation&,bool&,std::chrono::milliseconds){++waits;return capacity;}
  bool AddVideoPicture(BufferReservation&,const VideoPicture&,int,bool&,EINTERLACEMETHOD,bool){++published;return true;}
  int delay=0;
  int GetDelay(){return delay;}
};
struct CVideoPlayerVideo:IDVDStreamPlayer {
  enum EOutputState {OUTPUT_NORMAL,OUTPUT_AGAIN,OUTPUT_ABORT,OUTPUT_DROPPED};
  bool m_waitForDiscPts=false;
  bool m_bAbortOutput=false,m_bFpsInvalid=false,m_stalled=false;
  double m_fFrameRate=24000./1001.;int m_speed=1000;
  uint64_t m_syncEpoch=7;ESyncState m_syncState=SYNC_STARTING;
  enum class DrainKind {NONE, STREAM_CHANGE};
  struct {DrainKind kind=DrainKind::NONE;} m_drain;
  VideoPicture m_picture;
  bool m_bStop=false;
  std::atomic<uint64_t> m_syncRequest{7};
  int m_iDroppedFrames=0;
  struct OutputTiming {double pts;bool hasTimestamp;};
  std::optional<OutputTiming> m_retryOutput;
  bool OutputFrame(double&,OutputTiming);
  struct Info {
    std::string stereo;
    struct Settings {int m_Orientation=0;EINTERLACEMETHOD m_InterlaceMethod=EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;} settings;
    std::string GetVideoStereoMode(){return stereo;}void SetVideoStereoMode(std::string v){stereo=v;}
    bool interlaced=false,hardware=true;
    bool GetVideoInterlaced(){return interlaced;}bool IsVideoHwDecoder(){return hardware;}
    Settings& GetVideoSettings(){return settings;}
    bool Supports(EINTERLACEMETHOD){return true;}
    EINTERLACEMETHOD GetDeinterlacingMethodDefault(){return EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;}
  } m_processInfo;
  struct {int orientation=0,hdrType=0,codec=AV_CODEC_ID_HEVC,codecOptions=0;
          std::shared_ptr<const void> subtitleProbeSource;}m_hints;
  struct Codec {unsigned GetAllowedReferences(){return 0;}}codec;
  Codec* m_pVideoCodec=&codec;
  struct {void Add(double){}void Flush(){}}m_ptsTracker;
  struct {void AddOutputDropGain(double,int){}}m_droppingStats;
  struct Clock {void UpdateFramerate(double){}double GetClock(double& t,bool){t=0;return 3633254000.;}}clock;
  Clock* m_pClock=&clock;
  struct {struct Counter{void Add(int64_t){}}capacity,publish;int capacityRejected=0;}m_diagnostics;
  struct Parent {bool late=false;double timestamp=0;int starts=0;void Put(std::shared_ptr<CDVDMsg> msg){if(auto p=std::dynamic_pointer_cast<CDVDMsgType<SStartMsg>>(msg)){++starts;late=p->value.lateVideoPts;timestamp=p->value.timestamp;assert(p->value.epoch==7);}}}m_messageParent;
  CRenderManager m_renderManager;
  void CalcFrameRate(){}int ProcessOverlays(const VideoPicture*,double){return 0;}
  void UpdateSubtitleProbe(const VideoPicture&){}
  void LogSyncTransition(const char*,double){}
  EOutputState OutputPicture(const VideoPicture*);
  void Accept(const VideoPicture& p) {
    m_picture=p;double frametime=0;
    OutputFrame(frametime,{p.pts+41708,true});
  }
};
@START@
@OUTPUT@
'''

TESTS = r'''
int main(int argc, char**)
{
  const bool observeOriginal = argc > 1;
  const auto target = uint64_t{3633254000};
  CAMLCodec codec;
  codec.SetPrerollTarget(static_cast<double>(target));
  codec.incoming = {{3626373000, 308, false}, {3626414000, 309, false},
                    {target, 310, false}, {3626456000, 311, false},
                    {target + 41708, 312, false}};
  VideoPicture picture;
  CVideoPlayerVideo player;
  const std::array<bool, 5> expectedDropped{true, true, false, true, false};
  for (size_t i = 0; i < expectedDropped.size(); ++i)
  {
    // Input's mutable wrapper flags: DROP for the first packet, cleared before
    // the delayed second preroll output; no assumed packet-output association.
    picture.iFlags = i == 0 ? DVP_FLAG_DROPPED : 0;
    const auto priorHoldCalls = codec.holdDecodedPts.size();
    const auto result = codec.GetPicture(picture);
    require(result == CDVDVideoCodec::VC_PICTURE, "actual_getpicture_returns_picture");
    require(codec.m_bufferIndex == 308 + i, "native_index_fifo_preserved");
    require(codec.dequeues == static_cast<int>(i + 1), "dequeue_bookkeeping_preserved");
    const bool dropped = picture.iFlags & DVP_FLAG_DROPPED;
    const bool admittedToHold = codec.holdDecodedPts.size() > priorHoldCalls;
    std::cout << "frame=" << i << " index=" << codec.m_bufferIndex
              << " pts=" << picture.pts << " dropped=" << dropped
              << " decoded_hold_admission=" << admittedToHold << std::endl;
    if (!observeOriginal) {
      const int beforePublished=player.m_renderManager.published;
      const int beforeWaits=player.m_renderManager.waits;
      player.Accept(picture);
      require(player.m_renderManager.published==beforePublished+!expectedDropped[i], "preroll_not_published_to_either_presenter");
      require(player.m_renderManager.waits==beforeWaits+!expectedDropped[i], "preroll_does_not_reserve_renderer_slot");
      require(player.m_messageParent.starts==(i<2?0:1), "startup_waits_for_target_frame");
    }
    if (observeOriginal)
    {
      require(!dropped, "original_erases_packet_drop_and_admits_all_frames");
      require(admittedToHold, "original_preroll_reaches_decoded_hold");
    }
    else
    {
      require(dropped == expectedDropped[i], "decoded_preroll_is_dropped_independent_of_input_flag");
      require(admittedToHold == !expectedDropped[i], "preroll_cannot_admit_decoded_hold");
    }
  }
  require(codec.holdPolls == 5, "hold_timeout_poll_preserved");
  require(codec.m_prerollTarget == static_cast<double>(target), "target_survives_first_eligible_output");
  if (!observeOriginal)
  {
    // A small disc still can drain below the startup fill threshold on SC2.
    // The decoder may already have the picture even without an EOF signal.
    for (bool drain : {false,true}) for (bool still : {false,true})
      for (bool empty : {false,true}) for (bool abort : {false,true})
      {
        CAMLCodec c;
        c.m_buffer_level_ready = false;
        c.m_hints.codec = AV_CODEC_ID_H264;
        c.m_hints.stills = still;
        c.m_drain = drain;
        c.m_no_data_since_reset = empty;
        c.m_abort = abort;
        c.incoming = {{target, 510, false}};
        const bool take = drain && still && !empty && !abort;
        VideoPicture output;
        require((c.GetPicture(output) == CDVDVideoCodec::VC_PICTURE) == take,
                "below_threshold_still_drain");
        require(c.dequeues == int(take) && c.incoming.empty() == take,
                "only_dequeue_fed_stills_during_drain");
      }
    // Repeated/paused chapter seeks, exact target, and a later reordered preroll.
    for (const auto floor : {uint64_t{4181510000}, uint64_t{1000000000}, uint64_t{8000000000}})
    {
      codec.SetPrerollTarget(static_cast<double>(floor));
      codec.m_speed = DVD_PLAYSPEED_PAUSE;
      codec.m_hints.stills = true;
      codec.m_drain = true;
      codec.m_buffer_level_ready = false; // drained HEVC still can also yield a picture
      codec.incoming = {{floor - 100000, 500, true}, {floor, 501, true},
                        {floor - 40000, 502, true}};
      codec.m_keepMPEG2Progressive = true;
      for (int i=0; i<3; ++i)
      {
        const auto holds = codec.holdDecodedPts.size();
        require(codec.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE, "paused_still_preroll_decodes");
        require(bool(picture.iFlags & DVP_FLAG_DROPPED) == (i != 1), "replacement_target_applies");
        require(bool(picture.iFlags & DVP_FLAG_INTERLACED), "dropped_interlace_flags_preserved");
        require(codec.holdDecodedPts.size() == holds + (i == 1), "only_eligible_still_admits_hold");
      }
    }
    // Reverse scan may legitimately visit output before the preceding chapter.
    codec.m_speed = -1000;
    codec.SetPrerollTarget(8000000000.);
    codec.incoming = {{7990000000, 599, false}};
    require(codec.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE &&
            !(picture.iFlags & DVP_FLAG_DROPPED), "reverse_scan_does_not_inherit_forward_floor");
    codec.SetPrerollTarget(DVD_NOPTS_VALUE);
    codec.incoming = {{42, 600, false}};
    require(codec.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE &&
            !(picture.iFlags & DVP_FLAG_DROPPED), "nonaccurate_seek_clears_old_floor");
    CAMLCodec ordinary;
    ordinary.incoming = {{3626373000, 401, true}};
    ordinary.m_keepMPEG2Progressive = true;
    VideoPicture p;
    require(ordinary.GetPicture(p) == CDVDVideoCodec::VC_PICTURE, "ordinary_output_preserved");
    require(!(p.iFlags & DVP_FLAG_DROPPED), "no_target_means_no_preroll_drop");
    require(p.iFlags & DVP_FLAG_INTERLACED, "interlace_flag_preserved");
    require(ordinary.holdDecodedPts.size() == 1, "ordinary_hold_admission_preserved");
    // A detector-owned pause can last longer than the five-second watchdog.
    CAMLCodec waiting;waiting.m_speed=DVD_PLAYSPEED_PAUSE;activeAreaPending=true;activeAreaHeld=true;
    for(int i=0;i<3;++i){
      waiting.m_tp_last_frame=std::chrono::system_clock::now()-std::chrono::seconds(10);
      const auto result=waiting.GetPicture(p);
      require(result!=CDVDVideoCodec::VC_FLUSHED_TIMEOUT,"startup_wait_is_not_decoder_stall");
    }
    waiting.incoming={{77,1,false}};
    require(waiting.GetPicture(p)==CDVDVideoCodec::VC_PICTURE,"startup_wait_allows_first_decode");
    activeAreaPending=false;activeAreaHeld=false;
    using Status=CRenderLifecycle::Status;
    const auto previousErrors=errors;
    {
      CVideoPlayerVideo disc;
      double frametime=0;
      disc.m_syncState=IDVDStreamPlayer::SYNC_INSYNC;
      disc.m_waitForDiscPts=true;
      disc.m_picture.pts=0;
      assert(disc.OutputFrame(frametime,{41708,false}));
      assert(!disc.m_messageParent.starts && disc.m_waitForDiscPts);
      disc.m_picture.pts=600000000;
      disc.m_renderManager.status=Status::PENDING;
      assert(disc.OutputFrame(frametime,{600041708,true}));
      assert(!disc.m_messageParent.starts && disc.m_waitForDiscPts);
      disc.m_renderManager.status=Status::COMPLETED;
      assert(disc.OutputFrame(frametime,disc.m_retryOutput.value()));
      assert(disc.m_messageParent.starts==1 && disc.m_messageParent.late);
      assert(disc.m_messageParent.timestamp==600041708 && !disc.m_waitForDiscPts);
      assert(disc.m_syncState==IDVDStreamPlayer::SYNC_INSYNC);
      assert(disc.OutputFrame(frametime,{600083416,true}));
      assert(disc.m_messageParent.starts==1);
    }
    {
      CVideoPlayerVideo replacement;
      double frametime=0;
      replacement.m_drain.kind=CVideoPlayerVideo::DrainKind::STREAM_CHANGE;
      replacement.m_renderManager.status=Status::PENDING;
      assert(replacement.OutputFrame(frametime,{5000000,true}));
      replacement.m_renderManager.status=Status::COMPLETED;
      assert(replacement.OutputFrame(frametime,replacement.m_retryOutput.value()));
      assert(replacement.m_renderManager.published==1 && !replacement.m_messageParent.starts);
      assert(replacement.m_syncState==IDVDStreamPlayer::SYNC_STARTING);
      replacement.m_drain={};
      assert(replacement.OutputFrame(frametime,{0,true}));
      assert(replacement.m_messageParent.starts==1 && replacement.m_messageParent.timestamp==0);
    }
    for (bool timestamp : {true,false}) {
      CVideoPlayerVideo delayed;
      auto& renderer=delayed.m_renderManager;
      delayed.m_picture.pts=0;
      renderer.status=Status::PENDING;
      double frametime=0;
      assert(delayed.OutputFrame(frametime,{41708,timestamp}));
      for(int i=0;i<114;++i)
        assert(delayed.OutputFrame(frametime,delayed.m_retryOutput.value()));
      assert(!renderer.waits && !renderer.published && !delayed.m_messageParent.starts);
      renderer.status=Status::COMPLETED;
      renderer.capacity=-1;
      assert(delayed.OutputFrame(frametime,delayed.m_retryOutput.value()));
      assert(!renderer.published && !delayed.m_messageParent.starts);
      renderer.capacity=1;
      assert(delayed.OutputFrame(frametime,delayed.m_retryOutput.value()));
      assert(!delayed.m_retryOutput && renderer.published==1);
      assert(delayed.m_messageParent.starts==1 && delayed.m_syncState==IDVDStreamPlayer::SYNC_WAITSYNC);
      assert(delayed.m_messageParent.timestamp==(timestamp ? 41708 : DVD_NOPTS_VALUE));
    }
    for(int reason : {0,1,2}) {
      CVideoPlayerVideo closing;
      closing.m_renderManager.status=Status::PENDING;
      closing.Accept(p);
      assert(closing.m_retryOutput);
      closing.m_renderManager.status=reason==0 ? Status::CANCELLED : Status::COMPLETED;
      if(reason==1) ++closing.m_syncRequest;
      if(reason==2) closing.m_bStop=true;
      double frametime=0;
      assert(!closing.OutputFrame(frametime,closing.m_retryOutput.value()));
      assert(!closing.m_retryOutput && !closing.m_messageParent.starts && !closing.m_renderManager.waits);
    }
    assert(errors==previousErrors);
    CVideoPlayerVideo failedRenderer;failedRenderer.m_renderManager.status=Status::FAILED;
    activeAreaPending=true;
    require(failedRenderer.OutputPicture(&p)==CVideoPlayerVideo::OUTPUT_ABORT,"failed_config_aborts_output");
    assert(errors==previousErrors+1);
    require(!activeAreaPending,"failed_config_resolves_probe_admission");
    waiting.m_tp_last_frame=std::chrono::system_clock::now()-std::chrono::seconds(10);
    require(waiting.GetPicture(p)==CDVDVideoCodec::VC_FLUSHED_TIMEOUT,"watchdog_returns_after_wait");
    activeAreaPending=true;activeAreaHeld=false;
    waiting.m_tp_last_frame=std::chrono::system_clock::now()-std::chrono::seconds(10);
    require(waiting.GetPicture(p)==CDVDVideoCodec::VC_FLUSHED_TIMEOUT,"unheld_admission_keeps_recovery");
    activeAreaHeld=true;waiting.m_speed=DVD_PLAYSPEED_NORMAL;
    waiting.m_tp_last_frame=std::chrono::system_clock::now()-std::chrono::seconds(10);
    require(waiting.GetPicture(p)==CDVDVideoCodec::VC_FLUSHED_TIMEOUT,"normal_speed_watchdog_preserved");
    activeAreaPending=false;

    // The Last Knight's shared FEL parser leaves 15395 bytes in a 15 MiB ring.
    // Only a complete padded end marker and an idle decoder can end this wait.
    CAMLCodec fel;
    fel.m_drain = fel.m_inputEnded = true;
    auto& still = fel.m_stillFrameDrain;
    using State = CAMLCodec::StillFrameDrain::State;
    const auto past = std::chrono::system_clock::now() - std::chrono::seconds(1);
    fel.m_tp_last_frame = fel.m_tp_input_ended = fel.m_tp_drain_start = past;
    still.state = State::DONE;
    still.pictureEmitted = true;
    fel.bufferedBytes = 15395;
    for (unsigned sent : {0u, 6u, 16383u}) {
      still.bytesWritten = sent;
      require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "ordinary_and_partial_writes_wait");
    }
    still.bytesWritten = 16384;
    fel.m_inputEnded = false;
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "temporary_drain_waits");
    fel.m_inputEnded = true;
    still.pictureEmitted = false;
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "no_output_yet_waits");
    still.pictureEmitted = true;
    fel.bufferedBytes = 16378;
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "unread_eos_nal_waits");
    for (int residual : {16377, 15395, 1}) {
      fel.bufferedBytes = residual;
      require(fel.GetPicture(p)==CDVDVideoCodec::VC_EOF, "only_fel_padding_after_idle");
    }
    fel.bufferedBytes = 15395;
    fel.m_tp_input_ended = std::chrono::system_clock::now();
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "input_end_starts_its_own_wait");
    fel.m_tp_input_ended = past;
    fel.incoming = {{target, 789, false}};
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_PICTURE, "reordered_picture_before_eof");
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_NONE, "late_picture_restarts_idle_wait");
    fel.m_tp_last_frame = past;
    require(fel.GetPicture(p)==CDVDVideoCodec::VC_EOF, "idle_after_late_picture");
  }
  std::cout << (observeOriginal ? "ORIGINAL BAD BOUNDARY REPRODUCED" : "NATIVE GETPICTURE PREROLL CHECKS PASS") << std::endl;
}
'''


def run(actual, setter, admission, observe=False, reject=False):
    with tempfile.TemporaryDirectory(prefix='aml-preroll-') as temp:
        out = Path(temp)
        cpp, binary = out / 'fixture.cpp', out / 'fixture'
        cpp.write_text(PREFIX + '\n' + setter + '\n' + actual + '\n' + admission + '\n' + TESTS)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-g', '-O1', '-fno-omit-frame-pointer', '-no-pie',
                        '-fsanitize=address,undefined', '-I'+str(ROOT / 'xbmc'), str(cpp), '-o', str(binary)], check=True)
        env = dict(os.environ, ASAN_OPTIONS=os.environ.get('ASAN_OPTIONS', 'detect_leaks=1:halt_on_error=1'),
                   UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
        result = subprocess.run([str(binary)] + (['observe-original'] if observe else []),
                                env=env, capture_output=True, text=True, timeout=20)
        if reject:
            assert result.returncode == 1 and 'ASSERTION:' in result.stderr, result.stderr
            assert 'AddressSanitizer' not in result.stderr and 'runtime error:' not in result.stderr
            assert 'LeakSanitizer' not in result.stderr, result.stderr
        else:
            assert result.returncode == 0, result.stderr
        print(result.stdout, end='')
        if reject:
            print('REJECTED:', result.stderr.strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', help='Git revision whose complete GetPicture must fail corrected checks')
    parser.add_argument('--observe-original', action='store_true')
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    source = DEFAULT.read_text()
    if args.baseline:
        source = subprocess.check_output(['git', 'show', args.baseline + ':' + CODEC], cwd=ROOT, text=True)
    actual = method(source)
    # Run the actual production setter, not a second implementation of the policy.
    import runpy
    extract = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']
    setter = extract(HEADER, 'void SetPrerollTarget(').replace('void SetPrerollTarget(', 'void CAMLCodec::SetPrerollTarget(')
    owner=(ROOT / 'xbmc/cores/VideoPlayer/VideoPlayerVideo.cpp').read_text()
    start=extract(owner, 'bool CVideoPlayerVideo::OutputFrame(')
    output=extract(owner, 'CVideoPlayerVideo::EOutputState CVideoPlayerVideo::OutputPicture(')
    admission=ADMISSION.replace('@START@',start).replace('@OUTPUT@',output.replace('#if defined(HAS_LIBAMCODEC)', '#if 1'))
    run(actual, setter, admission, observe=args.observe_original, reject=bool(args.baseline) and not args.observe_original)
    if args.negative_controls:
        controls = [
            ('reverse scan inherits floor', 'm_speed >= DVD_PLAYSPEED_PAUSE &&', ''),
            ('disabled decoded floor', '(videoPicture.pts == DVD_NOPTS_VALUE || videoPicture.pts < std::trunc(m_prerollTarget))', 'false'),
            ('eligible output clears target', '      VideoHoldDecoded();',
             '      VideoHoldDecoded(); m_prerollTarget = DVD_NOPTS_VALUE;'),
            ('preroll admits unsupported hold', '      videoPicture.iFlags |= DVP_FLAG_DROPPED;',
             '      videoPicture.iFlags |= DVP_FLAG_DROPPED; VideoHoldDecoded();'),
        ]
        for name, old, new in controls:
            assert actual.count(old) == 1, name
            run(actual.replace(old, new, 1), setter, admission, reject=True)
            print('Rejected negative control:', name)
    print('PASS: native GetPicture/setter and OutputPicture/start admission; recording hardware/renderer/hold boundaries')


if __name__ == '__main__':
    main()
