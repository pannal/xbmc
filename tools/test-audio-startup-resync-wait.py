#!/usr/bin/env python3
"""Production audio writes into a paused startup sink against a waiting resync.

Extracts WaitsForResync, Process's queue selection, the head of its timeout
branch and the hold in ProcessDecoderOutput unchanged, and runs them with a
host queue, a sink that only reports its levels and pause state, and a codec
that serves frames it already holds - the way Omniphony serves its rendered
reserve while no packet is read. A write the paused sink has no room for must
not be attempted: CAudioSinkAE::AddPackets would wait out its deadline with the
resync queued behind it. The frame waits on the queue instead, which hands over
the resync at once, and is written whole after it. Frames that fit, exactly or
with room to spare, a playing sink, other sync states and passthrough are
written as before.

The matrix only varies the inputs of those claims: sync state, pause state, an
existing stream, passthrough, sink level and the part of a frame still to go.
Host test only, not a device measurement.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def between(text, start, end, after=None, include_end=False):
    begin = text.index(start, text.index(after) if after else 0)
    stop = text.index(end, begin) + (len(end) if include_end else 0)
    return text[begin:stop]


def sources(root):
    audio = (root / "xbmc/cores/VideoPlayer/VideoPlayerAudio.cpp").read_text()
    waits = between(audio, "bool WaitsForResync(", "\n}\n", include_end=True)
    selection = between(audio, "    auto timeout =", "    onlyPrioMsgs = false;",
                        after="void CVideoPlayerAudio::Process()", include_end=True)
    branch = between(audio, "      if (!sinkPaused && !waitForResync && ProcessDecoderOutput",
                     "      // if we only wanted priority messages",
                     after="else if (ret == MSGQ_TIMEOUT)")
    hold = between(audio, "  if (WaitsForResync(m_syncState, m_audioSink, audioframe))",
                   "    return true;\n", after="bool CVideoPlayerAudio::ProcessDecoderOutput(",
                   include_end=True)
    return waits, selection, branch, hold


HARNESS = r'''
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <vector>
using namespace std::chrono_literals;

#define CHECK(condition, witness) \
  do { if (!(condition)) { std::cerr << "FAIL: " << (witness) << "\n"; std::exit(1); } } while (0)

constexpr int DVD_PLAYSPEED_NORMAL = 1000, DVD_PLAYSPEED_PAUSE = 0;
constexpr double DVD_TIME_BASE = 1000000.0;
constexpr int RATE = 48000;
enum MsgQueueReturnCode { MSGQ_OK, MSGQ_TIMEOUT };
struct CDVDMsg { enum Type { GENERAL_RESYNC, DEMUXER_PACKET } type; };
struct IDVDStreamPlayer { enum ESyncState { SYNC_STARTING, SYNC_WAITSYNC, SYNC_INSYNC }; };

struct DVDAudioFrame {
  unsigned int nb_frames = 0, framesOut = 0;
  bool passthrough = false;
  double duration = 0;
};
DVDAudioFrame Block(unsigned int samples, bool passthrough = false) {
  DVDAudioFrame frame;
  frame.nb_frames = samples;
  frame.passthrough = passthrough;
  frame.duration = samples * DVD_TIME_BASE / RATE;
  return frame;
}

// Levels in whole samples, as ActiveAE's buffers hold them. The stream takes
// exactly GetCacheTotal(): the smallest pool it can have.
struct CAudioSinkAE {
  int buffered = 0;
  bool stream = true, paused = true;
  double GetCacheTime() { return static_cast<double>(buffered) / RATE; }
  double GetCacheTotal() { return 0.4; }
  bool IsPaused() { return stream && paused; }
  int Free() { return static_cast<int>(std::lround(GetCacheTotal() * RATE)) - buffered; }
};

@WAITS@

struct Queue {
  std::deque<std::shared_ptr<CDVDMsg>> controls, packets;
  std::vector<std::chrono::milliseconds> timeouts;
  std::vector<int> priorities;
  void Put(CDVDMsg::Type type) {
    auto message = std::make_shared<CDVDMsg>();
    message->type = type;
    (type == CDVDMsg::DEMUXER_PACKET ? packets : controls).push_back(message);
  }
  MsgQueueReturnCode Get(std::shared_ptr<CDVDMsg>& message, std::chrono::milliseconds timeout,
                         int& priority) {
    timeouts.push_back(timeout);
    priorities.push_back(priority);
    // DVDMessageQueue::Get: controls first, packets only below the priority floor.
    // A control queued while it waits is handed over at once.
    auto& queue = priority > 0 || !controls.empty() ? controls : packets;
    if (queue.empty())
      return MSGQ_TIMEOUT;
    message = queue.front();
    queue.pop_front();
    priority = message->type == CDVDMsg::DEMUXER_PACKET ? 0 : 1;
    return MSGQ_OK;
  }
};
struct Clock { double GetClock() { return 0; } };
struct ProcessInfo {
  bool IsTempoAllowed(float speed) { return speed == 1.0f; }
};

struct Player {
  bool m_rendererPending = false;
  IDVDStreamPlayer::ESyncState m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
  int m_speed = DVD_PLAYSPEED_PAUSE;
  bool m_paused = false, onlyPrioMsgs = false;
  bool m_eofDraining = false, m_eofPending = false;
  double m_audioClock = 0;
  Clock clock;
  Clock* m_pClock = &clock;
  ProcessInfo m_processInfo;
  CAudioSinkAE m_audioSink;
  Queue m_messageQueue;
  DVDAudioFrame audioframe;
  std::deque<DVDAudioFrame> codec; // output the codec holds, served without a packet
  int decoderCalls = 0, writes = 0;
  unsigned int written = 0;

  bool ProcessDecoderOutput(DVDAudioFrame& audioframe) {
    ++decoderCalls;
    if (audioframe.nb_frames <= audioframe.framesOut) {
      if (codec.empty())
        return false;
      audioframe = codec.front();
      codec.pop_front();
    }
    {
@HOLD@
    }
    // CAudioSinkAE::AddPackets. A paused sink frees nothing, so in SYNC_WAITSYNC
    // what does not fit would wait for the resync that is queued behind this write.
    const int rest = static_cast<int>(audioframe.nb_frames - audioframe.framesOut);
    CHECK(m_syncState != IDVDStreamPlayer::SYNC_WAITSYNC || audioframe.passthrough ||
              !m_audioSink.IsPaused() || rest <= m_audioSink.Free(),
          "AddPackets called for a frame the paused sink cannot take");
    ++writes;
    written += rest;
    if (!audioframe.passthrough)
      m_audioSink.buffered += rest;
    audioframe.framesOut = audioframe.nb_frames;
    return true;
  }

  // One pass of Process up to its stall test.
  MsgQueueReturnCode Step(std::shared_ptr<CDVDMsg>& pMsg) {
@SELECTION@
    if (ret == MSGQ_TIMEOUT) {
      do {
@BRANCH@
      } while (false);
    }
    return ret;
  }

  void Resync() {
    m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
    m_speed = DVD_PLAYSPEED_NORMAL;
    m_audioSink.paused = false;
  }
};

// A frame the codec just served when the sink is this full.
Player Startup(int buffered, unsigned int samples = 1536, unsigned int out = 0) {
  Player player;
  player.m_audioSink.buffered = buffered;
  player.audioframe = Block(samples);
  player.audioframe.framesOut = out;
  return player;
}

void Matrix() {
  using S = IDVDStreamPlayer;
  for (auto state : {S::SYNC_STARTING, S::SYNC_WAITSYNC, S::SYNC_INSYNC})
    for (bool paused : {false, true})
      for (bool stream : {true, false})
        for (bool passthrough : {false, true})
          for (unsigned int out : {0u, 768u, 1535u})
            for (int margin : {-1, 0, 1}) {
              CAudioSinkAE sink;
              sink.paused = paused;
              sink.stream = stream;
              DVDAudioFrame frame = Block(1536, passthrough);
              frame.framesOut = out;
              const int rest = static_cast<int>(frame.nb_frames - out);
              // One sample of room short, exact, one to spare. The exact levels add up
              // to GetCacheTotal() in double arithmetic as well.
              sink.buffered = 19200 - rest - margin;
              const bool held = WaitsForResync(state, sink, frame);
              const bool eligible = state == S::SYNC_WAITSYNC && paused && stream && !passthrough;
              if (margin < 0)
                CHECK(held == eligible, eligible ? "frame without room written into the paused sink"
                                                 : (!paused ? "running sink starved"
                                                  : !stream ? "frame held with no stream to wait on"
                                                  : passthrough ? "passthrough packet held"
                                                  : "frame held outside SYNC_WAITSYNC"));
              if (margin == 0)
                CHECK(!held, out ? "partial frame measured whole" : "frame that exactly fits held");
              if (margin > 0)
                CHECK(!held, out ? "partial frame measured whole" : "frame that fits held");
            }
  // Every frame done: nothing left to hold.
  CAudioSinkAE full;
  full.buffered = 19200;
  DVDAudioFrame done = Block(1536);
  done.framesOut = done.nb_frames;
  CHECK(!WaitsForResync(S::SYNC_WAITSYNC, full, done), "finished frame held");
}

void HeldUntilResync(bool afterServe, bool eof) {
  // 384 ms buffered: a 32 ms block does not fit the 400 ms stream.
  Player player = Startup(18432);
  player.onlyPrioMsgs = afterServe;
  player.m_eofDraining = player.m_eofPending = eof;
  player.m_messageQueue.Put(CDVDMsg::DEMUXER_PACKET);
  std::shared_ptr<CDVDMsg> message;
  for (int pass = 0; pass < 3; ++pass)
    CHECK(player.Step(message) == MSGQ_TIMEOUT, "message read while none was queued");
  CHECK(player.decoderCalls == 0, "decoder output processed while waiting for the resync");
  CHECK(player.writes == 0, "frame written before the resync");
  CHECK(player.audioframe.framesOut == 0, "held frame lost its place");
  CHECK(player.m_messageQueue.packets.size() == 1, "packet read while waiting for the resync");
  for (size_t i = afterServe ? 1 : 0; i < player.m_messageQueue.timeouts.size(); ++i)
    CHECK(player.m_messageQueue.timeouts[i] > 0ms,
          "held frame polled instead of waiting for the resync");
  for (int priority : player.m_messageQueue.priorities)
    CHECK(priority == 1, "packets admitted while waiting for the resync");
  if (eof)
    CHECK(player.m_eofDraining && player.m_eofPending,
          "end of stream concluded with a frame still held");

  // The resync is read the moment it is queued, then the frame goes out whole.
  player.m_messageQueue.Put(CDVDMsg::GENERAL_RESYNC);
  CHECK(player.Step(message) == MSGQ_OK && message->type == CDVDMsg::GENERAL_RESYNC,
        "resync not handed over to a waiting frame");
  player.Resync();
  CHECK(player.Step(message) == MSGQ_TIMEOUT, "message read while none was queued");
  CHECK(player.m_messageQueue.timeouts.back() == 0ms, "held frame not offered after the resync");
  CHECK(player.writes == 1 && player.written == 1536, "held frame not written whole after the resync");
  if (eof) {
    player.Step(message);
    CHECK(!player.m_eofDraining && !player.m_eofPending, "end of stream never concluded");
  }
}

void ServedBlocksFillThenWait() {
  // The codec serves its reserve with no packet: 320 ms in the sink, three more
  // blocks in hand. Two fit, the third waits for the resync.
  Player player = Startup(15360, 0);
  for (int i = 0; i < 3; ++i)
    player.codec.push_back(Block(1536));
  std::shared_ptr<CDVDMsg> message;
  for (int pass = 0; pass < 8; ++pass)
    player.Step(message);
  CHECK(player.writes == 2 && player.m_audioSink.buffered == 18432,
        "blocks that fit not written before the resync");
  CHECK(player.audioframe.framesOut == 0 && player.codec.empty(), "third block not held whole");
  player.m_messageQueue.Put(CDVDMsg::GENERAL_RESYNC);
  CHECK(player.Step(message) == MSGQ_OK, "resync not handed over to a waiting frame");
  player.Resync();
  player.Step(message);
  CHECK(player.writes == 3 && player.written == 3 * 1536, "held block not written after the resync");
}

void WrittenAsBefore() {
  std::shared_ptr<CDVDMsg> message;
  {
    // Room for the block: submitted at once.
    Player player = Startup(16896);
    player.Step(message);
    CHECK(player.m_messageQueue.timeouts.back() == 0ms && player.writes == 1, "frame that fits held");
  }
  {
    // The rest of a partly written block fits where the whole would not.
    Player player = Startup(18000, 1536, 768);
    player.Step(message);
    CHECK(player.writes == 1 && player.written == 768, "partial frame measured whole");
  }
  {
    // A packet drop restarts the sync with the stream playing: room comes by itself.
    Player player = Startup(18432);
    player.m_audioSink.paused = false;
    player.Step(message);
    CHECK(player.writes == 1, "running sink starved");
  }
  {
    // Passthrough is left as it was.
    Player player = Startup(18432);
    player.audioframe = Block(1536, true);
    player.Step(message);
    CHECK(player.writes == 1, "passthrough packet held");
  }
  {
    // Still starting: the frame that reaches the start level is written.
    Player player = Startup(18432);
    player.m_syncState = IDVDStreamPlayer::SYNC_STARTING;
    player.Step(message);
    CHECK(player.writes == 1, "frame held outside SYNC_WAITSYNC");
  }
}

int main() {
  Matrix();
  for (bool afterServe : {false, true})
    for (bool eof : {false, true})
      HeldUntilResync(afterServe, eof);
  ServedBlocksFillThenWait();
  WrittenAsBefore();
  std::cout << "PASS: audio-startup-resync-wait\n";
}
'''

# Each control removes one part of the change and must be rejected by its witness.
CONTROLS = [
    ("poll-held-frame", "selection",
     "audioframe.nb_frames > audioframe.framesOut && !sinkPaused && !waitForResync;",
     "audioframe.nb_frames > audioframe.framesOut && !sinkPaused;",
     "held frame polled instead of waiting for the resync"),
    ("decode-while-held", "branch",
     "if (!sinkPaused && !waitForResync && ProcessDecoderOutput(audioframe))",
     "if (!sinkPaused && ProcessDecoderOutput(audioframe))",
     "decoder output processed while waiting for the resync"),
    ("conclude-eof-while-held", "branch",
     "if (m_eofDraining && !m_paused && !waitForResync)",
     "if (m_eofDraining && !m_paused)",
     "end of stream concluded with a frame still held"),
    ("write-held-frame", "hold",
     "  if (WaitsForResync(m_syncState, m_audioSink, audioframe))\n    return true;\n",
     "",
     "AddPackets called for a frame the paused sink cannot take"),
    ("hold-running-sink", "waits",
     " || !sink.IsPaused())", ")",
     "running sink starved"),
    ("hold-passthrough", "waits",
     " || frame.passthrough ||", " ||",
     "passthrough packet held"),
    ("measure-whole-frame", "waits",
     "(frame.nb_frames - frame.framesOut) /", "frame.nb_frames /",
     "partial frame measured whole"),
    ("hold-exact-fit", "waits",
     " > sink.GetCacheTotal();", " >= sink.GetCacheTotal();",
     "frame that exactly fits held"),
    ("hold-in-any-state", "waits",
     "syncState != IDVDStreamPlayer::SYNC_WAITSYNC ||",
     "(static_cast<void>(syncState), false) ||",
     "frame held outside SYNC_WAITSYNC"),
]


def harness(parts):
    waits, selection, branch, hold = parts
    return (HARNESS.replace("@WAITS@", waits).replace("@SELECTION@", selection)
            .replace("@BRANCH@", branch).replace("@HOLD@", hold))


def run(source, directory, label, root):
    path = directory / (label + ".cpp")
    path.write_text(source)
    exe = directory / label
    subprocess.run([os.environ.get("CXX", "g++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-variable", "-fsanitize=address,undefined",
                    "-fno-omit-frame-pointer", str(path), "-o", str(exe)], check=True)
    env = os.environ.copy()
    env.setdefault("ASAN_OPTIONS", "detect_leaks=0")
    return subprocess.run([str(exe)], text=True, capture_output=True, env=env)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=ROOT)
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    parts = dict(zip(("waits", "selection", "branch", "hold"), sources(args.root)))
    with tempfile.TemporaryDirectory(prefix="audio-startup-resync-wait-") as tmp:
        directory = Path(tmp)
        result = run(harness(parts.values()), directory, "production", args.root)
        if result.returncode:
            raise AssertionError(result.stdout + result.stderr)
        print(result.stdout, end="")
        if args.negative_controls:
            for label, part, old, new, witness in CONTROLS:
                assert parts[part].count(old) == 1, (label, old)
                mutated = dict(parts)
                mutated[part] = parts[part].replace(old, new)
                result = run(harness(mutated.values()), directory, label, args.root)
                if result.returncode == 0 or "FAIL: " + witness not in result.stderr:
                    raise AssertionError("negative control %s not rejected by '%s': %s"
                                         % (label, witness, result.stdout + result.stderr))
                print("REJECTED:", label, "-", witness)


if __name__ == "__main__":
    main()
