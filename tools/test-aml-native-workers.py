#!/usr/bin/env python3
"""Run exact worker cancellation/admission, real joins and extracted AML boundaries.

FFmpeg scanning, settings, metadata and sysfs are substitutes. Scanner publication,
watch loop, start/stop/replacement and pre-display shutdown methods are production.
"""
import argparse
from pathlib import Path
import runpy

ROOT=Path(__file__).resolve().parents[1]
fixture=runpy.run_path(str(ROOT/'tools/test-aml-native-continuation.py'))
function,run=fixture['function'],fixture['run']
PREFIX=r'''
#include "utils/AMLNativeWorker.h"
#include "utils/AMLActiveAreaVDIN.h"
#include "utils/PM4KStartup.h"
#include "utils/DetectorAdmission.h"
void aml_subtitle_active_area_startup_begin(uint64_t pm4kStartupToken = 0);
@CACHE_HEADER@
#include "windowing/amlogic/AMLDisplayLifecycle.h"
#include <cassert>
#include <cmath>
#include <future>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
using namespace std::chrono_literals;
constexpr int LOGINFO=0,LOGDEBUG=1,LOGWARNING=2,LOGERROR=3;
struct CLog{template<class...T>static void Log(T...){}};
struct Metadata{bool has_level5_metadata=false;int level5_active_area_top_offset=0,level5_active_area_bottom_offset=0,level5_active_area_left_offset=0,level5_active_area_right_offset=0;bool level5_detected=false;};
struct Cache{Metadata meta;Metadata GetVideoDoViFrameMetadata(){return meta;}void ClearVideoDoViFrameMetadata(){meta={};}}cache;
struct CApplicationPlayer{bool IsPlaying(){return true;}int GetCacheLevel(){return 10;}};
struct Components{template<class T>std::shared_ptr<T> GetComponent(){static auto p=std::make_shared<T>();return p;}}components;
struct CServiceBroker{static Cache& GetDataCacheCore(){return cache;}static bool IsServiceManagerUp(){return true;}static Components& GetAppComponents(){return components;}};
struct App{std::string CurrentFile(){return "fallback";}}g_application;
CAMLSession* session=nullptr;
std::atomic<int> writes{0},watchWrites{0};
std::function<void()> writeHook;
struct CSysfsPath{CSysfsPath(const char*,int){assert(session&&!session->AcquireDecoder());++writes;if(writeHook)writeHook();}};
void aml_dv_apply_l5_override_sysfs(){assert(session&&!session->AcquireDecoder());++watchWrites;if(writeHook)writeHook();}
@AUTO_GLOBALS@
struct CSettings {static constexpr int SETTING_COREELEC_AMLOGIC_DV_L5_AUTO_LETTERBOX=1,SETTING_SUBTITLES_DETECTACTIVEAREA=2,SETTING_SUBTITLES_CACHEACTIVEAREA=3,SETTING_SUBTITLES_ISOLATEACTIVEAREA=4,SETTING_SUBTITLES_WAITACTIVEAREA=5,SETTING_COREELEC_AMLOGIC_DV_LEVEL5=6,SETTING_COREELEC_AMLOGIC_DV_DETECT_ACTIVE_AREA=7;};
struct Settings {bool detect=true,wait=false,dvRequested=true;bool GetBool(int id){return id==5?wait:id==2?detect:(id>=6?dvRequested:id<3);}} settingsValue;
Settings* settings(){return &settingsValue;}
bool aml_dv_l5_override_active(){return false;}
bool aml_dv_active_area_detection_requested(){return settingsValue.dvRequested;}
bool aml_subtitle_active_area_enable_decoder_live(const std::shared_ptr<const void>&, unsigned int,
                                                  bool, bool = false);
bool aml_detector_retire_jobs(){return true;}
@CONSTANTS@
@GEOMETRY@
bool aml_dv_auto_letterbox_active(){uint16_t t,b,l,r;return _auto_letterbox_geometry(t,b,l,r);}
@SAMPLE@
@DETECT_ENUM@
int s_dvModeCached=1;constexpr int DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL=1;
bool dvDetection=true;bool aml_dv_detect_active_area_enabled(){return dvDetection;}
bool aml_dv_live_frame_l5_eligible(const std::shared_ptr<const void>& session)
{
 return session && dvDetection;
}
std::atomic<bool> s_detectStable{false},s_detectThrottleActive{false},s_detectCacheStarved{false};
std::atomic<int> s_detectState{DV_DETECT_FAILED};
std::atomic<uint16_t> s_detectedTop{0},s_detectedBottom{0},s_detectedLeft{0},s_detectedRight{0};
constexpr int kDetectCacheCriticalPct=40;
std::atomic<int64_t> s_detectLastCacheCheckMs{0};
@DETECT_GLOBALS@
@IO@
@PUBLISH@
std::function<void(const std::shared_ptr<DetectSource>&,const CAMLNativeWorker::Run&)> scanHook;
void DetectActiveAreaFromFile(const std::shared_ptr<DetectSource>& source,const CAMLNativeWorker::Run& state){assert(scanHook);scanHook(source,state);}
void aml_subtitle_active_area_invalidate(bool preserveGeometry = false, bool restartProbe = false);
void aml_dv_detect_set_file(const std::string&);
void select(const std::string& path,bool native=true,int w=1920,int h=1080){
  aml_dv_detect_set_file(path);assert(aml_subtitle_active_area_configure(w,h,native,true,aml_subtitle_active_area_source()));
}
@CACHE_BOUNDARY@
namespace PERFORMANCE_CORES {inline bool ApplyDetectionCurrentThread(){return true;}} // affinity is covered separately
@METHODS@
struct DV{bool ready=false;bool Retire(){return ready;}};
struct CWinSystemAmlogic{std::unique_ptr<DV> m_dolbyVisionAML=std::make_unique<DV>();bool RetireNativeTransactions();};
@RETIRE@
struct CWinSystemAmlogicGLESContext:CWinSystemAmlogic{
 struct {void CloseTextureUploadContext(){}} m_pGLContext; // EGL lifetime has separate coverage
 void GuiABFinish(const char*){} // diagnostics are a boundary of the shutdown fixture
 void SetNativeGuiWait(bool){} // lease policy is covered by the native GUI wait fixture
 bool m_shutdownRequested=false;CAMLDisplayLifecycle m_displayLifecycle;
 std::unique_ptr<CAMLDisplayLifecycle::Mutation> m_shutdownAdmission;void StopVncGuiListener() {} // No VNC transport in this fixture.
  bool PrepareForShutdown();
};
@PREPARE@
template<class P>void until(P p){auto end=std::chrono::steady_clock::now()+3s;while(!p()){assert(std::chrono::steady_clock::now()<end);std::this_thread::sleep_for(1ms);}}
void ready(){auto d=CAMLSession::FenceDisplay();assert(CAMLSession::TryBeginDisplay(d));assert(CAMLSession::EndDisplay(d,CAMLSession::DisplayPhase::READY));}
void open(CAMLSession& s){auto r=s.Fence();assert(s.BeginMutation(r));assert(s.Complete(r,true));}
void init(CAMLSession& s){ready();open(s);session=&s;writes=0;watchWrites=0;writeHook={};cache.meta={};}
'''
TESTS=r'''
void cancel_before_native_join(){
 // Real joins while the joining owner holds native admission. A lost Cancel
 // becomes a bounded failed future assertion, never an unbounded test hang.
 auto joined=std::async(std::launch::async,[]{
  CAMLNativeWorker worker;CAMLNativeTransaction owner;assert(owner.TryBegin());
  std::promise<void> entered;auto started=entered.get_future();
  worker.Start([&](const CAMLNativeWorker::Run& run){entered.set_value();CAMLNativeTransaction native;assert(!run.Admit(native));});
  assert(started.wait_for(2s)==std::future_status::ready);worker.Stop();assert(!worker.Failure());
 });
 assert(joined.wait_for(3s)==std::future_status::ready);joined.get();
}
void active_retirement_exception(){
 CAMLNativeWorker worker;std::promise<void> entered,release;auto gate=release.get_future().share();
 auto capture=std::make_shared<int>(1);std::weak_ptr<int> weak=capture;
 worker.Start([&,capture](const CAMLNativeWorker::Run& run){CAMLNativeTransaction native;assert(run.Admit(native));entered.set_value();gate.wait();throw 1;});capture.reset();
 auto active=entered.get_future();assert(active.wait_for(2s)==std::future_status::ready);
 assert(!worker.Retire()&&!weak.expired());
 auto display=CAMLSession::FenceDisplay();assert(!CAMLSession::TryBeginDisplay(display));
 release.set_value();until([&]{return worker.Retire();});assert(weak.expired()&&worker.Failure());
 assert(CAMLSession::TryBeginDisplay(display));assert(CAMLSession::EndDisplay(display,CAMLSession::DisplayPhase::READY));
 assert(!worker.Start([](const auto&){assert(false);}));
}
void detector_replacement(){
 CAMLSession s;init(s);std::atomic<int> scanned{0};std::promise<void> entered,cancelled;
 scanHook=[&](const std::shared_ptr<DetectSource>& source,const CAMLNativeWorker::Run& run){assert(source->path=="first");++scanned;entered.set_value();detect_publish(run,source,10,10,0,0);cancelled.set_value();};
 {
  CAMLNativeTransaction owner;assert(owner.TryBegin());select("first");aml_dv_detect_active_area_start();
  auto started=entered.get_future();assert(started.wait_for(2s)==std::future_status::ready);
  assert(writes==4); // only caller-owned reset, never pending result publication
  aml_dv_detect_set_file("first"); // even identical path replaces stream identity
  auto stopped=cancelled.get_future();assert(stopped.wait_for(2s)==std::future_status::ready);
  s_detectWorker.Stop();assert(writes==4);assert(!s_detectWorker.Failure());
  uint16_t t,b,l,r;assert(!aml_subtitle_detect_active_area_get(1920,1080,t,b,l,r));
 }
 // Latest captured selection publishes only after owner admission releases.
 std::promise<void> finished;auto complete=finished.get_future();
 scanHook=[&](const std::shared_ptr<DetectSource>& source,const CAMLNativeWorker::Run& run){assert(source->path=="second");++scanned;detect_publish(run,source,20,20,0,0);finished.set_value();};
 {
  CAMLNativeTransaction owner;assert(owner.TryBegin());select("second");aml_dv_detect_active_area_start();
  assert(writes==8);
 }
 assert(complete.wait_for(2s)==std::future_status::ready);s_detectWorker.Stop();assert(writes==12&&scanned==2&&s_detectedTop==20&&s_detectStable);
 // Source-authored L5 still suppresses detector injection after admission.
 cache.meta.has_level5_metadata=true;cache.meta.level5_active_area_top_offset=8;
 CAMLNativeWorker::Run state({});detect_publish(state,s_detectSource,30,30,0,0);assert(writes==12&&s_detectState==DV_DETECT_OK); // geometry is independent; authored L5 still prevents injection
 {CAMLNativeTransaction owner;assert(owner.TryBegin());aml_dv_detect_active_area_stop();}assert(writes==16&&!s_detectStable);
}
void stop_resets_after_join(){
 CAMLSession s;init(s);std::promise<void> entered;
 scanHook=[&](const std::shared_ptr<DetectSource>&,const CAMLNativeWorker::Run& run){entered.set_value();assert(detect_wait_for_cache(run,80,12000)==-1);assert(detect_interrupt_cb(const_cast<CAMLNativeWorker::Run*>(&run))==1);s_detectStable=true;s_detectState=DV_DETECT_OK;};
 {
  CAMLNativeTransaction owner;assert(owner.TryBegin());select("scan");aml_dv_detect_active_area_start();
  auto active=entered.get_future();assert(active.wait_for(2s)==std::future_status::ready);
  aml_dv_detect_active_area_stop();assert(!s_detectStable&&s_detectState==DV_DETECT_FAILED);
 }
}
void watcher_identity_and_join(){
 CAMLSession s;init(s);
 {
  CAMLNativeTransaction owner;assert(owner.TryBegin());aml_dv_set_active_area_geometry(1918,802,true);aml_dv_auto_letterbox_watch_start();
  auto original=std::atomic_load(&s_autoLbGeneration);
  aml_dv_set_active_area_geometry(3840,1600,true);assert(original->load());
  aml_dv_auto_letterbox_watch_stop();assert(watchWrites==0&&s_autoLbAdditive);
 }
 cache.meta={true,280,280,0,0,false};
 std::promise<void> applied;auto complete=applied.get_future();writeHook=[&]{applied.set_value();};
 {CAMLNativeTransaction owner;assert(owner.TryBegin());aml_dv_auto_letterbox_watch_start();}
 assert(complete.wait_for(2s)==std::future_status::ready);aml_dv_auto_letterbox_watch_stop();assert(watchWrites==1&&!s_autoLbAdditive);
}
void shutdown_drains_before_display(){
 CAMLSession s;init(s);CWinSystemAmlogicGLESContext window;
 std::promise<void> entered,release;auto gate=release.get_future().share();
 scanHook=[&](const std::shared_ptr<DetectSource>&,const CAMLNativeWorker::Run& run){entered.set_value();gate.wait();assert(run.Cancelled());};
 {CAMLNativeTransaction owner;assert(owner.TryBegin());select("last");aml_dv_detect_active_area_start();aml_dv_auto_letterbox_watch_start();}
 auto active=entered.get_future();assert(active.wait_for(2s)==std::future_status::ready);
 assert(!window.PrepareForShutdown()&&!window.m_shutdownAdmission);
 assert(s_detectWorker.Closed()&&s_autoLbWorker.Closed()); // cancellation even while settings unready
 release.set_value();until([&]{return aml_dv_retire_background_work();});
 assert(!window.PrepareForShutdown()&&!window.m_shutdownAdmission);
 window.m_dolbyVisionAML->ready=true;assert(window.PrepareForShutdown());
 auto count=writes.load();aml_dv_detect_active_area_start();aml_dv_auto_letterbox_watch_start();assert(writes==count);
}

void generic_detector(){
 CAMLSession s;init(s);cache.meta={};settingsValue.detect=true;
 auto count=writes.load();
 std::promise<void> finished;auto done=finished.get_future();
 scanHook=[&](const auto& source,const CAMLNativeWorker::Run& run){
   detect_publish(run,source,140,140,0,0);finished.set_value();
 };
 {CAMLNativeTransaction owner;assert(owner.TryBegin());select("SDR|Header=value",false);aml_dv_detect_active_area_start();}
 assert(done.wait_for(2s)==std::future_status::ready);s_detectWorker.Stop();assert(writes==count);
 uint16_t t,b,l,r;assert(aml_subtitle_detect_active_area_get(1920,1080,t,b,l,r)&&t==140&&b==140);
 assert(!aml_dv_detect_active_area_stable());
 assert(!aml_subtitle_detect_active_area_get(3840,2160,t,b,l,r));
 auto selected=aml_subtitle_active_area_source();auto oldSource=s_detectSource;
 aml_subtitle_active_area_invalidate();assert(!aml_subtitle_detect_active_area_get(1920,1080,t,b,l,r));
 CAMLNativeWorker::Run run(oldSource->superseded);detect_publish(run,oldSource,200,200,0,0);
 assert(!aml_subtitle_detect_active_area_get(1920,1080,t,b,l,r));
 assert(aml_subtitle_active_area_configure(1920,1080,false,true,selected));
 CAMLNativeWorker::Run current(s_detectSource->superseded);detect_publish(current,s_detectSource,100,100,0,0);
 assert(aml_subtitle_detect_active_area_get(1920,1080,t,b,l,r)&&t==100);
 aml_dv_detect_set_file("SDR|Header=value"); // identical path, new playback identity
 assert(!aml_subtitle_active_area_configure(1920,1080,true,true,selected));
 detect_publish(current,oldSource,300,300,0,0);assert(!s_detectSource->result);
 assert(writes==count);
 // The default getter deliberately withholds subtitle-only estimates.
 // Missing aspect metadata is not proof of a coded crop. The normal text
 // detection path remains eligible and subtitle-only publication never writes sysfs.
 std::promise<void> cropFinished;auto cropDone=cropFinished.get_future();
 scanHook=[&](const auto& source,const CAMLNativeWorker::Run& state){
   assert(source->path=="crop"&&!source->nativeDV&&source->width==1920&&source->height==800);
   detect_publish_subtitle(state,source,DetectResult{12,12,0,0});cropFinished.set_value();
 };
 select("crop",false,1920,800);aml_dv_detect_active_area_start();
 assert(cropDone.wait_for(2s)==std::future_status::ready);s_detectWorker.Stop();
 assert(aml_subtitle_detect_active_area_get(1920,800,t,b,l,r,true)&&t==12&&b==12&&l==0&&r==0);
 assert(!aml_subtitle_detect_active_area_get(1920,800,t,b,l,r));
 assert(!aml_dv_detect_active_area_stable()&&writes==count&&!s_detectSource->result);
 // Native initial cleanup remains unconditional even after a previous process crash.
 {CAMLNativeTransaction owner;assert(owner.TryBegin());select("native");dvDetection=false;
  aml_dv_detect_active_area_start();assert(writes==count+4);dvDetection=true;
  aml_dv_detect_active_area_stop();}
 assert(writes==count+8);
}

void vdin_samples()
{
 using namespace AML_ACTIVE_AREA_VDIN;
 auto read = [](const char* line) {
  std::istringstream input(line);
  return Read(input, 1920, 1080);
 };
 const auto first = read("1 100 1920 1080 140 939 0 1919 16 180");
 assert(first && (first->borders == Borders{140, 140, 0, 0}));
 assert(!read("2 100 1920 1080 140 939 0 1919 16 180"));
 assert(!read("1 100 3840 2160 140 939 0 1919 16 180"));
 assert(!read("1 100 1920 1080 140 939 0 1919 16 19"));
 assert(!read("1 100 1920 1080 0 939 0 1919 16 180"));
 assert(!read("1 100 1920 1080 940 140 0 1919 16 180"));
 assert(!read("1 100 1920 1080 0 1079 0 1919 2147483647 180"));

 Consensus consensus;
 assert(!consensus.Observe(first));
 assert(!consensus.Observe(first));
 assert(!consensus.Observe(read("1 101 1920 1080 142 937 0 1919 16 180")));
 assert(consensus.Observe(read("1 102 1920 1080 140 939 0 1919 16 180")) == first->borders);
 assert(!consensus.Observe(read("1 103 1920 1080 0 1079 0 1919 16 180")));
 assert(!consensus.Observe(std::nullopt));
 assert(!consensus.Observe(read("1 104 1920 1080 0 1079 0 1919 16 180")));
 assert(!consensus.Observe(read("1 105 1920 1080 0 1079 0 1919 16 180")));
 assert(consensus.Observe(read("1 106 1920 1080 0 1079 0 1919 16 180")) == Borders{});
}

void hevc_border_samples()
{
 using namespace AML_ACTIVE_AREA_VDIN;
 auto read = [](const char* line, Source source) {
  std::istringstream input(line);
  return Read(input, 1920, 1036, source);
 };
 const char* window = "1 1 1920 1036 100 923 212 1707 0 180";
 assert(!read(window, Source::VDIN));
 const auto cropped = read(window, Source::HEVC);
 const auto oneSided = read("1 2 1920 1036 0 1035 0 1887 0 180", Source::HEVC);
 assert(cropped && (cropped->borders == Borders{100, 112, 212, 212}));
 assert(oneSided && (oneSided->borders == Borders{0, 0, 0, 32}));
 assert(!read("1 3 1920 1040 100 923 212 1707 0 180", Source::HEVC));
 assert(!read("1 4 1920 1036 400 923 212 1707 0 180", Source::HEVC));
 auto readUhd = [](const char* line) {
  std::istringstream input(line);
  return Read(input, 3840, 2160, Source::HEVC);
 };
 const auto nearCentered = readUhd("1 1 3840 2160 276 1887 0 3839 0 180 279 275 0 0");
 const auto rawJitter = readUhd("1 2 3840 2160 272 1887 0 3839 0 180 272 272 0 0");
 assert(nearCentered && (nearCentered->borders == Borders{276, 272, 0, 0}));
 assert((nearCentered->snapped == Borders{279, 275, 0, 0}));
 assert(rawJitter && (rawJitter->snapped == Borders{272, 272, 0, 0}));
 const auto legacy = readUhd("1 3 3840 2160 276 1887 0 3839 0 180");
 const auto malformed = readUhd("1 3 3840 2160 276 1887 0 3839 0 180 280 272 0 0");
 assert(legacy && !legacy->snapped && legacy->borders == nearCentered->borders);
 assert(malformed && !malformed->snapped && malformed->borders == nearCentered->borders);
 Consensus refined{Source::HEVC};
 assert(!refined.Observe(nearCentered));
 assert(!refined.Observe(rawJitter));
 assert(refined.Observe(readUhd("1 3 3840 2160 276 1887 0 3839 0 180 279 275 0 0")) ==
        nearCentered->snapped);
 const auto half = readUhd("1 4 3840 2160 276 1883 0 3839 0 180 277 277 0 0 2");
 assert(half && half->tapStep == 2 && (half->snapped == Borders{277, 277, 0, 0}));
 assert(legacy->tapStep == 4 && nearCentered->tapStep == 4);
 assert(!refined.Observe(half)); // New scale starts a fresh consensus.
 assert(!refined.Observe(readUhd("1 5 3840 2160 278 1883 0 3839 0 180 278 276 0 0 2")));
 assert(refined.Observe(readUhd("1 6 3840 2160 276 1883 0 3839 0 180 277 277 0 0 2")) ==
        half->snapped);
 assert(!refined.Observe(readUhd("1 7 3840 2160 280 1883 0 3839 0 180 280 276 0 0 2")));
 const Borders scope{204, 204, 0, 0};
 const Borders jitter{208, 204, 0, 0};
 const Borders different{212, 212, 0, 0};
 const Borders full{};
 const Borders thin{4, 4, 0, 0};
 Consensus consensus{Source::HEVC};
 assert(!consensus.Observe(Sample{1, scope}));
 assert(!consensus.Observe(Sample{2, jitter}));
 assert(!consensus.Observe(Sample{2, jitter}));
 assert(consensus.Observe(Sample{3, scope}) == scope);
 assert(consensus.Observe(Sample{4, jitter}) == scope);
 assert(!consensus.Observe(Sample{5, different}));
 assert(!consensus.Observe(Sample{6, full}));
 assert(!consensus.Observe(Sample{7, full}));
 assert(consensus.Observe(Sample{8, full}) == full);
 assert(!consensus.Observe(Sample{9, thin}));
 assert(!consensus.Observe(Sample{10, thin}));
 assert(consensus.Observe(Sample{11, thin}) == thin);
 assert(!consensus.Observe(Sample{12, full}));
 assert(!consensus.Observe(std::nullopt));
 assert(!consensus.Observe(Sample{13, full}));
 assert(!consensus.Observe(Sample{14, full}));
 assert(consensus.Observe(Sample{15, full}) == full);

 Consensus drifting{Source::HEVC};
 assert(!drifting.Observe(Sample{1, scope}));
 assert(!drifting.Observe(Sample{2, Borders{208, 208, 0, 0}}));
 assert(!drifting.Observe(Sample{3, different}));

 Consensus vdin;
 assert(!vdin.Observe(Sample{1, scope}));
 assert(!vdin.Observe(Sample{2, jitter}));
 assert(!vdin.Observe(Sample{3, scope}));
}

void h264_border_samples()
{
 using namespace AML_ACTIVE_AREA_VDIN;
 auto read = [](const char* line) {
  std::istringstream input(line);
  return Read(input, 1920, 1080, Source::H264);
 };
 const Borders mixed{30, 30, 1, 1};
 const auto sample = read("1 1 1920 1080 30 1049 1 1918 16 100");
 assert(sample && sample->borders == mixed && sample->tapStep == 2 && !sample->snapped);
 Consensus consensus{Source::H264};
 assert(!consensus.Observe(sample));
 assert(!consensus.Observe(read("1 2 1920 1080 29 1047 2 1918 16 100")));
 assert(!consensus.Observe(read("1 3 1920 1080 30 1049 0 1919 16 100")));
 consensus.Reset();
 assert(!consensus.Observe(sample)); // A replacement decoder can repeat the same sequence.
 assert(!consensus.Observe(sample));
 assert(!consensus.Observe(read("1 2 1920 1080 29 1047 2 1918 16 100")));
 assert(consensus.Observe(read("1 3 1920 1080 30 1049 1 1918 16 100")) == mixed);
}

void vdin_playback()
{
 CAMLSession s;init(s);
 std::promise<void> entered;
 auto ready = entered.get_future();
 liveHook = [&](const auto& source, const auto& run) {
  {
   std::lock_guard<std::mutex> lock(s_detectSourceMutex);
   source->liveResult = DetectResult{140, 140, 0, 0};
  }
  entered.set_value();
  assert(!run.WaitFor(2s));
 };
 scanHook = [](const auto&, const auto&) { assert(false); };
 select("live", false);
 assert(!detect_can_use_vdin(*s_detectSource));
 auto selection = aml_subtitle_active_area_source();
 assert(aml_subtitle_active_area_configure(1920, 1080, false, true, selection, 16.0/9.0, true));
 auto explicitScanner = detect_reserve_scanner();
 assert(explicitScanner);
 aml_dv_detect_active_area_start();
 assert(ready.wait_for(2s) == std::future_status::ready);
 uint16_t t, b, l, r;
 assert(aml_subtitle_detect_active_area_get(1920, 1080, t, b, l, r) && t == 140 && b == 140);
 assert(!s_detectSource->result && !s_detectSource->subtitleResult && writes == 0);
 aml_subtitle_active_area_invalidate(true);
 s_detectWorker.Stop();
 assert(!aml_subtitle_detect_active_area_get(1920, 1080, t, b, l, r));
 explicitScanner.reset();

 std::promise<void> fallback;
 auto finished = fallback.get_future();
 liveHook = [](const auto&, const auto&) {};
 scanHook = [&](const auto&, const auto&) { fallback.set_value(); };
 assert(aml_subtitle_active_area_configure(1920, 1080, false, true, selection, 16.0/9.0, true));
 aml_dv_detect_active_area_start();
 assert(finished.wait_for(2s) == std::future_status::ready);
 s_detectWorker.Stop();
 liveHook = {};
}

void hevc_live_only()
{
 CAMLSession s;init(s);
 const bool savedDV = dvDetection;
 dvDetection = false;
 for (bool native : {false, true}) {
  select("hevc-live", native, 3840, 2160);
  s_detectSource->decoderBorderToken = 1;
  std::promise<void> entered;
  auto ready = entered.get_future();
  hevcHook = [&](const auto&, const auto&) { entered.set_value(); return false; };
  scanHook = [](const auto&, const auto&) { assert(false); };
  auto scanner = native ? detect_reserve_scanner() : std::shared_ptr<const void>{};
  assert(!native || scanner);
  {
   CAMLNativeTransaction owner;
   assert(owner.TryBegin());
   aml_dv_detect_active_area_start();
  }
  assert(ready.wait_for(2s) == std::future_status::ready);
  s_detectWorker.Stop();
  assert(!s_detectSource->pending && !s_detectSource->result && !s_detectSource->subtitleResult);
  assert(s_detectSource->scanState == DV_DETECT_SKIPPED);
 }
 select("hevc-fallback", true, 3840, 2160);
 s_detectSource->decoderBorderToken = 2;
 std::promise<void> scanned;
 auto finished = scanned.get_future();
 hevcHook = [](const auto&, const auto&) { return true; };
 scanHook = [&](const auto& source, const auto& run) {
  assert(source->subtitleOnly);
  detect_publish_subtitle(run, source, {40, 40, 0, 0});
  scanned.set_value();
 };
 {
  CAMLNativeTransaction owner;
  assert(owner.TryBegin());
  aml_dv_detect_active_area_start();
 }
 assert(finished.wait_for(2s) == std::future_status::ready);
 s_detectWorker.Stop();
 assert(s_detectSource->subtitleResult && !s_detectSource->result && !s_detectStable);

 settingsValue.detect = false;
 dvDetection = true;
 select("hevc-frame-l5", true, 3840, 2160);
 assert(aml_subtitle_active_area_enable_decoder_live(s_detectSource->selection, 4, true));
 std::promise<void> frameL5Entered;
 auto frameL5Started = frameL5Entered.get_future();
 hevcHook = [&](const auto& source, const auto&) {
  assert(source->hevcFrameL5 && !source->startupScan);
  frameL5Entered.set_value();
  return false;
 };
 scanHook = [](const auto&, const auto&) { assert(false && "native live L5 reached FFmpeg"); };
 {
  CAMLNativeTransaction owner;
  assert(owner.TryBegin());
  aml_dv_detect_active_area_start();
 }
 assert(frameL5Started.wait_for(2s) == std::future_status::ready);
 s_detectWorker.Stop();
 assert(!s_detectSource->result && !s_detectSource->subtitleResult && !s_detectStable);
 settingsValue.detect = true;
 dvDetection = false;

 for (bool unavailable : {false, true}) {
  aml_dv_detect_set_file("hevc-cropped");
  const auto selected = aml_subtitle_active_area_source();
  assert(aml_subtitle_active_area_configure(1920, 1036, false, true, selected,
                                            1920.0 / 1036.0, true));
  assert(s_detectSource->codedCrop);
  assert(aml_subtitle_active_area_enable_decoder_live(selected, 3, false));
  std::promise<void> entered;
  auto started = entered.get_future();
  hevcHook = [&](const auto& source, const auto&) {
   assert(source->decoderBorderToken == 3 && !source->startupScan);
   entered.set_value();
   return unavailable;
  };
  scanHook = [](const auto&, const auto&) { assert(false && "cropped source reached FFmpeg"); };
  {
   CAMLNativeTransaction owner;
   assert(owner.TryBegin());
   aml_dv_detect_active_area_start();
  }
  assert(started.wait_for(2s) == std::future_status::ready);
  const int state = unavailable ? DV_DETECT_SKIP_NON16X9 : DV_DETECT_SKIPPED;
  until([&] { return s_detectSource->scanState == state; });
  s_detectWorker.Stop();
  assert(!s_detectSource->result && !s_detectSource->subtitleResult);
 }
 hevcHook = {};
 dvDetection = savedDV;
}

void fel_subtitles_alongside_l5()
{
 CAMLSession decoder;
 init(decoder);
 select("fel-with-l5", true, 3840, 2160);
 auto source = s_detectSource;
 source->startupWait->store(true);
 assert(aml_subtitle_active_area_enable_decoder_live(source->selection, 5, false, true));
 assert(source->startupWait->load());

 std::promise<void> live, scanned;
 auto liveReady = live.get_future();
 auto scanReady = scanned.get_future();
 hevcHook = [&](const auto& current, const auto& run) {
  {
   std::lock_guard<std::mutex> lock(s_detectSourceMutex);
   assert(current == source && !current->hevcFrameL5);
   current->liveResult = DetectResult{68, 68, 0, 0};
  }
  live.set_value();
  while (run.WaitFor(10ms)) {}
  return false;
 };
 scanHook = [&](const auto& current, const auto& run) {
  assert(current == source && current->startupScan && !current->subtitleOnly);
  detect_publish_subtitle(run, current, {110, 110, 0, 0});
  detect_publish(run, current, 276, 276, 0, 0);
  scanned.set_value();
 };
 {
  CAMLNativeTransaction owner;
  assert(owner.TryBegin());
  aml_dv_detect_active_area_start();
 }
 assert(liveReady.wait_for(2s) == std::future_status::ready);
 assert(scanReady.wait_for(2s) == std::future_status::ready);
 uint16_t top, bottom, left, right;
 bool preferLiveFEL = false;
 assert(aml_subtitle_detect_active_area_get(3840, 2160, top, bottom, left, right,
                                            true, &preferLiveFEL));
 assert(top == 68 && preferLiveFEL);
 aml_dv_detect_active_area_get(top, bottom, left, right);
 assert(top == 276);
 source->policy->timedOut.store(true);
 assert(aml_subtitle_detect_active_area_get(3840, 2160, top, bottom, left, right, true));
 assert(top == 68);
 {
  CAMLNativeTransaction owner;
  assert(owner.TryBegin());
  aml_dv_detect_active_area_stop();
 }
 assert(!aml_subtitle_detect_active_area_get(3840, 2160, top, bottom, left, right, true));
 hevcHook = {};
}

int main(){ready();cancel_before_native_join();active_retirement_exception();detector_replacement();stop_resets_after_join();generic_detector();vdin_samples();hevc_border_samples();h264_border_samples();vdin_playback();hevc_live_only();fel_subtitles_alongside_l5();watcher_identity_and_join();shutdown_drains_before_display();std::cout<<"PASS: native participants, exact runs, real joins and shutdown retirement (ASan/UBSan)\n";}
'''

def source():
    aml=(ROOT/'xbmc/utils/AMLUtils.cpp').read_text()
    globals=aml[aml.index('static CAMLNativeWorker s_autoLbWorker;'):aml.index('void aml_dv_set_active_area_geometry(')]
    detector=aml[aml.index('static CAMLNativeWorker s_detectWorker;'):aml.index('/* Mid-read cache guard.')]
    declaration=(ROOT/'xbmc/utils/AMLUtils.h').read_text().split('bool aml_subtitle_detect_active_area_get(',1)[1].split(';',1)[0]
    detector='bool aml_subtitle_detect_active_area_get('+declaration+';\n'+detector
    configure=(ROOT/'xbmc/utils/AMLUtils.h').read_text().split('bool aml_subtitle_active_area_configure(',1)[1].split(';',1)[0]
    detector='bool aml_subtitle_active_area_configure('+configure+';\n'+detector
    # Force ownership is covered by test-active-area-l5-override.py; this fixture
    # controls sysfs while exercising real worker joins and admission.
    if 'static void detect_apply_l5_override_locked()\n{' in detector:
        detector=detector.replace(function(detector,'static void detect_apply_l5_override_locked()\n{'),'static void detect_apply_l5_override_locked() {}')
        detector=detector.replace(function(detector,'void aml_dv_apply_l5_override_sysfs()'),'')
    detector+=function(aml,'static void detect_publish_subtitle(')
    methods='''
constexpr int AV_CODEC_ID_H264 = 27;
// VDIN sysfs is a boundary of this worker fixture.
std::function<void(const std::shared_ptr<DetectSource>&,const CAMLNativeWorker::Run&)> liveHook;
std::function<bool(const std::shared_ptr<DetectSource>&,const CAMLNativeWorker::Run&)> hevcHook;
void detect_from_vdin(const std::shared_ptr<DetectSource>& source,const CAMLNativeWorker::Run& run){
 assert(liveHook);liveHook(source,run);
}
bool detect_from_live_decoder(const std::shared_ptr<DetectSource>& source,const CAMLNativeWorker::Run& run){
 assert(hevcHook);return hevcHook(source,run);
}
''' + function(aml, 'static bool detect_can_use_vdin(').replace(
        'access(VDIN_ACTIVE_AREA_PATH, R_OK) == 0', 'static_cast<bool>(liveHook)') + '\n'
    methods+='\n'.join(function(aml,sig) for sig in (
      'void aml_dv_set_active_area_geometry(', 'static void _auto_letterbox_watch_run(',
      'void aml_dv_auto_letterbox_watch_start()', 'void aml_dv_auto_letterbox_watch_stop()',
      'void aml_dv_detect_set_file(', 'static void detect_clear_injection_locked(bool nativeSource)\n{',
      'static void detect_clear_injection(', 'bool aml_subtitle_active_area_enable_decoder_live(',
      'void aml_dv_detect_active_area_start()',
      'void aml_dv_detect_active_area_stop()', 'bool aml_dv_retire_background_work()'))
    # Wiring into FFmpeg's interrupt and final publication; the full scan is not host-compiled.
    scan=function(aml,'static void DetectActiveAreaFromFile(')
    assert 'fmtCtx->interrupt_callback.opaque = &input;' in scan
    confidence='aml_dv_detect_active_area_override_get(' in (ROOT/'xbmc/utils/AMLUtils.h').read_text()
    expected_publication='detect_publish(run, source, detTop, detBottom, detLeft, detRight'+(', nativeHighConfidence' if confidence else '')+');'
    assert expected_publication in scan
    assert 'if (source->nativeDV &&' in scan and 'state.store(DV_DETECT_SKIP_NON16X9);' in scan
    assert 's_detectCancel' not in aml
    base=(ROOT/'xbmc/windowing/amlogic/WinSystemAmlogic.cpp').read_text()
    window=(ROOT/'xbmc/windowing/amlogic/WinSystemAmlogicGLESContext.cpp').read_text()
    constants=aml[aml.index('static constexpr uint32_t AUTO_LB_AR_MAX'):aml.index('/* One sample of the current frame')]
    import re
    detector_enum=re.search(r'enum DvDetectState\s*\{.*?\};',(ROOT/'xbmc/utils/AMLUtils.h').read_text(),re.S).group()
    assert 'DV_DETECT_RUNNING = 6' in detector_enum and 'DV_DETECT_SKIP_NON16X9 = 1' in detector_enum
    constants+=re.search(r'enum\s*\{\s*AUTO_LB_SAMPLE_OK.*?\};',aml,re.S).group()
    cache_header='#include "utils/ActiveAreaCache.h"' if '#include "ActiveAreaCache.h"' in aml else ''
    cache_boundary='''namespace ACTIVE_AREA_CACHE {
inline bool ReadIdentity(Identity&){assert(false);return false;}
inline bool Load(const Identity&,Record&){assert(false);return false;}
inline bool Store(const Identity&,const Record&){assert(false);return false;}
}''' if cache_header else ''
    return PREFIX.replace('@CACHE_HEADER@',cache_header).replace('@CACHE_BOUNDARY@',cache_boundary).replace('@DETECT_ENUM@',detector_enum).replace('@CONSTANTS@',constants).replace('@GEOMETRY@',function(aml,'static bool _auto_letterbox_geometry(')).replace('@SAMPLE@',function(aml,'static int _auto_letterbox_duplicate_sample(')).replace('@AUTO_GLOBALS@',globals).replace('@DETECT_GLOBALS@',detector).replace('@IO@','\n'.join(function(aml,sig) for sig in ('static int64_t detect_steady_ms()', 'static int detect_check_interrupted(', 'static int detect_interrupt_cb(', 'static int detect_wait_for_cache('))).replace('@PUBLISH@',function(aml,'static void detect_publish(')+'\n'+function(aml,'static bool detect_schedule_binding()\n{')).replace('@METHODS@',methods).replace('@RETIRE@',function(base,'bool CWinSystemAmlogic::RetireNativeTransactions()')).replace('@PREPARE@',function(window,'bool CWinSystemAmlogicGLESContext::PrepareForShutdown()'))+TESTS

def main():
    parser=argparse.ArgumentParser();parser.add_argument('--negative-controls',action='store_true');args=parser.parse_args()
    code=source();run(code)
    if args.negative_controls:
        path='utils/AMLNativeWorker.h';original=(ROOT/'xbmc'/path).read_text()
        for label,old,new in [
          ('join without cancellation','if (run)\n      run->Cancel();','if (false && run)\n      run->Cancel();'),
          ('ignore stream replacement','m_cancelled || (m_superseded && m_superseded->load())','m_cancelled || (false && m_superseded && m_superseded->load())'),
          ('publish without admission','if (native.TryBegin())','if (native.TryBegin() || true)'),
          ('retire active participant','if (run && !run->m_done)\n      return false;','if (run && !run->m_done)\n      return true;'),
        ]:
            assert old in original
            run(code,(path,original.replace(old,new)),True);print('REJECTED:',label)
        for label,old,new in [
          ('stop misses state reset','s_detectStable.store(false);\n  s_detectState.store(DV_DETECT_FAILED);','/* omit reset */'),
          ('skip background retirement while settings pending','const bool background = aml_dv_retire_background_work();','const bool background = settings && aml_dv_retire_background_work();'),
        ]:
            assert old in code
            run(code.replace(old,new),negative=True);print('REJECTED:',label)

if __name__=='__main__':main()
