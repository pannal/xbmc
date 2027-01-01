#!/usr/bin/env python3
"""Force stream-open and display-pause publications to overlap in both orders.

Run the production callbacks and queue methods. A recording mutex, clock and
stream endpoints control scheduling without running a codec or display driver.
"""
import os
from pathlib import Path
import runpy
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PLAYER = ROOT / 'xbmc/cores/VideoPlayer'
fixture = runpy.run_path(str(ROOT / 'tools/test-player-lifecycle.py'))
block = fixture['block']


def harness():
    source = fixture['harness']().split('struct CVideoPlayerAudio {')[0]
    source = source.replace('PLAYER_ABORT, PLAYER_SEEK,', 'PLAYER_DISPLAY_RESET, PLAYER_ABORT, PLAYER_SEEK,')
    source = source.replace('using CCriticalSection = std::mutex;', MUTEX)
    queue = (PLAYER / 'DVDMessageQueue.cpp').read_text()
    header = (PLAYER / 'DVDMessageQueue.h').read_text()
    initialized = next(line for line in header.splitlines() if ' m_bInitialized{' in line)
    source = source.replace('bool m_bInitialized=true, m_bAbortRequest=false, m_drain=false;',
                            initialized + '\n  bool m_bAbortRequest=false, m_drain=false;')
    source = source.replace(block(source, 'bool IsInited()'), block(header, 'bool IsInited()'))
    init = block(queue, 'void CDVDMessageQueue::Init()').replace('CDVDMessageQueue::', '')
    source = source.replace('struct CDVDMessageQueue {', 'struct CDVDMessageQueue {\n' + init)
    player = (PLAYER / 'VideoPlayer.cpp').read_text()
    methods = [block(player, 'void CVideoPlayer::On' + event + 'Display()')
               for event in ('Lost', 'Reset')]
    for kind in ('Audio', 'Video'):
        opening = block(player, 'bool CVideoPlayer::Open' + kind + 'Stream(')
        assert opening.index('->OpenStream(hint)') < opening.index('SyncDisplayPause(*player);')
    methods.append(block(player, 'void CVideoPlayer::SyncDisplayPause('))
    return source + TEST.replace('@METHODS@', '\n'.join(methods).replace('CVideoPlayer::', ''))


MUTEX = r'''
#include <future>
#include <thread>
struct CCriticalSection {
  std::mutex mutex;
  std::function<void()> blocked;
  void lock() {
    if (mutex.try_lock()) return;
    if (blocked) blocked();
    mutex.lock();
  }
  void unlock() {mutex.unlock();}
};

// The outer operation can proceed once the other operation has either
// completed (unprotected code) or reached the occupied mutex (fixed code).
struct Overlap {
  std::thread worker;
  std::promise<void> reached;
  std::once_flag once;
  void start(CCriticalSection& lock, std::function<void()> other) {
    auto notify = [this]{std::call_once(once, [this]{reached.set_value();});};
    lock.blocked = notify;
    worker = std::thread([other, notify]{other();notify();});
    assert(reached.get_future().wait_for(std::chrono::seconds(5)) == std::future_status::ready);
  }
};
'''

TEST = r'''
struct IDVDStreamPlayer {
  CDVDMessageQueue queue;
  IDVDStreamPlayer() {queue.Init();}
  std::function<void()> beforePut;
  void SendMessage(std::shared_ptr<CDVDMsg> msg, int priority) {
    if (beforePut) {
      auto hook = std::exchange(beforePut, {});
      hook();
    }
    assert(queue.Put(msg, priority) == MSGQ_OK);
  }
  void check(bool lost, int pauses, int resets) {
    std::shared_ptr<CDVDMsg> msg;
    int priority = 1;
    bool paused = !lost;
    while (queue.Get(msg, 0ms, priority) == MSGQ_OK) {
      if (msg->IsType(CDVDMsg::GENERAL_PAUSE)) {
        paused = std::static_pointer_cast<CDVDMsgBool>(msg)->m_value;
        --pauses;
      } else {
        assert(msg->IsType(CDVDMsg::PLAYER_DISPLAY_RESET));
        --resets;
      }
    }
    assert(paused == lost);
    assert(pauses == 0 && resets == 0);
  }
};
struct Player {
  IDVDStreamPlayer audio, video;
  IDVDStreamPlayer *m_VideoPlayerAudio=&audio, *m_VideoPlayerVideo=&video;
  std::atomic<bool> m_displayLost{false};
  std::atomic<unsigned> m_displayResetGeneration{0};
  CCriticalSection m_displayPauseMutex;
  struct Clock {
    bool paused=false;
    std::function<void()> hook;
    void Pause(bool state) {paused=state; if (hook) hook();}
  } m_clock;
  @METHODS@
};

enum Order { BEFORE, DURING_CALLBACK, DURING_OPEN, AFTER };
void exercise(bool lost, bool audio, Order order) {
  Player p;
  p.m_displayLost = !lost;
  auto& stream = audio ? p.audio : p.video;
  auto open = [&]{p.SyncDisplayPause(stream);};
  auto display = [&]{if (lost) p.OnLostDisplay(); else p.OnResetDisplay();};
  Overlap overlap;
  switch (order) {
    case BEFORE: open();display();break;
    case AFTER: display();open();break;
    case DURING_CALLBACK:
      p.m_clock.hook = [&]{overlap.start(p.m_displayPauseMutex, open);};
      display();
      overlap.worker.join();
      break;
    case DURING_OPEN:
      // The old pause value has already been copied into the message.
      stream.beforePut = [&]{overlap.start(p.m_displayPauseMutex, display);};
      open();
      overlap.worker.join();
      break;
  }
  if (!lost) p.OnResetDisplay(); // duplicate reset must remain a no-op
  assert(p.m_displayLost == lost && p.m_clock.paused == lost);
  assert(p.m_displayResetGeneration == unsigned(!lost));
  p.audio.check(lost, 1 + audio, !lost);
  p.video.check(lost, 1 + !audio, 0);
}
int main() {
  for (bool lost : {false,true})
    for (bool audio : {false,true})
      for (auto order : {BEFORE,AFTER,DURING_CALLBACK,DURING_OPEN})
        exercise(lost, audio, order);
  CDVDMessageQueue q;
  static_assert(std::is_same_v<decltype(q.m_bInitialized), std::atomic<bool>>);
  assert(!q.IsInited());
  q.Init();
  q.End();
  Overlap overlap;
  {
    std::lock_guard lock(q.m_section);
    overlap.start(q.m_section, [&]{q.Init();});
    assert(!q.IsInited());
  }
  overlap.worker.join();
  assert(q.IsInited());
}
'''

if __name__ == '__main__':
    os.environ.setdefault('ASAN_OPTIONS', 'detect_leaks=0')
    with tempfile.TemporaryDirectory(prefix='player-display-pause-') as tmp:
        fixture['run'](harness(), Path(tmp), 'player-display-pause')
