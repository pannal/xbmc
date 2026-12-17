#!/usr/bin/env python3
"""Exercise production early-cache reads and default replacement for Dolby."""

import pathlib
import subprocess
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "xbmc/cores/AudioEngine/Engines/ActiveAE/ActiveAESink.cpp").read_text()
writer = source[source.index("void PutU32"):source.index("void PruneEarly()")]
reader = source[source.index("bool ReadEarly("):source.index("} // namespace\n\nuint64_t ActiveAE::SetEarlyPrimeKey")]
loader = source[source.index("bool ActiveAE::LoadEarlyPrime("):
                source.index("CActiveAESink::EarlyCache CActiveAESink::GetEarlyCacheState")]

driver = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
constexpr int LOGWARNING = 1, AE_FMT_RAW = 1, AE_CH_MAX = 32;
constexpr uint64_t EARLY_CACHE_BYTES = 32ull << 20;
struct CLog { template<class... T> static void Log(int, const char*, T...) {} };
enum AEDataFormat { RAW = AE_FMT_RAW };
enum AEChannel { CHANNEL = 0 };
struct Channels {
  std::vector<AEChannel> v;
  unsigned int Count() const { return v.size(); }
  AEChannel operator[](unsigned int i) const { return v[i]; }
  void Reset() { v.clear(); }
  void operator+=(AEChannel c) { v.push_back(c); }
};
struct CAEStreamInfo {
  enum DataType { STREAM_TYPE_AC3 = 1, STREAM_TYPE_EAC3 = 2, STREAM_TYPE_DTS = 3 };
  DataType m_type = STREAM_TYPE_AC3;
  unsigned int m_sampleRate = 48000, m_bitDepth = 16, m_channels = 2;
  bool m_dataIsLE = false;
  unsigned int m_dtsPeriod = 0, m_repeat = 1, m_ac3FrameSize = 0, m_dtsSamplesPerFrame = 0;
  bool m_hasAtmos = false;
  unsigned int m_atmosChannels = 0;
};
struct AEAudioFormat {
  AEDataFormat m_dataFormat = RAW;
  unsigned int m_sampleRate = 48000, m_frames = 1, m_frameSize = 4;
  CAEStreamInfo m_streamInfo;
  Channels m_channelLayout;
};
struct EarlyPrimeData {
  AEAudioFormat format;
  std::vector<std::vector<uint8_t>> silence;
  std::string source, file;
};
struct AEStartupPrime { static bool IsPrimeType(CAEStreamInfo::DataType t) {
  return t == CAEStreamInfo::STREAM_TYPE_AC3 || t == CAEStreamInfo::STREAM_TYPE_EAC3 ||
         t == CAEStreamInfo::STREAM_TYPE_DTS;
}};
struct CAEBitstreamSilence {
  static bool Generate(const CAEStreamInfo& i, const uint8_t* in, unsigned int n,
                       std::vector<uint8_t>& out) {
    if (i.m_repeat != 1 || n != 1 || in[0] == 3) return false;
    assert(i.m_type == CAEStreamInfo::STREAM_TYPE_AC3 ||
           i.m_type == CAEStreamInfo::STREAM_TYPE_EAC3);
    out = {0};
    return true;
  }
};
std::string EarlyDir() { return "cache"; }
std::string EarlyFile(const std::string& n) { return EarlyDir() + "/" + n + ".bin"; }
std::string EarlyKeyName(const std::string& key) { return "item-" + key; }
namespace CSpecialProtocol {
  std::string TranslatePath(const char*) { return EarlyDir(); }
}
namespace ActiveAE {
  bool LoadEarlyPrime(const std::string&, const std::string&, EarlyPrimeData&);
}
""" + writer + reader + loader + r"""
int main() {
  AEAudioFormat ac3, eac3, dts;
  eac3.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
  dts.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTS;
  const std::vector<std::vector<uint8_t>> legacy{{7}, {7}}, shortFrame{{3}};
  EarlyPrimeData data;
  assert(WriteEarly(EarlyFile("item-a"), ac3, legacy));
  assert(ActiveAE::LoadEarlyPrime("a", "", data) && data.source == "cache");
  assert(data.silence == std::vector<std::vector<uint8_t>>({{0}, {0}}));
  // Reading is in-memory only, so repeat use of the legacy file is also safe.
  assert(ActiveAE::LoadEarlyPrime("a", "", data) && data.silence[0][0] == 0);
  assert(WriteEarly(EarlyFile("item-a"), eac3, shortFrame));
  assert(WriteEarly(EarlyFile("def-eac3"), eac3, legacy));
  assert(ActiveAE::LoadEarlyPrime("a", "def-eac3", data));
  assert(data.source == "default:def-eac3" && data.silence[0][0] == 0);
  assert(!ShouldWriteEarlyDefault(EarlyFile("def-eac3"), eac3));
  assert(WriteEarly(EarlyFile("def-eac3"), eac3, shortFrame));
  assert(!ActiveAE::LoadEarlyPrime("a", "def-eac3", data));
  assert(ShouldWriteEarlyDefault(EarlyFile("def-eac3"), eac3));
  assert(WriteEarly(EarlyFile("def-eac3"), eac3, legacy));
  assert(ActiveAE::LoadEarlyPrime("a", "def-eac3", data) && data.silence[0][0] == 0);
  assert(WriteEarly(EarlyFile("item-d"), dts, legacy));
  assert(ActiveAE::LoadEarlyPrime("d", "", data) && data.silence == legacy);
  assert(!ShouldWriteEarlyDefault(EarlyFile("item-d"), dts));
  assert(ShouldWriteEarlyDefault(EarlyFile("missing"), eac3));
}
"""

with tempfile.TemporaryDirectory(prefix="ae-dolby-cache-") as directory:
    path = pathlib.Path(directory)
    (path / "test.cpp").write_text(driver)
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    str(path / "test.cpp"), "-o", str(path / "test")], check=True)
    subprocess.run([str(path / "test")], cwd=path, check=True)
print("Dolby early-cache tests passed")
