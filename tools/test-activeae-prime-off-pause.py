#!/usr/bin/env python3
"""Host test: TrueHD pause silence doesn't depend on receiver priming.

Pause silence loses less audio on resume than pause bursts, so the sink sends
it for every passthrough TrueHD stream, primed at startup or not. DTS-HD and
AC-3 pause silence belong to the plain passthrough pause handling. This test
compiles the sink's real InitPauseSilence, TrackPausePacket and
ResetStreamState against counting stubs and checks that:

* the TrueHD tracker exists once pause silence is set up, and only TrueHD
  packets are tracked;
* a new stream forgets the previous stream's layout;
* OpenSink sets pause silence up without reading the startup prime option, and
  nothing else in the pause path reads it or creates the tracker.

Run with --negative-control to check that broken copies of the code fail.
"""

import argparse
import pathlib
import re
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
SINK = ROOT / "xbmc" / "cores" / "AudioEngine" / "Engines" / "ActiveAE" / "ActiveAESink.cpp"
FUNCTIONS = ["void CActiveAESink::InitPauseSilence(", "void CActiveAESink::TrackPausePacket(",
             "void CActiveAESink::ResetStreamState("]


def block(source, marker):
    start = source.index(marker)
    depth = 0
    for end in range(source.index("{", start), len(source)):
        depth += {"{": 1, "}": -1}.get(source[end], 0)
        if depth == 0:
            return source[start:end + 1]
    raise ValueError(f"unterminated block {marker!r}")


DRIVER = r"""
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

constexpr int LOGINFO = 1;
struct CLog
{
  template<class... T>
  static void Log(int, const char*, const T&...) {}
};

struct CAEStreamInfo
{
  enum DataType { STREAM_TYPE_NULL, STREAM_TYPE_TRUEHD, STREAM_TYPE_DTSHD_MA, STREAM_TYPE_AC3 };
  DataType m_type = STREAM_TYPE_NULL;
  bool m_dataIsLE = false;
};
struct Format
{
  CAEStreamInfo m_streamInfo;
};

int g_tracks = 0, g_trackers = 0;

struct CActiveAESink
{
  struct TrueHDPause
  {
    TrueHDPause() { g_trackers++; }
    void Track(const uint8_t*, unsigned int) { g_tracks++; }
    bool active = true;
    bool hasLayout = true;
  };
  Format m_sinkFormat;
  std::unique_ptr<TrueHDPause> m_thdPause;
  void InitPauseSilence();
  void TrackPausePacket(const uint8_t* data, unsigned int size);
  void ResetStreamState();
};

@SINK@

int failures = 0;
void Expect(bool ok, const char* what)
{
  if (!ok)
  {
    failures++;
    std::printf("FAIL: %s\n", what);
  }
}

void Play(CActiveAESink& s, CAEStreamInfo::DataType type, int packets)
{
  static const uint8_t packet[64] = {};
  s.m_sinkFormat.m_streamInfo.m_type = type;
  for (int i = 0; i < packets; ++i)
    s.TrackPausePacket(packet, sizeof(packet));
}

int main()
{
  CActiveAESink s;
  s.InitPauseSilence();
  Expect(s.m_thdPause != nullptr && g_trackers == 1, "TrueHD tracker exists");
  Play(s, CAEStreamInfo::STREAM_TYPE_DTSHD_MA, 3);
  Expect(g_tracks == 0, "DTS-HD MA packets are not tracked");
  Play(s, CAEStreamInfo::STREAM_TYPE_TRUEHD, 2);
  Expect(g_tracks == 2 && !s.m_thdPause->active, "TrueHD packets are tracked");
  Play(s, CAEStreamInfo::STREAM_TYPE_AC3, 5);
  Expect(g_tracks == 2, "other formats are not tracked");
  s.ResetStreamState();
  Expect(!s.m_thdPause->hasLayout, "a new stream forgets the layout");
  std::printf("%s\n", failures ? "FAILED" : "OK");
  return failures ? 1 : 0;
}
"""


def structural(source):
    """Pause silence must not depend on the startup prime option."""
    problems = []
    open_sink = block(source, "void CActiveAESink::OpenSink(")
    if not re.search(r"make_unique<CAEBitstreamPacker>\(\);\s*InitPauseSilence\(\);", open_sink):
        problems.append("OpenSink does not set pause silence up unconditionally")
    option = "SETTING_COREELEC_AUDIO_STARTUP_PRIME"
    for marker in FUNCTIONS + ["bool CActiveAESink::PackTrueHDPauseSilence()",
                               "void CActiveAESink::TrueHDPause::Track("]:
        if option in block(source, marker):
            problems.append(f"{marker} reads the startup prime option")
    init = block(source, FUNCTIONS[0])
    helper = "TrueHDPause>("
    if source.count(helper) != init.count(helper):
        problems.append(f"make_unique<{helper[:-2]}> outside InitPauseSilence")
    return problems


def run(source):
    problems = structural(source)
    if problems:
        return False, "\n".join(problems)
    sink = "\n\n".join(block(source, marker) for marker in FUNCTIONS)
    with tempfile.TemporaryDirectory() as directory:
        main = pathlib.Path(directory) / "main.cpp"
        main.write_text(DRIVER.replace("@SINK@", sink), encoding="utf-8")
        binary = pathlib.Path(directory) / "run"
        build = subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                                "-fsanitize=address,undefined", str(main), "-o", str(binary)],
                               capture_output=True, text=True)
        if build.returncode:
            return False, build.stderr
        result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
        return result.returncode == 0, result.stdout + result.stderr


MUTANTS = [
    ("OpenSink gates on the option", "      InitPauseSilence();\n",
     "      if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(\n"
     "              CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME))\n"
     "        InitPauseSilence();\n"),
    ("TrueHD not tracked", "    m_thdPause->Track(data, size);\n", ""),
    ("layout kept across streams", "    m_thdPause->hasLayout = false;\n", ""),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--negative-control", action="store_true")
    args = parser.parse_args()
    source = SINK.read_text(encoding="utf-8")
    ok, output = run(source)
    if not ok:
        print(output)
        return 1
    print("prime-off pause: OK")
    if args.negative_control:
        for name, code, replacement in MUTANTS:
            if source.count(code) != 1:
                print(f"mutant {name!r}: code not found exactly once")
                return 1
            ok, _ = run(source.replace(code, replacement))
            if ok:
                print(f"mutant {name!r} was not rejected")
                return 1
        print(f"all {len(MUTANTS)} negative controls rejected")
    return 0


if __name__ == "__main__":
    sys.exit(main())
