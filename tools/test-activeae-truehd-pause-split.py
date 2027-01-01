#!/usr/bin/env python3
"""Host test: TrueHD pause silence doesn't start inside a split access unit.

The sink's real TrueHDPause tracker, Track and PackTrueHDPauseSilence are
compiled against stubs and fed MAT frames of synthetic access units. The test
checks that:

* when every frame ends on a unit boundary, pause silence starts;
* when the last unit continues in the next frame, the pause keeps the pause
  bursts (no silence) and logs that once, and silence starts again once
  frames end on a boundary;
* other sample rates, and more than 5.1 without the content's own layout, keep
  the pause bursts.

Run with --negative-control to check that copies without each check fail.
"""

import argparse
import pathlib
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SINK = ROOT / "xbmc" / "cores" / "AudioEngine" / "Engines" / "ActiveAE" / "ActiveAESink.cpp"


def block(source, marker, terminator=""):
    start = source.index(marker)
    depth = 0
    for end in range(source.index("{", start), len(source)):
        depth += {"{": 1, "}": -1}.get(source[end], 0)
        if depth == 0:
            return source[start:end + 1] + terminator
    raise ValueError(f"unterminated block {marker!r}")


DRIVER = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

constexpr int LOGINFO = 1;
static int g_splitLogs = 0;
struct CLog
{
  template<class... T>
  static void Log(int, const char* f, const T&...)
  {
    if (strstr(f, "split unit"))
      g_splitLogs++;
  }
};

struct CAETrueHDSilence
{
  struct Layout
  {
    std::vector<int> substreams;
  };
  static bool ParseLayout(const uint8_t*, size_t, Layout&) { return false; }
  static void AppendUnit(std::vector<uint8_t>& u, size_t, uint16_t) { u.assign(8, 1); }
  static void AppendUnit(std::vector<uint8_t>& u, const Layout&, size_t, uint16_t)
  {
    u.assign(8, 1);
  }
};

struct CPackerMAT
{
  bool have = false;
  void Reset() { have = false; }
  bool PackTrueHD(const uint8_t*, int) { return have = true; }
  std::vector<uint8_t> GetOutputFrame()
  {
    std::vector<uint8_t> f;
    if (have)
      f.assign(61440, 0);
    have = false;
    return f;
  }
};

struct CAEStreamInfo
{
  unsigned int m_sampleRate = 48000;
  unsigned int m_channels = 6;
};
struct AEAudioFormat
{
  CAEStreamInfo m_streamInfo;
};
struct Packer
{
  unsigned int size = 0;
  void Reset() { size = 0; }
  void Pack(const CAEStreamInfo&, const uint8_t*, int n) { size = n; }
  unsigned int GetSize() const { return size; }
};

@MAT@

@FRAMES@

struct CActiveAESink
{
  struct TrueHDPause;
  std::unique_ptr<TrueHDPause> m_thdPause;
  AEAudioFormat m_sinkFormat;
  std::unique_ptr<Packer> m_packer = std::make_unique<Packer>();
  bool PackTrueHDPauseSilence();
};

@STRUCT@

@FUNCTIONS@

// Lays a stream of units into MAT frames' payload regions, as Track reads them.
struct Writer
{
  std::vector<std::vector<uint8_t>> frames;
  unsigned int pos = 0;
  uint16_t timing = 1000;
  bool first = true;
  static constexpr unsigned int start = 28, middle = 30716, end = 61416;
  void NewFrame()
  {
    frames.emplace_back(61440, 0);
    memcpy(frames.back().data() + 8, MAT_START_CODE, sizeof(MAT_START_CODE));
    pos = start;
  }
  void Put(uint8_t b)
  {
    if (frames.empty() || pos == end)
      NewFrame();
    if (pos == middle)
      pos += 12;
    frames.back()[pos++] = b;
  }
  void Unit(unsigned int len)
  {
    timing += 40;
    Put(0xF0 | ((len / 2) >> 8 & 0x0F));
    Put((len / 2) & 0xFF);
    Put(timing >> 8);
    Put(timing & 0xFF);
    static const uint8_t majorSync[4] = {0xF8, 0x72, 0x6F, 0xBA};
    for (unsigned int i = 4; i < len; ++i)
      Put(first && i < 8 ? majorSync[i - 4] : 0x11);
    first = false;
  }
  // Zero padding to the end of the current frame.
  void Pad()
  {
    while (pos != end)
      Put(0);
  }
};

static int Pause(CActiveAESink& sink)
{
  int silent = 0;
  for (int i = 0; i < 4; ++i)
    silent += sink.PackTrueHDPauseSilence();
  return silent;
}

int main()
{
  CActiveAESink sink;
  sink.m_thdPause = std::make_unique<CActiveAESink::TrueHDPause>();
  auto& t = *sink.m_thdPause;

  // Units that end with each frame.
  Writer w;
  for (int f = 0; f < 2; ++f)
  {
    for (int i = 0; i < 24; ++i)
      w.Unit(1900);
    w.Pad();
  }
  for (auto& f : w.frames)
  {
    t.active = false;
    t.Track(f.data(), f.size());
  }
  assert(t.valid && !t.MidUnit());
  assert(Pause(sink) == 4 && t.active);

  // The last unit of the frame continues in the next one.
  Writer s;
  for (int i = 0; i < 31; ++i)
    s.Unit(1984);
  t = CActiveAESink::TrueHDPause();
  t.active = false;
  t.Track(s.frames[0].data(), s.frames[0].size());
  assert(t.valid && t.MidUnit());
  assert(Pause(sink) == 0 && !t.active && g_splitLogs == 1);

  // The next frame finishes it; frames that end on a boundary allow silence again.
  s.Pad();
  for (int i = 0; i < 24; ++i)
    s.Unit(1900);
  s.Pad();
  for (size_t f = 1; f < s.frames.size(); ++f)
  {
    t.active = false;
    t.Track(s.frames[f].data(), s.frames[f].size());
  }
  assert(t.valid && !t.MidUnit());
  assert(Pause(sink) == 4 && t.active && g_splitLogs == 1);

  // Other rates, and more than 5.1 without the content's layout, keep the pause bursts.
  auto& info = sink.m_sinkFormat.m_streamInfo;
  t.active = false;
  info.m_sampleRate = 96000;
  assert(Pause(sink) == 0 && !t.active);
  info.m_sampleRate = 48000;
  info.m_channels = 8;
  t.hasLayout = false;
  assert(Pause(sink) == 0 && !t.active);
  t.hasLayout = true;
  t.layout.substreams = {1, 2, 3};
  assert(Pause(sink) == 4 && t.active);
  puts("truehd pause split checks passed");
  return 0;
}
"""


def driver(source):
    mat = block(source, "constexpr uint8_t MAT_START_CODE[20] =", ";")
    struct = block(source, "struct CActiveAESink::TrueHDPause\n{", ";")
    functions = "\n\n".join(block(source, m) for m in [
        "void CActiveAESink::TrueHDPause::Track(", "bool CActiveAESink::PackTrueHDPauseSilence()"])
    frames = block(source, "class CTrueHDSilenceFrames\n{", ";")
    return (DRIVER.replace("@MAT@", mat).replace("@FRAMES@", frames).replace("@STRUCT@", struct)
            .replace("@FUNCTIONS@", functions))


def run(source):
    with tempfile.TemporaryDirectory() as directory:
        work = pathlib.Path(directory)
        (work / "main.cpp").write_text(driver(source), encoding="utf-8")
        build = subprocess.run(["g++", "-std=c++17", "-pedantic-errors", "-O1", "-g", "-fsanitize=address,undefined",
                                "-o", str(work / "t"), str(work / "main.cpp")],
                               capture_output=True, text=True)
        if build.returncode:
            sys.stderr.write(build.stderr)
            raise SystemExit("build failed")
        return subprocess.run([str(work / "t")], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--negative-control", action="store_true")
    args = parser.parse_args()
    source = SINK.read_text(encoding="utf-8")
    result = run(source)
    sys.stdout.write(result.stdout)
    sys.stderr.write(result.stderr)
    if result.returncode:
        raise SystemExit(result.returncode)
    if args.negative_control:
        mutants = {
            "split-unit": ("if (!t.active && t.MidUnit())", "if (false)"),
            "sample rate": ("!m_thdPause || m_sinkFormat.m_streamInfo.m_sampleRate != 48000",
                            "!m_thdPause"),
            "layout": ("if (!own && m_sinkFormat.m_streamInfo.m_channels != 6)", "if (false)"),
        }
        for name, (check, replacement) in mutants.items():
            assert source.count(check) == 1, name
            if run(source.replace(check, replacement, 1)).returncode == 0:
                raise SystemExit(f"negative control passed without the {name} check")
        print("negative controls failed as expected")


if __name__ == "__main__":
    main()
