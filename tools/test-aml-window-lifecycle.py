#!/usr/bin/env python3
"""Production AML window/resolution admission with recording native/EGL stubs.

Executes real CAMLDisplayLifecycle/AMLSession, full AML base and GLES window
creation, SetFullScreen/ResetRenderSystem/Resize/Present, graphics resolution
request/retry methods and RenderManager::UpdateResolution/FrameMove. FrameMove
queue, active-picture, GUI, capture and clock-sync callees are stubs; its readiness guard is real. Native mode/DV/EGL,
GLES geometry implementation, services and callbacks are controlled stubs.
Independent presentation is absent in this fixture; its stand-ins reject entry.
Diagnostic formatting, native GUI resizing and native-wait/VSync backend effects are stand-ins.
Direct shutdown/InitWindowSystem are outside this fixture and remain a separate
production dependency. No real display, driver, GL or worker readiness is claimed.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']


def harness():
    sources = {
        'window': 'xbmc/windowing/amlogic/WinSystemAmlogicGLESContext.cpp',
        'base': 'xbmc/windowing/amlogic/WinSystemAmlogic.cpp',
        'gfx': 'xbmc/windowing/GraphicContext.cpp',
        'resolution': 'xbmc/windowing/Resolution.cpp',
        'render': 'xbmc/cores/VideoPlayer/VideoRenderers/RenderManager.cpp',
    }
    signatures = {
        'window': ['StreamHdrType SinkHdrType(',
                   'bool CWinSystemAmlogicGLESContext::CreateNewWindow(',
                   'bool CWinSystemAmlogicGLESContext::DestroyWindow()',
                   'bool CWinSystemAmlogicGLESContext::SetFullScreen(',
                   'bool CWinSystemAmlogicGLESContext::ResetRenderSystem(',
                   'bool CWinSystemAmlogicGLESContext::ResizeWindow(',
                   'void CWinSystemAmlogicGLESContext::PresentRenderImpl(',
                   'void CWinSystemAmlogicGLESContext::QueueKernelSwitch(',
                   'void CWinSystemAmlogicGLESContext::ApplyPendingKernelSwitch()'],
        'base': ['bool CWinSystemAmlogic::IsHeadlessPlaceholder(',
                 'bool CWinSystemAmlogic::CreateNativeWindow('],
        'gfx': ['bool CGraphicContext::SetVideoResolution(',
                'void CGraphicContext::RequestVideoResolutionRefresh()',
                'void CGraphicContext::ReleaseFullscreenResolutionRetry()',
                'void CGraphicContext::ProcessPendingVideoResolution()',
                'bool CGraphicContext::SetVideoResolutionInternal('],
        'resolution': ['void CResolutionUtils::FindResolutionFromWhitelist('],
        'render': ['void CRenderManager::UpdateResolution(', 'void CRenderManager::FrameMove()'],
    }
    methods = []
    for group, path in sources.items():
        source = (ROOT / path).read_text()
        methods.extend(function(source, signature) for signature in signatures[group])
    begin = function((ROOT / sources['window']).read_text(), 'bool CWinSystemAmlogicGLESContext::BeginRender()')
    methods.append('void CWinSystemAmlogicGLESContext::BeginHandoff()' + begin[begin.index('{'):begin.index('  if (!CanRender())')] + '}')
    header = (ROOT / 'xbmc/windowing/amlogic/WinSystemAmlogicGLESContext.h').read_text()
    query = function(header, 'bool IsDisplayReadyForVideo()').replace(' override', '')
    render_header = (ROOT / 'xbmc/cores/VideoPlayer/VideoRenderers/RenderManager.h').read_text()
    applied = function(render_header, 'struct AppliedResolution') + ';'
    result = function((ROOT / 'xbmc/windowing/WinSystem.h').read_text(),
                      'enum class NativeGuiWaitResult') + ';'
    gfx_header = (ROOT / 'xbmc/windowing/GraphicContext.h').read_text()
    return (PRELUDE.replace('@STEREO_MODE@', function(gfx_header, 'RENDER_STEREO_MODE GetStereoMode()'))
            .replace('@STEREO_MODE_FOR_RESOLUTION@', function(gfx_header, 'RENDER_STEREO_MODE GetStereoModeForResolution('))
            .replace('@READY_QUERY@', query).replace('@APPLIED_RESOLUTION@', applied)
            .replace('@NATIVE_WAIT_RESULT@', result) + '\n'.join(methods) + TESTS)


def run(source, negative=False):
    with tempfile.TemporaryDirectory(prefix='aml-window-') as temporary:
        out = Path(temporary)
        (out / 'test.cpp').write_text(source)
        command = [os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                   '-Wno-unused-parameter', '-pthread', '-fno-pie', '-no-pie', '-I', str(ROOT / 'xbmc'),
                   str(out / 'test.cpp'), '-o', str(out / 'test')]
        if not negative:
            command += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
        subprocess.run(command, check=True)
        result = subprocess.run([str(out / 'test')], capture_output=negative,
                                text=True, check=not negative, timeout=20)
        if negative:
            assert result.returncode != 0 and 'Assertion' in result.stderr, result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    source = harness()
    if args.negative_controls:
        controls = [
            ('desktop size excludes advertised frame packing',
             'meetsSizeFloor || (dwFlags & D3DPRESENTFLAG_MODE3DFP)', 'meetsSizeFloor'),
            ('unflagged timing enables hardware stereo',
             'return RENDER_STEREO_MODE_MONO;', 'return RENDER_STEREO_MODE_HARDWAREBASED;'),
            ('old frame releases handoff', 'm_videoMuteHandoff, true,', 'aml_video_mute_controller().HandoffGeneration(), true,'),
            ('unready display releases handoff', 'IsDisplayReadyForVideo(), GetGfxContext().IsFullScreenVideo()', 'true, GetGfxContext().IsFullScreenVideo()'),
            ('skipped renders never expire handoff', '  aml_video_mute_controller().Expire(std::chrono::steady_clock::now());', ''),

            ('VS10 to DV keeps its source type',
             'SinkHdrType(CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType())',
             'CServiceBroker::GetWinSystem()->GetGfxContext().GetHDRType()'),
            ('native DV mapped to SDR counts as DV',
             'return mode == DOLBY_VISION_OUTPUT_MODE_SDR10 ? StreamHdrType::HDR_TYPE_NONE : hdrType;',
             'return hdrType;'),
            ('GUI resize suppresses required HDMI handshake',
             'if (((current_resolution.iScreenWidth == res.iScreenWidth',
             'if (((current_resolution.iWidth == res.iWidth && current_resolution.iScreenWidth == res.iScreenWidth'),
            ('window omits native child',
             'CAMLNativeTransaction native(display.Request());\n  if (!native.TryBegin())\n    return false;',
             '/* no native child */'),
            ('base omits native child',
             'CAMLNativeTransaction native(display);\n  if (!native.TryBegin())\n    return false;',
             '/* no native child */'),
            ('base accepts absent parent', 'if (!display)\n    return false;\n  CAMLNativeTransaction native(display);',
             'CAMLNativeTransaction native(display);'),
            ('window drops exact receipt', 'CreateNativeWindow(name, fullScreen, res, display.Request())',
             'CreateNativeWindow(name, fullScreen, res, {})'),
            ('failed bind reports success', 'if (!m_pGLContext.BindContext())',
             'if (false && !m_pGLContext.BindContext())'),
            ('pending graphics intent lost', 'm_pendingVideoResolution = ResolutionRequest{res, forceUpdate};',
             '(void)ResolutionRequest{res, forceUpdate};'),
            ('render trigger cleared while pending',
             'return; // Failed/pending window work must still retry.',
             '{m_bTriggerUpdateResolution = false;return;}'),
            ('no-mode engage bypasses display readiness',
             'if (!CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo())',
             'if (false && !CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo())'),
            ('stale engage bypasses display readiness',
             'if (!CServiceBroker::GetWinSystem()->IsDisplayReadyForVideo())\n    CancelDeferredDV();',
             'if (false)\n    CancelDeferredDV();'),
            ('failed swap applies kernel switches', 'else\n    m_presentResult = PresentResult::SWAP_FAILED;',
             'else {ApplyPendingKernelSwitch();m_presentResult = PresentResult::SWAP_FAILED;}'),
        ]
        for name, before, after in controls:
            assert before in source, name
            run(source.replace(before, after, 1), negative=True)
            print('Rejected runtime negative control:', name)
    else:
        run(source)
        print('AML window lifecycle: PASS (production window/graphics/renderer methods; '
              'ASan/UBSan; recording native/EGL/GLES/service effects)')


PRELUDE = r'''
#include "utils/AMLVideoMute.h"
CAMLVideoMute& aml_video_mute_controller(){static CAMLVideoMute c([](bool){});return c;}
#include "windowing/amlogic/AMLDisplayLifecycle.h"
#include "windowing/amlogic/AMLNativeTransaction.h"
#include "rendering/RenderResource.h"
#include "utils/PlaybackEndDiagnostics.h"
#include "utils/AMLFrameL5.h"
#include <cassert>
#include <sys/socket.h>
#include <cmath>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#define HAS_LIBAMCODEC 1
using namespace std::chrono_literals;
using CCriticalSection=std::recursive_mutex;
using RESOLUTION=int;
constexpr int RES_WINDOW=0,RES_DESKTOP=1;
constexpr int LOGDEBUG=0,LOGERROR=1,LOGINFO=2,LOGWARNING=3,DV_MODE_OFF=0;
constexpr unsigned D3DPRESENTFLAG_MODEMASK=255, D3DPRESENTFLAG_MODE3DFP=32,
    D3DPRESENTFLAG_MODE3DSBS=8, D3DPRESENTFLAG_MODE3DTB=16,
    D3DPRESENTFLAG_INTERLACED=1, D3DPRESENTFLAG_PROGRESSIVE=4;
constexpr int SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN=4, SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE=5;
constexpr int SETTING_VIDEOSCREEN_WHITELIST_PREFERNATIVE=7;
struct MathUtils{static bool FloatEquals(float a,float b,float tolerance){return std::abs(a-b)<=tolerance;}};
struct CVariant{
  std::string value;
  CVariant(const std::string& mode):value(mode){}
  const std::string& asString() const{return value;}
};
// This fixture has a stable HDMI sink. test-aml-display-modes exercises the
// production filter during a temporary fallback.
namespace AML::HDMI { void FilterPlaybackModes(std::vector<CVariant>&) {} }
constexpr int TMSG_SETVIDEORESOLUTION=1,GUI_MSG_NOTIFY_ALL=2,GUI_MSG_WINDOW_RESIZE=3;
enum RENDER_STEREO_MODE{RENDER_STEREO_MODE_OFF,RENDER_STEREO_MODE_HARDWAREBASED,RENDER_STEREO_MODE_MONO,RENDER_STEREO_MODE_SPLIT_VERTICAL,RENDER_STEREO_MODE_SPLIT_HORIZONTAL,RENDER_STEREO_MODE_UNDEFINED};
constexpr int RENDER_STEREO_VIEW_OFF=0;
enum STEREOSCOPIC_PLAYBACK_MODE{STEREOSCOPIC_PLAYBACK_MODE_OFF,STEREOSCOPIC_PLAYBACK_MODE_ASK};
constexpr int ADJUST_REFRESHRATE_OFF=0;
enum class StreamHdrType{HDR_TYPE_NONE,HDR_TYPE_HDR10,HDR_TYPE_HDR10PLUS,HDR_TYPE_HLG,HDR_TYPE_DOLBYVISION};
constexpr unsigned DOLBY_VISION_OUTPUT_MODE_IPT=0,DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL=1,
    DOLBY_VISION_OUTPUT_MODE_SDR10=3,DOLBY_VISION_OUTPUT_MODE_BYPASS=5;
// The output mode aml_dv_open() admitted; test-dv-disc-hold runs the real one.
unsigned dvOpenOutputMode=DOLBY_VISION_OUTPUT_MODE_BYPASS;
unsigned aml_dv_open_output_mode(){return dvOpenOutputMode;}
struct RESOLUTION_INFO{int iWidth{1920},iHeight{1080},iScreenWidth{1920},iScreenHeight{1080},iBlanking{0};float fRefreshRate{60.0f};unsigned dwFlags{0};std::string strId,strMode;};
struct CLog{template<class... T>static void Log(T&&...) {}};
namespace fmt{template<class... T>std::string format(T&&...){return {};}}
struct CStreamDetails{static const char* DynamicRangeToString(StreamHdrType){return "hdr";}};
std::vector<std::string> events;
CAMLSession* probe=nullptr;
void event(const std::string& name){events.push_back(name);}
std::function<void()> nativeScopeCheck;
void native(const std::string& name){if(nativeScopeCheck)nativeScopeCheck();if(probe){assert(probe->DisplayBlocked());assert(!probe->AcquireDecoder());}event(name);}
RESOLUTION_INFO currentNative;
bool nativeRead=true,fracPolicy=false,restoreGui=false,currentBound=true;
int fracValue=0,dvMode=1;
bool nativeGuiResize=false,lastNativeForced=false,rejectNativeResolution=false;
void aml_native_gui_prepare(RESOLUTION){}
void aml_native_gui_commit(){}
void aml_native_gui_prepare_failed(){}
void aml_native_gui_osd_present(bool){}
bool aml_native_gui_needs_update(RESOLUTION,bool=false){return false;}
bool aml_native_gui_size_changing(){return nativeGuiResize;}
std::function<void(bool)> engageHook;
bool aml_get_native_resolution(RESOLUTION_INFO* info){native("native-read");*info=currentNative;return nativeRead;}
bool aml_has_frac_rate_policy(){return fracPolicy;}
int aml_dv_mode(){return dvMode;}
void aml_dv_wait_for_pipeline(){native("dv-wait");}
bool aml_dv_restore_gui_ipt(const char*){native("restore-ipt");return restoreGui;}
void aml_dv_display_trigger(){native("dv-trigger");}
bool aml_display_mode_changing(const RESOLUTION_INFO& info){return info.iScreenWidth!=currentNative.iScreenWidth||info.iScreenHeight!=currentNative.iScreenHeight||info.fRefreshRate!=currentNative.fRefreshRate;}
void aml_dv_engage_stale_deferred_disc(){event("engage-stale");}
void aml_dv_engage_deferred_disc(bool mode){event(mode?"engage-mode":"engage-no-mode");if(engageHook)engageHook(mode);}
bool aml_set_framebuffer_resolution(const RESOLUTION_INFO&,const std::string&){native("framebuffer");return true;}
bool aml_set_native_resolution(const RESOLUTION_INFO& info,const std::string&,RENDER_STEREO_MODE,bool forced){lastNativeForced=forced;native("native-set:"+std::to_string(info.iWidth));if(rejectNativeResolution)return false;currentNative=info;return true;}
void aml_hdr10plus_vsif_hold(bool hold){event(hold?"hdr-hold":"hdr-release");}
enum class AMLHDMILinkSample {SKIPPED,UNCHANGED,CHANGED};
AMLHDMILinkSample linkSample=AMLHDMILinkSample::SKIPPED;
AMLHDMILinkSample aml_hdmi_link_probe(const char*){event("link-probe");return linkSample;}
struct CSysfsPath{explicit CSysfsPath(const char*){}template<class T>std::optional<T> Get(){return static_cast<T>(fracValue);}};
struct Rect{void SetRect(float,float,float,float){event("scissor");}};
struct CSettings{static constexpr int SETTING_VIDEOPLAYER_STEREOSCOPICPLAYBACKMODE=1,SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE=2,SETTING_COREELEC_AMLOGIC_DV_HANDSHAKE_BYPASS=3,SETTING_VIDEOSCREEN_WHITELIST=6;};
struct Settings{
  std::vector<CVariant> whitelist;
  auto GetList(int){return whitelist;}
  bool m_fullScreen=true;bool handshakeBypass=false;int delay=0,adjust=1,stereo=0;
  Settings* GetAdvancedSettings(){return this;}Settings* GetSettings(){return this;}
  bool GetBool(int setting){return setting==CSettings::SETTING_COREELEC_AMLOGIC_DV_HANDSHAKE_BYPASS&&handshakeBypass;}
  int GetInt(const char*){return delay;}
  int GetInt(int setting){return setting==CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE?adjust:stereo;}
};
Settings settings;
constexpr RESOLUTION uhdFilmMode = 6, dciFilmMode = 7;
struct Messenger{bool main=true;bool IsProcessThread(){return main;}void SendMsg(int,int,int){event("send-resolution");}}messenger;
struct Input{void SetMouseResolution(int,int,int,int){event("mouse");}}input;
struct CGUIComponent{
  CGUIComponent& GetWindowManager(){return *this;}CGUIComponent& GetStereoscopicsManager(){return *this;}
  void SendMessage(int,int,int,int){event("window-resize");}
  RENDER_STEREO_MODE GetStereoModeByUser(){return RENDER_STEREO_MODE_OFF;}
}gui;
struct CDisplaySettings{
  static CDisplaySettings& GetInstance(){static CDisplaySettings instance;return instance;}
  auto GetWhitelist(){return settings.whitelist;}
  std::string GetStringFromRes(int res){return std::to_string(res);}
  int GetResFromString(const std::string& mode){return std::stoi(mode);}
  int GetCurrentResolution(){return 4;}
  RESOLUTION_INFO GetResolutionInfo(int res){RESOLUTION_INFO info;if(res==0){info.iWidth=info.iScreenWidth=1280;info.iHeight=info.iScreenHeight=720;}if(res==2){info.iWidth=info.iScreenWidth=2560;info.iHeight=info.iScreenHeight=1440;}if(res==3)info.fRefreshRate=59.94f;
    if(res==4){info.dwFlags=D3DPRESENTFLAG_PROGRESSIVE;info.iScreenWidth=3840;info.iScreenHeight=2160;info.fRefreshRate=30.0f;}
    if(res==5){info.dwFlags=D3DPRESENTFLAG_PROGRESSIVE|D3DPRESENTFLAG_MODE3DFP;info.iBlanking=45;info.fRefreshRate=24.0f/1.001f;}
    if (res == uhdFilmMode || res == dciFilmMode)
    {
      info.dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
      info.iScreenWidth = res == uhdFilmMode ? 3840 : 4096;
      info.iScreenHeight = 2160;
      info.fRefreshRate = 24000.0f / 1001.0f;
    }
    return info;}
};
class CWinSystemAmlogicGLESContext;
CWinSystemAmlogicGLESContext* window=nullptr;
struct CServiceBroker{
  static CWinSystemAmlogicGLESContext* GetWinSystem(){return window;}
  static Settings* GetSettingsComponent(){return &settings;}
  static Messenger* GetAppMessenger(){return &messenger;}
  static Input& GetInputManager(){return input;}
  static CGUIComponent* GetGUI(){return &gui;}
};
class CGraphicContext:public CCriticalSection{
public:
  struct ResolutionRequest{RESOLUTION resolution;bool forceUpdate;};
  std::optional<ResolutionRequest> m_pendingVideoResolution;
 std::optional<uint64_t> m_fullscreenResolutionGeneration;
  bool m_videoResolutionRefreshPending{false};
  RESOLUTION m_Resolution{RES_DESKTOP};bool m_bFullScreenRoot{true};
  int m_iScreenWidth{1920},m_iScreenHeight{1080};float m_fFPSOverride{0};Rect m_scissors;
  StreamHdrType hdr{StreamHdrType::HDR_TYPE_NONE};RENDER_STEREO_MODE stereo{RENDER_STEREO_MODE_OFF};
  bool SetVideoResolution(RESOLUTION,bool,bool retryPending=true);bool SetVideoResolutionInternal(RESOLUTION,bool,bool retryPending=true);
  void ReleaseFullscreenResolutionRetry();
  void ProcessPendingVideoResolution();
  void RequestVideoResolutionRefresh();
  RESOLUTION GetVideoResolution(){return m_Resolution;}
  auto GetResInfo(int res){return CDisplaySettings::GetInstance().GetResolutionInfo(res);}
  void GetAllowedResolutions(std::vector<RESOLUTION>& modes){modes={4,5};}
  bool IsValidResolution(int res){return res>=0&&res<=5;}
  void UpdateInternalStateWithResolution(int res){m_Resolution=res;auto info=CDisplaySettings::GetInstance().GetResolutionInfo(res);m_iScreenWidth=info.iWidth;m_iScreenHeight=info.iHeight;m_fFPSOverride=info.fRefreshRate;event("provisional:"+std::to_string(res));}
  std::atomic<unsigned> m_videoModeFlags{0};
  RENDER_STEREO_MODE GetRequestedStereoMode() const{return stereo;}
  @STEREO_MODE@
  @STEREO_MODE_FOR_RESOLUTION@
  StreamHdrType GetHDRType(){return hdr;}
  void SetHDRType(StreamHdrType type){hdr=type;event("set-hdr");}
  void SetStereoView(int){event("stereo-view");}
  bool fullscreenVideo{true};
  bool IsFullScreenVideo(){return fullscreenVideo;}bool IsFullScreenRoot(){return m_bFullScreenRoot;}
};
CGraphicContext* graphics=nullptr;
struct IDispResource{
  virtual ~IDispResource()=default;
  virtual void OnLostDisplay(){native("lost");}
  virtual void OnResetDisplay(){native("reset-callback");}
};
struct Timer{
  bool past=false;std::chrono::steady_clock::time_point start{};std::chrono::milliseconds timeout{};
  void Set(std::chrono::milliseconds value){past=false;start=std::chrono::steady_clock::now();timeout=value;}
  bool IsTimePast(){return past;}
  auto GetStartTime()const{return start;}auto GetInitialTimeoutValue()const{return timeout;}
};
struct fbdev_window{int width{},height{};};
using EGLNativeWindowType=fbdev_window*;
struct CEGLContextUtils{struct SwapDiagnostics{bool attempted=false;int error=0;};};
struct EGL{
  bool surfaceOk=true,bindOk=true,swapOk=true;
  bool CreateSurface(EGLNativeWindowType){native("surface-create");return surfaceOk;}
  bool BindContext(){native("bind");currentBound=bindOk;return bindOk;}
  void DestroySurface(){native("surface-destroy");currentBound=false;}
  bool TrySwapBuffers(CEGLContextUtils::SwapDiagnostics* diagnostics=nullptr){event("swap");if(diagnostics){diagnostics->attempted=true;diagnostics->error=swapOk?0:1;}return swapOk;}
};
class CWinSystemAmlogic{
public:
  std::atomic<bool> m_hdrRefreshPending{false};
  int hdrRefreshes=0;
  void PollDisplayRecovery() {}
  bool m_headlessDesktop=false;
  bool IsHeadlessPlaceholder(const RESOLUTION_INFO&) const;
  void RefreshHDRCapabilities(){++hdrRefreshes;}
  virtual ~CWinSystemAmlogic(){delete m_nativeWindow;}
  bool CreateNativeWindow(const std::string&,bool,RESOLUTION_INFO&,CAMLSession::DisplayRequest);
  bool DestroyWindow(){event("base-destroy");m_bWindowCreated=false;return true;}
  int m_nWidth{1920},m_nHeight{1080};float m_fRefreshRate{60};
  fbdev_window* m_nativeWindow{nullptr};
  bool m_delayDispReset{false},m_force_mode_switch{false},m_bWindowCreated{true},m_bFullScreen{true};
  Timer m_dispResetTimer;CCriticalSection m_resourceSection;std::vector<IDispResource*> m_resources;
  RENDER_STEREO_MODE m_stereo_mode{RENDER_STEREO_MODE_OFF};std::string m_framebuffer_name="fb0";
};
class CRenderSystemGLES{
public:
  bool geometryOk=true;
  bool ResetRenderSystem(int,int){native("geometry");return geometryOk&&currentBound;}
  void ResetVSync(){event("reset-vsync");}
};
class CWinSystemAmlogicGLESContext:public CWinSystemAmlogic,public CRenderSystemGLES{
public:
  // Unarmed GUI A/B diagnostics are inert; the dedicated fixture exercises them.
  void GuiABFinish(const char*){}
  bool GuiABDraw(){return true;}
  void GuiABPresented(bool){}
  int startupCalls=0;
  void EngageDolbyVisionAtStartup(){++startupCalls;}
  CAMLDisplayLifecycle m_displayLifecycle;bool m_displayGeometryReady{true};bool m_shutdownRequested=false;
  bool m_vncGuiWants1080p=false;
  bool m_vsyncFailureReported=false;
  @NATIVE_WAIT_RESULT@
  NativeGuiWaitResult SetNativeGuiWait(bool enabled){assert(!enabled);event("disable-native-wait");return NativeGuiWaitResult::READY;}
  void ObserveEndDisplay(const char*,bool=false){}
  EGL m_pGLContext;StreamHdrType m_hdrType{StreamHdrType::HDR_TYPE_NONE};
  uint64_t target{1};PresentResult m_presentResult{PresentResult::NOT_ATTEMPTED};
  struct PendingSwitch{const char* path{nullptr};int value{0};};PendingSwitch m_pendingSwitches[2];
  CGraphicContext& GetGfxContext(){return *graphics;}
  bool CanRender()const{return currentBound;}
  bool IsPrimaryContextCurrent(){return currentBound;}
  uint64_t CaptureRenderTarget(){return target;}
  bool IsRenderTargetCurrent(uint64_t token){return CanRender()&&token==target;}
  void InvalidateRenderTarget(){++target;event("invalidate");}
  void CancelGuiComposite(){event("cancel-composite");}
  bool IsDisplayChangePending() const {return m_displayLifecycle.Pending();}
  uint64_t GetDisplayGeneration()const{return m_displayLifecycle.Serial();}
  @READY_QUERY@
  bool CreateNewWindow(const std::string&,bool,RESOLUTION_INFO&);bool DestroyWindow();
  bool SetFullScreen(bool,RESOLUTION_INFO&,bool);bool ResetRenderSystem(int,int);
  bool ResizeWindow(int,int,int,int);void BeginHandoff();uint64_t m_videoMuteHandoff{0};void PresentRenderImpl(bool);
  static constexpr char VNC_GUI_READY = 'R';
  bool m_vncGuiFramePending = false;
  int m_vncGuiViewer = -1;
  bool m_afbcFrame{false};
  struct {
    void Destroy(bool) {}
    uint64_t Present() { return 0; }
    bool Shown() const { return false; }
    void ReturnToLinear() {}
  } m_afbcPresenter;
  struct AFBCPresented {
    uint64_t frame;
    uint64_t videoMuteHandoff;
    bool displayReady;
    bool fullscreenVideo;
  };
  std::vector<AFBCPresented> m_afbcPresented;
  void TakeAFBCOutcome() {}
  void AbandonAFBCScanoutFrame() { m_afbcFrame = false; }
  void MarkGuiDirty() {}
  void QueueKernelSwitch(const char*,int);void ApplyPendingKernelSwitch();
};
void SetKernelSwitch(const char* path,int value){event(std::string("kernel:")+path+":"+std::to_string(value));}
struct CResolutionUtils{static void FindResolutionFromWhitelist(float,int,int,bool,RESOLUTION&);
  static inline int chosen=2;static RESOLUTION ChooseBestResolution(float,int,int,bool){return chosen;}};
// FrameMove is extracted whole; independent-presentation bodies must compile,
// but are outside this window/readiness fixture and may never execute here.
struct CRendererAML{void Update(){event("renderer-update");}void SetPresentationEpoch(uint64_t){assert(false);}};
struct CAMLPresenterSession{
  struct OverlayObservation{int field,method;std::vector<int> overlays;AML_FRAME_L5::Bounds liveL5;};
  struct Queue{
    struct Observation{std::shared_ptr<void> payload;uint64_t epoch;double pts;};
    Observation ObserveForGui(bool,double&){assert(false);return {};}
    struct Control{bool frame;};Control PendingControl(){assert(false);return {};}
  };
  std::shared_ptr<Queue> queue;
};
class CRenderManager{
public:
  @APPLIED_RESOLUTION@
  std::optional<AppliedResolution> m_appliedResolution;
  std::shared_ptr<CAMLPresenterSession> m_amlPresenter;
  std::shared_ptr<const void> m_pausedMenu;
  std::vector<int> SelectMenuStill(const std::vector<int>&,const std::shared_ptr<const void>&){
    assert(false);return {};
  }
  struct AppPlayer{int GetPlaySpeed(){return 1;} bool IsCaching(){return false;}};
  AppPlayer* m_appPlayer=nullptr;
  void LogAMLPresenter(const char*,bool){assert(false);}void StopAMLPresenter(bool){assert(false);}
  bool UpdateAMLPresenter(){assert(false);return false;}
  enum EPRESENTMETHOD{SINGLE};struct SPresent{double pts;int field;EPRESENTMETHOD method;AML_FRAME_L5::Bounds liveL5;};
  struct FrameSelection{int index,index2;SPresent info;std::vector<int> overlays;};
  std::shared_ptr<const FrameSelection> m_frameSelection;CCriticalSection m_presentlock;
  bool m_presentstarted=false;double m_presentpts=0;Timer m_presentTimer;
  CCriticalSection m_resolutionlock,m_statelock;bool m_bTriggerUpdateResolution{true};
  bool m_configuredFramePending{false};
  enum {STATE_UNCONFIGURED,STATE_CONFIGURING,STATE_CONFIGURED};
  int m_renderState{STATE_CONFIGURED};
  void ClearFrameSelection(){event("clear-selection");}
  bool m_deferredDVResolutionAttempted{false};
  bool m_deferredDVNative{false};
  void CancelDeferredDV(){}
  bool ContinueDeferredDV(bool stale){
    if(stale)aml_dv_engage_stale_deferred_disc();
    else {m_deferredDVResolutionAttempted=true;m_bTriggerUpdateResolution=false;m_hdrType_override=StreamHdrType::HDR_TYPE_NONE;aml_dv_engage_deferred_disc(false);}
    return true;
  }
  void FrameWait(std::chrono::milliseconds){event("frame-wait");}
  void CheckEnableClockSync(){}
  void ProcessPresentationQueue(){}
  void UpdateGuiPresentationState(bool){}
  void ManageCaptures(){}
  void UpdateActivePicture(){}
  void FrameMove();
  StreamHdrType m_hdrType_override{StreamHdrType::HDR_TYPE_HDR10};float m_fps{24};
  struct{StreamHdrType hdrType{StreamHdrType::HDR_TYPE_NONE};unsigned iWidth{1920},iHeight{1080};std::string stereoMode;}m_picture;
  CRendererAML renderer;CRendererAML* m_pRenderer{&renderer};
  struct Port{void VideoParamsChange(){event("params");}}port;Port* m_playerPort{&port};
  void UpdateLatencyTweak(){event("latency");}void UpdateResolution(bool force=false);
};
'''
TESTS = r'''
struct Fixture{
  CAMLSession session;CGraphicContext gfx;CWinSystemAmlogicGLESContext win;IDispResource resource;
  Fixture(){auto open=session.Fence();assert(session.BeginMutation(open)&&session.Complete(open,true));probe=&session;window=&win;graphics=&gfx;settings=Settings{};messenger.main=true;currentNative=RESOLUTION_INFO{};currentBound=true;nativeRead=true;restoreGui=false;fracPolicy=false;fracValue=0;dvMode=1;nativeGuiResize=false;lastNativeForced=false;rejectNativeResolution=false;dvOpenOutputMode=DOLBY_VISION_OUTPUT_MODE_BYPASS;engageHook={};events.clear();win.m_resources.push_back(&resource);}
  ~Fixture(){probe=nullptr;engageHook={};assert(!session.DisplayBlocked());}
  void Repair(){win.m_pGLContext.bindOk=true;win.m_pGLContext.surfaceOk=true;win.geometryOk=true;win.m_delayDispReset=false;currentBound=true;assert(win.ResetRenderSystem(1920,1080));}
};
size_t at(const std::string& name){auto it=std::find(events.begin(),events.end(),name);assert(it!=events.end());return it-events.begin();}
bool has(const std::string& name){return std::find(events.begin(),events.end(),name)!=events.end();}
void ExactNativeParents(){
  Fixture f;auto info=CDisplaySettings::GetInstance().GetResolutionInfo(2);
  assert(!f.win.CreateNativeWindow("",true,info,{}));assert(events.empty());
  CAMLSession::DisplayRequest old;
  {
    CAMLDisplayLifecycle::Mutation parent(f.win.m_displayLifecycle);assert(parent);old=parent.Request();
    auto stale=old;++stale.serial;
    assert(!f.win.CreateNativeWindow("",true,info,stale));assert(events.empty());
    std::thread foreign([&]{assert(!f.win.CreateNativeWindow("",true,info,old));});foreign.join();
    assert(events.empty());
    nativeScopeCheck=[&]{assert(!CAMLSession::EndDisplay(old,CAMLSession::DisplayPhase::READY));};
    assert(f.win.CreateNativeWindow("",true,info,old));
    nativeScopeCheck={};parent.Finish(CAMLDisplayLifecycle::Phase::READY);
  }
  assert(!f.session.DisplayBlocked());events.clear();
  assert(!f.win.CreateNativeWindow("",true,info,old));assert(events.empty());
  {
    CAMLDisplayLifecycle::Mutation parent(f.win.m_displayLifecycle);assert(parent);
    nativeScopeCheck=[&]{assert(!CAMLSession::EndDisplay(parent.Request(),CAMLSession::DisplayPhase::READY));};
    assert(f.win.CreateNewWindow("",true,info));
    nativeScopeCheck={};parent.Finish(CAMLDisplayLifecycle::Phase::READY);
  }
  assert(!f.session.DisplayBlocked());
  {
    CAMLDisplayLifecycle::Mutation parent(f.win.m_displayLifecycle);assert(parent);
    nativeScopeCheck=[] {throw 7;};
    try{f.win.CreateNewWindow("",true,info);assert(false);}catch(int){}
    nativeScopeCheck={};parent.Finish(CAMLDisplayLifecycle::Phase::READY);
  }
  assert(!f.session.DisplayBlocked()&&f.session.AcquireDecoder());
  events.clear();
  {
    CAMLNativeTransaction unrelated;assert(unrelated.TryBegin());
    assert(!f.gfx.SetVideoResolution(1,false));
    assert(f.gfx.m_pendingVideoResolution&&!has("native-read")&&!has("restore-ipt"));
  }
  f.gfx.ProcessPendingVideoResolution();
  assert(!f.gfx.m_pendingVideoResolution&&!f.session.DisplayBlocked());
}
void PendingAndLatestPayload(){
  Fixture f;const auto epoch=f.session.Epoch();
  {
    auto decoder=f.session.AcquireDecoder();assert(decoder);
    assert(!f.gfx.SetVideoResolution(2,false));
    assert(f.gfx.m_pendingVideoResolution&&f.gfx.m_pendingVideoResolution->resolution==2);
    f.gfx.RequestVideoResolutionRefresh();
    f.gfx.RequestVideoResolutionRefresh();
    assert(f.gfx.m_Resolution==1&&f.gfx.m_iScreenWidth==1920&&f.gfx.m_bFullScreenRoot);
    assert(!has("native-read")&&!has("surface-destroy")&&!has("restore-ipt"));
    f.gfx.ProcessPendingVideoResolution();assert(f.gfx.m_pendingVideoResolution);
    assert(!f.gfx.SetVideoResolution(0,true));
    assert(f.gfx.m_pendingVideoResolution->resolution==0&&f.gfx.m_pendingVideoResolution->forceUpdate);
    assert(settings.m_fullScreen&&f.gfx.m_bFullScreenRoot); // provisional rollback
  }
  CAMLSession newSession;auto open=newSession.Fence();assert(newSession.BeginMutation(open)&&newSession.Complete(open,true));
  assert(newSession.DisplayBlocked()&&!newSession.AcquireDecoder());
  events.clear();f.gfx.ProcessPendingVideoResolution();
  assert(!f.gfx.m_pendingVideoResolution&&f.gfx.m_Resolution==0&&f.gfx.m_iScreenWidth==1280);
  assert(!f.gfx.m_videoResolutionRefreshPending);
  assert(!settings.m_fullScreen&&!f.gfx.m_bFullScreenRoot);
  assert(at("surface-destroy")<at("native-set:1280")&&at("bind")<at("geometry"));
  assert(!f.session.DisplayBlocked()&&!newSession.DisplayBlocked()&&f.session.Epoch()==epoch);
  assert(!has("native-set:2560"));
}
void OwnCaptureAndDirectWindow(){
  Fixture f;auto info=CDisplaySettings::GetInstance().GetResolutionInfo(2);
  {
    auto capture=f.session.Acquire(f.session.Epoch());
    assert(!f.win.CreateNewWindow("",true,info));assert(f.win.IsDisplayChangePending());
    assert(events.empty()); // own permit yields Pending; no self-wait/native effects
  }
  assert(f.win.CreateNewWindow("",true,info));assert(f.session.DisplayBlocked());
  assert(!f.win.m_displayGeometryReady);f.win.PresentRenderImpl(false);assert(f.session.DisplayBlocked());
  assert(f.win.ResizeWindow(info.iWidth,info.iHeight,-1,-1));assert(!f.session.DisplayBlocked());
}
void ExactWhitelistSizeWins()
{
  Fixture fixture;
  settings.whitelist = {std::to_string(dciFilmMode), std::to_string(uhdFilmMode)};
  RESOLUTION target = RES_DESKTOP;
  CResolutionUtils::FindResolutionFromWhitelist(24000.0f / 1001.0f, 3840, 2160, false, target);
  assert(target == uhdFilmMode);
}
void FramePackingTiming(){
  Fixture f;
  constexpr int gui4k=4, framePacking1080p=5;
  f.gfx.stereo=RENDER_STEREO_MODE_HARDWAREBASED;
  assert(f.gfx.SetVideoResolution(gui4k,false));
  assert(f.gfx.GetStereoMode()==RENDER_STEREO_MODE_MONO);
  assert(f.win.m_stereo_mode==RENDER_STEREO_MODE_MONO && currentNative.iHeight==1080);

  auto select=[&] {
    RESOLUTION target=gui4k;
    CResolutionUtils::FindResolutionFromWhitelist(24.0f/1.001f,1920,1080,true,target);
    return target;
  };
  settings.whitelist={std::to_string(gui4k)};
  assert(select()==gui4k);
  settings.whitelist={std::to_string(framePacking1080p)};
  assert(select()==framePacking1080p);
  settings.whitelist.clear();
  assert(select()==framePacking1080p);
  {
    auto decoder=f.session.AcquireDecoder();assert(decoder);
    assert(!f.gfx.SetVideoResolution(select(),false));
    assert(f.gfx.GetStereoMode()==RENDER_STEREO_MODE_MONO);
  }
  f.gfx.ProcessPendingVideoResolution();
  assert(f.gfx.GetStereoMode()==RENDER_STEREO_MODE_HARDWAREBASED);
  assert(f.win.m_stereo_mode==RENDER_STEREO_MODE_HARDWAREBASED && currentNative.iHeight==2205);

  f.gfx.stereo=RENDER_STEREO_MODE_OFF;
  assert(f.gfx.SetVideoResolution(gui4k,false));
  assert(f.win.m_stereo_mode==RENDER_STEREO_MODE_OFF && currentNative.iHeight==1080);
  assert(currentNative.iScreenHeight==2160 && currentNative.fRefreshRate==30.0f);
}
void FailedRebind(){
  Fixture f;f.win.m_pGLContext.bindOk=false;
  assert(!f.gfx.SetVideoResolution(2,false));
  assert(f.session.DisplayBlocked()&&!f.gfx.m_pendingVideoResolution);
  assert(f.gfx.m_Resolution==1&&f.gfx.m_iScreenWidth==1920);
  f.win.PresentRenderImpl(false);assert(f.session.DisplayBlocked());
  f.win.m_pGLContext.bindOk=true;
  assert(f.gfx.SetVideoResolution(2,false));assert(!f.session.DisplayBlocked());
  assert(f.gfx.m_Resolution==2&&at("geometry")>at("bind"));
}
void FailedGeometry(){
  Fixture f;f.win.geometryOk=false;
  assert(!f.gfx.SetVideoResolution(2,false));assert(f.session.DisplayBlocked());
  f.win.PresentRenderImpl(false);assert(f.session.DisplayBlocked());
  f.Repair();assert(!f.session.DisplayBlocked());
}
void DelayedResetAndSwap(){
  Fixture f;settings.delay=2;
  assert(f.gfx.SetVideoResolution(2,false));assert(f.win.m_displayGeometryReady);
  assert(f.session.DisplayBlocked()&&f.win.m_delayDispReset);
  f.win.QueueKernelSwitch("osd",1);f.win.m_pGLContext.swapOk=false;
  events.clear();f.win.PresentRenderImpl(true);
  assert(f.session.DisplayBlocked()&&f.win.m_presentResult==PresentResult::SWAP_FAILED);
  assert(has("swap")&&!has("kernel:osd:1"));
  f.win.m_dispResetTimer.past=true;events.clear();f.win.PresentRenderImpl(false);
  assert(!f.session.DisplayBlocked()&&!f.win.m_delayDispReset);
  assert(has("reset-callback")&&has("hdr-release")&&!has("swap")&&!has("kernel:osd:1"));
  f.win.m_pGLContext.swapOk=true;events.clear();f.win.PresentRenderImpl(true);
  assert(f.win.m_presentResult==PresentResult::SWAP_ACCEPTED&&at("swap")<at("kernel:osd:1"));
}
void RenderIntentAndEngage(){
  Fixture f;CRenderManager renderer;const auto epoch=f.session.Epoch();
  {
    auto active=f.session.AcquireDecoder();renderer.UpdateResolution(true);
    assert(renderer.m_bTriggerUpdateResolution&&renderer.m_hdrType_override==StreamHdrType::HDR_TYPE_HDR10);
    assert(!has("latency")&&!has("renderer-update")&&!has("engage-no-mode")&&!has("params"));
  }
  engageHook=[&](bool mode){if(!mode){assert(!renderer.m_bTriggerUpdateResolution);assert(renderer.m_hdrType_override==StreamHdrType::HDR_TYPE_NONE);renderer.m_bTriggerUpdateResolution=true;renderer.m_hdrType_override=StreamHdrType::HDR_TYPE_DOLBYVISION;}};
  events.clear();renderer.UpdateResolution(true);
  assert(at("engage-mode")<at("native-set:2560"));
  assert(at("geometry")<at("renderer-update")&&at("renderer-update")<at("engage-no-mode"));
  assert(renderer.m_bTriggerUpdateResolution&&renderer.m_hdrType_override==StreamHdrType::HDR_TYPE_DOLBYVISION);
  assert(f.session.Epoch()==epoch);
  engageHook={};settings.adjust=0;events.clear();renderer.UpdateResolution(true);
  assert(!renderer.m_bTriggerUpdateResolution&&!has("native-read")&&has("engage-no-mode"));
}
void HeadlessWindow(){
  Fixture f;
  f.win.m_headlessDesktop=true;
  f.win.m_bWindowCreated=false;
  restoreGui=true;fracPolicy=true;fracValue=1;
  RESOLUTION_INFO placeholder;
  assert(f.win.SetFullScreen(true,placeholder,false));
  assert(has("framebuffer")&&has("surface-create")&&has("geometry"));
  assert(!has("native-set:1920")&&!has("restore-ipt")&&!has("dv-trigger"));
  assert(!has("engage-mode")&&!f.win.m_delayDispReset&&f.win.startupCalls==0);
  fracValue=0;events.clear();
  assert(f.win.SetFullScreen(true,placeholder,false));
  assert(!has("surface-create")&&!has("dv-trigger")&&f.win.startupCalls==0);
  // A real mode with identical geometry must still program the transmitter.
  f.win.m_headlessDesktop=false;
  f.win.m_force_mode_switch=true;
  auto connected=placeholder;connected.strId="1080p60hz";events.clear();
  assert(f.win.SetFullScreen(true,connected,false));
  assert(has("native-set:1920")&&lastNativeForced&&has("dv-trigger"));
  assert(f.win.startupCalls==1&&!f.win.m_force_mode_switch);
}
void NoModeAndForcedFrac(){
  Fixture f;restoreGui=true;
  assert(f.gfx.SetVideoResolution(1,false));
  assert(at("restore-ipt")<at("dv-trigger")&&has("geometry")&&!has("surface-destroy"));
  assert(!f.session.DisplayBlocked());
  restoreGui=false;fracPolicy=true;fracValue=1;events.clear();
  assert(f.gfx.SetVideoResolution(1,false));
  assert(at("engage-mode")<at("native-set:1920"));assert(!f.win.m_force_mode_switch);
  assert(!f.session.DisplayBlocked());
}
void GuiResizeKeepsRequiredHandshake(){
  for(bool restoring:{false,true}) for(bool dvTransition:{false,true}) {
    Fixture f;fracPolicy=true;nativeGuiResize=true;
    currentNative.iScreenWidth=3840;currentNative.iScreenHeight=2160;
    currentNative.iWidth=restoring?1920:3840;currentNative.iHeight=restoring?1080:2160;
    f.win.m_nWidth=currentNative.iWidth;f.win.m_nHeight=currentNative.iHeight;
    auto target=currentNative;target.iWidth=restoring?3840:1920;target.iHeight=restoring?2160:1080;
    if(dvTransition) {
      if(restoring) f.win.m_hdrType=StreamHdrType::HDR_TYPE_DOLBYVISION;
      else f.gfx.hdr=StreamHdrType::HDR_TYPE_DOLBYVISION;
    }
    assert(f.win.SetFullScreen(true,target,false));
    assert(lastNativeForced==dvTransition);
    assert(has("engage-mode")==dvTransition&&has("dv-trigger")==dvTransition);
    assert(has("surface-create")&&has("geometry")&&f.win.IsDisplayReadyForVideo());
    assert(!f.session.DisplayBlocked());
  }
}
// One playback or GUI step at a 24 Hz mode: the stream's HDR type, the output
// mode aml_dv_open() admitted for it, and whether DV forced the mode switch.
bool DvForcesSwitch(Fixture& f,StreamHdrType source,unsigned admitted){
  auto film=CDisplaySettings::GetInstance().GetResolutionInfo(1);film.fRefreshRate=24.0f;
  f.gfx.hdr=source;dvOpenOutputMode=admitted;lastNativeForced=false;
  assert(f.win.SetFullScreen(true,film,false));
  assert(f.gfx.hdr==source&&!f.session.DisplayBlocked()); // the source type is left alone
  return lastNativeForced;
}
void Vs10ToDvCountsAsDv(){
  using T=StreamHdrType;
  for(unsigned dv:{DOLBY_VISION_OUTPUT_MODE_IPT,DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL})
    for(bool bypass:{false,true}) for(T mapped:{T::HDR_TYPE_HDR10,T::HDR_TYPE_HDR10PLUS,T::HDR_TYPE_HLG}) {
      Fixture f;settings.handshakeBypass=bypass;
      // DV title, then one mapped to DV without a stop: DV stays up, the stop leaves it.
      assert(!DvForcesSwitch(f,T::HDR_TYPE_DOLBYVISION,dv)&&has("native-set:1920")); // 60 -> 24 Hz
      assert(!DvForcesSwitch(f,mapped,dv));
      assert(DvForcesSwitch(f,T::HDR_TYPE_NONE,DOLBY_VISION_OUTPUT_MODE_BYPASS)==!bypass);
      // Bypass keeps the source type: a DV title, then an unconverted one, leaves DV at once.
      assert(DvForcesSwitch(f,T::HDR_TYPE_DOLBYVISION,DOLBY_VISION_OUTPUT_MODE_BYPASS)==!bypass);
      assert(DvForcesSwitch(f,mapped,DOLBY_VISION_OUTPUT_MODE_BYPASS)==!bypass);
      assert(!DvForcesSwitch(f,T::HDR_TYPE_NONE,DOLBY_VISION_OUTPUT_MODE_BYPASS));
    }
}
void DvMappedToSdrLeavesDv(){
  using T=StreamHdrType;
  for(unsigned dv:{DOLBY_VISION_OUTPUT_MODE_IPT,DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL}) for(bool bypass:{false,true}) {
    Fixture f;settings.handshakeBypass=bypass;
    // Deferred disc start mapped to DV: the graphics context still reports HDR10.
    assert(!DvForcesSwitch(f,T::HDR_TYPE_HDR10,dv)&&has("native-set:1920")); // 60 -> 24 Hz
    // Then a native DV segment mapped to SDR, without a stop: DV ends here, not at the stop.
    assert(DvForcesSwitch(f,T::HDR_TYPE_DOLBYVISION,DOLBY_VISION_OUTPUT_MODE_SDR10)==!bypass);
    assert(!DvForcesSwitch(f,T::HDR_TYPE_NONE,DOLBY_VISION_OUTPUT_MODE_BYPASS));
    // Started from the GUI, it never enters DV.
    assert(!DvForcesSwitch(f,T::HDR_TYPE_DOLBYVISION,DOLBY_VISION_OUTPUT_MODE_SDR10));
    assert(!DvForcesSwitch(f,T::HDR_TYPE_NONE,DOLBY_VISION_OUTPUT_MODE_BYPASS));
  }
}
void ShutdownOwnsPendingDisplay()
{
  Fixture f;
  auto target = CDisplaySettings::GetInstance().GetResolutionInfo(2);
  {
    auto decoder = f.session.AcquireDecoder();
    assert(decoder && !f.win.SetFullScreen(true, target, false));
  }
  f.win.m_shutdownRequested = true;
  assert(!f.win.SetFullScreen(true, target, false));
  assert(f.win.IsDisplayChangePending() && f.session.DisplayBlocked());
  CAMLDisplayLifecycle::Mutation shutdown(f.win.m_displayLifecycle);
  assert(shutdown);
  shutdown.Finish(CAMLDisplayLifecycle::Phase::READY);
}
void NoModeNeedsReadiness(){
  Fixture f;CRenderManager renderer;settings.adjust=0;
  {
    auto active=f.session.AcquireDecoder();auto info=CDisplaySettings::GetInstance().GetResolutionInfo(2);
    assert(!f.win.SetFullScreen(true,info,false));
    assert(!f.win.IsDisplayReadyForVideo());events.clear();renderer.FrameMove();
    assert(renderer.m_bTriggerUpdateResolution&&renderer.m_hdrType_override==StreamHdrType::HDR_TYPE_HDR10);
    assert(has("clear-selection")&&!has("engage-no-mode")&&!has("engage-stale"));
  }
  settings.delay=2;assert(f.gfx.SetVideoResolution(2,false));
  assert(!f.win.IsDisplayReadyForVideo());events.clear();renderer.FrameMove();
  assert(renderer.m_bTriggerUpdateResolution&&!has("engage-no-mode")&&!has("engage-stale"));
  f.win.m_dispResetTimer.past=true;f.win.PresentRenderImpl(false);
  assert(f.win.IsDisplayReadyForVideo());events.clear();renderer.FrameMove();
  assert(!renderer.m_bTriggerUpdateResolution&&has("engage-no-mode")&&has("engage-stale"));
  assert(at("engage-no-mode")<at("engage-stale"));
  settings.delay=0;f.win.m_pGLContext.bindOk=false;
  assert(!f.gfx.SetVideoResolution(1,false));renderer.m_bTriggerUpdateResolution=true;
  renderer.m_hdrType_override=StreamHdrType::HDR_TYPE_DOLBYVISION;
  events.clear();renderer.FrameMove();
  assert(renderer.m_bTriggerUpdateResolution&&renderer.m_hdrType_override==StreamHdrType::HDR_TYPE_DOLBYVISION);
  assert(!has("engage-no-mode")&&!has("engage-stale"));
  f.win.m_pGLContext.bindOk=true;assert(f.gfx.SetVideoResolution(1,false));
  events.clear();renderer.FrameMove();
  assert(!renderer.m_bTriggerUpdateResolution&&has("engage-no-mode")&&has("engage-stale"));
}
void OffMainDispatch(){
  Fixture f;messenger.main=false;assert(!f.gfx.SetVideoResolution(2,false));
  assert(events==std::vector<std::string>{"send-resolution"});assert(!f.session.DisplayBlocked());
}
void CloseHandoffPresentation(){
  Fixture f;f.gfx.fullscreenVideo=false;
  auto& mute=aml_video_mute_controller();
  f.win.BeginHandoff(); // Older frame cannot discharge a handoff published later.
  auto owner=mute.Acquire();mute.Handoff(owner,std::chrono::steady_clock::now()+std::chrono::seconds(6));
  const auto generation=mute.HandoffGeneration();assert(generation);
  f.win.PresentRenderImpl(true);assert(mute.HandoffGeneration()==generation);
  f.win.BeginHandoff();f.win.PresentRenderImpl(false);assert(mute.HandoffGeneration()==generation);
  f.win.m_pGLContext.swapOk=false;f.win.PresentRenderImpl(true);assert(mute.HandoffGeneration()==generation);
  f.win.m_pGLContext.swapOk=true;f.win.m_delayDispReset=true;f.win.m_dispResetTimer.past=false;
  f.win.PresentRenderImpl(true);assert(mute.HandoffGeneration()==generation);
  f.win.m_delayDispReset=false;f.gfx.fullscreenVideo=true;
  f.win.PresentRenderImpl(true);assert(mute.HandoffGeneration()==generation);
  f.gfx.fullscreenVideo=false;f.win.PresentRenderImpl(true);assert(!mute.HandoffGeneration());
  owner=mute.Acquire();mute.Handoff(owner,std::chrono::steady_clock::now()-std::chrono::seconds(1));
  f.win.PresentRenderImpl(false);assert(!mute.HandoffGeneration()); // skipped renders still expire
}
int main(){HeadlessWindow();ExactWhitelistSizeWins();FramePackingTiming();CloseHandoffPresentation();ExactNativeParents();PendingAndLatestPayload();OwnCaptureAndDirectWindow();FailedRebind();FailedGeometry();DelayedResetAndSwap();RenderIntentAndEngage();NoModeAndForcedFrac();GuiResizeKeepsRequiredHandshake();Vs10ToDvCountsAsDv();DvMappedToSdrLeavesDv();ShutdownOwnsPendingDisplay();NoModeNeedsReadiness();OffMainDispatch();}
'''

if __name__ == '__main__':
    main()
