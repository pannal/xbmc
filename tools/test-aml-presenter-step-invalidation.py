#!/usr/bin/env python3
"""VIDEO-1: real Run/INVALIDATED/Select must retain unconsumed paused steps.

Reuses cadence's deterministic clock/wait and recording frame adapters. The
entire production presenter header executes; there is no replacement credit
algorithm or expected-failure inversion. Native decoder/IRQ is not exercised.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
cadence = runpy.run_path(str(ROOT / "tools/test-aml-presenter-cadence.py"))

TEST = r"""
int main() {
  TestClock::now={};currentEpoch=2;
  const double period=1e6*1001/24000;
  const int consumed=@CONSUMED@,requested=@REQUESTED@,direction=@DIRECTION@;
  auto held=std::make_shared<Frame>();
  held->pts=0;held->epoch=1;held->presented=true;held->advanceCount=consumed;
  std::vector<std::shared_ptr<CAMLPresenter::Frame>> queued;
  for(int i=1;i<=6;++i){
    auto frame=std::make_shared<Frame>();frame->pts=i*period;frame->epoch=2;
    queued.push_back(frame);
  }
  CAMLPresenter* presenter=nullptr;int ticks=0,selected=0;
  CAMLPresenter::Hooks hooks;
  hooks.start=[]{return true;};hooks.finish=[]{};
  hooks.adjustClock=[](double value){assert(value==0);};
  hooks.timing=[&]{
    if(++ticks>20)presenter->m_stop=true;
    return CAMLPresenter::Timing{4*period,1,24000.0/1001,100000,false,true,true,requested};
  };
  hooks.selected=[&](double){
    ++selected;
    assert(presenter->Skipped()==0 &&
           "VIDEO-1 invalidation re-enabled lateness dropping with outstanding paused steps");
    assert(presenter->m_current->advanceCount==consumed+direction*selected &&
           "VIDEO-1 replacement consumed all outstanding step credits");
    if(selected==3)presenter->m_stop=true;
  };
  CAMLPresenter q(8,hooks);presenter=&q;q.Show(true);
  q.Restore(held,queued,-1);q.Authorized();
  onWait=[&]{auto control=q.PendingControl();if(control.frame)assert(q.CompleteControl(control));};
  q.Run();onWait={};
  assert(q.State()==CAMLPresenter::Phase::STOPPED);
  assert(selected==3 && "VIDEO-1 invalidation lost requested unconsumed steps");
  assert(q.m_current==queued[2]);
  q.TakeFrames();
}
"""

# Old-generation frames still queued after a seek are selected by a paused step
# and then INVALIDATED on submission; they must refund the step they consumed.
REFUND = r"""
int main() {
  TestClock::now={};currentEpoch=2;
  const double period=1e6*1001/24000;
  auto held=std::make_shared<Frame>();
  held->pts=0;held->epoch=2;held->presented=true;held->advanceCount=1;
  std::vector<std::shared_ptr<CAMLPresenter::Frame>> queued;
  for(int i=1;i<=6;++i){
    auto frame=std::make_shared<Frame>();frame->pts=i*period;frame->epoch=i<=2?1:2;
    queued.push_back(frame);
  }
  CAMLPresenter* presenter=nullptr;int ticks=0,valid=0;
  CAMLPresenter::Hooks hooks;
  hooks.start=[]{return true;};hooks.finish=[]{};
  hooks.adjustClock=[](double value){assert(value==0);};
  hooks.timing=[&]{
    if(++ticks>40)presenter->m_stop=true;
    return CAMLPresenter::Timing{period,1,24000.0/1001,100000,false,true,true,4};
  };
  hooks.selected=[&](double){
    assert(presenter->Skipped()==0);
    if(static_cast<Frame*>(presenter->m_current.get())->epoch!=currentEpoch)return;
    ++valid;
    assert(presenter->m_current->advanceCount==1+valid &&
           "VIDEO-1 invalidated stale frames kept their step credit");
    if(valid==3)presenter->m_stop=true;
  };
  CAMLPresenter q(8,hooks);presenter=&q;q.Show(true);
  q.Restore(held,queued,-1);q.Authorized();
  onWait=[&]{auto control=q.PendingControl();if(control.frame)assert(q.CompleteControl(control));};
  q.Run();onWait={};
  assert(valid==3 && "VIDEO-1 stale invalidated frames consumed visible steps");
  assert(q.m_current==queued[4]);
  q.TakeFrames();
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--direction", choices=["forward", "backward"], default="forward")
    parser.add_argument("--refund", action="store_true",
                        help="stale queued frames invalidated after a paused step")
    parser.add_argument("--negative-control", action="store_true",
                        help="with --refund, require the test to reject a charged invalidation")
    args = parser.parse_args()
    source = (ROOT / "xbmc/cores/VideoPlayer/VideoRenderers/AMLPresenter.h").read_text()
    source = source.replace("std::chrono::steady_clock::now()", "TestClock::Now()")
    source = source.replace("std::condition_variable m_changed;", "TestCondition m_changed;")
    source = source.replace("\nprivate:", "\npublic:")
    prefix = cadence["HARNESS"].split("void steady(")[0]
    test = TEST.replace("@CONSUMED@", "1" if args.direction == "forward" else "4")
    test = test.replace("@REQUESTED@", "4" if args.direction == "forward" else "1")
    test = test.replace("@DIRECTION@", "1" if args.direction == "forward" else "-1")
    if args.refund:
        test = REFUND
        if args.negative_control:
            old = "m_current->stepBase.value_or(m_current->advanceCount);"
            assert source.count(old) == 1
            source = source.replace(old, "m_current->advanceCount;")
    with tempfile.TemporaryDirectory(prefix="presenter-step-invalidation-") as directory:
        out = Path(directory)
        (out / "Presenter.h").write_text(source)
        (out / "test.cpp").write_text(prefix + test)
        subprocess.run([
            os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
            "-pthread", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie",
            "-I" + str(ROOT / "xbmc"), "-I" + str(out), str(out / "test.cpp"),
            "-o", str(out / "test"),
        ], check=True)
        result = subprocess.run([str(out / "test")], timeout=20)
        if args.refund and args.negative_control:
            assert result.returncode != 0, "negative control survived"
            print("Rejected negative control")
        else:
            assert result.returncode == 0, result.returncode


if __name__ == "__main__":
    main()
