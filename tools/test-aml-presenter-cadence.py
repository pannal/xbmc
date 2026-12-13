#!/usr/bin/env python3
"""Run actual presenter scheduling/selection with deterministic clock/wait substitutes.

No OS scheduling, native driver, audio-clock discipline or target/HDMI proof.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HARNESS = r'''

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <cassert>
#include <iostream>
#include <cmath>
using namespace std::chrono_literals;
struct TestClock {
 static inline std::chrono::steady_clock::time_point now{};
 static auto Now(){return now;}
 static double Us(){return std::chrono::duration<double,std::micro>(now.time_since_epoch()).count();}
 static void Add(double us){now+=std::chrono::nanoseconds(std::llround(us*1000));}
};
static double oversleep=100;
static std::function<void()> onWait;
static std::function<void(std::chrono::steady_clock::time_point)> inspectDeadline;
static bool stalled=false;
static double stallAt=0;
static uint64_t currentEpoch=1;
struct TestCondition {
 void notify_all(){}
 template<class L,class P> void wait(L&,P p){assert(p());}
 template<class L,class D,class P> bool wait_for(L&,D,P p){return p();}
 template<class L,class T,class P> bool wait_until(L& lock,T target,P p){
  lock.unlock();if(inspectDeadline)inspectDeadline(target);if(onWait)onWait();
  if(TestClock::now<target)TestClock::now=target;
  TestClock::Add(oversleep);lock.lock();return p();
 }
};
#include "Presenter.h"
struct Frame:CAMLPresenter::Frame {
 bool submitted=false;
 Submission Submit(int&) override {TestClock::Add(10);if(epoch!=currentEpoch)return Submission::INVALIDATED;if(submitted)return Submission::REUSED;submitted=true;return Submission::SUBMITTED;}
 bool Poll() override {
  if(stallAt>0&&!stalled&&TestClock::Us()>=stallAt){TestClock::Add(250000);stalled=true;}
  TestClock::Add(5);return true;
 }
 bool Retire() override {TestClock::Add(2);return true;}
};

void steady(double refresh, bool sync, CAMLPresenter::Method method, bool reset=false,
            bool stall=false, double sourceRate=24000.0/1001)
{
 TestClock::now={};int baseline=-1;uint64_t produced=0;CAMLPresenter* q=nullptr;
 currentEpoch=1;double seekOffset=0;
 stalled=false;stallAt=stall?60000000:0;bool resetDone=false,refreshDone=false;
 bool checkReset=false,afterStall=false;double tickBegan=0;
 int recoverySkips=-1;
 const double framePeriod=1e6/sourceRate;
 CAMLPresenter::Hooks h;h.start=[] {return true;};h.finish=[]{};h.adjustClock=[](double){};
 h.timing=[&]{
  tickBegan=TestClock::Us();TestClock::Add(5);const double now=TestClock::Us();
  if(reset&&!resetDone&&now>=20000000){
   q->Discard();++currentEpoch;seekOffset=30000000;
   produced=static_cast<uint64_t>(std::ceil((now+seekOffset)/framePeriod));
   q->ResetClock();resetDone=true;checkReset=true;
  }
  if(reset&&!refreshDone&&now>=40000000){refresh=24000.0/1001;refreshDone=true;checkReset=true;}
  while(produced*framePeriod<now+seekOffset+5*framePeriod){
   auto frame=std::make_shared<Frame>();frame->pts=produced++*framePeriod;frame->epoch=currentEpoch;frame->method=method;
   const auto id=q->Reserve(0ms);assert(id);assert(q->Publish(id,frame));
  }
  assert(q->Outstanding()<=16);
  if(now>=2000000&&baseline<0)baseline=q->Skipped();
  if(stall&&now>=62000000&&recoverySkips<0)recoverySkips=q->Skipped();
  if(now>=180000000)q->m_stop=true;
  return CAMLPresenter::Timing{now+seekOffset,1,refresh,0,sync};
 };
 CAMLPresenter presenter(16,h);q=&presenter;
 onWait=[&]{auto c=q->PendingControl();if(c.frame)assert(q->CompleteControl(c));};
 inspectDeadline=[&](auto target){
  const double targetUs=std::chrono::duration<double,std::micro>(target.time_since_epoch()).count();
  if(checkReset){assert(std::abs(targetUs-tickBegan-1e6/refresh)<0.002);checkReset=false;}
  if(stalled&&afterStall)assert(targetUs>tickBegan); // no expired timer slots replayed at entry
  if(stalled)afterStall=true;
 };
 presenter.Show(true);presenter.Authorized();presenter.Run();
 assert(presenter.State()==CAMLPresenter::Phase::STOPPED);
 auto stats=presenter.Diagnostics();
 auto skips=presenter.TakeSkipEpisodes();
 assert(presenter.TakeSkipEpisodes().empty());
 if(!reset&&!stall){
  std::cout<<"refresh="<<refresh<<" sync="<<sync<<" method="<<int(method)
           <<" steady_skipped="<<presenter.Skipped()-baseline<<" wakeMax="<<stats.wakeLateMaxUs<<"\n";
  assert(presenter.Skipped()==baseline);
  assert(stats.missedDeadlines==0&&stats.wakeLateMaxUs==100);
 }
 if(stall){
  assert(stalled&&stats.missedDeadlines>=4&&stats.loopGapMaxUs>=250000);
  assert(presenter.Skipped()>baseline&&presenter.Skipped()==recoverySkips);
  bool found=false;
  for(const auto& event:skips){
   if(event.loopGapUs>=250000){
    assert(event.render-event.pts>62000&&event.queued>2&&event.count>0);
    assert(event.epoch==1&&event.timing.refresh==refresh&&event.wakeLateUs>200000);found=true;
   }
  }
  assert(found);
 }
 if(reset){assert(resetDone&&refreshDone&&stats.missedDeadlines==0&&presenter.Observe().epoch==2);}
 presenter.TakeFrames();onWait={};inspectDeadline={};
}
void bounded_events()
{
 CAMLPresenter::Hooks h;h.adjustClock=[](double){};
 CAMLPresenter q(16,h);q.Show(true);
 // Exercise the production late-selection branch, independently of Run's clock.
 for(int i=0;i<12;++i){
  q.m_queue.clear();
  for(int j=0;j<6;++j){auto f=std::make_shared<Frame>();f->pts=j*41708;f->epoch=i+1;q.m_queue.push_back(f);}
  q.Select({1000000,1,24000.0/1001,0,false});
 }
 const auto events=q.TakeSkipEpisodes();
 assert(events.size()==8&&q.m_lostSkipEpisodes==4);
 assert(events.front().serial==5&&events.back().serial==12);
 for(const auto& e:events)assert(e.count==4&&e.queued==6&&e.render-e.pts==1000000&&e.serial==e.epoch);
 assert(q.TakeSkipEpisodes().empty());q.TakeFrames();
}
void queued_text_wakes_gui_before_onset()
{
 using Content = CAMLPresenter::OverlayContent;
 const double pts = 1000000;
 // Four refreshes at 24 Hz. At 120 Hz a repeatedly selected 24p picture
 // still needs to see the next Matroska timestamp, rounded to milliseconds.
 const double until = CAMLPresenter::TextPrerollEnd(pts, 24, 24);
 assert(std::abs(until - pts - 4 * DVD_TIME_BASE / 24.0) < 1);
 assert(CAMLPresenter::TextPrerollEnd(pts, 120, 24) >= pts + 42000);
 assert(CAMLPresenter::TextPrerollEnd(pts, 60, 0) < pts + 67000);

 CAMLPresenter queue(4, {});
 auto next = std::make_shared<Frame>();
 queue.m_appliedEpoch = next->epoch = 1;
 queue.m_applied = queue.m_control;
 queue.m_show = true;
 queue.m_queue.push_back(next);
 next->pts = until;
 for (auto content : {Content::EMPTY, Content::OTHER, Content::TEXT})
 {
   next->overlayContent = content;
   assert(queue.HasUpcomingText(pts, until) == (content == Content::TEXT));
 }
 // A wake requests a redraw only. Nothing was submitted, selected or published.
 assert(!queue.Observe().payload && !next->selected && queue.m_queue.front() == next);
 assert(!queue.HasUpcomingText(until, until));
 assert(!queue.HasUpcomingText(pts, until - 1));
 queue.m_show = false;
 assert(!queue.HasUpcomingText(pts, until));
 queue.m_show = true;
 next->epoch = 2;
 assert(!queue.HasUpcomingText(pts, until));
 next->epoch = 1;
 ++queue.m_control;
 assert(!queue.HasUpcomingText(pts, until));
}
void gui_refresh_selection()
{
 using Content=CAMLPresenter::OverlayContent;
 CAMLPresenter q(4,{});
 auto current=std::make_shared<Frame>(), next=std::make_shared<Frame>();
 current->epoch=next->epoch=1;
 current->pts=1000000;next->pts=1041667; // 24 fps content
 q.m_current=current;q.m_queue.push_back(next);
 q.m_observation={nullptr,958333,1,Content::TEXT};
 current->overlayContent=next->overlayContent=Content::TEXT;
 q.m_applied=q.m_control;q.m_appliedEpoch=1;q.m_show=true;
 q.m_guiRefreshPeriod=1000000.0/60;
 double submitted;
 auto gui=[&]{return q.ObserveForGui(true,submitted).pts;};
 assert(gui()==958333); // Poll has no admission.
 current->pollingSubmitted=true;
 q.m_nextRefreshPts=current->pts+q.m_guiRefreshPeriod;
 assert(gui()==current->pts && submitted==current->pts);
 q.m_nextRefreshPts+=q.m_guiRefreshPeriod;
 assert(gui()==next->pts && submitted==current->pts);
 q.m_past=std::make_shared<Frame>(); // A combined pass cannot combine again.
 assert(gui()==current->pts);
 q.m_past.reset();
 next->overlayContent=Content::OTHER;
 assert(gui()==current->pts);
 next->overlayContent=Content::EMPTY;
 assert(gui()==next->pts); // End of a timed cue.
 current->overlayContent=Content::EMPTY;
 q.m_observation.overlayContent=Content::OTHER;
 assert(gui()==958333); // Keep the completed menu until the native pass completes.
 q.m_observation.overlayContent=Content::EMPTY;
 assert(gui()==958333); // No timed overlay involved.
 next->overlayContent=Content::TEXT;
 assert(gui()==next->pts); // Start of a cue in a previously empty batch.
 next->epoch=2;
 assert(gui()==958333);
}
void paused_selection()
{
 int adjustments=0;
 CAMLPresenter::Hooks h;h.adjustClock=[&](double){++adjustments;};
 CAMLPresenter q(4,h);q.Show(true);
 auto held=std::make_shared<Frame>();held->pts=0;held->presented=true;
 auto next=std::make_shared<Frame>();next->pts=41708;
 q.Restore(held,{next},-1);
 for(int i=0;i<40;++i)q.Select({1000000,1,24000.0/1001,0,true,true});
 assert(q.m_current==held&&q.m_queue.size()==1);
 assert(adjustments==0); // paused selection must not discipline the clock
 next->force=true;
 q.Select({1000000,1,24000.0/1001,0,true,true});
 assert(q.m_current==next&&q.m_queue.empty());
 q.TakeFrames();

 CAMLPresenter stepping(4,h);stepping.Show(true);
 auto stepHeld=std::make_shared<Frame>();stepHeld->pts=0;
 auto stepNext=std::make_shared<Frame>();stepNext->pts=41708;
 auto future=std::make_shared<Frame>();future->pts=83416;
 stepping.Restore(stepHeld,{stepNext,future},-1);
 const int beforeStep=adjustments;
 stepping.Select({41708,1,24000.0/1001,0,true,true,true,1});
 assert(stepping.m_current==stepNext); // actual frame advance need not set Frame::force
 for(int i=0;i<40;++i)stepping.Select({41708,1,24000.0/1001,0,true,true,true,1});
 assert(stepping.m_current==stepNext&&adjustments==beforeStep);
 stepping.TakeFrames();

 // A forward step crosses a PTS gap the paused clock never reaches, then holds.
 CAMLPresenter gap(4,h);gap.Show(true);
 auto gapHeld=std::make_shared<Frame>();gapHeld->pts=0;gapHeld->presented=true;
 auto gapNext=std::make_shared<Frame>();gapNext->pts=125124;
 auto gapAfter=std::make_shared<Frame>();gapAfter->pts=166832;
 gap.Restore(gapHeld,{gapNext,gapAfter},-1);
 for(int i=0;i<120;++i)gap.Select({41708,1,24000.0/1001,0,true,true,true,1});
 assert(gap.m_current==gapNext&&gapNext->advanceCount==1&&gap.Skipped()==0);
 assert(gap.m_queue.size()==1&&gap.m_queue.front()==gapAfter); // held until the next step
 gap.Select({83416,1,24000.0/1001,0,true,true,true,2});
 assert(gap.m_current==gapAfter&&gapAfter->advanceCount==2);
 gap.TakeFrames();

 CAMLPresenter initial(4,h);initial.Show(true);
 auto first=std::make_shared<Frame>();first->pts=0;
 initial.Restore(nullptr,{first},-1);
 initial.Select({0,1,24000.0/1001,0,false,true});
 assert(initial.m_current==first); // permit a paused startup/replacement frame
 auto draining=std::make_shared<Frame>();draining->pts=41708;
 initial.m_queue.push_back(draining);
 initial.m_forceNext=true;
 initial.Select({0,1,24000.0/1001,0,false,true});
 assert(initial.m_current==draining); // preserve explicit queue draining
 initial.TakeFrames();
}
void step_credits()
{
 const double period=1e6*1001/24000;
 for(double latency:{0.,60000.,100000.})for(double offset:{0.,-60000.}){
  CAMLPresenter::Hooks h;h.adjustClock=[](double){assert(false);};
  CAMLPresenter q(8,h);q.Show(true);q.m_syncOffset=offset;
  auto held=std::make_shared<Frame>();held->pts=0;held->presented=true;
  std::vector<std::shared_ptr<CAMLPresenter::Frame>> frames;
  for(int i=1;i<=6;++i){auto f=std::make_shared<Frame>();f->pts=i*period;frames.push_back(f);}
  q.Restore(held,frames,-1);
  q.Select({0,1,24000.0/1001,latency,true,true,true,0});
  assert(q.m_current==held); // the flag precedes the actual clock advance
  q.Select({period,1,24000.0/1001,latency,true,true,true,1});
  assert(q.m_current==frames[0]&&q.Skipped()==0); // latency must not drop the requested frame
  for(int i=0;i<40;++i)q.Select({period,1,24000.0/1001,latency,true,true,true,1});
  assert(q.m_current==frames[0]);
  for(int i=0;i<40;++i)q.Select({3*period,1,24000.0/1001,latency,true,true,true,3});
  assert(q.m_current==frames[2]&&q.Skipped()==0); // two queued single-step requests
  q.TakeFrames();
 }
 CAMLPresenter::Hooks h;h.adjustClock=[](double){};
 CAMLPresenter q(8,h);q.Show(true);
 auto held=std::make_shared<Frame>();held->presented=true;
 q.Restore(held,{},-1);
 q.Select({0,1,24000.0/1001,0,false,false,false,17});
 assert(held->advanceCount==17); // baseline is recorded even with an empty queue
 q.Select({0,1,24000.0/1001,0,false,true,true,17});
 q.Select({3*period,1,24000.0/1001,0,false,true,true,20});
 assert(held->advanceCount==17); // FrameAdvance(3) before picture delivery
 std::vector<std::shared_ptr<Frame>> frames;
 for(int i=1;i<=3;++i){
  auto f=std::make_shared<Frame>();f->pts=i*period;frames.push_back(f);q.m_queue.push_back(f);
  q.Select({3*period,1,24000.0/1001,0,false,true,true,20});
  assert(q.m_current==f&&f->advanceCount==17+i);
 }
 for(int i=0;i<40;++i)q.Select({3*period,1,24000.0/1001,0,false,true,true,20});
 assert(q.m_current==frames[2]);
 q.ResetClock();q.Discard();
 auto next=std::make_shared<Frame>();next->pts=4*period;q.m_queue.push_back(next);
 q.Select({3*period,1,24000.0/1001,0,false,true,true,20});
 assert(q.m_current==frames[2]); // timing resets do not authorize another step
 q.Select({4*period,1,24000.0/1001,0,false,true,true,21});
 assert(q.m_current==next&&next->advanceCount==21);
 q.TakeFrames();
}


void live_drop_recomputes_lateness()
{
  auto makeQueue = [](int& droppedOut, double& nextOut, size_t& depthOut)
  {
    CAMLPresenter::Hooks hooks;
    hooks.adjustClock = [](double) {};
    hooks.liveDropped = [&](int dropped, double, size_t depth, double nextPts)
    {
      droppedOut = dropped;
      depthOut = depth;
      nextOut = nextPts;
    };
    auto q = std::make_unique<CAMLPresenter>(16, std::move(hooks));
    q->m_show = true;
    for (int i = 0; i < 9; ++i)
    {
      auto f = std::make_shared<Frame>();
      f->pts = i * 20000.0;
      f->epoch = 1;
      f->method = CAMLPresenter::Method::SINGLE;
      f->force = false;
      q->m_queue.push_back(std::move(f));
    }
    return q;
  };

  // Pannal's exact 4 cases: 40, 60, 80, 100 ms corrections on a 50 Hz queue.
  for (double corr : {40000.0, 60000.0, 80000.0, 100000.0})
  {
    int dropped = -1;
    double nextPts = -1;
    size_t depth = 0;
    auto q = makeQueue(dropped, nextPts, depth);
    q->RequestDrop(corr);
    CAMLPresenter::Timing timing{};
    timing.refresh = 50.0;
    timing.clock = 0.0;
    timing.latency = corr;
    timing.speed = 1.0;
    timing.sync = false;
    q->Select(timing);
    assert(q->m_current && q->m_current->pts == corr);
    assert(dropped == static_cast<int>(corr / 20000.0));
    assert(depth == 9);
    assert(nextPts == corr);
    assert(q->m_skipped == 0);
    assert(q->m_late == 0);
    assert(q->m_skipEpisodes.empty());
  }

  // 62 ms ShouldSkip boundary after an 80 ms live drop: 60 ms residual does
  // not trigger an extra skip.
  {
    int dropped = -1;
    double nextPts = -1;
    size_t depth = 0;
    auto q = makeQueue(dropped, nextPts, depth);
    q->RequestDrop(80000.0);
    CAMLPresenter::Timing timing{};
    timing.refresh = 50.0;
    timing.clock = 60000.0;
    timing.latency = 80000.0;
    timing.speed = 1.0;
    timing.sync = false;
    q->Select(timing);
    assert(q->m_current && q->m_current->pts == 80000.0);
    assert(dropped == 4);
    assert(q->m_skipped == 0);
    assert(q->m_skipEpisodes.empty());
    assert(q->m_late == 3);
  }

  // 70 ms residual after an 80 ms live drop skips post-drop 80 ms, selects
  // 100 ms, and records post-drop queue diagnostics (pts=80 ms, queued=5).
  {
    int dropped = -1;
    double nextPts = -1;
    size_t depth = 0;
    auto q = makeQueue(dropped, nextPts, depth);
    q->RequestDrop(80000.0);
    CAMLPresenter::Timing timing{};
    timing.refresh = 50.0;
    timing.clock = 70000.0;
    timing.latency = 80000.0;
    timing.speed = 1.0;
    timing.sync = false;
    q->Select(timing);
    assert(q->m_current && q->m_current->pts == 100000.0);
    assert(dropped == 4);
    assert(q->m_skipped == 1);
    assert(q->m_late == 2);
    assert(q->m_skipEpisodes.size() == 1);
    const auto& ep = q->m_skipEpisodes.back();
    assert(ep.pts == 80000.0);
    assert(ep.queued == 5);
    assert(ep.count == 1);
    assert(ep.render == 150000.0);
  }

  // A paused forward step must neither trigger nor consume a pending live drop.
  {
    int dropped = -1;
    double nextPts = -1;
    size_t depth = 0;
    auto q = makeQueue(dropped, nextPts, depth);
    auto held = std::move(q->m_queue.front());
    q->m_queue.pop_front();
    held->presented = true;
    held->advanceCount = 0;
    q->m_current = std::move(held);
    q->RequestDrop(80000.0);

    CAMLPresenter::Timing paused{};
    paused.refresh = 50.0;
    paused.clock = 20000.0;
    paused.latency = 80000.0;
    paused.speed = 1.0;
    paused.sync = false;
    paused.paused = true;
    paused.frameAdvance = true;
    paused.advanceCount = 1;
    q->Select(paused);
    assert(q->m_current && q->m_current->pts == 20000.0);
    assert(q->m_current->advanceCount == 1);
    assert(dropped == -1);
    assert(q->m_skipped == 0);

    // Resuming consumes the preserved drop request cleanly.
    CAMLPresenter::Timing resumed{};
    resumed.refresh = 50.0;
    resumed.clock = 40000.0;
    resumed.latency = 80000.0;
    resumed.speed = 1.0;
    resumed.sync = false;
    resumed.paused = false;
    resumed.frameAdvance = false;
    resumed.advanceCount = 1;
    q->Select(resumed);
    assert(q->m_current && q->m_current->pts == 120000.0);
    assert(dropped == 4);
    assert(depth == 7);
    assert(nextPts == 120000.0);
    assert(q->m_skipped == 0);
    assert(q->m_late == 0);
  }
}

void trace_equivalence(){
 auto trace=std::make_unique<PLAYBACK_DIAGNOSTICS::SyncTrace>();
 CAMLPresenter::Hooks hooks;hooks.adjustClock=[](double){};
 CAMLPresenter plain(16,hooks),traced(16,hooks);
 plain.Show(true);traced.Show(true);
 const double period=1e6*1001/24000;
 for(int i=0;i<1600;++i){
  for(auto q:{&plain,&traced}){
   while(q->m_queue.size()<6){
    auto f=std::make_shared<Frame>();
    f->pts=(i+q->Skipped()+q->m_queue.size())*period;
    q->m_queue.push_back(f);
   }
   CAMLPresenter::Timing t{(i+(i>=100))*period+10000-195000,1,24000./1001,195000,true};
   if(q==&traced)t.trace=trace.get();
   t.clockSerial=i;
   q->Select(t);
   q->m_retired.clear();
  }
  assert(plain.m_current->pts==traced.m_current->pts&&plain.Skipped()==traced.Skipped());
  assert(plain.m_samples==traced.m_samples&&plain.m_syncOffset==traced.m_syncOffset);
  assert(plain.m_error==traced.m_error&&plain.m_renderPts==traced.m_renderPts);
 }
 assert(plain.Skipped()==1&&trace->video.Count()==1600&&trace->video.Lost()==64);
 uint64_t serial=64;
 trace->video.Visit([&](const auto& v){
  assert(v.clockSerial==serial&&v.samples==int(serial%31)&&v.skipped==(serial==100));
  assert(v.advanced&&v.selected==(serial+(serial>=100))*period);
  ++serial;
 });
 assert(serial==1600);
 plain.TakeFrames();traced.TakeFrames();
}

int main(){
  PLAYBACK_DIAGNOSTICS::SetEnabled(true);
 trace_equivalence();
 paused_selection();
 step_credits();
 for(double rate : {24000./1001,24.,25.,30000./1001,30.,50.,60000./1001,60.})
  for(bool sync : {false,true})
   steady(rate,sync,CAMLPresenter::Method::SINGLE,false,false,rate);
 steady(48000.0/1001,true,CAMLPresenter::Method::SINGLE);
 steady(48000.0/1001,true,CAMLPresenter::Method::BOB);
 steady(60000.0/1001,false,CAMLPresenter::Method::SINGLE);
 steady(60,false,CAMLPresenter::Method::SINGLE);
 steady(60,false,CAMLPresenter::Method::SINGLE,true);
 steady(24000.0/1001,true,CAMLPresenter::Method::SINGLE,false,true);
 bounded_events();
 queued_text_wakes_gui_before_onset();
 gui_refresh_selection();
 live_drop_recomputes_lateness();
 std::cout<<"PASS cadence/reset/refresh/stall recovery, bounded skip events and live-drop lateness\n";
}
'''


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--negative-control',action='store_true')
    args=parser.parse_args()
    original=(ROOT/'xbmc/cores/VideoPlayer/VideoRenderers/AMLPresenter.h').read_text()
    # Only the platform time/wait backend and private test access are replaced.
    source=original.replace('std::chrono::steady_clock::now()', 'TestClock::Now()')
    source=source.replace('std::condition_variable m_changed;', 'TestCondition m_changed;')
    source=source.replace('\nprivate:', '\npublic:')
    with tempfile.TemporaryDirectory(prefix='presenter-cadence-') as tmp:
        out=Path(tmp);(out/'test.cpp').write_text(HARNESS)
        def run(header, negative=False):
            (out/'Presenter.h').write_text(header)
            subprocess.run([os.environ.get('CXX','g++'),'-std=c++17','-Wall','-Wextra','-Werror','-pthread',
                            '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(ROOT/'xbmc'),
                            '-I'+str(out),str(out/'test.cpp'),'-o',str(out/'test')],check=True)
            result=subprocess.run([str(out/'test')],capture_output=negative,text=True,timeout=20)
            if negative:
                assert result.returncode!=0 and 'Assertion' in result.stderr, result
                print('Rejected negative control')
            else:
                result.check_returncode()
        run(source)
        if args.negative_control:
            needle='      timing.trace->video.Add('
            assert source.count(needle)==1
            run(source.replace(needle,'      m_syncOffset += 1;\n'+needle),True)
            needle='          nextTick += period;'
            assert source.count(needle)==1
            run(source.replace(needle,'          nextTick = iterationStart; // restored deadline drift\n'+needle),True)
            run(source.replace('timing.advanceCount != *consumed', 'true'),True)
            run(source.replace(' || forwardStep)', ' || (forwardStep && false))'),True)
            run(source.replace('!pausedStep && ShouldSkip(diff, m_queue.size())',
                               'ShouldSkip(diff, m_queue.size())'),True)


if __name__=='__main__':
    main()
