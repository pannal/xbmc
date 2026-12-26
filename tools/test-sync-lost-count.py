#!/usr/bin/env python3
"""Count the sync losses of DTS and AC-3 streams with the production CAEStreamParser.

A loss makes the player skip ahead by itself to get audio and video back together, so only
damage in the middle of a stream may count. After a seek the first packet can be the rest of a
frame that the seek landed in, as in Blu-ray streams, and nothing is lost there. Frames are
synthetic; decoding is not involved.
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

Bytes Dts()
{
  Bytes f(1024, 0x11); // 512 samples, 48 kHz
  f[0] = 0x7f; f[1] = 0xfe; f[2] = 0x80; f[3] = 0x01;
  f[4] = 0xfc; f[5] = 0x3c; f[6] = 0x3f; f[7] = 0xf2; f[8] = 0x75;
  return f;
}

Bytes Ac3()
{
  Bytes f(1792, 0); // 48 kHz, 448 kbit/s
  f[0] = 0x0b; f[1] = 0x77; f[4] = 0x1e; f[5] = 0x40; f[6] = 0xe1;
  for (int crc = 0; crc < 65536; ++crc)
  {
    f[1790] = crc >> 8; f[1791] = crc & 0xff;
    if (av_crc(av_crc_get_table(AV_CRC_16_ANSI), 0, f.data() + 2, f.size() - 2) == 0)
      return f;
  }
  std::abort();
}

struct Stream
{
  CAEStreamParser parser;
  int frames = 0;
  void Feed(const Bytes& data)
  {
    uint8_t* out = nullptr;
    unsigned int outSize = 0;
    Bytes in = data;
    for (size_t at = 0; at < in.size();)
    {
      const int used = parser.AddData(in.data() + at, in.size() - at, &out, &outSize);
      if (outSize)
        ++frames;
      if (used <= 0)
        break;
      at += used;
    }
    delete[] out;
  }
};

int failures = 0;
void Check(bool ok, const char* format, const char* what, unsigned int count)
{
  if (!ok)
  {
    std::cerr << "CHECK FAILED: " << format << ", " << what << ": " << count << '\n';
    ++failures;
  }
}

void Run(const Bytes& frame, const char* format)
{
  Stream s;
  const Bytes rest(frame.begin() + frame.size() / 2, frame.end()), damage(frame.size(), 0x33);
  const auto play = [&](int n) { while (n--) s.Feed(frame); };
  play(10);
  Check(s.frames >= 8 && s.parser.GetSyncLostCount() == 0, format, "clean stream", s.parser.GetSyncLostCount());
  for (int seek = 0; seek < 3; ++seek)
  {
    s.parser.Reset();
    s.frames = 0;
    s.Feed(rest);
    play(10);
    Check(s.frames >= 8, format, "frames after a seek", s.frames);
    Check(s.parser.GetSyncLostCount() == 0, format, "rest of a frame after a seek", s.parser.GetSyncLostCount());
  }
  for (unsigned int n = 1; n <= 3; ++n)
  {
    s.frames = 0;
    for (int packet = 0; packet < 3; ++packet)
      s.Feed(damage);
    play(10);
    Check(s.frames >= 7, format, "frames after damage", s.frames);
    Check(s.parser.GetSyncLostCount() == n, format, "damage in the stream", s.parser.GetSyncLostCount());
  }
}

int main()
{
  Run(Dts(), "DTS");
  Run(Ac3(), "AC-3");
  if (!failures)
    std::cout << "PASS: sync losses count in a stream, not after a seek\n";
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
    with tempfile.TemporaryDirectory(prefix='sync-lost-') as tmp:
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
            guarded = '  if (m_hasSync)\n    m_syncLostCount++;\n'
            assert info_cpp.count(guarded) == 2
            for name, change in {'counted after a seek': '  m_syncLostCount++;\n', 'never counted': ''}.items():
                result = run(root, name.replace(' ', '-'), info_cpp.replace(guarded, change))
                assert result.returncode, name
                print(f'rejected: {name}: {result.stderr.splitlines()[0]}')


if __name__ == '__main__':
    main()
