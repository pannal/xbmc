#!/usr/bin/env python3
"""Subtitle reread replay filter regression.

Compiles the real CVideoPlayer::CheckIsCurrent, IsReplayedPacket, UpdateTimestamps and
RereadSubtitleData from the source tree into a host fixture. Demuxer, input stream, clock
messenger and the synchronized seek (SeekForSubtitleData) are recording stubs. Delivered
packets go through UpdateTimestamps like ProcessAudioData/ProcessVideoData, which also remembers
their pts and size and the last packet for the re-read. The player handles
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
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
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
struct DemuxPacket { int iStreamId; double pts, dts, duration; int dispTime; std::string name; int iSize = 0; int64_t filePosition = -1; int64_t filePositionOrdinal = -1; };
struct CDemuxStream { int64_t demuxerId = 0; int source = 0; StreamType type; };
struct Hint { bool is_dual_track = false; };
struct CCurrentStream {
  int id = -1; int64_t demuxerId = 0; int source = 0; StreamType type;
  double dts = DVD_NOPTS_VALUE, dur = DVD_NOPTS_VALUE; int dispTime = 0;
  bool replaying = false, dtsFromPts = false; double replayDts = DVD_NOPTS_VALUE; bool replayPasses = false;
  bool positionOrdinalSafe = false, replayPositionOrdinal = false;
  bool evictedMissingPts = false;
  struct RecentPacket { double pts; int size; int64_t position = -1; int64_t ordinal = -1; };
  std::array<RecentPacket, 64> recentPackets = Unused(); size_t recentPacketsNext = 0; double recentPacketsEvictedPts = DVD_NOPTS_VALUE;
  RecentPacket lastPacket{DVD_NOPTS_VALUE, 0}, replayEnd{DVD_NOPTS_VALUE, 0}; size_t replayEndCount = 0, lastPacketRun = 0;
  // Fields of earlier revisions, so --source-root runs them as negative controls
  double maxPts = DVD_NOPTS_VALUE, replayMaxPts = DVD_NOPTS_VALUE, lostPts = DVD_NOPTS_VALUE; bool untimedPts = false;
  static std::array<RecentPacket, 64> Unused() { std::array<RecentPacket, 64> a; a.fill({DVD_NOPTS_VALUE, -1}); return a; }
  IDVDStreamPlayer::ESyncState syncState = IDVDStreamPlayer::SYNC_INSYNC;
  double startpts = DVD_NOPTS_VALUE; Hint hint;
  @RESET@
  explicit CCurrentStream(StreamType t) : type(t) { ResetReplayHistory(); }
};
@ORDINAL_TRACKER@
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
// The same packet read again has the same size, different packets have different sizes
static int SizeOf(const char* n) { return 100 + static_cast<int>(std::hash<std::string>{}(n) % 100000); }
static DemuxPacket V(const char* n, double pts, double dts, int size = 0) { return {0, pts, dts, N, 0, n, size ? size : SizeOf(n)}; }
static DemuxPacket A(const char* n, double ts, bool hasDts = true) { return {1, ts, hasDts ? ts : N, 21333, 0, n, SizeOf(n)}; }
static DemuxPacket L(const char* n, double ts, int64_t position, int64_t ordinal) {
  auto packet = A(n, ts); packet.iSize = 512; packet.filePosition = position;
  packet.filePositionOrdinal = ordinal;
  return packet;
}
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
    CMatroskaPacketPosition positions;
    check(positions.Next(1, 100) == 0 && positions.Next(1, 100) == 1 &&
          positions.Next(2, 100) == 0 && positions.Next(1, 100) == 2,
          "packet ordinals count independently per stream and position");
    check(positions.Next(1, -1) == -1 && positions.Next(1, 100) == 0 &&
          positions.Next(1, 200) == 0, "unknown or changed positions reset the run");
    positions.Reset();
    check(positions.Next(1, 200) == 0 && positions.Next(1, 200) == 1,
          "a seek resets ordinals and counts packets discarded during seek probing");
  }
  {
    Fixture fx;
    auto first = V("valid", 1100000, 1000000);
    first.dispTime = 18000;
    fx.Deliver(first);
    auto pending = V("unconfirmed", N, N);
    pending.dispTime = 1033783;
    fx.Deliver(pending);
    check(fx.p.m_CurrentVideo.dts == 1000000 && fx.p.m_CurrentVideo.dispTime == 18000,
          "unconfirmed seam retains both halves of the prior display anchor");
  }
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
    std::puts("pannal: forced replay without dts (replaying=true, current.dts=1000000), the delivered packets are not remembered");
    Fixture fx;
    fx.p.m_CurrentVideo.replaying = true; fx.p.m_CurrentVideo.dts = fx.p.m_CurrentVideo.replayDts = 1000000; fx.p.m_CurrentVideo.dtsFromPts = true;
    fx.delivered = {"I0", "P3", "B1"};
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(fx.p.syncSeeks == 1, "synchronized seek queued");
  }
  {
    std::puts("pannal: forced replay, not remembered, the fallback seek ends without a flush");
    Fixture fx;
    fx.p.m_CurrentVideo.replaying = true; fx.p.m_CurrentVideo.dts = fx.p.m_CurrentVideo.replayDts = 1000000; fx.p.m_CurrentVideo.dtsFromPts = true;
    fx.delivered = {"I0", "P3", "B1"};
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "one seek, not repeated");
    check(d.find("B2:deliver") != std::string::npos, "playback goes on, new packet delivered");
    check(Join(again) == "P3", "only the packet that can't be told apart repeats (again: " + Join(again) + ")");
  }
  {
    std::puts("pannal: forced replay without dts, the delivered packets are remembered");
    Fixture fx;
    fx.Deliver(V("I0", 960000, N)); fx.Deliver(V("P3", 1080000, N)); fx.Deliver(V("B1", 1000000, N));
    fx.p.m_CurrentVideo.replaying = true; fx.p.m_CurrentVideo.replayDts = fx.p.m_CurrentVideo.dts; fx.p.m_CurrentVideo.replayEnd = fx.p.m_CurrentVideo.lastPacket; fx.p.m_CurrentVideo.replayEndCount = 1;
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "no packet twice, no seek (again: " + Join(again) + ")");
    check(d.find("P3:drop") != std::string::npos && d.find("B2:deliver") != std::string::npos, "P3 dropped, new B2 delivered");
    check(!fx.p.m_CurrentVideo.replaying, "B1, the last packet delivered, found without dts, ends the replay");
  }
  for (bool seekFlushes : {true, false}) {
    // pannal: P3 itself loses its dts, its pts is past the cutoff and equal to the highest
    // delivered one. B2 at 1040 ms is new and in the same range.
    std::puts(seekFlushes ? "dts disappears during the reread"
                          : "dts disappears during the reread, a seek would end without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({A("a980", 980000), V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, N), V("B2", 1040000, N),
                                           V("P6", 1200000, 1120000)}, d, seekFlushes);
    std::printf("    replay: %s\n", d.c_str());
    check(d.find("P3:drop") != std::string::npos, "P3 found by its delivered pts and dropped");
    check(again.empty(), "no packet delivered twice (again: " + Join(again) + ")");
    check(d.find("B2:deliver") != std::string::npos, "new B2 delivered");
    check(d.find("P6:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying, "the replay ended at B1, P6 delivered");
    check(fx.p.syncSeeks == 0, "no synchronized seek needed");
  }
  for (bool seekFlushes : {true, false}) {
    // X was delivered without pts, so the remembered packets don't hold every pts past the
    // cutoff. On the re-read it has a pts in the ambiguous range.
    std::puts(seekFlushes ? "packet delivered without pts gets one on the reread"
                          : "packet delivered without pts gets one on the reread, the seek ends without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("X", N, 940000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("X", 1040000, N), V("P3", 1080000, N), V("B1", 1000000, 1000000), V("B2", 1060000, 1060000)}, d, seekFlushes);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "can't be told apart, seek queued");
    check(Join(again) == (seekFlushes ? "none" : "X"), "only the packet that can't be told apart may repeat (again: " + Join(again) + ")");
    if (!seekFlushes)
      check(d.find("P3:drop") != std::string::npos && d.find("B1:drop") != std::string::npos &&
            d.find("B2:deliver") != std::string::npos, "older dropped, new delivered");
  }
  {
    // A leading untimed packet of another size cannot match the replay end.
    std::puts("leading packet without timestamps gets one on the reread, the seek ends without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("X", N, N)); fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("X", 1040000, N), V("I0", 960000, N), V("P3", 1080000, N), V("B1", 1000000, 1000000), V("B2", 1060000, 1060000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "can't be told apart, seek queued");
    check(Join(again) == "X", "only that packet repeats (again: " + Join(again) + ")");
  }
  struct Changed { const char* what; double pts; int size; };
  for (Changed c : {Changed{"another pts", 1070000, 0}, Changed{"a pts past every delivered one", 1100000, 0},
                    Changed{"another size", 1080000, SizeOf("P3") + 1}})
    for (bool seekFlushes : {true, false}) {
    // A demuxer that fills in a missing pts may give the packet another value after the seek.
    // Past the highest delivered pts it must not end the replay: B1 would repeat.
    std::printf("replayed packet comes back with %s%s\n", c.what, seekFlushes ? "" : ", the seek ends without a flush");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("I0", 960000, N), V("P3", c.pts, N, c.size), V("B1", 1000000, N), V("B2", 1040000, 1040000)}, d, seekFlushes);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "can't be told apart, seek queued");
    check(Join(again) == (seekFlushes ? "none" : "P3"), "only that packet may repeat (again: " + Join(again) + ")");
    if (!seekFlushes) {
      check(d.find("B1:drop") != std::string::npos, "filtering goes on after it, B1 dropped");
      check(d.find("B2:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying, "the replay ends at B1, new B2 delivered");
    }
  }
  for (bool withDts : {true, false}) {
    // Astra: TrueHD frames in one block share pts, dts and size. The last delivered one ends
    // the replay, not the first one that matches.
    std::puts(withDts ? "the last packets delivered share pts, dts and size"
                      : "the last packets delivered share pts, dts and size, re-read without dts");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    auto T = [&](const char* n) { DemuxPacket t = A(n, 1120000, withDts); t.iSize = 10; return t; };
    DemuxPacket t1 = T("t1"), t2 = T("t2"); t1.dts = t2.dts = 1120000;
    fx.Deliver(t1); fx.Deliver(t2);
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    check(fx.p.m_CurrentAudio.replayEndCount == 2, "both remembered");
    std::string d; auto again = fx.Replay({A("a1100", 1100000, withDts), T("t1"), T("t2"), A("a1140", 1140000, withDts),
                                           V("B1", 1000000, 1000000), V("B2", 1040000, 1040000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "no packet twice, no seek (again: " + Join(again) + ")");
    check(d.find("a1140:deliver") != std::string::npos && !fx.p.m_CurrentAudio.replaying, "new audio ends the replay");
  }
  for (bool withDts : {true, false}) {
    // Astra: an earlier frame shares the last one's pts and size (H.264 in MKV)
    std::puts(withDts ? "an earlier packet shares the last packet's pts and size"
                      : "an earlier packet shares the last packet's pts and size, re-read without dts");
    Fixture fx; Audio(fx);
    fx.Deliver(V("v26", 1040000, 960000, 12)); fx.Deliver(V("v27", 960000, 960000, 13)); fx.Deliver(V("v28", 1040000, 1040000, 12));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("v26", 1040000, withDts ? 960000 : N, 12), V("v27", 960000, withDts ? 960000 : N, 13),
                                           V("v28", 1040000, withDts ? 1040000 : N, 12), V("v29", 1200000, withDts ? 1040000 : N, 20)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "no packet twice, no seek (again: " + Join(again) + ")");
    check(d.find("v29:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying, "new v29 delivered, replay ended");
  }
  for (bool withDts : {true, false}) {
    Fixture fx; Audio(fx);
    auto first = V("v26", 1080000, 960000, 12);
    auto last = V("v28", 1040000, 1040000, 12);
    first.filePosition = 200;
    last.filePosition = 400;
    fx.Deliver(first); fx.Deliver(V("v27", 960000, 960000, 13)); fx.Deliver(last);
    check(fx.p.RereadSubtitleData(), "distinct packet positions allow the reread");
    first.pts = last.pts;
    if (!withDts) first.dts = last.dts = N;
    std::string d;
    auto again = fx.Replay({first, V("v27", 960000, withDts ? 960000 : N, 13),
                            last, V("v29", 1200000, 1040000, 20)}, d, false);
    check(again.empty() && fx.p.syncSeeks == 0 && d.find("v29:deliver") != std::string::npos,
          "changed PTS at an earlier file position cannot consume the end marker");
  }
  for (bool timestamp : {true, false}) {
    Fixture fx; Audio(fx);
    fx.Deliver(V("v26", timestamp ? 1080000 : 1040000, 960000, timestamp ? 12 : 14));
    fx.Deliver(V("v27", 960000, 960000, 13));
    fx.Deliver(V("v28", 1040000, 1040000, 12));
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0,
          "without positions a changed PTS or size can create a false marker");
  }
  for (double originalDts : {960000.0, N}) {
    // v26 can gain v28's PTS on reread, with or without a DTS. Decline
    // before seeking so neither v27 nor v28 can be delivered twice.
    Fixture fx; Audio(fx);
    fx.Deliver(V("v26", N, originalDts, 12));
    fx.Deliver(V("v27", 960000, 960000, 13));
    fx.Deliver(V("v28", 1040000, 1040000, 12));
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0 &&
          !fx.p.m_CurrentVideo.replaying && !fx.p.m_CurrentAudio.replaying,
          "ambiguous end marker uses the synchronized seek");
  }
  {
    Fixture fx; Audio(fx);
    fx.Deliver(V("v26", N, 960000, 12));
    for (int i=0; i<64; ++i) fx.Deliver(V("other", 980000+i, 980000+i, 13));
    fx.Deliver(V("v28", 1040000, 1040000, 12));
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0,
          "a missing PTS evicted from history cannot shorten the count");
    fx.p.m_CurrentVideo.ResetReplayHistory();
    fx.Deliver(V("fresh", 1200000, 1200000, 12));
    check(fx.p.RereadSubtitleData(), "a real flush clears the ambiguity");
  }
  {
    Fixture fx; Audio(fx);
    fx.Deliver(V("v28", 1040000, 1040000, 12));
    DemuxPacket missing = A("unknown", 1080000);
    missing.pts = N;
    missing.iSize = SizeOf("end");
    fx.Deliver(missing);
    fx.Deliver(A("end", 1100000));
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0,
          "an ambiguous audio marker also prevents the demuxer seek");
  }
  for (int position : {-1, 200}) {
    Fixture fx;
    fx.Deliver(V("v28", 1040000, 1040000, 12));
    for (const int time : {1040000, 1060000, 1080000}) {
      auto packet = A("audio", time);
      packet.filePosition = position;
      packet.iSize = 512;
      fx.Deliver(packet);
    }
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0,
          "same-sized audio at a shared position could acquire the marker PTS");
  }
  for (int marker : {0, 1, 2}) {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    std::vector<DemuxPacket> laces{L("lace0", 1040000, 200, 0),
                                   L("lace1", 1060000, 200, 1),
                                   L("lace2", 1060000, 200, 2),
                                   L("new", 1100000, 200, 3)};
    for (int i = 0; i <= marker; ++i)
      fx.Deliver(laces[i]);
    const bool started = fx.p.RereadSubtitleData();
    check(started, "a complete laced audio run allows rereading");
    if (started) {
      std::string decisions;
      auto again = fx.Replay(laces, decisions);
      bool ordered = true;
      for (size_t i = 0; i < laces.size(); ++i)
        ordered &= decisions.find(laces[i].name + (i <= static_cast<size_t>(marker)
                                                      ? ":drop" : ":deliver")) != std::string::npos;
      check(again.empty() && fx.p.syncSeeks == 0 && ordered,
            "first, middle and last markers drop only previously delivered laces");
    }
  }
  {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    auto one = L("lace0", 1040000, 200, 0);
    auto two = L("lace1", 1060000, 200, 1);
    auto three = L("lace2", 1080000, 200, 2);
    fx.Deliver(one); fx.Deliver(two); fx.Deliver(three);
    check(fx.p.RereadSubtitleData(), "valid laced audio starts a reread");
    std::string decisions;
    auto again = fx.Replay({two, three, L("new", 1100000, 200, 3)}, decisions);
    check(again.empty() && fx.p.syncSeeks == 0 &&
          decisions.find("new:deliver") != std::string::npos,
          "seek probing can discard a lace without renumbering the retained packet");
  }
  for (int failure : {0, 1, 2, 3, 4}) {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    auto one = L("lace0", 1040000, 200, 0);
    auto two = L("lace1", 1060000, 200, 1);
    auto three = L("lace2", 1080000, 200, 2);
    fx.Deliver(one); fx.Deliver(two); fx.Deliver(three);
    check(fx.p.RereadSubtitleData(), "valid marker starts before loss detection");
    auto missing = L("later", 1100000, 300, 2);
    if (failure == 1) missing = L("after-marker", 1100000, 200, 3);
    if (failure == 2) { missing = two; missing.filePositionOrdinal = -1; }
    if (failure == 3) { missing = two; missing.dts = 1100000; }
    if (failure == 4) { missing = three; missing.pts = 1070000; }
    std::string decisions;
    fx.Replay({missing}, decisions);
    check(fx.p.syncSeeks == 1,
          "missing, late, unknown or changed ordinal marker queues a synchronized seek");
  }
  for (int ambiguity : {0, 1, 2, 3}) {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    auto one = L("lace0", 1040000, 200, 0);
    auto two = L("lace1", 1060000, 200, 1);
    auto three = L("lace2", 1080000, 200, 2);
    if (ambiguity == 0) one.filePositionOrdinal = -1;
    if (ambiguity == 1) two.pts = N;
    if (ambiguity == 2) two.dts = N;
    if (ambiguity == 3) two.filePositionOrdinal = 2;
    fx.Deliver(one); fx.Deliver(two); fx.Deliver(three);
    check(!fx.p.RereadSubtitleData() && fx.p.demuxer.seeks == 0,
          "unknown ordinal, incomplete run or missing timestamp preserves the fallback");
  }
  {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("lace0", 1040000, 200, 0));
    fx.Deliver(L("lace1", 1060000, 200, 1));
    check(!fx.p.RereadSubtitleData(), "the first observed position is not a proven run start");
  }
  {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 300, 0));
    fx.Deliver(L("lace0", 1040000, 200, 0));
    fx.Deliver(L("lace1", 1060000, 200, 1));
    check(!fx.p.RereadSubtitleData(), "a backward position change does not establish a safe run");
  }
  {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    auto one = L("lace0", 1040000, 200, 0);
    auto two = L("lace1", 1060000, 200, 1);
    auto three = L("lace2", 1080000, 200, 2);
    fx.Deliver(one); fx.Deliver(two); fx.Deliver(three);
    check(fx.p.RereadSubtitleData(), "ordinal replay starts before a rejected seek");
    auto unknown = one; unknown.filePositionOrdinal = -1;
    std::string decisions;
    auto again = fx.Replay({unknown, two, three, L("new", 1100000, 200, 3)}, decisions, false);
    check(fx.p.syncSeeks == 1 && Join(again) == "lace0" &&
          decisions.find("new:deliver") != std::string::npos,
          "a skipped fallback seek keeps filtering and admits later new audio");
  }
  for (int position : {200, 300}) {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    fx.Deliver(L("lace0", 1040000, 200, 0));
    fx.Deliver(L("lace1", 1060000, 200, 1));
    check(fx.p.RereadSubtitleData(), "ordinal replay starts before crossing a lost marker");
    auto later = L("later", 1100000, position, position == 200 ? 2 : -1);
    check(!fx.p.IsReplayedPacket(&audioStream, &later) &&
          !fx.p.m_CurrentAudio.replaying && fx.p.m_CurrentVideo.replaying &&
          fx.p.syncSeeks == 1 && fx.p.m_messenger.seeks == 1 &&
          fx.p.m_subtitleReplaySeek == CVideoPlayer::SubtitleReplaySeek::QUEUED,
          "crossing a lost marker ends only audio replay and retains the queued seek");
  }
  {
    Fixture fx;
    fx.Deliver(V("video", 1100000, 1100000));
    fx.Deliver(L("prior", 1020000, 100, 0));
    fx.Deliver(L("lace0", 1040000, 200, 0));
    fx.Deliver(L("lace1", 1060000, 200, 1));
    check(fx.p.RereadSubtitleData(), "ordinal replay starts before a skipped fallback");
    auto unknown = L("unknown", 1100000, 200, -1);
    check(!fx.p.IsReplayedPacket(&audioStream, &unknown) && fx.p.m_CurrentAudio.replaying,
          "an unknown ordinal and later DTS do not prove the marker was passed");
    fx.p.m_messenger.seeks = 0;
    auto earlier = L("earlier", 1040000, 200, 0);
    check(fx.p.IsReplayedPacket(&audioStream, &earlier) && fx.p.m_CurrentAudio.replaying,
          "a skipped fallback keeps filtering packets before the marker");
    auto unknownPosition = L("unknown-position", 1100000, -1, -1);
    check(!fx.p.IsReplayedPacket(&audioStream, &unknownPosition) && fx.p.m_CurrentAudio.replaying,
          "an unknown position does not end replay");
    auto later = L("later", 1100000, 300, 0);
    check(!fx.p.IsReplayedPacket(&audioStream, &later) && !fx.p.m_CurrentAudio.replaying &&
          fx.p.m_CurrentVideo.replaying && fx.p.syncSeeks == 1 &&
          fx.p.m_subtitleReplaySeek == CVideoPlayer::SubtitleReplaySeek::SKIPPED,
          "after a skipped seek, a later position ends only audio replay without another seek");
  }
  for (int split : {0, 144}) {
    // Astra: 192 kHz PCM, one sample per packet: more packets with the last one's pts than
    // recentPackets holds, in one run or broken by a packet of another size. The count could
    // be short, the reread is refused and the player seeks.
    std::puts(split ? "more packets sharing the last pts than the ring holds, another size among them"
                    : "more identical packets than the ring holds");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    for (int i = 0; i < 192; ++i) { DemuxPacket t = A(("pcm" + std::to_string(i)).c_str(), 1120000); t.iSize = i == split && split ? 8 : 4; fx.Deliver(t); }
    check(!fx.p.RereadSubtitleData() && !fx.p.m_CurrentAudio.replaying, "reread refused, the player seeks");
  }
  {
    std::puts("identical packets that fit in the ring");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    std::vector<DemuxPacket> run;
    for (int i = 0; i < 63; ++i) { DemuxPacket t = A(("pcm" + std::to_string(i)).c_str(), 1120000); t.iSize = i == 20 ? 8 : 4; run.push_back(t); fx.Deliver(t); }
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    check(fx.p.m_CurrentAudio.replayEndCount == 62, "all counted");
    std::vector<DemuxPacket> replay{A("a1100", 1100000)}; replay.insert(replay.end(), run.begin(), run.end());
    replay.push_back(A("a1140", 1140000));
    std::string d; auto again = fx.Replay(replay, d, false);
    check(again.empty() && fx.p.syncSeeks == 0, "no packet twice, no seek (again: " + Join(again) + ")");
    check(d.find("a1140:deliver") != std::string::npos && !fx.p.m_CurrentAudio.replaying, "new audio ends the replay");
  }
  {
    // Astra: reordered video with quantized pts. A packet with the last one's pts and size
    // was forgotten while the oldest remembered has another pts, the count would be short.
    std::puts("a forgotten packet shares the last pts, the oldest remembered doesn't");
    Fixture fx; Audio(fx);
    fx.Deliver(V("m0", 1200000, 800000, 19));
    for (int i = 0; i < 63; ++i) fx.Deliver(V(("f" + std::to_string(i)).c_str(), 800000 + i * 10, 800000 + i * 5, 12));
    fx.Deliver(V("m1", 1200000, 1200000, 19));
    fx.Deliver(A("a1200", 1200000));
    check(!fx.p.RereadSubtitleData() && !fx.p.m_CurrentVideo.replaying, "reread refused, the player seeks");
  }
  {
    std::puts("new packets after the last delivered one, also with a delivered pts and size");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; auto again = fx.Replay({V("P3", 1080000, N), V("B1", 1000000, N), V("Q3", 1080000, N, SizeOf("P3") + 1),
                                           V("R3", 1080000, N, SizeOf("P3")), V("B2", 1040000, 1040000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(again.empty() && fx.p.syncSeeks == 0, "no packet twice, no seek (again: " + Join(again) + ")");
    check(d.find("P3:drop") != std::string::npos && d.find("Q3:deliver") != std::string::npos &&
          d.find("R3:deliver") != std::string::npos, "replayed dropped, new delivered");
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
    check(fx.p.syncSeeks == 0, "found by its delivered pts, no seek");
    check(d.find("P9:drop") != std::string::npos && d.find("B1:drop") != std::string::npos && again.empty(),
          "replayed packets dropped (again: " + Join(again) + ")");
    check(d.find("B2:deliver") != std::string::npos, "new video delivered");
  }
  {
    // P9 is delivered more packets before the re-read than are remembered: its pts is lost and
    // higher than the last packet's, so the count could be short. The player seeks as before.
    std::puts("reorder delay longer than the remembered pts");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 0, 0)); fx.Deliver(V("P9", 5000000, 10000));
    for (int i = 1; i <= 64; ++i) fx.Deliver(V(("B" + std::to_string(i)).c_str(), 10000 + i * 20000, 10000 + i * 20000));
    check(!fx.p.RereadSubtitleData() && !fx.p.m_CurrentVideo.replaying, "reread refused, the player seeks");
  }
  {
    // B1, the last packet delivered, comes back changed: everything after it is filtered until
    // a dts past the cutoff or a flush. A timestamp reset before that would be dropped
    // (documented trade-off); here B4 comes first.
    std::puts("dts stays lost after the rejected seek and the last packet comes back changed");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; fx.Replay({V("X", N, N), V("P3", 1080000, N), V("B1", 1000000, N, SizeOf("B1") + 1)}, d, false);
    check(fx.p.m_CurrentVideo.replaying && fx.p.m_CurrentVideo.replayPasses, "still filtering, queue wait applies");
    fx.Replay({V("B2", 1040000, N), V("P6", 1200000, N), V("B4", 1120000, 1080000), V("R0", 40000, 0), V("R1", 80000, 40000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(fx.p.syncSeeks == 1, "exactly one seek queued");
    check(d.find("P3:drop") != std::string::npos && d.find("B1:drop") != std::string::npos, "older dropped");
    check(d.find("B2:deliver") != std::string::npos && d.find("P6:deliver") != std::string::npos, "new packets without a match delivered");
    check(d.find("B4:deliver") != std::string::npos && !fx.p.m_CurrentVideo.replaying, "a dts past the cutoff ends the replay");
    check(d.find("R0:deliver") != std::string::npos && d.find("R1:deliver") != std::string::npos,
          "packets after the replay ended are delivered");
  }
  {
    // Documented trade-off: with the last packet changed and no dts past the cutoff, a timestamp
    // reset inside the window is still filtered (packets at or before the cutoff are dropped).
    std::puts("trade-off: timestamp reset while the changed last packet keeps filtering on");
    Fixture fx; Audio(fx);
    fx.Deliver(V("I0", 960000, 920000)); fx.Deliver(V("P3", 1080000, 960000)); fx.Deliver(V("B1", 1000000, 1000000));
    check(fx.p.RereadSubtitleData(), "reread starts with real dts");
    std::string d; fx.Replay({V("X", N, N), V("P3", 1080000, N), V("B1", 1000000, N, SizeOf("B1") + 1),
                              V("R0", 40000, 0), V("R1", 80000, 40000)}, d, false);
    std::printf("    replay: %s\n", d.c_str());
    check(d.find("R0:drop") != std::string::npos && d.find("R1:drop") != std::string::npos && fx.p.m_CurrentVideo.replaying,
          "reset packets dropped until a dts past the cutoff or a flush");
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
    header = (ROOT / 'xbmc/cores/VideoPlayer/VideoPlayer.h').read_text()
    reset = f.block(header, 'void ResetReplayHistory()')
    tracker = (ROOT / 'xbmc/cores/VideoPlayer/DVDDemuxers/MatroskaPacketPosition.h').read_text()
    prefix = PREFIX.replace('@RESET@', reset).replace(
        '@ORDINAL_TRACKER@', f.block(tracker, 'class CMatroskaPacketPosition') + ';')
    return prefix + '\n'.join(parts) + MAIN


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