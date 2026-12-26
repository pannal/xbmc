#!/usr/bin/env python3
"""Follow the type of DTS-HD frames across seeks with the production CAEStreamParser.

DTS-HD MA evens out its data rate, so for seconds at a time a frame need not begin its lossless
part with a sync word. Such a frame does not say what it is, or by chance says something else. Taken for plain DTS it is too large
for the bursts that DTS goes out in, and every one would be dropped. Frames are synthetic;
decoding is not involved.
"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
UTILS = ROOT / 'xbmc/cores/AudioEngine/Utils'

HARNESS = r'''
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>
#include "utils/log.h"
#include "libavutil/crc.h"
#include "AEStreamInfo.h"

using Bytes = std::vector<uint8_t>;

// A 512 sample core with an extension substream, 2092 bytes in all. DTS bursts hold 2048.
Bytes Frame(uint32_t subSync)
{
  Bytes f(2092, 0x11);
  f[0] = 0x7f; f[1] = 0xfe; f[2] = 0x80; f[3] = 0x01;
  f[4] = 0xfc; f[5] = 0x3c; f[6] = 0x3f; f[7] = 0xf2; f[8] = 0x75;
  constexpr unsigned int core = 1024, header = 16, size = 2092 - core;
  uint8_t* e = f.data() + core;
  e[0] = 0x64; e[1] = 0x58; e[2] = 0x20; e[3] = 0x25; e[4] = 0;
  e[5] = (header - 1) >> 3;
  e[6] = ((header - 1) & 7) << 5 | (size - 1) >> 11;
  e[7] = (size - 1) >> 3;
  e[8] = ((size - 1) & 7) << 5;
  for (int i = 0; i < 4; ++i)
    e[header + i] = subSync >> (24 - 8 * i);
  return f;
}

struct Stream
{
  CAEStreamParser parser;
  int frames = 0;
  unsigned int size = 0;
  void Feed(const Bytes& data)
  {
    uint8_t* out = nullptr;
    unsigned int outSize = 0;
    Bytes in = data;
    for (size_t at = 0; at < in.size();)
    {
      const int used = parser.AddData(in.data() + at, in.size() - at, &out, &outSize);
      if (outSize)
      {
        ++frames;
        size = outSize;
      }
      if (used <= 0)
        break;
      at += used;
    }
    delete[] out;
  }
};

int failures = 0;
void Check(Stream& s, CAEStreamInfo::DataType type, unsigned int size, const char* what)
{
  const auto got = s.parser.GetStreamInfo().m_type;
  if (s.frames < 3 || got != type || s.size != size)
  {
    std::cerr << "CHECK FAILED: " << what << ": " << s.frames << " frames, type " << got << ", " << s.size
              << " bytes\n";
    ++failures;
  }
}

int main()
{
  constexpr uint32_t XLL = 0x41a29547, HRA = 0x1d95f262, XCH = 0x5a5a5a5a, NONE = 0x5e6f7081;
  const auto MA = CAEStreamInfo::STREAM_TYPE_DTSHD_MA, HD = CAEStreamInfo::STREAM_TYPE_DTSHD,
             CORE = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
  const Bytes silent = Frame(NONE), rest(silent.begin() + 1000, silent.end());
  const auto play = [](Stream& s, const Bytes& frame) {
    s.frames = 0;
    for (int n = 0; n < 6; ++n)
      s.Feed(frame);
  };
  for (const bool known : {false, true}) // from the file, or only from the first sync word
  {
    Stream s;
    s.parser.SetDTSHDMA(known);
    if (known)
    {
      s.Feed(rest);
      play(s, silent);
      Check(s, MA, 2092, "start among frames without a sync word");
    }
    play(s, Frame(XLL));
    Check(s, MA, 2092, "from the start");
    for (const auto& frame : {silent, Frame(XCH)})
    {
      play(s, frame);
      Check(s, MA, 2092, "into frames without a sync word of their own");
      for (const bool partial : {false, true})
      {
        s.parser.Reset();
        if (partial)
          s.Feed(rest);
        play(s, frame);
        Check(s, MA, 2092, partial ? "seek into the middle of such a frame" : "seek to such a frame");
      }
    }
  }
  Stream hra;
  play(hra, Frame(HRA));
  Check(hra, HD, 2092, "high resolution audio");
  // Where the file does not tell either, the core always fits and can be heard.
  Stream fresh;
  fresh.Feed(rest);
  play(fresh, silent);
  Check(fresh, CORE, 1024, "start among such frames");
  play(fresh, Frame(XLL));
  Check(fresh, MA, 2092, "first sync word");
  // A core cut from its extension is not a plain DTS stream, not even for one frame
  for (const bool known : {false, true})
  {
    Stream s;
    s.parser.SetDTSHDMA(known);
    play(s, Frame(XLL));
    s.parser.Reset();
    s.frames = 0;
    Bytes cut(silent.begin(), silent.begin() + 1024);
    cut.insert(cut.end(), silent.begin() + 1500, silent.end()); // what a flush left of the extension
    s.Feed(cut);
    for (int n = 0; n < 6 && (!s.frames || s.parser.GetStreamInfo().m_type == MA); ++n)
      s.Feed(Frame(XLL));
    Check(s, MA, 2092, "core cut from its extension");
  }
  // Plain DTS is still found, from the start and from the middle of a frame
  Stream dts;
  const Bytes core(silent.begin(), silent.begin() + 1024);
  for (const bool partial : {false, true})
  {
    dts.parser.Reset();
    if (partial)
      dts.Feed(Bytes(core.begin() + 500, core.end()));
    play(dts, core);
    Check(dts, CAEStreamInfo::STREAM_TYPE_DTS_512, 1024, "plain DTS");
  }
  if (!failures)
    std::cout << "PASS: DTS-HD keeps its type across seeks\n";
  return failures ? 1 : 0;
}
'''


def run(root, name, info_cpp):
    work = root / name
    work.mkdir()
    (work / 'AEStreamInfo.cpp').write_text(info_cpp)
    (work / 'main.cpp').write_text(HARNESS)
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-O1', '-w', '-fsanitize=address,undefined',
                    '-I' + str(root), '-I' + str(UTILS), '-I' + str(ROOT / 'xbmc'),
                    str(UTILS / 'AEChannelInfo.cpp'), str(work / 'AEStreamInfo.cpp'),
                    str(work / 'main.cpp'), '-o', str(work / 'test')], check=True)
    return subprocess.run([str(work / 'test')], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'},
                          capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    info_cpp = (UTILS / 'AEStreamInfo.cpp').read_text()
    with tempfile.TemporaryDirectory(prefix='dts-type-') as tmp:
        root = Path(tmp)
        (root / 'utils').mkdir()
        (root / 'libavutil').mkdir()
        (root / 'utils/log.h').write_text(
            '#pragma once\n'
            '#include <cstring>\n'
            'constexpr int LOGDEBUG = 0, LOGINFO = 1, LOGERROR = 2;\n'
            'struct CLog { template<class... T> static void Log(int, const char*, const T&...) {} };\n'
        )
        (root / 'libavutil/crc.h').write_text(
            '#pragma once\n'
            '#include <cstddef>\n'
            '#include <cstdint>\n'
            'typedef uint32_t AVCRC;\n'
            'enum AVCRCId { AV_CRC_16_ANSI };\n'
            'static inline int av_crc_init(AVCRC* ctx, int le, int bits, uint32_t poly, int ctx_size) {\n'
            '  (void)le; (void)ctx_size;\n'
            '  for (uint32_t i = 0; i < 256; ++i) {\n'
            '    uint32_t c = i << (bits - 8);\n'
            '    for (int b = 0; b < 8; ++b)\n'
            '      c = (c & (1u << (bits - 1))) ? ((c << 1) ^ poly) : (c << 1);\n'
            '    ctx[i] = c & ((1u << bits) - 1);\n'
            '  }\n'
            '  return 0;\n'
            '}\n'
            'static inline const AVCRC* av_crc_get_table(AVCRCId) {\n'
            '  static AVCRC tbl[256];\n'
            '  static bool ready = false;\n'
            '  if (!ready) { av_crc_init(tbl, 0, 16, 0x8005, sizeof(tbl)); ready = true; }\n'
            '  return tbl;\n'
            '}\n'
            'static inline uint32_t av_crc(const AVCRC* ctx, uint32_t crc, const uint8_t* buf, size_t len) {\n'
            '  for (size_t i = 0; i < len; ++i)\n'
            '    crc = (ctx[((crc >> 8) ^ buf[i]) & 0xFF] ^ (crc << 8)) & 0xFFFF;\n'
            '  return crc;\n'
            '}\n'
        )
        (root / 'libavutil/common.h').write_text(
            '#define FFALIGN(x,a) (((x)+(a)-1)&~((a)-1))\n'
        )
        (root / 'libavutil/intreadwrite.h').write_text(
            '#define AV_RB16(p) (((unsigned)(p)[0]<<8)|(p)[1])\n'
            '#define AV_RB32(p) (((unsigned)AV_RB16(p)<<16)|AV_RB16((p)+2))\n'
        )


        result = run(root, 'current', info_cpp)
        print(result.stdout + result.stderr, end='')
        if result.returncode:
            raise SystemExit(result.returncode)
        if args.negative_controls:
            for name, change in {
                'type forgotten at a seek': ('DTS_SYNC_EXT_XLL || m_dtsHDMA)', 'DTS_SYNC_EXT_XLL)'),
                'cut core taken as DTS': ('else if (!m_hasSync && ext_sync != header)', 'else if (false)'),
                'type of the file not used': ('m_dtsHDMA = true;', ''),
                'unknown frame sent as plain DTS': (
                    '          dataType = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;\n      }', '          ;\n      }'),
            }.items():
                assert info_cpp.count(change[0]) == 1, name
                result = run(root, name.replace(' ', '-'), info_cpp.replace(*change))
                assert result.returncode, name
                print(f'rejected: {name}: {result.stderr.splitlines()[0]}')


if __name__ == '__main__':
    main()
