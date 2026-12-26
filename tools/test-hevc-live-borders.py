#!/usr/bin/env python3
"""Replay local video luma through the HEVC driver helpers and Kodi's subtitle consensus.

Use --hail-mary with the full FraMeSToR hybrid remux. Add --ffmpeg-build
with a local static FFmpeg 8 build to check the authored RPU blocks. Optional --control
arguments compare the first 12 seconds of local clips without resizing. Use
--reference with an older vh265.c for paired measurements. This models the
two decoder taps by averaging pixels. Controls test the edge algorithm,
including on inputs without a hardware tap. Device testing is required for
hardware sampling, timing, source L5 and HDMI output.
"""
import argparse
import itertools
import re
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DRIVER = Path("drivers/frame_provider/decoder/h265/vh265.c")
HARNESS = r'''
#include "AMLActiveAreaVDIN.h"
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
using namespace AML_ACTIVE_AREA_VDIN;
using u8 = unsigned char;
using std::min;
using std::max;
#define ARRAY_SIZE(a) (sizeof(a)/sizeof(a[0]))
#define DIV_ROUND_CLOSEST(a,b) (((a)+(b)/2)/(b))
#include "current.h"
#ifdef COMPARE
#include "reference.h"
#endif

int main()
{
  // Y4M carries the actual frame dimensions, including coded crops.
  char line[512];
  unsigned width, height;
  if (!fgets(line, sizeof(line), stdin) ||
      sscanf(line, "YUV4MPEG2 W%u H%u", &width, &height) != 2 ||
      !strstr(line, " Cmono10") || width < 256 || height < 256 ||
      width > 3840 || height > 2176 || width % 4 || height % 4)
    return 1;

  std::vector<std::uint16_t> raw(width * height);
  std::vector<u8> fine(raw.size()/4), coarse(raw.size()/16);
  int n = 0;
  current::Run now[2];
#ifdef COMPARE
  reference::Run old[2];
#endif
  while (fgets(line, sizeof(line), stdin))
  {
    if (strncmp(line, "FRAME", 5) ||
        fread(raw.data(), sizeof(raw[0]), raw.size(), stdin) != raw.size())
      return 2;
    for (unsigned y = 0; y < height/2; ++y)
    {
      const auto *a = raw.data() + 2*y*width, *b = a + width;
      for (unsigned x = 0; x < width/2; ++x)
      {
        unsigned k = 2*x;
        fine[y*width/2+x] = min(255, (a[k]+a[k+1]+b[k]+b[k+1]+8) >> 4);
      }
    }
    for (unsigned y = 0; y < height/4; ++y)
      for (unsigned x = 0; x < width/4; ++x)
      {
        const auto *p = fine.data() + y*width + 2*x;
        coarse[y*width/4+x] = (p[0]+p[1]+p[width/2]+p[width/2+1]+2) >> 2;
      }
    for (int i = 0; i < 2; ++i)
    {
      const auto *tap = i ? coarse.data() : fine.data();
      now[i].measure(n, width, height, i ? 4 : 2, tap);
#ifdef COMPARE
      old[i].measure(n, width, height, i ? 4 : 2, tap);
#endif
      puts("");
    }
    ++n;
  }
  return ferror(stdin) || !n;
}
'''

MEASURE = r'''
struct Run
{
  // The decoder publishes at 8 Hz. Exercise every phase of the 24 fps source.
  Consensus votes[3] = {Consensus(Source::HEVC), Consensus(Source::HEVC), Consensus(Source::HEVC)};
  Borders held[3] = {{65535}, {65535}, {65535}};

  void measure(int n, unsigned width, unsigned height, unsigned scale, const u8* luma)
  {
    unsigned w = width / scale, h = height / scale;
    int stride = w;
    p3i_border_edge edges[4] = {
      {0, stride, 1, w, h}, {int(h-1)*stride, -stride, 1, w, h},
      {0, 1, w, h, w}, {int(w-1), -1, w, h, w}};
    int peak = 0;
    for (unsigned y = h/4; y < 3*h/4; y += 32)
      for (unsigned x = w/4; x < 3*w/4; x += 32)
        peak = max(peak, int(luma[y*w+x]));

    unsigned b[4] = {}, snapped[4] = {};
    std::optional<Sample> obs;
    if (peak >= 40 && p3i_measure_edges(luma, edges, b))
    {
      Sample s{};
      s.stamp = n;
      s.tapStep = scale;
      s.snapped = Borders{};
      for (int i = 0; i < 4; ++i)
        snapped[i] = s.borders[i] = b[i] * scale;
      p3i_snap_borders(width, height, scale, snapped);
      for (int i = 0; i < 4; ++i)
        (*s.snapped)[i] = snapped[i];
      obs = s;
    }
    if (auto result = votes[n%3].Observe(obs))
      held[n%3] = *result;
    printf(" %d", int(obs.has_value()));
    for (auto v : b)
      printf(" %u", v * scale);
    for (auto v : held[n%3])
      printf(" %u", unsigned(v));
  }
};
'''

def build(args, work):
    command = ["g++", "-O3", "-std=c++17", "-I", str(ROOT / "xbmc/utils")]
    for name, path in (("current", args.media_modules / DRIVER), ("reference", args.reference)):
        if not path:
            continue
        source = path.read_text()
        helpers = source[source.index("#define P3I_BORDER_BLACK_MAX"):
                         source.index("static void p3i_border_status")]
        (work / (name + ".h")).write_text("namespace " + name + " {\n" + helpers + MEASURE + "\n}\n")
    if args.reference:
        command.append("-DCOMPARE")
    (work / "run.cpp").write_text(HARNESS)
    subprocess.run(command + ["run.cpp", "-o", "run"], cwd=work, check=True)


def check_authored_l5(args, work):
    ff = args.ffmpeg_build
    libraries = [ff / name / (name + ".a") for name in ("libavformat", "libavcodec", "libavutil")]
    probe = work / "check-l5"
    subprocess.run(["cc", "-O2", "-I", ff, Path(__file__).with_name("test-hevc-hail-mary-l5.c"),
                    *libraries, "-pthread", "-lm", "-o", probe], check=True)
    # Keep the original PTS and all enhancement data. The host ffmpeg can
    # access a media share even if the probe cannot open the path directly.
    section = work / "section.mkv"
    with section.open("wb") as output:
        subprocess.run([args.ffmpeg, "-nostdin", "-loglevel", "error", "-ss", "420",
                        "-copyts", "-i", args.hail_mary, "-to", "482", "-map", "0:v:0",
                        "-c:v", "copy", "-map_metadata", "-1", "-map_chapters", "-1",
                        "-avoid_negative_ts", "disabled", "-f", "matroska", "pipe:1"],
                       stdout=output, check=True)
    subprocess.run([probe, section], check=True)


def replay(args, work, path, film):
    # Make timestamp comparisons in milliseconds even for MP4 time bases.
    command = [args.ffmpeg, "-nostdin", "-hide_banner", "-nostats", "-loglevel", "info"]
    if film:
        command += ["-ss", "420", "-copyts"]
    command += ["-i", str(path), "-map", "0:v:0", "-an", "-sn",
                "-vf", "trim=end=" + ("482" if film else "12") +
                ",format=yuv420p10le,extractplanes=y,settb=1/1000,showinfo",
                "-fps_mode", "passthrough", "-pix_fmt", "gray10le",
                "-strict", "-1", "-f", "yuv4mpegpipe", "pipe:1"]
    with tempfile.TemporaryFile() as log, subprocess.Popen(
            command, stdout=subprocess.PIPE, stderr=log) as decoder:
        try:
            result = subprocess.run([work / "run"], stdin=decoder.stdout, stdout=subprocess.PIPE)
        finally:
            decoder.stdout.close()
        status = decoder.wait()
        log.seek(0)
        info = log.read().decode(errors="replace")
    if status or result.returncode:
        raise RuntimeError(info[-1000:])
    frames = re.findall(r"\bn:\s*\d+ pts:\s*(-?\d+) pts_time:.*?\bs:(\d+x\d+)", info)
    rows = [tuple(map(int, line.split())) for line in result.stdout.splitlines()]
    assert frames and len(rows) == 2 * len(frames), (len(rows), len(frames))
    size = frames[0][1]
    assert all(dim == size for _, dim in frames), "resolution changed during playback"
    if film:
        assert size == "3840x2160", "wrong edition or raster"
    for i, scale in enumerate((2, 4)):
        data = [(int(pts), n % 3, row[:9], row[9:])
                for n, ((pts, _), row) in enumerate(zip(frames, rows[i::2]))
                if not film or 425000 <= int(pts) < 480000]
        print(Path(path).name, size, "scale", scale, len(data), "frames", flush=True)
        if film:
            check_hail_mary(data)
        if args.reference:
            changed = [(t, new, old) for t, _, new, old in data if new != old]
            print("  changed votes", sum(new[5:] != old[5:] for _, new, old in changed),
                  "rejected samples", sum(new[0] < old[0] for _, new, old in changed))
            assert all(new[1:5] == old[1:5] and new[0] <= old[0] for _, new, old in changed)
            if not film:
                assert all(new[5:] == old[5:] for _, new, old in changed), changed[:3]
        held = {new[5:] for _, _, new, _ in data if new[5] != 65535}
        assert held, "no accepted border measurement"
        print("  held borders", sorted(held), flush=True)


def check_hail_mary(data):
    assert len(data) == 1319
    scope = [new for t, _, new, _ in data if t >= 477519]
    assert len(scope) == 60 and all(row[:5] == (1, 276, 276, 0, 0) for row in scope)
    assert all(not new[0] or min(new[1:3]) <= 4 for t, _, new, _ in data if t < 477519)
    for phase in range(3):
        samples = [(t, new[5:]) for t, p, new, _ in data if p == phase]
        transitions = [(next(group)[0], value) for value, group in
                       itertools.groupby(samples, lambda item: item[1])]
        assert [v for _, v in transitions] == [(0, 0, 0, 0), (277, 277, 0, 0)], transitions
        assert 477769 <= transitions[1][0] <= 477852, transitions
        print("  phase", phase, transitions)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="ffmpeg")
    parser.add_argument("--ffmpeg-build", type=Path, help="FFmpeg 8 build with static libraries")
    parser.add_argument("--media-modules", type=Path, default=ROOT.parent / "media_modules-aml")
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--hail-mary")
    parser.add_argument("--control", action="append", default=[])
    args = parser.parse_args()
    if not __debug__:
        parser.error("assertions must be enabled")
    if not args.hail_mary and not args.control:
        parser.error("provide --hail-mary or --control")
    if args.ffmpeg_build and not args.hail_mary:
        parser.error("--ffmpeg-build requires --hail-mary")
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        build(args, work)
        if args.hail_mary:
            if args.ffmpeg_build:
                check_authored_l5(args, work)
            replay(args, work, args.hail_mary, True)
        for path in args.control:
            replay(args, work, path, False)


if __name__ == "__main__":
    main()
