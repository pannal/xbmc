#!/usr/bin/env python3
"""Execute production application loop and GLES/AML present branches with synthetic time.
No full GUI, real input backend, OS CPU measurement or target proof.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(path, signature):
    source = (ROOT / path).read_text()
    start = source.index(signature)
    body = source.index('{', start)
    depth = 1
    end = body + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


HARNESS = r"""
#include "utils/AMLVideoMute.h"
#include "utils/GUIFrameTiming.h"
void aml_native_gui_osd_present(bool){}
void aml_refresh_preblack_expire(){}
CAMLVideoMute& aml_video_mute_controller(){static CAMLVideoMute c([](bool){});return c;}
#include <cassert>
#include <chrono>
#include <memory>
#include <mutex>
#include <vector>
#include <iostream>
#include "rendering/RenderResource.h"
#include "utils/PlaybackEndDiagnostics.h"
namespace fmt {template<class... T>std::string format(const char*,T...){return {};}}
inline void aml_end_display_diagnostics_pump(){}
namespace PERFORMANCE_CORES { inline void ApplyRenderThread() {} inline void MaintainRenderThread() {} }
struct CEGLContextUtils {struct SwapDiagnostics {bool attempted=false;int error=0;};};
using namespace std::chrono_literals;
struct Clock {
 static inline std::chrono::steady_clock::time_point now{};
 static auto Now(){return now;}
 static auto Us(){return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();}
};
static int sleeps,swaps,iterations,inputs;
static long long waited,inputAt=-1,inputHandled=-1;
static bool independent=true,renderGUI=true,dirty=false,videoLayer=true,stopInFrame=false,reject=false;
static int workUs=0;
static bool displayReady=true,syncPoll=false;static long long readyAt=-1;
static bool fallBack=false,inputDirty=false;
namespace KODI::TIME {void Sleep(std::chrono::milliseconds d){++sleeps;waited+=d.count()*1000;Clock::now+=d;}}
constexpr int LOGINFO=0,TMSG_PLAYLISTPLAYER_PLAY=0;
struct CLog {template<class... T>static void Log(int,const char*,T...) {}};
namespace PLAYLIST {enum Id{TYPE_MUSIC};}
struct CFileItemList{int Size(){return 0;}};
struct Params{CFileItemList list;CFileItemList& GetPlaylist(){return list;}};
struct Playlist{void Add(PLAYLIST::Id,CFileItemList&){} void SetCurrentPlaylist(PLAYLIST::Id){}};
struct Messenger{void PostMsg(int,int){}};
struct Gfx {int GetVideoResolution(){return 0;}bool IsFullScreenVideo(){return true;}};
struct Window {Gfx gfx;Gfx& GetGfxContext(){return gfx;}bool IsDisplayReadyForVideo(){return displayReady;}};
struct Manager {int GetActiveWindow(){return 10025;}};
struct Gui {Manager manager;Manager& GetWindowManager(){return manager;}};
struct CServiceBroker{
 static Gui* GetGUI(){static Gui gui;return &gui;}
 static Window* GetWinSystem(){static Window window;return &window;}
 static Params* GetAppParams(){static Params p;return &p;}
 static Playlist& GetPlaylistPlayer(){static Playlist p;return p;}
 static Messenger* GetAppMessenger(){static Messenger p;return &p;}
};
struct CApplicationPowerHandling {bool GetRenderGUI(){return renderGUI;}};
struct CRenderManager {std::shared_ptr<int> m_amlPresenter;bool IsVideoPresentationIndependent()const;};
struct IPlayer {virtual ~IPlayer()=default;virtual bool IsVideoPresentationIndependent()const{return false;}};
struct CVideoPlayer:IPlayer {CRenderManager m_renderManager;bool IsVideoPresentationIndependent()const override;};
struct CApplicationPlayer {
 std::shared_ptr<IPlayer> player;
 std::shared_ptr<const IPlayer> GetInternal()const{return player;}
 bool IsVideoPresentationIndependent()const;
};
@QUERIES@
struct IDispResource {void OnResetDisplay(){}};
enum class AMLHDMILinkSample {SKIPPED,UNCHANGED,CHANGED};
static AMLHDMILinkSample aml_hdmi_link_probe(const char*){return AMLHDMILinkSample::SKIPPED;}
static void aml_hdr10plus_vsif_hold(bool){}
using CCriticalSection=std::mutex;
struct CWinSystemAmlogicGLESContext {
 // Unarmed GUI A/B diagnostics are inert; the dedicated fixture exercises them.
 void GuiABFinish(const char*){}
 bool GuiABDraw(){return true;}
 void GuiABPresented(bool){}
 std::atomic<bool> m_hdrRefreshPending{false};
 void PollDisplayRecovery() {}
 void RefreshHDRCapabilities(){}
 bool m_delayDispReset=false,m_displayGeometryReady=true;
 struct Timer {bool IsTimePast(){return false;} std::chrono::milliseconds GetTimeLeft()const{return {};}}m_dispResetTimer;
 void SetDelayDispReset(bool active){m_delayDispReset=active;}
 bool DelayDispResetDone(){return m_dispResetTimer.IsTimePast();}
 CCriticalSection m_resourceSection;
 std::vector<IDispResource*>m_resources;
 struct Life {void Resume(){}bool Ready(){return true;}uint64_t Serial(){return 1;}}m_displayLifecycle;
 struct GL {bool TrySwapBuffers(CEGLContextUtils::SwapDiagnostics* = nullptr){++swaps;Clock::now+=10ms;return true;}}m_pGLContext;
 PresentResult m_presentResult=PresentResult::NOT_ATTEMPTED;
 int CaptureRenderTarget(){return 1;} bool CanRender(){return true;}
 bool IsRenderTargetCurrent(int){return true;}void ApplyPendingKernelSwitch(){}
 void ObserveEndDisplay(const char*,bool = false){}
 bool IsDisplayReadyForVideo(){return displayReady;}
 Gfx& GetGfxContext(){return CServiceBroker::GetWinSystem()->gfx;}
""" + (ROOT / 'tools/aml-linear-display.inc').read_text() + r"""
 bool aml_native_gui_needs_update(int){return false;}
 static constexpr int VNC_GUI_READY=1;
 static constexpr int MSG_NOSIGNAL=0;
 int send(int,const int*,int,int){std::abort();}
 uint64_t m_videoMuteHandoff{0};void MarkGuiDirty(){std::abort();}void PresentRenderImpl(bool rendered);
};
@AML@
struct CRenderSystemGLES:CWinSystemAmlogicGLESContext{
 void SetVSync(bool){}void PresentRender(bool rendered,bool videoLayer);
};
@GLES@
struct CApplication {
 bool m_bStop=false;int m_ExitCode=0;
 RenderAttemptResult m_lastRenderAttempt;
 uint64_t m_lastRenderDisplay=1,m_lastRenderTargetGeneration=1;
 CApplicationPlayer player;CApplicationPowerHandling power;CRenderSystemGLES renderer;
 CApplication(){auto v=std::make_shared<CVideoPlayer>();if(independent)v->m_renderManager.m_amlPresenter=std::make_shared<int>(1);player.player=v;}
 template<class T>T* GetComponent(){if constexpr(std::is_same_v<T,CApplicationPlayer>)return &player;else return &power;}
 void Process(){++iterations;Clock::now+=100us;if(Clock::Us()>=1000000)m_bStop=true;assert(iterations<=10001);}
 void FrameMove(bool events,bool gui){
  assert(events&&gui==renderGUI);
  if(inputAt>=0&&inputHandled<0&&Clock::Us()>=inputAt){++inputs;inputHandled=Clock::Us();if(inputDirty)dirty=true;}
  if(readyAt>=0&&Clock::Us()>=readyAt)displayReady=true;
  Clock::now+=std::chrono::microseconds(workUs);
  if(syncPoll&&displayReady)Clock::now+=40ms;
  if(fallBack)std::static_pointer_cast<CVideoPlayer>(player.player)->m_renderManager.m_amlPresenter.reset();
  if(stopInFrame)m_bStop=true;
 }
 void Render(){
  m_lastRenderAttempt={};
  if(reject){m_lastRenderAttempt.status=RenderAttemptStatus::BEGIN_REJECTED;return;}
  renderer.PresentRender(dirty,videoLayer);
  m_lastRenderAttempt={RenderAttemptStatus::COMMANDS_COMPLETED,dirty,renderer.m_presentResult};
 }
 void Cleanup(){}int Run();
};
@RUN@
static void reset(){Clock::now={};sleeps=swaps=iterations=inputs=0;waited=0;inputAt=inputHandled=-1;
 independent=renderGUI=videoLayer=true;dirty=stopInFrame=reject=fallBack=inputDirty=false;workUs=0;
 displayReady=true;syncPoll=false;readyAt=-1;}
int main(){
#ifndef HAS_LIBAMCODEC
 CRenderManager manager;manager.m_amlPresenter=std::make_shared<int>(1);
 assert(!manager.IsVideoPresentationIndependent());
 std::cout<<"PASS non-AML default remains synchronous\n";return 0;
#endif
 PLAYBACK_DIAGNOSTICS::endDisplay.Begin(0,"ended");
 reset();CApplication idle;idle.Run();
 std::cout<<"clean independent: iterations="<<iterations<<" sleep_us="<<waited<<" swaps="<<swaps<<std::endl;
 assert(iterations>=66&&iterations<=73&&sleeps==iterations-1&&swaps==0&&waited>=980000);
 reset();inputAt=153;inputDirty=true;CApplication input;input.Run();
 // Existing millisecond budget rounds elapsed work down; include 100 us of
 // work on each side of the wait, distinct from real OS/input-backend latency.
 assert(inputs==1&&inputHandled-inputAt<=15200&&swaps>0&&sleeps==1);
 reset();workUs=20000;CApplication busy;busy.Run();assert(sleeps==0);
 reset();workUs=5000;CApplication partial;partial.Run();assert(sleeps>0&&waited==sleeps*10000);
 reset();dirty=true;CApplication gui;gui.Run();assert(swaps>0&&sleeps==0);
 reset();independent=false;CApplication legacy;legacy.Run();assert(iterations==10000&&sleeps==0);
 reset();fallBack=true;CApplication fallback;fallback.Run();assert(sleeps==0);
 // Display fences can leave OFF with no admitted poll or swap. Reproduce the
 // startup spin with real Run/Present branches, then check bounded servicing.
 reset();independent=false;displayReady=false;inputAt=153;
 CApplication waiting;waiting.Run();
 assert(iterations>=66&&iterations<=73&&sleeps==iterations-1&&swaps==0);
 assert(inputs==1&&inputHandled-inputAt<=15200);
 // Readiness is pumped on each iteration; normal synchronous work resumes
 // without the idle budget once reset completes.
 reset();independent=false;displayReady=false;readyAt=90000;syncPoll=true;
 CApplication recovered;recovered.Run();assert(displayReady&&sleeps==6&&iterations<40);
 // Fallback during a pending reset still needs servicing. Dirty GUI swaps
 // remain outside this idle correction, preserving animations/OSD redraws.
 reset();fallBack=true;displayReady=false;CApplication resetFallback;resetFallback.Run();
 assert(iterations>=66&&iterations<=73&&sleeps==iterations-1);
 reset();independent=false;displayReady=false;dirty=true;
 CApplication resetGui;resetGui.Run();assert(swaps>0&&sleeps==0);
 reset();stopInFrame=true;CApplication stopped;stopped.Run();assert(sleeps==0&&swaps==0&&iterations==1);
 reset();reject=true;CApplication cancelled;cancelled.Run();assert(sleeps==0);
 reset();renderGUI=false;CApplication hidden;hidden.Run();assert(sleeps>0&&iterations<=73);
 reset();videoLayer=false;CApplication noVideo;noVideo.Run();assert(iterations<=26&&sleeps==iterations-1);
 CApplicationPlayer empty;assert(!empty.IsVideoPresentationIndependent());
 IPlayer other;assert(!other.IsVideoPresentationIndependent());
 std::cout<<"PASS clean-loop pacing, OFF reset spin/recovery, input/dirty wake, fallback, stop and existing presentation branches\n";
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--negative-control', action='store_true')
    args = parser.parse_args()
    run = function('xbmc/application/Application.cpp', 'int CApplication::Run()')
    run = run.replace('std::chrono::steady_clock::now()', 'Clock::Now()')
    queries = '\n'.join(function(path, signature) for path, signature in [
        ('xbmc/cores/VideoPlayer/VideoRenderers/RenderManager.cpp', 'bool CRenderManager::IsVideoPresentationIndependent() const'),
        ('xbmc/cores/VideoPlayer/VideoPlayer.cpp', 'bool CVideoPlayer::IsVideoPresentationIndependent() const'),
        ('xbmc/application/ApplicationPlayer.cpp', 'bool CApplicationPlayer::IsVideoPresentationIndependent() const')])
    # Ensure the observation is exposed through every production interface.
    for path in ['xbmc/cores/IPlayer.h', 'xbmc/cores/VideoPlayer/VideoPlayer.h',
                 'xbmc/application/ApplicationPlayer.h', 'xbmc/cores/VideoPlayer/VideoRenderers/RenderManager.h']:
        assert 'IsVideoPresentationIndependent() const' in (ROOT/path).read_text()
    render = function('xbmc/application/Application.cpp', 'void CApplication::Render()')
    assert 'm_lastRenderAttempt.guiRendered = hasRendered;' in render
    assert 'm_lastRenderAttempt.present = renderSystem->GetPresentResult();' in render
    assert 'm_lastRenderAttempt.status = RenderAttemptStatus::COMMANDS_COMPLETED;' in render
    source = HARNESS.replace('@QUERIES@', queries).replace('@RUN@', run)
    source = source.replace('@AML@', function('xbmc/windowing/amlogic/WinSystemAmlogicGLESContext.cpp',
                                             'void CWinSystemAmlogicGLESContext::PresentRenderImpl(bool rendered)'))
    source = source.replace('@GLES@', function('xbmc/rendering/gles/RenderSystemGLES.cpp',
                                              'void CRenderSystemGLES::PresentRender(bool rendered, bool videoLayer)'))
    with tempfile.TemporaryDirectory(prefix='aml-main-pacing-') as tmp:
        out = Path(tmp)
        def check(code, negative=False, aml=True, reset_gap=False):
            (out/'test.cpp').write_text(code)
            subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            *(['-DHAS_LIBAMCODEC'] if aml else []), '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            '-I'+str(ROOT/'xbmc'), str(out/'test.cpp'), '-o', str(out/'test')], check=True)
            result = subprocess.run([str(out/'test')],
                                    capture_output=negative, text=True, timeout=10)
            if negative:
                assert result.returncode != 0 and 'iterations>=66' in result.stderr, result
                print('Rejected negative control:', 'OFF display-reset spin' if reset_gap else 'independent GUI-enabled no-redraw spin')
            else:
                result.check_returncode()
        check(source)
        check(source, aml=False)
        if args.negative_control:
            needle = '(!renderGUI || idleVideoPresentation)'
            assert source.count(needle) == 1
            check(source.replace(needle, '(!renderGUI || (idleVideoPresentation && false))'), True)
            lost = '!CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo()'
            assert source.count(lost) == 1
            # The independent idle case still passes, but the OFF reset case
            # must fail if we restore the original readiness pacing omission.
            check(source.replace(lost, 'false'), True, reset_gap=True)


if __name__ == '__main__':
    main()
