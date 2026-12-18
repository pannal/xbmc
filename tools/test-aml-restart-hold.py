#!/usr/bin/env python3
"""Production restart-hold, QBUF, poll and DQBUF-release fragment with real session
admission; device/sysfs, settings and clock ageing are controlled host inputs.
No hardware or scanout acceptance. --baseline-dqbuf replaces only the successful
DQBUF fragment with the requested old revision to reproduce its early release.
--baseline-unsupported demonstrates the receipt-only revision delaying an
explicitly unsupported route instead of preserving first-DQBUF compatibility.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CODEC = 'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.cpp'

def function(s, sig):
    a = s.index(sig); b = s.index('{', a) + 1; depth = 1
    while depth:
        depth += (s[b] == '{') - (s[b] == '}'); b += 1
    return s[a:b]

PRELUDE = r'''
#include "cores/VideoPlayer/DVDCodecs/Video/AMLSession.h"
#include "utils/AMLVideoMute.h"
#include "utils/AMLFrameL5.h"
#include <cassert>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <linux/videodev2.h>
#include <memory>
#include <poll.h>
#include <string>
#include <thread>
#include <sstream>
#include "cores/VideoPlayer/Interface/TimingConstants.h"
constexpr int DVP_FLAG_DROPPED=4,DVP_FLAG_INTERLACED=8;
enum class MPEG2OutputMode {UNKNOWN,INTERLACED_FIELD,PROGRESSIVE};
constexpr int LOGDEBUG=0, LOGVIDEO=0, LOGERROR=0, LOGAVTIMING=0;
static std::string lastReleaseReason;
struct CLog {template<class... T> static void Log(int,int,const char* format,T&&... args){Log(0,format,std::forward<T>(args)...);}
 template<class... T> static void Log(int,const char* format,T&&... args) {
 if(strstr(format,"HoldVideo - release")){std::ostringstream out;if constexpr(sizeof...(args)>0){(out<<...<<args);}lastReleaseReason=out.str();}
}};
struct CSettings {static constexpr int SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE_SETTLE=0, SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE=1, SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE_DV_ONLY=2;};
struct Settings {bool master=true,dvOnly=false,settle=false;int GetInt(const char*) {return 0;} bool GetBool(int id) {return id==1?master:id==2?dvOnly:settle;} Settings* GetSettings(){return this;}} settings;
enum class StreamHdrType {HDR_TYPE_NONE,HDR_TYPE_DOLBYVISION};
struct Graphics {double GetFPS(){return 24.;} Graphics& GetGfxContext(){return *this;}} graphics;
struct CServiceBroker {static Settings* GetSettingsComponent(){return &settings;} static Graphics* GetWinSystem(){return &graphics;}};
@DV_TRANSITION@
static bool muted; static unsigned unmutes;
static std::function<void()> muteHook;
void aml_video_mute(bool mute){if(muteHook)muteHook();muted=mute;if(!mute)++unmutes;}
CAMLVideoMute& aml_video_mute_controller(){static CAMLVideoMute c(aml_video_mute);return c;}
static std::string receiptPath,routePath;
static int nextQbuf=0, nextPoll=1; static unsigned qbufs; static short nextEvents=POLLOUT;
struct Device {int IOControl(unsigned long op,v4l2_buffer*){assert(op==VIDIOC_QBUF);++qbufs;errno=EIO;return nextQbuf;}};
int fixture_poll(pollfd* fds,nfds_t n,int timeout){assert(n==1&&timeout==50);fds[0].revents=nextEvents;return nextPoll;}
#define poll fixture_poll
std::mutex pollSyncMutex;
struct {void Set(){}} g_aml_sync_event;
@PTS_BASE@
class CAMLCodec {
public:
 CAMLSession m_session;
 std::shared_ptr<const void> m_dvSession=std::make_shared<const int>(1);
 std::shared_ptr<const void> m_videoMuteOwner;
 bool m_videoHoldDVWaiting=false;
 struct {StreamHdrType hdrType=StreamHdrType::HDR_TYPE_NONE;}m_hints;
 bool VideoRestartHoldWanted() const;
 std::mutex m_presentationMutex,m_videoHoldMutex;
 bool m_presentationActive=true,m_videoHoldActive=false;
 uint64_t m_presentationGeneration=1,m_videoHoldProviderEpoch=0,m_videoHoldDecodedEpoch=0;
 int m_videoHoldTimeoutMs=3000,m_pollDevice=7;
 std::chrono::steady_clock::time_point m_videoHoldStart;
 std::unique_ptr<Device> m_amlVideoFile=std::make_unique<Device>();
 struct Frame {uint64_t pts,index;bool interlaced=false;AML_FRAME_L5::Bounds liveL5;}; std::deque<Frame> m_reorderQueue;
 uint64_t m_prev_last_pts=0,m_last_pts=0,m_cur_pts=0,m_bufferIndex=0;
 double m_prerollTarget=DVD_NOPTS_VALUE;
 bool m_keepMPEG2Progressive=false;
 int m_speed=DVD_PLAYSPEED_NORMAL;
 bool m_lifecycleFailed=false,m_speedPending=false;
 int m_requestedSpeed=DVD_PLAYSPEED_NORMAL;
 void SetSpeed(int speed){m_speed=speed;m_speedPending=false;}
 bool Service(){@IDLE_SERVICE@}
 bool VideoHoldDVReady();
 void StartupHold(){@STARTUP_HOLD@}
 void HandoffVideoHold();void HoldVideo(bool);void CheckVideoHold();void VideoHoldDecoded();
 void ReleaseVideoHoldLocked(const char* reason="cancel");
 @PRESENTATION_TYPES@
 static bool ReadVideoPresentation(VideoPresentation&);
 int PollFrame(const CAMLSession::Permit&);
 int ReleaseFrame(uint32_t,uint64_t,const CAMLSession::Permit&,bool=false);
 void DQBuf(){m_reorderQueue.push_back({5,3,false,{}});struct {int iFlags=0;double dts=0,pts=0;MPEG2OutputMode mpeg2OutputMode=MPEG2OutputMode::UNKNOWN;AML_FRAME_L5::Bounds amlFrameL5;} videoPicture; @DQBUF@ (void)videoPicture;}
 void Open(){auto r=m_session.Fence();assert(m_session.BeginMutation(r));assert(m_session.Complete(r,true));}
 void Reset(){auto r=m_session.Fence();assert(m_session.BeginMutation(r));HoldVideo(VideoRestartHoldWanted());assert(m_session.Complete(r,true));}
 void Submit(bool drop=false){auto p=m_session.Acquire(m_session.Epoch(),drop);assert(p);ReleaseFrame(3,1,p,drop);}
 void Poll(){auto p=m_session.Acquire(m_session.Epoch());assert(p);PollFrame(p);}
};
'''
TESTS = r'''
void receipt(const char* text){std::ofstream out(receiptPath);out<<text;}
void routeReceipt(const char* text){std::ofstream out(routePath);out<<text;}
void age(CAMLCodec& c){c.m_videoHoldStart-=std::chrono::seconds(4);}
void idleCases(CAMLCodec& c){
 // No GetPicture, DQBUF, submission or PollFrame: the player-loop service
 // alone must release the abandoned active hold, including DV's own budget.
 c.Reset();age(c);
 aml_video_mute_controller().Expire(std::chrono::steady_clock::now()+std::chrono::seconds(60));
 assert(muted && "GUI expiry does not own active codec hold");
 auto native=CAMLSession::FenceNative();assert(native);
 assert(c.Service());assert(muted && "idle service respects native fence");
 assert(CAMLSession::CancelNative(native));
 auto display=CAMLSession::FenceDisplay();assert(display);
 assert(!c.Service());assert(muted && "idle service respects display fence");
 assert(CAMLSession::TryBeginDisplay(display));
 assert(CAMLSession::EndDisplay(display,CAMLSession::DisplayPhase::READY));
 c.m_lifecycleFailed=true;assert(!c.Service());assert(muted);
 c.m_lifecycleFailed=false;assert(c.Service());
 assert(!muted && lastReleaseReason=="timeout" && "idle service expires hold without a frame");
 s_dvOutputTransition=std::make_shared<AMLDVOutputTransition>(c.m_dvSession,0);
 c.Reset();age(c);assert(c.Service());assert(muted && "idle service preserves DV budget");
 age(c);assert(c.Service());
 assert(!muted && lastReleaseReason=="DV output timeout");
 s_dvOutputTransition.reset();
 puts("PASS idle hold: no-frame expiry, native/display/failed-session fencing and bounded DV transition");
}
void dvCases(CAMLCodec& c){
 // Early application and unsupported decode do not expose the bypass interval.
 s_dvOutputTransition=std::make_shared<AMLDVOutputTransition>(c.m_dvSession, 0);
 c.Reset();receipt("1 51 51");c.Submit();c.Poll();
 assert(muted && "applied frame must wait for DV output");
 routeReceipt("1 51 200 2 0");c.DQBuf();
 assert(muted && "unsupported decode must wait for DV output");
 age(c);c.Poll();assert(muted && "DV fallback has its own bounded transition budget");
 // A programmed output still waits for the renderer's explicit completion.
 s_dvOutputTransition->programmed=true;c.Poll();assert(muted);
 auto old=std::shared_ptr<const void>(std::make_shared<const int>(7));
 aml_dv_complete_output_transition(old);c.Poll();assert(muted);
 aml_dv_complete_output_transition(c.m_dvSession);c.Poll();
 assert(!muted && lastReleaseReason=="legacy unsupported route" && "sole decoded paused frame survives output completion");
 std::remove(routePath.c_str());
 s_dvOutputTransition=std::make_shared<AMLDVOutputTransition>(c.m_dvSession, 0);
 c.Reset();receipt("1 52 52");c.Submit();age(c);c.Poll();assert(muted);
 s_dvOutputTransition->programmed=true;aml_dv_complete_output_transition(c.m_dvSession);c.Poll();
 assert(!muted && lastReleaseReason=="applied replacement" && "sole submitted paused frame survives output completion");
 // Completion before the first poll still starts a new frame-receipt budget.
 s_dvOutputTransition=std::make_shared<AMLDVOutputTransition>(c.m_dvSession, 0);
 c.Reset();age(c);s_dvOutputTransition->programmed=true;aml_dv_complete_output_transition(c.m_dvSession);
 c.Poll();assert(muted && "display work must not consume replacement budget");
 age(c);c.Poll();assert(!muted && lastReleaseReason=="timeout");
 // Lost renderer, decoder error, close and repeated reset remain bounded.
 s_dvOutputTransition=std::make_shared<AMLDVOutputTransition>(c.m_dvSession, 0);
 c.Reset();age(c);age(c);c.Poll();
 assert(!muted && lastReleaseReason=="DV output timeout" && "abandoned DV transition cannot hang blackout");
 c.Reset();c.HoldVideo(false);assert(!muted && lastReleaseReason=="cancel");
 c.Reset();receipt("1 53 53");c.Submit();c.Reset();
 s_dvOutputTransition->programmed=true;aml_dv_complete_output_transition(c.m_dvSession);c.Poll();
 assert(muted && "DV completion does not revive pre-reset receipt");
 c.Submit();c.Poll();assert(!muted);
 puts("PASS DV blackout: pending/failed output gate, supported/unsupported sole frame, replacement budget, reset/cancel and bounded recovery");
}
void routeCases(CAMLCodec& c){
 // One paused/still replacement: route classification can arrive after QBUF,
 // and only the current route-generation receipt permits supported release.
 c.Reset();receipt("1 20 0");routeReceipt("1 20 100 0 0");c.DQBuf();c.Submit();c.Poll();assert(muted && "unknown route is not unsupported");
 routeReceipt("1 20 101 1 0");c.Poll();assert(muted);
 routeReceipt("1 20 101 1 100");c.Poll();assert(muted && "stale route must stay blank"); // older supported route completed
 routeReceipt("1 20 101 1 101");c.Poll();assert(!muted&&lastReleaseReason=="applied replacement");
 // Explicit unsupported restores the prior first-DQBUF boundary. Neither a
 // submission nor a serialized nonzero stale token alone is decoded evidence.
 c.Reset();receipt("1 21 0");routeReceipt("1 21 102 2 102");c.Submit();c.Poll();assert(muted && "unsupported is not applied proof");
 c.DQBuf();assert(!muted&&lastReleaseReason=="legacy unsupported route");
 // Requery paused frames; UNKNOWN and zero must never select compatibility.
 c.Reset();receipt("1 22 0");routeReceipt("1 22 103 0 0");c.DQBuf();c.Poll();assert(muted);
 routeReceipt("1 22 104 2 0");c.Poll();assert(!muted&&lastReleaseReason=="legacy unsupported route");
 // Do not cache unsupported from QBUF across a route change to supported.
 c.Reset();receipt("1 23 0");routeReceipt("1 23 105 2 0");c.Submit();c.Poll();assert(muted);
 routeReceipt("1 23 106 1 0");c.DQBuf();c.Poll();assert(muted && "DQBUF cannot release supported route");
 routeReceipt("1 23 106 1 105");c.Poll();assert(muted);
 routeReceipt("1 23 106 1 106");c.Poll();assert(!muted&&lastReleaseReason=="applied replacement");
 // Unsupported evidence from a different provider cannot discharge a hold.
 c.Reset();receipt("1 24 0");routeReceipt("1 24 107 0 0");c.DQBuf();
 routeReceipt("1 25 108 2 0");c.Poll();assert(muted && "poll rejects replaced decoded provider");
 c.DQBuf();assert(muted && "DQBUF rejects replaced decoded provider");age(c);c.Poll();assert(!muted&&lastReleaseReason=="timeout");
 // Renewal cancels old decoded eligibility as well as accepted submissions.
 c.Reset();routeReceipt("1 26 109 0 0");c.DQBuf();c.Reset();
 routeReceipt("1 26 110 2 0");c.Poll();assert(muted && "renewal clears decoded eligibility");
 routeReceipt("1 27 111 2 0");c.Poll();assert(muted);c.DQBuf();assert(!muted);
 // Missing handle/frame, unregister, malformed protocol and true failures keep
 // the cap; a present malformed route file cannot fall through to a legacy ack.
 for(const char* bad:{"", "1", "broken", "2 28 112 2 0", "1 0 112 2 0", "1 28 0 2 0", "1 28 112 3 0",
                     "1 28 112 2 0 extra", "1 -1 112 2 0", "1 28 112 2 0\n1 28 112 2 0"}){
  c.Reset();receipt("1 28 28");routeReceipt(bad);c.DQBuf();c.Submit();c.Poll();assert(muted);
  age(c);c.Poll();assert(!muted&&lastReleaseReason=="timeout");
 }
 c.Reset();routeReceipt("1 29 113 1 0");c.DQBuf();c.Submit();c.Poll();assert(muted);
 age(c);c.Poll();assert(!muted&&lastReleaseReason=="timeout");
 c.Reset();routeReceipt("1 30 114 0 0");c.DQBuf();c.HoldVideo(false);assert(!muted&&lastReleaseReason=="cancel");
 std::remove(routePath.c_str());
 puts("PASS route capability: explicit unsupported decoded fallback, zero/unknown fail-closed, route/provider changes, sole paused/still frame, renewal and failure cap");
}
int main(int argc,char** argv){
 assert(argc==2);receiptPath=argv[1];routePath=receiptPath+".route";
 CAMLCodec c;c.Open();receipt("1 8 0");c.HoldVideo(true);c.DQBuf();
 assert(muted && c.m_videoHoldActive && "DQBUF is not applied proof"); // old GetPicture releases here
 c.Poll();assert(muted); // old/pacing wake without accepted submission
 receipt("1 8 8");c.Submit(true);c.Poll();assert(muted && "drop does not arm receipt"); // drop never arms
 nextQbuf=-1;c.Submit();c.Poll();assert(muted && "failed QBUF does not arm receipt");nextQbuf=0;
 c.m_presentationActive=false;c.Submit();c.Poll();assert(muted);c.m_presentationActive=true;
 {auto p=c.m_session.Acquire(c.m_session.Epoch());c.ReleaseFrame(3,99,p);}c.Poll();assert(muted);
 {CAMLSession other;auto r=other.Fence();assert(other.BeginMutation(r));assert(other.Complete(r,true));
 auto p=other.Acquire(other.Epoch());c.ReleaseFrame(3,1,p);}c.Poll();assert(muted);
 receipt("1 8 0");c.Submit();c.Poll();assert(muted && "successful QBUF still needs applied proof");
 receipt("1 7 7");c.Poll();assert(muted && "receipt must match submitted provider"); // stale provider receipt
 receipt("1 9 9");c.Poll();assert(muted); // replaced provider receipt
 receipt("1 8 8");c.Poll();assert(!muted&&unmutes==1 && "paused poll observes receipt"); // paused first frame, no second DQBUF
 c.Reset();receipt("1 10 0");c.Submit();c.Reset();
 receipt("1 10 10");c.Poll();assert(muted && "renewal clears submitted eligibility"); // prior seek's completion
 receipt("1 11 0");c.Submit();c.Poll();assert(muted);
 receipt("1 11 11");c.Poll();assert(!muted&&unmutes==2);
 for(const char* bad:{"", "1", "broken", "2 12 12", "1 0 0"}){
  c.Reset();receipt(bad);c.Submit();c.Poll();assert(muted);age(c);c.Poll();assert(!muted);
 }
 c.Reset();receipt("1 13 0");c.Submit();age(c);c.CheckVideoHold();assert(!muted); // decoder-side cap
 c.Reset();c.HoldVideo(false);assert(!muted); // close/settings-off cancellation
 receipt("1 13 13");c.Poll();assert(!muted);
 // A concurrent release cannot cross renewed hold ownership. The mute write is
 // inside the same lock as epoch/deadline changes, not an atomic bool-only fix.
 c.Reset();receipt("1 14 14");c.Submit();
 std::promise<void> entered,finish;auto ready=finish.get_future().share();
 std::atomic<int> calls{0};muteHook=[&]{if(calls.fetch_add(1)==0){entered.set_value();ready.wait();}};
 auto release=std::async(std::launch::async,[&]{c.CheckVideoHold();});entered.get_future().wait();
 auto renew=std::async(std::launch::async,[&]{c.HoldVideo(true);});
 assert(renew.wait_for(std::chrono::milliseconds(20))==std::future_status::timeout);
 finish.set_value();release.get();renew.get();muteHook={};assert(muted&&c.m_videoHoldProviderEpoch==0);
 c.HoldVideo(false);
 routeCases(c);
 dvCases(c);
 idleCases(c);
 // A failed restart's handoff must not pulse unmute before a replacement.
 c.HoldVideo(true);const unsigned before=unmutes;
 c.HandoffVideoHold();assert(muted&&!c.m_videoHoldActive&&unmutes==before);
 const auto lease=aml_video_mute_controller().HandoffGeneration();assert(lease);
 c.HoldVideo(false);assert(muted&&unmutes==before); // old decoder destruction
 CAMLCodec next;next.StartupHold();
 aml_video_mute_controller().Presented(lease,true,true,false);assert(muted);
 next.HoldVideo(false);assert(!muted&&unmutes==before+1);
 c.HoldVideo(true);c.HandoffVideoHold();
 aml_video_mute_controller().Expire(std::chrono::steady_clock::now()+std::chrono::seconds(7));
 assert(!muted && "abandoned restart handoff expires");
 c.HoldVideo(true);c.HandoffVideoHold();settings.master=false;
 next.StartupHold();assert(!muted&&!aml_video_mute_controller().HandoffGeneration());
 settings.master=true;

 settings.master=false;c.Reset();assert(!muted);c.Submit();c.Poll();assert(!muted);
 settings.master=true;settings.dvOnly=true;c.Reset();assert(!muted);
 c.m_hints.hdrType=StreamHdrType::HDR_TYPE_DOLBYVISION;c.Reset();assert(muted);c.HoldVideo(false);
 settings.settle=true;c.Reset();assert(muted);c.HoldVideo(false); // existing opt-in assertion settle only
 settings.dvOnly=false;settings.settle=false;c.m_hints.hdrType=StreamHdrType::HDR_TYPE_NONE;
 c.Reset();assert(muted);settings.master=false;c.Reset();assert(!muted); // live disable cancels existing hold
 puts("PASS restart hold: DQBUF/QBUF/poll separation, stale/drop/failure guards, epochs, paused frame, timeout/cancel, serialized ownership");
}
'''

def decoder_pts_base(source):
    """The production decoder pts base block, if the source has one."""
    start = source.find('namespace\n{\n// The decoder takes 0 as no pts')
    if start < 0:
        return ''
    end = source.index('} // namespace\n', start) + len('} // namespace\n')
    # A fixture may not call every helper.
    return source[start:end].replace('\ndouble ', '\n[[maybe_unused]] double ') + '\n'


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--negative-controls',action='store_true')
    p.add_argument('--baseline-dqbuf')
    p.add_argument('--baseline-unsupported')
    args=p.parse_args();s=(ROOT/CODEC).read_text()
    if args.baseline_unsupported:
        s=subprocess.check_output(['git','show',f'{args.baseline_unsupported}:{CODEC}'],cwd=ROOT,text=True)
    dq=s
    if args.baseline_dqbuf:
        dq=subprocess.check_output(['git','show',f'{args.baseline_dqbuf}:{CODEC}'],cwd=ROOT,text=True)
    body=function(dq,'CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(')
    dq=body[body.index('    m_prev_last_pts ='):body.index('    // Frame mode:')]
    # The eligibility call now follows finalized PTS and preroll classification.
    # Execute that production fragment too; old-baseline mode retains its old call.
    if 'VideoHoldDecoded();' not in dq:
        dq += body[body.index('    videoPicture.dts ='):body.index('    const int infoResult =')]
    methods='\n'.join(function(s,sig) for sig in [
        'bool CAMLCodec::VideoRestartHoldWanted(', 'void CAMLCodec::HoldVideo(', 'bool CAMLCodec::ReadVideoPresentation(',
        'void CAMLCodec::VideoHoldDecoded(', 'void CAMLCodec::HandoffVideoHold(',
        'bool CAMLCodec::VideoHoldDVReady(', 'void CAMLCodec::ReleaseVideoHoldLocked(', 'void CAMLCodec::CheckVideoHold(',
        'int CAMLCodec::ReleaseFrame(', 'int CAMLCodec::PollFrame('] if sig in s)
    methods=methods.replace('"/sys/class/video/presentation_state"','receiptPath').replace('"/sys/class/video/presentation_route_state"','routePath')
    assert 'CheckVideoHold();' in function(s,'CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(')
    if not args.baseline_unsupported:
        assert 'HandoffVideoHold();' in function(s,'bool CAMLCodec::ContinueLifecycle(')
        assert 'HoldVideo(false);' not in function(s,'void CAMLCodec::CloseDecoderInternal(')
    assert 'HoldVideo(VideoRestartHoldWanted());' in function(s,'void CAMLCodec::ResetInternal(')
    header=(ROOT/'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h').read_text()
    types=function(header,'enum class VideoPresentationRoute')+';\n'+function(header,'struct VideoPresentation\n')+';'
    aml=(ROOT/'xbmc/utils/AMLUtils.cpp').read_text()
    dv=function(aml,'struct AMLDVOutputTransition')+';\nstatic std::shared_ptr<AMLDVOutputTransition> s_dvOutputTransition;\n'
    dv+=function(aml,'bool aml_dv_output_transition_pending(')+function(aml,'void aml_dv_complete_output_transition(')
    startup=function(s,'bool CAMLCodec::OpenDecoderInternal(')
    startup=startup[startup.index('  if (VideoRestartHoldWanted())'):startup.index('  am_packet_init(')]
    idle=function(s,'bool CAMLCodec::ContinueLifecycle(')
    idle=function(idle,'if (m_lifecycle == Lifecycle::NONE)')
    idle=idle[idle.index('{')+1:-1]
    prelude=PRELUDE.replace('@IDLE_SERVICE@',idle).replace('@STARTUP_HOLD@',startup).replace('@DQBUF@',dq).replace('@PRESENTATION_TYPES@',types).replace('@DV_TRANSITION@',dv).replace('@PTS_BASE@',decoder_pts_base(s))
    tests=TESTS
    if args.baseline_unsupported:
        prelude=prelude.replace('static bool ReadVideoPresentation(VideoPresentation&);','static bool ReadVideoPresentation(uint64_t&,uint64_t&);').replace('void ReleaseVideoHoldLocked(const char* reason="cancel");','void ReleaseVideoHoldLocked();')
        tests=r'''int main(int argc,char** argv){assert(argc==2);receiptPath=argv[1];routePath=receiptPath+".route";
        {std::ofstream out(receiptPath);out<<"1 40 0";}{std::ofstream out(routePath);out<<"1 40 120 2 0";}
        CAMLCodec c;c.Open();c.HoldVideo(true);c.DQBuf();assert(!muted && "confirmed unsupported should retain first-DQBUF compatibility");}'''
    source=prelude+methods+tests
    with tempfile.TemporaryDirectory(prefix='aml-restart-hold-') as d:
        d=Path(d)
        def run(source,expected=None):
            (d/'test.cpp').write_text(source)
            cmd=[os.environ.get('CXX','g++'),'-std=c++17','-pthread','-Wall','-Wextra','-Werror',
                 '-I',str(ROOT/'xbmc'),str(d/'test.cpp'),'-o',str(d/'test')]
            if expected is None:cmd+=['-fsanitize=address,undefined','-fno-omit-frame-pointer']
            subprocess.run(cmd,check=True)
            for receipt_file in (d/'receipt', d/'receipt.route'):
                receipt_file.unlink(missing_ok=True)
            r=subprocess.run([str(d/'test'),str(d/'receipt')],capture_output=True,text=True,timeout=15,
                             env={**os.environ,'UBSAN_OPTIONS':'halt_on_error=1'})
            if expected is not None:
                assert r.returncode and 'Assertion' in r.stderr and expected in r.stderr,r.stderr
            else:
                print(r.stdout,end='');assert r.returncode==0,r.stderr
        run(source)
        if args.negative_controls:
            for name,old,new,expected in [
                ('idle hold service missing', '        CheckVideoHold();', '        (void)0;', 'idle service expires hold without a frame'),
                ('idle service bypasses native fence', '      if (operation)\n        CheckVideoHold();', '      CheckVideoHold();', 'idle service respects native fence'),
                ('receipt bypasses DV gate','  if (!VideoHoldDVReady())\n    return;','','applied frame must wait for DV output'),
                ('decoded bypasses DV gate','if (outputReady && state.epoch','if ((outputReady || true) && state.epoch','unsupported decode must wait for DV output'),
                ('no post-transition budget','    m_videoHoldDVWaiting = false;\n    m_videoHoldStart = std::chrono::steady_clock::now();','    m_videoHoldDVWaiting = false;','sole decoded paused frame survives output completion'),
                ('unbounded transition','      ReleaseVideoHoldLocked("DV output timeout");','      (void)0;','abandoned DV transition cannot hang blackout'),
                ('forget paused receipt','    m_videoHoldDVWaiting = false;\n    m_videoHoldStart =','    m_videoHoldProviderEpoch = m_videoHoldDecodedEpoch = 0;\n    m_videoHoldDVWaiting = false;\n    m_videoHoldStart =','sole decoded paused frame survives output completion'),
                ('DQBUF releases old frame',dq,dq+'HoldVideo(false);','DQBUF is not applied proof'),
                ('generic poll means applied','state.applied == state.epoch','true','successful QBUF still needs applied proof'),
                ('provider mismatch accepted','state.epoch == m_videoHoldProviderEpoch','m_videoHoldProviderEpoch != 0','receipt must match submitted provider'),
                ('drop arms receipt','else if (!drop)','else','drop does not arm receipt'),
                ('failed QBUF arms receipt','else if (!drop)','if (!drop)','failed QBUF does not arm receipt'),
                ('renewal retains prior submission','m_videoHoldProviderEpoch = 0;','// keep previous submission','renewal clears submitted eligibility'),
                ('paused poll does not observe receipt','\n  CheckVideoHold();','\n  // no receipt check','paused poll observes receipt'),
                ('zero means unsupported','state.route = static_cast<VideoPresentationRoute>(support);','state.route = applied == 0 ? VideoPresentationRoute::UNSUPPORTED : static_cast<VideoPresentationRoute>(support);','unknown route is not unsupported'),
                ('unsupported claims applied','state.route == VideoPresentationRoute::SUPPORTED && generation != 0','generation != 0','unsupported is not applied proof'),
                ('stale route applied accepted','applied == generation','applied != 0','stale route must stay blank'),
                ('DQBUF stale unsupported provider accepted','state.epoch == m_videoHoldDecodedEpoch','true','DQBUF rejects replaced decoded provider'),
                ('renewal retains decoded frame','m_videoHoldDecodedEpoch = 0;','// keep previous decoded frame','renewal clears decoded eligibility'),
                ('DQBUF releases supported route','state.route == VideoPresentationRoute::UNSUPPORTED','state.route != VideoPresentationRoute::UNKNOWN','DQBUF cannot release supported route'),
                ('poll stale unsupported provider accepted',
                 'state.route == VideoPresentationRoute::UNSUPPORTED &&\n        state.epoch == m_videoHoldDecodedEpoch',
                 'state.route == VideoPresentationRoute::UNSUPPORTED && m_videoHoldDecodedEpoch != 0',
                 'poll rejects replaced decoded provider'),
            ]:
                assert old in source;run(source.replace(old,new,1),expected);print('Rejected:',name)
if __name__=='__main__':main()
