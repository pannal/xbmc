#!/usr/bin/env python3
"""Subtitle reread replay filter regression.

Compiles the real CVideoPlayer::CheckIsCurrent, IsReplayedPacket, UpdateTimestamps and
RereadSubtitleData from the source tree into a host fixture. Demuxer, input stream, clock
messenger and the synchronized seek (SeekForSubtitleData) are recording stubs. Delivered
packets go through UpdateTimestamps like ProcessAudioData/ProcessVideoData. The player handles
a queued seek before the next demuxer read: with a flush it ends the feed (the flush drops what
was delivered after it was queued), a skipped seek (not seekable, rejected) only leaves the
queue. Not a decoder or device test.

The video sequence is pannal's review case: decode order I0, P3, B1, B2 with PTS 960000,
1080000, 1000000, 1040000 us, the first three already delivered.
"""
import argparse
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('lifecycle', ROOT / 'tools/test-player-lifecycle.py')
f = importlib.util.module_from_spec(spec)
spec.loader.exec_module(f)

PREFIX = r'''
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>
#define DVD_NOPTS_VALUE 0xFFF0000000000000
#define DVD_TIME_BASE 1000000
#define DVD_MSEC_TO_TIME(x) ((double)(x) * DVD_TIME_BASE / 1000)
#define DVD_TIME_TO_MSEC(x) ((int)((double)(x) * 1000 / DVD_TIME_BASE))
#define __FUNCTION__ "fixture"
constexpr int LOGDEBUG = 0, LOGWARNING = 1, DVDSTREAM_TYPE_FILE = 1;
constexpr int DVD_PLAYSPEED_NORMAL = 1000, DVD_PLAYSPEED_PAUSE = 0;
enum StreamType { STREAM_NONE, STREAM_AUDIO, STREAM_VIDEO };
struct CLog { template<typename... A> static void LogF(int, const char*, A&&...) {} };
struct IDVDStreamPlayer { enum ESyncState { SYNC_STARTING, SYNC_WAITSYNC, SYNC_INSYNC }; };
struct DemuxPacket { int iStreamId; double pts, dts, duration; int dispTime; std::string name; };
struct CDemuxStream { int64_t demuxerId = 0; int source = 0; StreamType type; };
struct Hint { bool is_dual_track = false; };
struct CCurrentStream {
  int id = -1; int64_t demuxerId = 0; int source = 0; StreamType type;
  double dts = DVD_NOPTS_VALUE, dur = DVD_NOPTS_VALUE; int dispTime = 0;
  bool replaying = false, dtsFromPts = false; double replayDts = DVD_NOPTS_VALUE, maxPts = DVD_NOPTS_VALUE, replayMaxPts = DVD_NOPTS_VALUE; bool replayPasses = false;
  IDVDStreamPlayer::ESyncState syncState = IDVDStreamPlayer::SYNC_INSYNC;
  double startpts = DVD_NOPTS_VALUE; Hint hint;
  explicit CCurrentStream(StreamType t) : type(t) {}
};
struct ProcessInfo { bool IsTempoAllowed(float) { return false; } };
struct Demuxer { int seeks = 0; bool SeekTime(double, bool) { ++seeks; return true; } };
struct Input { bool IsStreamType(int t) { return t == DVDSTREAM_TYPE_FILE; } bool IsEOF() { return false; } };
struct Clock { double now = 0; double GetClock() { return now; } };
struct CDVDMsg { enum Message { PLAYER_SEEK, PLAYER_SEEK_CHAPTER }; };
struct Messenger { int seeks = 0; int GetPacketCount(CDVDMsg::Message m) { return m == CDVDMsg::PLAYER_SEEK ? seeks : 0; } };
struct State { bool canseek = true; };

class CVideoPlayer {
public:
  CCurrentStream m_CurrentAudio{STREAM_AUDIO}, m_CurrentVideo{STREAM_VIDEO};
  int m_playSpeed = DVD_PLAYSPEED_NORMAL; double m_offset_pts = 0.0;
  ProcessInfo processInfo; ProcessInfo* m_processInfo = &processInfo;
  Demuxer demuxer; Demuxer* m_pDemuxer = &demuxer;
  Input input; Input* m_pInputStream = &input;
  Clock m_clock; bool m_subtitleSeekNewRun = false; int syncSeeks = 0;
  Messenger m_messenger; State m_State;
  enum class SubtitleReplaySeek { NONE, QUEUED, SKIPPED };
  SubtitleReplaySeek m_subtitleReplaySeek = SubtitleReplaySeek::NONE;
  void RecallSubtitlesAfterSeek(double, double) {}
  // PutIfNoMessages
  void SeekForSubtitleData() { ++syncSeeks; if (!m_messenger.seeks) m_messenger.seeks = 1; }
  bool CheckIsCurrent(const CCurrentStream& current, CDemuxStream* stream, DemuxPacket* pkg);
  bool IsReplayedPacket(CDemuxStream* stream, DemuxPacket* packet);
  void UpdateTimestamps(CCurrentStream& current, DemuxPacket* pPacket);
  bool RereadSubtitleData();
};
'''

MAIN = r'''
static int failures = 0;
static void check(bool ok, const std::string& what) {
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) ++failures;
}
static const double N = DVD_NOPTS_VALUE;
static CDemuxStream videoStream{0, 0, STREAM_VIDEO}, audioStream{0, 0, STREAM_AUDIO};
static DemuxPacket V(const char* n, double pts, double dts) { return {0, pts, dts, N, 0, n}; }
static DemuxPacket A(const char* n, double ts, bool hasDts = true) { return {1, ts, hasDts ? ts : N, 21333, 0, n}; }
static CDemuxStream* StreamOf(const DemuxPacket& p) { return p.iStreamId == 0 ? &videoStream : &audioStream; }

struct Fixture {
  CVideoPlayer p; std::vector<std::string> delivered;
  Fixture() { p.m_CurrentVideo.id = 0; p.m_CurrentAudio.id = 1; }
  void Deliver(DemuxPacket pkt) {
    p.UpdateTimestamps(pkt.iStreamId == 0 ? p.m_CurrentVideo : p.m_CurrentAudio, &pkt);
    delivered.push_back(pkt.name);
  }
  // Process(): drop replayed packets, deliver the rest; a queued seek is handled before the
  // next read. With a flush the feed ends and what was delivered since the seek was queued is
  // dropped by it, a skipped seek just leaves the queue.
  std::vector<std::string> Replay(std::vector<DemuxPacket> packets, std::string& decisions,
                                  bool seekFlushes = true) {
    std::vector<std::string> again;
    for (auto& pkt : packets) {
      const size_t before = again.size();
      if (p.IsReplayedPacket(StreamOf(pkt), &pkt))
        decisions += pkt.name + ":drop ";
      else {
        decisions += pkt.name + ":deliver ";
        for (auto& d : delivered) if (d == pkt.name) again.push_back(pkt.name);
        Deliver(pkt);
      }
      if (p.m_messenger.seeks) {
        p.m_messenger.seeks = 0;
        if (seekFlushes) { again.resize(before); decisions += "| seek, flush"; break; }
        decisions += "| seek skipped | ";
      }
    }
    return again;
  }
};
static std::string Join(const std::vector<std::string>& v) {
  std::string s; for (auto& x : v) s += (s.empty() ? "" : ",") + x; return s.empty() ? "none" : s;
}
// Audio already delivered up to 1100000 with real dts.
static void Audio(Fixture& fx, bool lastHasDts = true) {
  for (double t = 980000; t <= 1100000; t += 20000) fx.Deliver(A(("a" + std::to_string((int)t / 1000)).c_str(), t, lastHasDts || t < 1100000));
}

int main() {
  {
    std::puts("pannal: no video dts, reread must fall back to the synchronized seek");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, N)); fx.Deliver(V("P3", 1080000, N)); fx.Deliver(V("B1", 1000000, N));
    check(fx.p.m_CurrentVideo.dts == 1000000, "current.dts is B1's pts via the UpdateTimestamps fallback");
    const bool reread = fx.p.RereadSubtitleData();
    check(!reread && fx.p.demuxer.seeks == 0, "reread refused, the caller seeks");
    if (reread) {
      std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d);
      std::printf("    replay: %s\n", d.c_str());
      check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    }
  }
  {
    std::puts("pannal: forced replay without dts (replaying=true, current.dts=1000000)");
    Fixture fx;
    fx.p.m_CurrentVideo.replaying = true; fx.p.m_CurrentVideo.dts = fx.p.m_CurrentVideo.replayDts = 1000000; fx.p.m_CurrentVideo.replayMaxPts = 1080000; fx.p.m_CurrentVideo.dtsFromPts = true;
    fx.delivered = {"I0", "P3", "B1"};
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(fx.p.syncSeeks == 1, "synchronized seek queued");
  }
  {
    std::puts("pannal: forced replay, the fallback seek ends without a flush");
    Fixture fx;
    fx.p.m_CurrentVideo.replaying = true; fx.p.m_CurrentVideo.dts = fx.p.m_CurrentVideo.replayDts = 1000000; fx.p.m_CurrentVideo.replayMaxPts = 1080000; fx.p.m_CurrentVideo.dtsFromPts = true;
    fx.delivered = {"I0", "P3", "B1"};
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "one seek, not repeated");
    check(d.find("B2:deliver") != std::string::npos, "playback goes on, new packet delivered");
    check(Join(again) == "P3", "only the packet that can't be told apart repeats (again: " + Join(again) + ")");
  }
  {
    std::puts("dts disappears during the reread");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({A("a980", 980000), V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(fx.p.syncSeeks == 1, "synchronized seek queued");
  }
  {
    std::puts("dts disappears during the reread, the seek is rejected without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({A("a980", 980000), V("X", N, N), A("a1000", 1000000), V("P3", 1080000, 960000),
                                           A("a1100", 1100000), V("B2", 1040000, 1040000), A("a1120", 1120000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "exactly one seek queued");
    check(d.find("P3:drop") != std::string::npos, "P3 dropped, the original video cutoff is kept");
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    auto count = [&](const std::string& n) { int c = 0; for (auto& x : fx.delivered) c += x == n; return c; };
    check(count("B2") == 1 && count("a1120") == 1, "B2 and a1120 delivered once");
    check(!fx.p.m_CurrentVideo.replaying && !fx.p.m_CurrentAudio.replaying, "replay ended at new data");
  }
  {
    std::puts("audio without timestamps during the reread, the seek is rejected without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    DemuxPacket untimed = A("aX", N, false);
    std::string d; auto again = fx.Replay({A("a980", 980000), untimed, A("a1000", 1000000), V("P3", 1080000, 960000),
                                           A("a1100", 1100000), V("B2", 1040000, 1040000), A("a1120", 1120000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "exactly one seek queued");
    check(d.find("a1000:drop") != std::string::npos && d.find("a1100:drop") != std::string::npos,
          "older audio dropped, the original audio cutoff is kept");
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(d.find("a1120:deliver") != std::string::npos && d.find("B2:deliver") != std::string::npos, "new data delivered");
  }
  {
    std::puts("untimed audio while video only drops: video keeps the full queue bypass");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; fx.Replay({A("a980", 980000), A("aX", N, false), V("I0", 960000, 920000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.m_CurrentAudio.replayPasses && !fx.p.m_CurrentVideo.replayPasses, "only audio lets packets through");
  }
  {
    std::puts("audio without dts past the cutoff is new, no seek");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({A("a1100", 1100000, false), A("a1120", 1120000, false)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "old audio dropped, no seek");
    check(d.find("a1120:deliver") != std::string::npos && !fx.p.m_CurrentAudio.replaying, "new audio ends the replay");
  }
  {
    std::puts("replayed video without dts far past the cutoff (long reorder delay)");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 900000)); fx.Deliver(V("P9", 2200000, 940000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("P9", 2200000, N), V("B1", 1000000, 1000000), V("B2", 1040000, 1040000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "can't be told apart, seek queued");
    check(d.find("B1:drop") != std::string::npos && Join(again) == "P9", "older packets still dropped (again: " + Join(again) + ")");
    check(d.find("B2:deliver") != std::string::npos, "new video delivered");
  }
  {
    std::puts("dts stays lost after the rejected seek, then the timestamps reset");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; fx.Replay({V("X", N, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d, false);
    check(fx.p.m_CurrentVideo.replaying && fx.p.m_CurrentVideo.replayPasses, "still filtering, queue wait applies");
    fx.Replay({V("P6", 1200000, N), V("R0", 40000, 0), V("R1", 80000, 40000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "exactly one seek queued");
    check(d.find("B1:drop") != std::string::npos && d.find("B2:deliver") != std::string::npos, "older dropped, the rest goes on");
    check(d.find("P6:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying,
          "a pts past every delivered one ends the replay");
    check(d.find("R0:deliver") != std::string::npos && d.find("R1:deliver") != std::string::npos,
          "packets after a timestamp reset are delivered");
  }
  {
    std::puts("new video without dts past the delivered pts, no seek");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, 960000), V("B1", 1000000, 1000000),
                                           V("P6", 1200000, N)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "replayed dropped, no seek");
    check(d.find("P6:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying, "new video ends the replay");
  }
  {
    std::puts("the fallback seek ends without a flush while a user seek is queued");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; fx.Replay({A("a980", 980000), V("X", N, N)}, d, false);
    fx.p.m_messenger.seeks = 1;
    DemuxPacket a = A("a1120", 1120000);
    check(!fx.p.IsReplayedPacket(StreamOf(a), &a), "new audio not dropped for a foreign seek");
    DemuxPacket b = A("a1000", 1000000);
    fx.p.m_CurrentAudio.replaying = true;
    check(fx.p.IsReplayedPacket(StreamOf(b), &b), "replayed audio still dropped");
  }
  {
    std::puts("player can't seek, reread must not start");
    Fixture fx; Audio(fx); fx.p.m_State.canseek = false;
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0, "reread refused");
  }
  {
    std::puts("packet without any timestamp during the reread");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("I0", 960000, 920000), V("X", N, N), V("P3", 1080000, 960000)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 1, "untimed packet queues the synchronized seek");
  }
  {
    std::puts("audio without dts, reread must fall back");
    Fixture fx; Audio(fx, false);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(!fx.p.RereadSubtitleData(), "reread refused, the caller seeks");
  }
  for (bool keyWithoutDts : {false, true}) {
    std::puts(keyWithoutDts ? "control: keyframe without dts after the demuxer seek (matroska)"
                            : "control: valid dts keeps the uninterrupted path");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 1, "reread without a player seek");
    std::vector<DemuxPacket> replay{A("a980", 980000), V("I0", 960000, keyWithoutDts ? N : 920000),
                                    A("a1000", 1000000), V("P3", 1080000, 960000), A("a1100", 1100000),
                                    V("B1", 1000000, 1000000), A("a1120", 1120000), V("B2", 1040000, 1040000),
                                    V("P6", 1200000, 1080000)};
    std::string d; auto again = fx.Replay(replay, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(fx.p.syncSeeks == 0, "no synchronized seek");
    check(d.find("B2:deliver") != std::string::npos && d.find("a1120:deliver") != std::string::npos,
          "B2 and new audio delivered");
    check(!fx.p.m_CurrentVideo.replaying && !fx.p.m_CurrentAudio.replaying, "replay ended at new data");
  }
  {
    std::puts("control: several packets without dts after the demuxer seek (hevc, b-pyramid)");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P4", 1120000, 940000)); fx.Deliver(V("B2", 1040000, 960000));
    fx.Deliver(V("B1", 1000000, 1000000)); fx.Deliver(V("B3", 1080000, 1040000)); fx.Deliver(V("P8", 1280000, 1080000));
    fx.Deliver(V("B6", 1200000, 1120000)); fx.Deliver(V("B5", 1160000, 1160000));
    check(fx.p.RereadSubtitleData(), "reread without a player seek");
    std::vector<DemuxPacket> replay{V("I0", 960000, N), V("P4", 1120000, N), V("B2", 1040000, N), V("B1", 1000000, 1000000),
                                    V("B3", 1080000, 1040000), V("P8", 1280000, 1080000), V("B6", 1200000, 1120000),
                                    V("B5", 1160000, 1160000), V("B7", 1240000, 1200000), A("a1120", 1120000)};
    std::string d; auto again = fx.Replay(replay, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "dropped without a seek, no packet twice (again: " + Join(again) + ")");
    check(d.find("B7:deliver") != std::string::npos, "new video delivered");
  }
  std::printf("%s\n", failures ? "FAILED" : "PASSED");
  return failures ? 1 : 0;
}
'''


def harness(root):
    player = (root / 'xbmc/cores/VideoPlayer/VideoPlayer.cpp').read_text()
    parts = [f.block(player, sig) for sig in (
        'bool CVideoPlayer::CheckIsCurrent(', 'bool CVideoPlayer::IsReplayedPacket(',
        'void CVideoPlayer::UpdateTimestamps(', 'bool CVideoPlayer::RereadSubtitleData()')]
    return PREFIX + '\n'.join(parts) + MAIN


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--source-root', type=Path, default=ROOT, help='Kodi tree to test (default: this one)')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='subtitle-replay-') as directory:
        src = Path(directory) / 'replay.cpp'
        exe = Path(directory) / 'replay'
        src.write_text(harness(args.source_root))
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                        '-fsanitize=address,undefined', '-o', str(exe), str(src)], check=True)
        sys.exit(subprocess.run([str(exe)]).returncode)


if __name__ == '__main__':
    main()