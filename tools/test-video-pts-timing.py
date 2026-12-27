#!/usr/bin/env python3
"""Replay decoded timestamps through AML GetPicture and VideoPlayer startup.

The decoder queue, renderer delay and interlace reports are controlled inputs.
This exercises timing after decode, without bitstream parsing or HDMI hardware.
"""
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
VP = ROOT / "xbmc/cores/VideoPlayer"
AML = VP / "DVDCodecs/Video"
fixture = runpy.run_path(str(ROOT / "tools/test-aml-preroll.py"))
extract = runpy.run_path(str(ROOT / "tools/test-render-slot-publication.py"))[
    "function"
]

TESTS = r"""
struct Player : CVideoPlayerVideo {
  CMPEG2Cadence m_mpeg2Cadence;
  double pts=0, frametime=0;
  bool Submit() {
    bool hasTimestamp=true;
    @TIMING@
  }
};

void near(double actual, double expected) {
  assert(std::abs(actual-expected)<0.001);
}

int main() {
  // Codec IDs exercise timing branches after decoded pictures are available.
  const int formats[] = {@FORMATS@};
  for (int id : formats) {
    for (double fps : {24000./1001, 24., 25., 30000./1001, 30., 50., 60000./1001, 60.}) {
      const double period=DVD_TIME_BASE/fps;
      const auto ticks=std::lround(UNIT_FREQ/fps);
      const double nominal=ticks*double(DVD_TIME_BASE)/UNIT_FREQ;
      for (uint64_t base : {11ULL, 3600000000ULL}) {
        CAMLCodec decoder;
        Player video;
        decoder.m_hints.codec=video.m_hints.codec=id;
        decoder.storage.video_rate=ticks;
        video.m_fFrameRate=fps;
        // The first picture can arrive while the player is still caching.
        const bool paused = base == 11;
        video.m_speed=paused ? DVD_PLAYSPEED_PAUSE : DVD_PLAYSPEED_NORMAL;
        video.m_renderManager.delay=paused ? 0 : -25;
        uint64_t previous=base;
        for (unsigned i=0; i<96; ++i) {
          const uint64_t pts=base+std::llround(i*period);
          decoder.incoming.push_back({pts,i,false});
          assert(decoder.GetPicture(video.m_picture)==CDVDVideoCodec::VC_PICTURE);
          const double duration=i ? double(pts-previous) : nominal;
          near(video.m_picture.pts,pts);
          near(video.m_picture.iDuration,duration);
          assert(video.Submit());
          near(video.m_picture.pts,pts);
          near(video.pts,pts+(paused && i==0 ? 0 : duration));
          assert(video.m_messageParent.starts==1);
          near(video.m_messageParent.timestamp,paused ? 11. : base+nominal-25000.);
          video.m_speed=DVD_PLAYSPEED_NORMAL;
          video.m_syncState=IDVDStreamPlayer::SYNC_INSYNC;
          previous=pts;
        }
      }
    }
  }

  // A transient interlaced vfmt on progressive VC-1 must never add DI delay.
  for (int id : {AV_CODEC_ID_HEVC, AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3})
    for (bool hardware : {false,true}) for (bool di : {false,true})
      for (bool flagged : {false,true}) {
        Player video;
        video.m_fFrameRate=50;
        video.m_hints.codec=id;
        video.m_hints.codecOptions=flagged ? CODEC_INTERLACED : 0;
        video.m_processInfo.interlaced=true;
        video.m_processInfo.hardware=hardware;
        CSysfsPath::deinterlacer=di;
        video.m_picture.dts=1000000;
        video.m_picture.iDuration=20000;
        video.m_renderManager.delay=15;
        assert(video.Submit());
        near(video.m_picture.pts,1000000);
        const bool compensate=hardware && di && (flagged || id==AV_CODEC_ID_HEVC);
        near(video.m_messageParent.timestamp,1035000+(compensate ? 240000 : 0));
      }

  Player missing;
  missing.pts=500000;
  missing.m_picture.iDuration=40000;
  assert(missing.Submit());
  near(missing.m_picture.pts,500000);
  assert(missing.m_messageParent.timestamp==DVD_NOPTS_VALUE);

  // The VC-1 repair clock survives a bad lookup and reanchors on a real seek.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec=id;
    decoder.m_repairTimestamps=true;
    decoder.storage.video_rate=3840;
    decoder.incoming={{1000000,1,false},{1200000,2,false},{300000000,3,false}};
    for (int expected : {1000000,1040000,300000000}) {
      VideoPicture picture;
      assert(decoder.GetPicture(picture)==CDVDVideoCodec::VC_PICTURE);
      near(picture.pts,expected);
      near(picture.iDuration,40000);
    }
  }
  // VC-1 / WMV3 startup re-anchor and skipped-frame regressions.
  constexpr uint64_t kRate4004 = 4004;
  constexpr double kFrameDur = static_cast<double>(kRate4004) * DVD_TIME_BASE / UNIT_FREQ;
  constexpr uint64_t kNominalStep = 41708ULL;

  // Case A: Single bad startup lookup (pannal's reproducer) must stay monotonic.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = id;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = -1.0;
    for (unsigned i = 0; i < 18; ++i) {
      const uint64_t raw = (i == 1 ? 10ULL : i) * kNominalStep;
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      near(picture.pts, i * static_cast<double>(static_cast<uint64_t>(kFrameDur)));
      prevPts = picture.pts;
    }
  }

  // Case B: Two unrelated wild startup spikes must not trigger a false re-anchor.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = id;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = -1.0;
    for (unsigned i = 0; i < 18; ++i) {
      const uint64_t raw = (i == 1 ? 10ULL : (i == 2 ? 25ULL : i)) * kNominalStep;
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      prevPts = picture.pts;
    }
  }

  // Case C: Sustained startup loss without skips confirms and re-anchors on picture 2.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = id;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = -1.0;
    for (unsigned i = 0; i < 12; ++i) {
      const uint64_t raw = (i == 0 ? 0ULL : (9ULL + i)) * kNominalStep;
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      if (i == 0)
        near(picture.pts, 0.0);
      else if (i == 1)
        near(picture.pts, static_cast<double>(static_cast<uint64_t>(kFrameDur)));
      else if (i == 2)
        near(picture.pts, 11.0 * kNominalStep);
      else
        assert(std::abs((picture.pts - prevPts) - static_cast<uint64_t>(kFrameDur)) <= 1.0);
      prevPts = picture.pts;
    }
  }

  // Case D: Sustained startup loss with alternating skips (Valentine's Day / AHX pattern).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    uint64_t idx = 0;
    for (uint64_t f = 1; f <= 23; f += 2)
      decoder.m_vc1SkipSlots.push_back({f * kNominalStep, idx++, false});
    for (uint64_t f = 26; f <= 50; f += 2)
      decoder.m_vc1SkipSlots.push_back({f * kNominalStep, idx++, false});
    const uint64_t rawSeq[] = {0, 25, 27, 29, 28, 31, 33, 35, 37, 39};
    double prevPts = -1.0;
    for (size_t i = 0; i < std::size(rawSeq); ++i) {
      decoder.incoming.push_back({rawSeq[i] * kNominalStep, static_cast<uint32_t>(i), false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      if (i == 2)
        near(picture.pts, 27.0 * kNominalStep);
      else if (i >= 3)
        assert(std::abs((picture.pts - prevPts) - 2.0 * static_cast<uint64_t>(kFrameDur)) <= 1.0);
      prevPts = picture.pts;
    }
  }

  // Case E: Alternating picture/skip replay keeps exact 83.416 ms spacing (including jitter).
  for (bool jitter : {false, true}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    for (uint64_t f = 1; f <= 39; f += 2)
      decoder.m_vc1SkipSlots.push_back({f * kNominalStep, f, false});
    double prevPts = -1.0;
    for (unsigned i = 0; i <= 20; ++i) {
      uint64_t frame = 2ULL * i;
      if (jitter && i > 0)
        frame = (i % 2 == 1) ? frame + 1 : frame - 1;
      decoder.incoming.push_back({frame * kNominalStep, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0) {
        const double gap = picture.pts - prevPts;
        assert(std::abs(gap - 2.0 * static_cast<uint64_t>(kFrameDur)) <= 1.0);
      }
      prevPts = picture.pts;
    }
  }

  // Case F: Skip-explained large startup step (Three Kings pattern) stays on the skip path.
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    for (uint64_t f = 1; f <= 23; ++f)
      decoder.m_vc1SkipSlots.push_back({f * kNominalStep, f, false});
    for (uint64_t f = 25; f <= 47; ++f)
      decoder.m_vc1SkipSlots.push_back({f * kNominalStep, f, false});
    const uint64_t rawSeq[] = {0, 24, 48};
    for (size_t i = 0; i < std::size(rawSeq); ++i) {
      decoder.incoming.push_back({rawSeq[i] * kNominalStep, static_cast<uint32_t>(i), false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      const double expected = static_cast<double>(static_cast<uint64_t>(i * 24.0 * kFrameDur));
      assert(std::abs(picture.pts - expected) <= 1.0);
    }
  }

  // Case G: Pannal's 2-frame transient startup burst (0, 10, 11, 3, 4, ...)
  // confirms on picture 2 but must recover monotonically and re-lock exactly.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = id;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = -1.0;
    for (unsigned i = 0; i < 18; ++i) {
      const uint64_t raw = (i == 1 || i == 2 ? i + 9ULL : i) * kNominalStep;
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      if (i >= 15)
        assert(std::abs(picture.pts - i * kNominalStep) <= 1.0);
      prevPts = picture.pts;
    }
  }

  // Case H: 4-frame transient startup burst (0, 10, 11, 12, 13, 5, 6, ...)
  // must also recover monotonically and re-lock exactly.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = id;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = -1.0;
    for (unsigned i = 0; i < 24; ++i) {
      const uint64_t raw = (i >= 1 && i <= 4 ? i + 9ULL : i) * kNominalStep;
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts > prevPts);
      if (i >= 20)
        assert(std::abs(picture.pts - i * kNominalStep) <= 1.0);
      prevPts = picture.pts;
    }
  }

  // Case I: one outlier splits the verification window. Four good pictures
  // on either side cannot confirm an anchor that then disappears.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    for (unsigned outlier : {7U, 20U}) {
      CAMLCodec decoder;
      decoder.m_hints.codec = id;
      decoder.m_repairTimestamps = true;
      decoder.storage.video_rate = kRate4004;
      double prevPts = -1.0;
      for (unsigned i = 0; i < 32; ++i) {
        const unsigned frame = i == 7 ? outlier : (i > 0 && i < 12 ? i + 9 : i);
        decoder.incoming.push_back({frame * kNominalStep, i, false});
        VideoPicture picture;
        assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
        assert(picture.pts > prevPts);
        if (i >= 25)
          assert(std::abs(picture.pts - i * kFrameDur) < 15.0);
        prevPts = picture.pts;
      }
    }
  }

  // Progressive VC-1: a late lookup coincides with a skipped picture, then
  // each raw timestamp can match the previous output for `lag` pictures
  // before returning to the grid. Only progressive VC-1 with explicit PTS
  // moves back a frame, and only after five matches. It moves forward again
  // if the decoder returns to the grid. DTS-only carries sub-microsecond fractions without a lag correction.
  struct LateSkip
  {
    uint64_t rate = kRate4004;
    unsigned late = 21, skips = 1, lag = 1000;
    unsigned later = 0; // a further skip at this picture, 0 for none
    double back = 7.0, jitter = 0.0; // frames, relative to the previous output
    bool hasPts = true, fields = false;
    int codec = AV_CODEC_ID_VC1;
  };
  auto lateSkip = [](const LateSkip& c, unsigned length) {
    CAMLCodec d;
    d.m_hints.codec = c.codec;
    d.m_repairTimestamps = true;
    d.m_vc1Interlace = c.fields ? 1 : 0;
    d.m_vc1HasPts = c.hasPts;
    d.m_vc1DtsOnly = !c.hasPts;
    d.storage.video_rate = c.rate;
    const double duration = static_cast<double>(c.rate) * DVD_TIME_BASE / UNIT_FREQ;
    const auto step = static_cast<uint64_t>(duration);
    // The chain steps over kept skips in one truncated interval.
    const auto gap = static_cast<uint64_t>(duration * (1 + c.skips));
    for (unsigned k = 0; k < c.skips; ++k)
      d.m_vc1SkipSlots.push_back({(c.late + k) * step, c.late + k, false});
    const auto base = [&](unsigned i) -> uint64_t {
      if (c.fields || i <= 16)
        return i < c.late ? i * step : (c.late - 1) * step + gap + (i - c.late) * step;
      const double frames = static_cast<double>(i - 16) + (i < c.late ? 0.0 : static_cast<double>(c.skips));
      return 16 * step + static_cast<uint64_t>(std::llround(frames * duration));
    };
    // The later skip lies on the lagged timeline, where the chain is once corrected.
    if (c.later)
      d.m_vc1SkipSlots.push_back({base(c.later) - step, c.later, false});
    const auto gap1 = static_cast<uint64_t>(duration * 2);
    std::vector<int64_t> error;
    double last = -1;
    for (unsigned i = 0; i < length; ++i) {
      const uint64_t grid = base(i) + (c.later && i >= c.later ? gap1 - step : 0);
      uint64_t raw = grid;
      if (i == c.late)
        raw = static_cast<uint64_t>(std::llround((c.late - 1 - c.back) * step));
      else if (i > c.late && i <= c.late + c.lag)
        raw = grid - step + static_cast<uint64_t>(std::llround(c.jitter * step));
      d.incoming.push_back({raw, i, c.fields});
      VideoPicture picture;
      assert(d.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(picture.pts > last);
      last = picture.pts;
      error.push_back(static_cast<int64_t>(picture.pts) - static_cast<int64_t>(grid));
    }
    assert(d.m_vc1SkipSlots.empty());
    return std::make_pair(error, static_cast<int64_t>(step));
  };
  // A sustained lag: back by half a frame at the fifth match, then a frame.
  auto corrects = [&](const LateSkip& c) {
    const auto [error, step] = lateSkip(c, c.late + 40);
    for (unsigned i = 0; i < error.size(); ++i) {
      const int64_t want = i < c.late + 5 ? 0 : i == c.late + 5 ? -(step / 2) : -step;
      assert(std::abs(error[i] - want) <= 1);
    }
  };
  // Dev output: the rebuilt grid throughout.
  auto unchanged = [&](const LateSkip& c) {
    for (const auto e : lateSkip(c, c.late + 40).first)
      assert(std::abs(e) <= 1);
  };
  // back = -1 puts the late picture on the skip's own slot.
  for (const double back : {7.0, -1.0})
  for (const uint64_t rate : {kRate4004, uint64_t{3750}, uint64_t{3840}, uint64_t{3203}}) {
    LateSkip c;
    c.rate = rate;
    c.back = back;
    corrects(c);
    // The lag clears after the correction: return to the grid with no
    // backwards step and no permanent offset, as on dev.
    std::vector<unsigned> lags;
    for (unsigned lag = 0; lag <= 120; ++lag)
      lags.push_back(lag);
    for (unsigned lag : {200u, 500u, 1500u})
      lags.push_back(lag);
    for (const unsigned lag : lags) {
      c.lag = lag;
      const auto [error, step] = lateSkip(c, c.late + lag + 30);
      for (unsigned i = c.late + 1; i < error.size(); ++i)
        assert(error[i] <= 1 && error[i] >= -step - 1);
      // Five whole-frame steps back on the grid, then half a frame each way.
      // At lag 5 the pending half takes the first picture on the grid.
      if (lag >= 5)
        for (unsigned i = c.late + std::max(lag, 6u) + 6; i < error.size(); ++i)
          assert(std::abs(error[i]) <= 1);
      assert(std::abs(error.back()) <= 1);
    }
  }
  {
    // Both sides of each threshold, at 25 fps where frames are whole µs.
    LateSkip c;
    c.rate = 3840;
    c.back = 4.0;
    corrects(c);
    c.back = 3.9;
    unchanged(c);
    c.back = -0.8; // within a quarter frame of the skip's slot
    corrects(c);
    c.back = -0.7;
    unchanged(c);
    c.back = -1.0;
    c.lag = 4; // on the slot, transient
    unchanged(c);
    c = LateSkip{};
    c.rate = 3840;
    c.jitter = 0.09;
    corrects(c);
    c.jitter = 0.11;
    unchanged(c);
    c = LateSkip{};
    c.later = c.late + 20; // a real skip while the correction can revert
    corrects(c);
    c = LateSkip{};
    c.lag = 4; // transient
    unchanged(c);
    c.lag = 5; // fires, then reverts when the grid returns
    {
      const auto [error, step] = lateSkip(c, c.late + 40);
      assert(error[c.late + 5] == -(step / 2) && error.back() == 0);
    }
    c = LateSkip{};
    c.late = 32; // the 32nd repaired picture, the last in the window
    corrects(c);
    c.late = 33;
    unchanged(c);
  }
  {
    LateSkip c;
    c.skips = 0;
    unchanged(c);
    c = LateSkip{};
    c.skips = 2;
    unchanged(c);
    c = LateSkip{};
    c.hasPts = false;
    unchanged(c);
    c.rate = 3840; // no fractional part
    unchanged(c);
    c = LateSkip{};
    c.fields = true; // interlaced
    unchanged(c);
    c = LateSkip{};
    c.codec = AV_CODEC_ID_WMV3;
    unchanged(c);
  }

  // Case J: a forward spike followed by one late lookup is ordinary reorder
  // noise. Catch-up here would leave a permanent three-quarter-frame offset.
  for (int id : {AV_CODEC_ID_VC1, AV_CODEC_ID_WMV3}) {
    // Include a late lookup just as the general excursion budget expires.
    for (unsigned late : {4U, 11U}) {
      CAMLCodec decoder;
      decoder.m_hints.codec = id;
      decoder.m_repairTimestamps = true;
      decoder.storage.video_rate = kRate4004;
      for (unsigned i = 0; i < 18; ++i) {
        const unsigned frame = i == 0 || i == late ? i : (i >= 3 && i < late ? i + 14 : i + 9);
        decoder.incoming.push_back({frame * kNominalStep, i, false});
        VideoPicture picture;
        assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
        if (i >= 2)
          assert(std::abs(picture.pts - ((i + 9) * kFrameDur)) < 10.0);
      }
    }
  }

  // Case F: Blu-ray M2TS VC-1 (interleaved B, skip, B, skip with 11.65s/600s shifted start).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.storage.video_rate = kRate4004;
    // Interleaved 12fps cadence: frames at 0, 2, 4, 6 with skips at 1, 3, 5.
    for (uint64_t s : {1ULL, 3ULL, 5ULL})
      decoder.m_vc1SkipSlots.push_back({s * kNominalStep, s, false});
    const std::array<uint64_t, 4> expected = {0, 2 * kNominalStep, 4 * kNominalStep, 6 * kNominalStep};
    for (unsigned i = 0; i < 4; ++i) {
      decoder.incoming.push_back({expected[i], i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      near(picture.pts, expected[i]);
      near(picture.iDuration, kFrameDur);
    }
  }

  // Fractional microseconds must not accumulate across an entire feature.
  for (int rate : {4004, 4000, 3840, 3203}) {
    CAMLCodec d;
    d.m_hints.codec = AV_CODEC_ID_VC1;
    d.m_vc1Interlace = 0;
    d.m_repairTimestamps = d.m_vc1DtsOnly = true;
    d.storage.video_rate = rate;
    const double frame = static_cast<double>(rate) * DVD_TIME_BASE / static_cast<double>(UNIT_FREQ);
    double base = 0;
    for (unsigned i = 0; i <= 180000; ++i) {
      d.incoming.push_back({static_cast<uint64_t>(i * frame), i, false});
      VideoPicture p;
      assert(d.GetPicture(p) == CDVDVideoCodec::VC_PICTURE);
      if (i == 16)
        base = p.pts;
      if (i > 16)
        assert(std::abs(p.pts - base - (i - 16) * frame) <= 0.501);
    }
  }

  // Exact rational frame duration + fractional carry across interlaced (force_frameint=1),
  // 59.94 fps and explicit-PTS (Blu-ray M2TS) VC-1 chains.
  {
    struct ExactCase { int videoRate; double exactUs; int vc1Interlace; bool hasPts; };
    const ExactCase cases[] = {
        {3203, 1001.0 * DVD_TIME_BASE / 30000.0, 1, false}, // 1080i29.97 Eagles MKV
        {1602, 1001.0 * DVD_TIME_BASE / 60000.0, 0, false}, // 59.94 fps progressive
        {4004, 1001.0 * DVD_TIME_BASE / 24000.0, 0, true},  // 23.976 fps Blu-ray M2TS
    };
    for (const auto& c : cases) {
      CAMLCodec d;
      d.m_hints.codec = AV_CODEC_ID_VC1;
      d.m_vc1Interlace = c.vc1Interlace;
      d.m_vc1HasPts = c.hasPts;
      d.m_vc1DtsOnly = !c.hasPts;
      d.m_repairTimestamps = true;
      d.storage.video_rate = c.videoRate;
      d.m_repairFrameDuration = c.exactUs;
      double base = 0;
      for (unsigned i = 0; i <= 180000; ++i) {
        d.incoming.push_back({static_cast<uint64_t>(i * c.exactUs), i, false});
        VideoPicture p;
        assert(d.GetPicture(p) == CDVDVideoCodec::VC_PICTURE);
        if (i == 16) base = p.pts;
        if (i > 16) assert(std::abs(p.pts - base - (i - 16) * c.exactUs) <= 0.501);
      }
    }
    // Safety guard: if video_rate diverges by >1% from m_repairFrameDuration, fall back.
    CAMLCodec g;
    g.m_hints.codec = AV_CODEC_ID_VC1;
    g.m_repairTimestamps = true;
    g.storage.video_rate = 3840; // 25 fps (40000 us)
    g.m_repairFrameDuration = 33366.6667; // stale 29.97 fps (>1% off)
    for (unsigned i = 0; i < 4; ++i) {
      g.incoming.push_back({i * 40000ULL, i, false});
      VideoPicture p;
      assert(g.GetPicture(p) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0) assert(std::abs(p.iDuration - 40000.0) < 0.01);
    }
  }

  // Case K: DTS-only VC-1 MKV (Valentine's Day 5:15 pattern: 1-B-frame +83.4ms DTS lead).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    const uint64_t base = 314689000ULL;
    const uint64_t raw[] = {
        base,
        base + 3 * kNominalStep,
        base + 2 * kNominalStep,
        base + 5 * kNominalStep,
        base + 4 * kNominalStep,
        base + 7 * kNominalStep,
    };
    const uint64_t exp[] = {
        base,
        base + kNominalStep,
        base + 2 * kNominalStep,
        base + 5 * kNominalStep, // aligned +2 frames on 2nd B-frame lead match
        base + 6 * kNominalStep,
        base + 7 * kNominalStep,
    };
    for (unsigned i = 0; i < 6; ++i) {
      decoder.incoming.push_back({raw[i], i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(std::abs(picture.pts - exp[i]) < 5.0);
    }
    assert(decoder.m_vc1DtsShifted > 0);
  }

  // Case L: DTS-only 2-B-frame (+125ms) & clamped-start (+104ms) patterns.
  {
    CAMLCodec ahx;
    ahx.m_hints.codec = AV_CODEC_ID_VC1;
    ahx.m_repairTimestamps = true;
    ahx.m_vc1DtsOnly = true;
    ahx.storage.video_rate = kRate4004;
    const uint64_t b = 314064000ULL;
    const uint64_t raw[] = {b, b + 4 * kNominalStep, b + 3 * kNominalStep, b + 6 * kNominalStep};
    for (unsigned i = 0; i < 4; ++i) {
      ahx.incoming.push_back({raw[i], i, false});
      VideoPicture picture;
      assert(ahx.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i == 3)
        assert(std::abs(picture.pts - (b + 6 * kNominalStep)) < 5.0);
    }
    assert(ahx.m_vc1DtsShifted > 0);

    CAMLCodec cad;
    cad.m_hints.codec = AV_CODEC_ID_VC1;
    cad.m_repairTimestamps = true;
    cad.m_vc1DtsOnly = true;
    cad.storage.video_rate = kRate4004;
    const uint64_t craw[] = {0ULL, 146000ULL, 188000ULL};
    for (unsigned i = 0; i < 3; ++i) {
      cad.incoming.push_back({craw[i], i, false});
      VideoPicture picture;
      assert(cad.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i == 2)
        assert(std::abs(picture.pts - 188000.0) < 500.0);
    }
    assert(cad.m_vc1DtsShifted > 0);
  }

  // Case M: Negative controls - stray spike and PTS-bearing Blu-ray stream must NOT shift.
  {
    CAMLCodec spike;
    spike.m_hints.codec = AV_CODEC_ID_VC1;
    spike.m_repairTimestamps = true;
    spike.m_vc1DtsOnly = true;
    spike.storage.video_rate = kRate4004;
    const uint64_t sraw[] = {1000000ULL, 1000000ULL + 3 * kNominalStep,
                             1000000ULL + 2 * kNominalStep, 1000000ULL + 3 * kNominalStep};
    for (unsigned i = 0; i < 4; ++i) {
      spike.incoming.push_back({sraw[i], i, false});
      VideoPicture picture;
      assert(spike.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(std::abs(picture.pts - (1000000.0 + (i <= 16 ? i * kNominalStep : 16 * kNominalStep + std::llround((i - 16) * kFrameDur)))) < 1.0);
    }
    assert(spike.m_vc1DtsShifted == 0);

    CAMLCodec bd;
    bd.m_hints.codec = AV_CODEC_ID_VC1;
    bd.m_repairTimestamps = true;
    bd.m_vc1DtsOnly = false;
    bd.storage.video_rate = kRate4004;
    const uint64_t braw[] = {1000000ULL, 1000000ULL + 3 * kNominalStep,
                             1000000ULL + 2 * kNominalStep, 1000000ULL + 5 * kNominalStep};
    for (unsigned i = 0; i < 4; ++i) {
      bd.incoming.push_back({braw[i], i, false});
      VideoPicture picture;
      assert(bd.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(std::abs(picture.pts - (1000000.0 + (i <= 16 ? i * kNominalStep : 16 * kNominalStep + std::llround((i - 16) * kFrameDur)))) < 1.0);
    }
    assert(bd.m_vc1DtsShifted == 0);
  }

  // Case N: DTS-only MKV with interleaved skips (The Hangover 0s pattern).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    // Skips sit on exact display grid at slots 6 (0.250s) and 8 (0.334s).
    decoder.m_vc1SkipSlots.push_back({209000ULL, 10, false});
    decoder.m_vc1SkipSlots.push_back({292000ULL, 11, false});
    const uint64_t raw[] = {0ULL, 83000ULL, 42000ULL, 167000ULL, 250000ULL, 334000ULL, 125000ULL};
    const uint64_t exp[] = {0ULL, 41708ULL, 83416ULL, 166708ULL, 250124ULL, 333540ULL, 375248ULL};
    for (unsigned i = 0; i < 7; ++i) {
      decoder.incoming.push_back({raw[i], i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(std::abs(picture.pts - exp[i]) < 500.0);
    }
    assert(decoder.m_vc1DtsShifted > 0);
  }

  // Case O: 3-frame-reorder (+125ms) pattern (Valentine's Day / Boat That Rocked seg1).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    const uint64_t raw[] = {
        320195000ULL, 320362000ULL, 320320000ULL, 320445000ULL,
        320403000ULL, 320529000ULL, 320487000ULL, 320612000ULL,
    };
    const uint64_t exp[] = {
        320195000ULL, 320236708ULL, 320278416ULL, 320445125ULL,
        320486833ULL, 320528541ULL, 320570249ULL, 320611957ULL,
    };
    for (unsigned i = 0; i < 8; ++i) {
      decoder.incoming.push_back({raw[i], i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(std::abs(picture.pts - exp[i]) < 2000.0);
    }
    assert(decoder.m_vc1DtsShifted >= 120000ULL && decoder.m_vc1DtsShifted <= 130000ULL);
  }

  // Case P: P-frames (+42ms) precede B-frames (+125ms) -> cumulative shift reaches +125ms.
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    const uint64_t b = 100000000ULL;
    const uint64_t raw[] = {
        b,
        b + 2 * kNominalStep,
        b + 3 * kNominalStep,
        b + 6 * kNominalStep,
        b + 7 * kNominalStep,
        b + 8 * kNominalStep,
    };
    for (unsigned i = 0; i < 6; ++i) {
      decoder.incoming.push_back({raw[i], i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i == 5)
        assert(std::abs(picture.pts - (b + 8 * kNominalStep)) < 1000.0);
    }
    assert(decoder.m_vc1DtsShifted >= 120000ULL && decoder.m_vc1DtsShifted <= 130000ULL);
  }

  // Case Q: Separated outliers (pannal 80-picture replay, spikes at 2 and 14) must not shift.
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = 0.0;
    for (unsigned i = 0; i < 80; ++i) {
      const uint64_t raw = 1000000ULL + i * 41708ULL + ((i == 2 || i == 14) ? 83416ULL : 0ULL);
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i > 0)
        assert(picture.pts - prevPts <= 41709.0);
      prevPts = picture.pts;
      if (i == 79)
        assert(std::abs(picture.pts - (1000000ULL + 79ULL * 41708ULL)) < 100.0);
    }
    assert(decoder.m_vc1DtsShifted == 0);
  }

  // Case R: Sweep a third spike through verification, recovery (29-32)
  // and steady state. Rejecting a spike must not end recovery early.
  auto checkRecovery = [&](unsigned idx, uint64_t extra, unsigned skipAt = 80) {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    double prevPts = 0.0;
    for (unsigned i = 0; i < 80; ++i) {
      const uint64_t grid = 1000000ULL + i * kNominalStep;
      if (i == skipAt)
        decoder.m_vc1SkipSlots.push_back({grid, i, false});
      const uint64_t expected = grid + (i >= skipAt ? kNominalStep : 0ULL);
      const uint64_t raw = expected +
          ((i == 3 || i == 4) ? 83416ULL : i == idx ? extra : 0ULL);
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (skipAt == 80 && i == idx && idx >= 29 && idx <= 32 && extra != 0)
        assert(decoder.m_vc1DtsRecoveryRemaining > 0);
      if (i > 0)
        assert(picture.pts > prevPts);
      prevPts = picture.pts;
      if (i == 79)
        assert(std::abs(picture.pts - static_cast<double>(expected)) <= 20.0);
    }
    assert(!decoder.m_vc1DtsRecoveryRemaining);
  };
  for (unsigned idx = 5; idx <= 40; ++idx) {
    for (uint64_t extra : {0ULL, 83416ULL, 166832ULL, 208540ULL})
      checkRecovery(idx, extra);
  }

  // A kept skip must advance the grid even while recovery is waiting
  // for its second match. Exercise both clean and interrupted recovery.
  for (unsigned skip = 28; skip <= 37; ++skip) {
    checkRecovery(29, 0, skip);
    checkRecovery(29, 83416, skip);
  }

  // One exact match followed by a miss on either side of the proposed
  // timeline is insufficient. A second near match confirms the shift.
  for (int miss : {-20000, 20000, -10000, 10000}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    double last = 0;
    for (unsigned i = 0; i < 80; ++i) {
      const uint64_t grid = 1000000ULL + i * kNominalStep;
      const uint64_t raw = grid + ((i == 3 || i == 4 || i == 6) ? 83416 :
                                  i == 8 ? 83416 + miss : 0);
      decoder.incoming.push_back({raw, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      assert(picture.pts > last);
      last = picture.pts;
      if (i == 79)
        assert(std::abs(last - (grid + (std::abs(miss) == 10000 ? 83416 : 0))) < 100.0);
    }
  }

  // Case S: 20 leading skips consume the 16-picture startup window (pannal replay).
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = true;
    decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    uint64_t t = 1000000ULL;
    decoder.incoming.push_back({t, 0, false});
    for (unsigned i = 1; i <= 25; ++i) {
      if (i <= 20) {
        t += kNominalStep;
        decoder.m_vc1SkipSlots.push_back({t, i, false});
        t += kNominalStep;
        decoder.incoming.push_back({t, i, false});
      } else {
        t += kNominalStep;
        const uint64_t raw = t + ((i == 21 || i == 23) ? 2 * kNominalStep : 0ULL);
        decoder.incoming.push_back({raw, i, false});
      }
    }
    for (unsigned i = 0; i <= 25; ++i) {
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
    }
    assert(decoder.m_vc1DtsShifted == 0);
  }

  // Case T: Three Kings startup after the two 23-picture skip gaps.
  // Replay the AM6B+ dequeue trace through the end of the P-only fade.
  {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_VC1;
    decoder.m_repairTimestamps = decoder.m_vc1DtsOnly = true;
    decoder.storage.video_rate = kRate4004;
    const uint64_t rawMs[] = {
        0, 1001, 2044, 2002, 2127, 2085, 2211, 2169, 2294, 2252, 2336, 2377,
        2419, 2461, 2503, 2544, 2586, 2628, 2669, 2711, 2753, 2794, 2836,
        2878, 2920, 2961, 3003, 3086, 3045, 3170, 3128, 3253, 3212, 3337};
    for (unsigned i = 1; i < 48; ++i) {
      if (i != 24)
        decoder.m_vc1SkipSlots.push_back({i * kNominalStep, i, false});
    }
    for (unsigned i = 0; i < std::size(rawMs); ++i) {
      decoder.incoming.push_back({rawMs[i] * 1000, i, false});
      VideoPicture picture;
      assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
      if (i >= 6)
        assert(std::abs(picture.pts - (i + 47) * kNominalStep) < 1000.0);
      if (i == 26)
        assert(decoder.m_vc1DtsVerifyRemaining == 1);
    }
    assert(!decoder.m_vc1DtsRecoveryRemaining && !decoder.m_vc1DtsVerifyRemaining);
    assert(decoder.m_vc1DtsShifted > 0 && decoder.m_vc1SkipSlots.empty());
  }


  // Kodi's transport stream demuxer can start a stream below zero. AddData carries every
  // timestamp on the decoder base (AML::PTS::BASE) and GetPicture takes it off, so each picture
  // keeps its own time on both sides of zero, for every codec and with VC-1 repair on or off.
  for (int id : formats) {
    for (bool repair : {false, true}) {
      if (repair && id != AV_CODEC_ID_VC1)
        continue;
      for (int64_t start = -1499000; start <= 1499000; start += 23000) {
        CAMLCodec decoder;
        decoder.m_hints.codec = id;
        decoder.m_repairTimestamps = repair;
        decoder.storage.video_rate = 4004;
        double previous = -1e18;
        for (unsigned i = 0; i < 40; ++i) {
          const int64_t source = start + static_cast<int64_t>(i) * 41708;
          const double checkedIn = static_cast<double>(source) + static_cast<double>(AML::PTS::BASE);
          assert(checkedIn >= 1.0);
          decoder.incoming.push_back({static_cast<uint64_t>(checkedIn), i, false});
          VideoPicture picture;
          assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
          const int64_t want = (repair && i > 16)
              ? start + 16LL * 41708 + static_cast<int64_t>(std::llround((i - 16) * kFrameDur))
              : source;
          near(picture.pts, static_cast<double>(want));
          assert(picture.pts > previous);
          previous = picture.pts;
        }
      }
    }
  }
  // The base is nine full wraps of the decoder's 32-bit 90 kHz copy, so amvideo's displayed
  // vpts, which the live TV lag measurement reads, is unchanged.
  for (int64_t us = -2000000; us <= 2000000; us += 100)
    assert(static_cast<uint32_t>((static_cast<uint64_t>(us + static_cast<int64_t>(AML::PTS::BASE)) * 9) / 100) ==
           static_cast<uint32_t>(us * 9 / 100));
  // Fractional timestamps just below an integer (as ConvertTimestamp() produces for
  // 1/1000 MKV, 1/24000 MP4 and 1/90000 M2TS) must round-trip through ToDecoder() and
  // GetPicture() to the same uint64_t cache key used by SetVideoDoViFrameMetadata().
  for (double source : {(1001.0 / 1000.0) * 1e6, (512012.0 / 1000.0) * 1e6,
                        (1024023.0 / 1000.0) * 1e6, (3003.0 / 24000.0) * 1e6,
                        ((54045045.0 / 90000.0) - 600.0) * 1e6}) {
    CAMLCodec decoder;
    decoder.m_hints.codec = AV_CODEC_ID_HEVC;
    const double checkedIn = AML::PTS::ToDecoder(source);
    decoder.incoming.push_back({static_cast<uint64_t>(checkedIn), 1, false});
    VideoPicture picture;
    assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
    assert(static_cast<uint64_t>(picture.pts) == static_cast<uint64_t>(source));
  }
  // A pts the decoder counted up from 0 for a missed lookup, and the no-pts value, are not
  // moved by the base.
  for (uint64_t raw : {uint64_t{0}, uint64_t{41708}, uint64_t{3600000000},
                       static_cast<uint64_t>(DVD_NOPTS_VALUE)}) {
    CAMLCodec decoder;
    decoder.incoming.push_back({raw, 1, false});
    VideoPicture picture;
    assert(decoder.GetPicture(picture) == CDVDVideoCodec::VC_PICTURE);
    assert(picture.pts == static_cast<double>(raw));
  }

  std::cout << "PASS " << std::size(formats) << " AML codec IDs, eight rates, startup, "
               "seek, DI, DTS fallback, missing PTS, negative start and VC-1 repair/skip/startup cases\n";
}
"""


def harness():
    wrapper = (AML / "DVDVideoCodecAmlogic.cpp").read_text()
    formats = sorted(set(re.findall(r"^\s*case (AV_CODEC_ID_\w+):", wrapper, re.M)))
    assert {"AV_CODEC_ID_H264", "AV_CODEC_ID_HEVC", "AV_CODEC_ID_VC1"} <= set(formats)
    other = [
        name
        for name in formats
        if not re.search(r"\b" + name + r"\b", fixture["PREFIX"])
    ]
    ids = "enum { firstSyntheticId=100, " + ", ".join(other) + " };\n"
    owner = (VP / "VideoPlayerVideo.cpp").read_text()
    decode = extract(owner, "bool CVideoPlayerVideo::ProcessDecoderOutput(")
    validate = decode[
        decode.index("if (m_picture.dts == DVD_NOPTS_VALUE") : decode.index(
            "if (m_fForcedAspectRatio"
        )
    ]
    start = decode.index(
        "if (m_picture.pts != DVD_NOPTS_VALUE)",
        decode.index("if (m_fForcedAspectRatio"),
    )
    end = decode.index(";", decode.index("return OutputFrame(", start))
    timing = validate + decode[start : end + 1]
    output = extract(
        owner, "CVideoPlayerVideo::EOutputState CVideoPlayerVideo::OutputPicture("
    )
    admission = fixture["ADMISSION"].replace(
        "@START@", extract(owner, "bool CVideoPlayerVideo::OutputFrame(")
    )
    admission = admission.replace(
        "@OUTPUT@", output.replace("#if defined(HAS_LIBAMCODEC)", "#if 1")
    )
    tests = TESTS.replace("@FORMATS@", ", ".join(formats)).replace("@TIMING@", timing)
    return (
        fixture["PREFIX"]
        + ids
        + fixture["method"](fixture["DEFAULT"].read_text())
        + admission
        + tests
    )


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="video-timing-") as directory:
        src = Path(directory) / "test.cpp"
        src.write_text(harness())
        binary = src.with_suffix("")
        subprocess.run(
            [
                os.environ.get("CXX", "g++"),
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-fsanitize=address,undefined",
                "-no-pie",
                "-I" + str(ROOT / "xbmc"),
                str(src),
                "-o",
                str(binary),
            ],
            check=True,
        )
        subprocess.run([str(binary)], check=True)
