#!/usr/bin/env python3
"""Host test: with receiver priming off, passthrough pauses use no priming code.

The format-matched pause silence (TrueHD access units, DTS-HD extension
substreams) and the DTS-HD MA low-bit detector that guards it come with the
startup prime option. This test compiles the sink's real InitPauseSilence,
TrackPausePacket and ResetStreamState against counting stubs and checks that:

* with the option off, no TrueHD tracker or detector exists, the detector's
  Feed() (an FFmpeg decode) is never called for DTS-HD MA packets, TrueHD
  packets are not tracked, and DTS-HD pause silence stays core-only, also
  after a new stream starts;
* with the option on, DTS-HD MA packets reach the detector, TrueHD packets are
  tracked and extension silence is used until the detector finds a data layer;
* OpenSink passes the option to InitPauseSilence and nothing else creates the
  tracker or detector.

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

struct CAEBitstreamPacker
{
  bool extension = true;
  int extensionCalls = 0;
  void SetDTSHDExtensionSilence(bool e)
  {
    extension = e;
    extensionCalls++;
  }
};

int g_feeds = 0, g_tracks = 0, g_detectors = 0, g_trackers = 0;
struct CAEDtsLsbDetector
{
  enum class Result { UNKNOWN, ABSENT, PRESENT };
  Result result = Result::UNKNOWN, next = Result::UNKNOWN;
  CAEDtsLsbDetector() { g_detectors++; }
  Result GetResult() const { return result; }
  Result Feed(const uint8_t*, unsigned int)
  {
    g_feeds++;
    return result = next;
  }
  double GetScore() const { return 0.5; }
  void Reset() { result = Result::UNKNOWN; }
};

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
  std::unique_ptr<CAEBitstreamPacker> m_packer = std::make_unique<CAEBitstreamPacker>();
  std::unique_ptr<TrueHDPause> m_thdPause;
  std::unique_ptr<CAEDtsLsbDetector> m_lsbDetector;
  void InitPauseSilence(bool formatMatched);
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
  {
    // Priming off: the state a sink opened with the option off is in, including after
    // an earlier sink with it on.
    CActiveAESink s;
    s.InitPauseSilence(true);
    g_feeds = g_tracks = g_detectors = g_trackers = 0;
    s.InitPauseSilence(false);
    Expect(!s.m_thdPause && !s.m_lsbDetector, "off: no tracker or detector");
    Expect(!s.m_packer->extension, "off: DTS-HD pause silence is core-only");
    Play(s, CAEStreamInfo::STREAM_TYPE_DTSHD_MA, 200);
    Expect(g_feeds == 0, "off: DTS-HD MA packets never reach Feed()");
    Play(s, CAEStreamInfo::STREAM_TYPE_TRUEHD, 200);
    Expect(g_tracks == 0, "off: TrueHD packets are not tracked");
    s.ResetStreamState();
    Expect(!s.m_packer->extension, "off: a new stream keeps core-only silence");
    Play(s, CAEStreamInfo::STREAM_TYPE_DTSHD_MA, 10);
    Expect(g_feeds == 0 && g_detectors == 0 && g_trackers == 0,
           "off: nothing is created or fed after a new stream");
  }
  {
    // Priming on
    CActiveAESink s;
    g_feeds = g_tracks = 0;
    s.InitPauseSilence(true);
    Expect(s.m_thdPause && s.m_lsbDetector, "on: tracker and detector exist");
    Expect(s.m_packer->extension, "on: extension silence");
    Play(s, CAEStreamInfo::STREAM_TYPE_DTSHD_MA, 3);
    Expect(g_feeds == 3, "on: DTS-HD MA packets reach Feed() until a verdict");
    s.m_lsbDetector->next = CAEDtsLsbDetector::Result::PRESENT;
    Play(s, CAEStreamInfo::STREAM_TYPE_DTSHD_MA, 3);
    Expect(g_feeds == 4, "on: Feed() stops after the verdict");
    Expect(!s.m_packer->extension, "on: a data layer switches to core-only silence");
    s.ResetStreamState();
    Expect(s.m_packer->extension, "on: a new stream restores extension silence");
    Play(s, CAEStreamInfo::STREAM_TYPE_TRUEHD, 2);
    Expect(g_tracks == 2 && !s.m_thdPause->active, "on: TrueHD packets are tracked");
    Play(s, CAEStreamInfo::STREAM_TYPE_AC3, 5);
    Expect(g_feeds == 4 && g_tracks == 2, "on: other formats are neither fed nor tracked");
  }
  std::printf("%s\n", failures ? "FAILED" : "OK");
  return failures ? 1 : 0;
}
"""


def structural(source):
    """OpenSink must pass the option, and only InitPauseSilence may create the helpers."""
    problems = []
    open_sink = block(source, "void CActiveAESink::OpenSink(")
    if not re.search(r"InitPauseSilence\([^;]*SETTING_COREELEC_AUDIO_STARTUP_PRIME\)", open_sink,
                     re.S):
        problems.append("OpenSink does not pass the startup prime option to InitPauseSilence")
    init = block(source, FUNCTIONS[0])
    for helper in ("TrueHDPause>(", "CAEDtsLsbDetector>("):
        if source.count(helper) != init.count(helper):
            problems.append(f"make_unique<{helper[:-2]}> outside InitPauseSilence")
    if "->Feed(" in source.replace(block(source, FUNCTIONS[1]), ""):
        problems.append("the detector is fed outside TrackPausePacket")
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
    ("helpers created with priming off", "  else\n  {\n    m_thdPause.reset();\n    m_lsbDetector.reset();\n  }",
     "  else\n  {\n    m_thdPause = std::make_unique<TrueHDPause>();\n    m_lsbDetector = std::make_unique<CAEDtsLsbDetector>();\n  }"),
    ("extension silence with priming off", "  m_packer->SetDTSHDExtensionSilence(formatMatched);",
     "  m_packer->SetDTSHDExtensionSilence(true);"),
    ("new stream re-enables extension silence",
     "m_packer->SetDTSHDExtensionSilence(m_lsbDetector != nullptr);",
     "m_packer->SetDTSHDExtensionSilence(true);"),
    ("OpenSink ignores the option",
     "InitPauseSilence(settings &&\n                       settings->GetBool(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME));",
     "InitPauseSilence(true);"),
    ("detector not re-checked after the verdict",
     "      m_lsbDetector->GetResult() == CAEDtsLsbDetector::Result::UNKNOWN)",
     "      true)"),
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
