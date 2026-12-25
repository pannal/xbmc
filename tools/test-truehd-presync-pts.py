#!/usr/bin/env python3
"""Verify TrueHD passthrough timestamps when pre-sync AUs are discarded.

Compiles production CAEStreamParser, CPackerMAT and CDVDAudioCodecPassthrough
(AddData, GetData, Reset) and feeds synthetic CRC-valid TrueHD major sync and
parity-valid minor AUs across:
- clean start on AU 0 (major sync),
- mid-stream track switch (fresh codec seeing non-major-sync AUs first),
- mid-stream seek (Reset() on a synced codec seeing non-major-sync AUs first),
- split major sync header across two demux packets (timestamp preserved),
- tiny initial fragment (< 8 bytes) before header sync (timestamp preserved),
- leading garbage followed by a split major sync header in the same packet,
- corrupt-CRC major sync AU followed by a valid major sync AU,
- PackerMAT padding-overflow reset mid-stream while parser stays synced.
"""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
UTILS = ROOT / 'xbmc/cores/AudioEngine/Utils'
CODEC = ROOT / 'xbmc/cores/VideoPlayer/DVDCodecs/Audio/DVDAudioCodecPassthrough.cpp'
extract = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

HARNESS = r'''
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>
#include "utils/log.h"
#include "AEStreamInfo.h"
#include "PackerMAT.h"
#include "cores/VideoPlayer/DVDCodecs/Audio/FloatingAverage.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"

constexpr double LOCAL_NOPTS = -1.0;
constexpr double MAX_REASONABLE_PTS = 86400000000.0;
constexpr auto TRUEHD_BUF_SIZE = 61440;

inline bool IsValidPts(double pts)
{
  return (pts >= 0.0) && (pts <= MAX_REASONABLE_PTS);
}

struct Format
{
  AEDataFormat m_dataFormat = AE_FMT_INVALID;
  int m_sampleRate = 48000;
  int m_frameSize = 1;
  CAEStreamInfo m_streamInfo;
  CAEChannelInfo m_channelLayout;
};

struct DemuxPacket
{
  uint8_t* pData = nullptr;
  int iSize = 0;
  double pts = DVD_NOPTS_VALUE;
};

struct DVDAudioFrame
{
  uint8_t* data[1]{};
  int nb_frames = 0, framesOut = 0, planes = 0, bits_per_sample = 0;
  bool passthrough = false, hasDiscontinuity = false;
  double discontinuityCorrection = 0, duration = 0, pts = DVD_NOPTS_VALUE;
  Format format;
};

struct Flag { bool load() const { return false; } };
struct Cache { double pts = 0; void SetAudioPts(double v) { pts = v; } };

class CDVDAudioCodecPassthrough
{
public:
  CAEStreamParser m_parser;
  uint8_t* m_buffer = nullptr;
  unsigned int m_bufferSize = 0;
  unsigned int m_dataSize = 0;
  Format m_format;
  uint8_t* m_backlogBuffer = nullptr;
  unsigned int m_backlogBufferSize = 0;
  unsigned int m_backlogSize = 0;
  double m_currentPts = LOCAL_NOPTS;
  double m_nextPts = LOCAL_NOPTS;

  std::unique_ptr<CPackerMAT> m_packerMAT = std::make_unique<CPackerMAT>();
  std::vector<uint8_t> m_trueHDBuffer;
  unsigned int m_trueHDoffset = 0;
  unsigned int m_trueHDframes = 0;
  bool m_deviceIsRAW = false;

  std::vector<uint8_t> m_eac3Burst;
  unsigned int m_eac3Frames = 0;
  unsigned int m_eac3Repeat = 0;
  unsigned int m_eac3SyncLeft = 0;
  double m_eac3Pts = 0.0;

  bool m_lavStyleSyncEnabled = true;
  bool m_lavSeamlessBranchEnabled = true;
  double m_lastOutputPts = LOCAL_NOPTS;
  double m_truehd_ptsCache = LOCAL_NOPTS;
  bool m_truehd_ptsCacheValid = false;
  AudioSync::CFloatingAverage<double, 256> m_jitterTracker;
  double m_jitterThreshold = 100000.0;
  Flag m_defeatAC3DialNorm, m_defeatEAC3AtmosDialNorm, m_defeatTrueHDDialNorm, m_defeatDTSDialNorm;
  double m_internalClock = LOCAL_NOPTS;
  bool m_needsResync = true;
  Cache m_dataCacheCore;

  explicit CDVDAudioCodecPassthrough(bool lav)
    : m_lavStyleSyncEnabled(lav), m_lavSeamlessBranchEnabled(lav)
  {
    m_trueHDBuffer.resize(TRUEHD_BUF_SIZE);
    m_packerMAT->SetLavStyleEnabled(lav);
    m_parser.SetSyncFamily(CAEStreamParser::SyncFamily::TrueHD);
    m_currentPts = lav ? LOCAL_NOPTS : DVD_NOPTS_VALUE;
    m_nextPts = lav ? LOCAL_NOPTS : DVD_NOPTS_VALUE;
  }

  ~CDVDAudioCodecPassthrough()
  {
    delete[] m_buffer;
    free(m_backlogBuffer);
  }

  bool AddData(const DemuxPacket& packet);
  void GetData(DVDAudioFrame& frame);
  int GetData(uint8_t** dst);
  void Reset();
  unsigned int PackTrueHD();
  unsigned int PackEAC3() { return m_dataSize; }
};

@ADDDATA@
@GETDATA_FRAME@
@GETDATA_RAW@
@RESET@
@PACKTRUEHD@

using Bytes = std::vector<uint8_t>;

void check(bool cond, const char* msg)
{
  if (!cond)
  {
    std::cerr << "CHECK FAILED: " << msg << "\n";
    std::exit(1);
  }
}

void nearPts(double actual, double expected, double tol, const char* msg)
{
  if (!std::isfinite(actual) || std::abs(actual - expected) > tol)
  {
    std::cerr << "CHECK FAILED: " << msg << " expected=" << expected
              << " actual=" << actual << " diff_ms=" << (actual - expected) / 1000.0 << "\n";
    std::exit(1);
  }
}

void writeMajorCrc(Bytes& f)
{
  AVCRC table[1024];
  av_crc_init(table, 0, 16, 0x2d, sizeof(table));
  unsigned n = 28;
  uint16_t crc = av_crc(table, 0, f.data() + 4, n - 4);
  crc ^= (f[n + 1] << 8) | f[n];
  f[n + 2] = crc & 0xFF;
  f[n + 3] = crc >> 8;
}

Bytes makeMajorAU(uint16_t frameTime, uint16_t outputTiming, int ratebits, int size = 400)
{
  Bytes f(size, 0x11);
  std::fill(f.begin(), f.begin() + 40, 0);
  f[0] = (size / 2) >> 8;
  f[1] = (size / 2) & 0xFF;
  f[2] = frameTime >> 8;
  f[3] = frameTime & 0xFF;
  f[4] = 0xf8; f[5] = 0x72; f[6] = 0x6f; f[7] = 0xba;
  f[8] = static_cast<uint8_t>(ratebits << 4);
  f[11] = 0x0F; // 5.1 channel map
  f[20] = 0x10; // 1 substream
  writeMajorCrc(f);
  f[34] = 0xc0; // block_header_exists + restart_header_exists
  f[36] = outputTiming >> 8;
  f[37] = outputTiming & 0xFF;
  return f;
}

Bytes makeMinorAU(uint16_t frameTime, int size = 320)
{
  Bytes f(size, 0x22);
  f[0] = (size / 2) >> 8;
  f[1] = (size / 2) & 0xFF;
  f[2] = frameTime >> 8;
  f[3] = frameTime & 0xFF;
  f[4] = 0x00; // 1 substream, no extra word
  f[5] = 0x01;
  uint8_t parity = 0;
  for (int i = 0; i < 6; ++i)
    parity ^= f[i];
  f[0] |= static_cast<uint8_t>(((0x0F ^ ((parity >> 4) ^ (parity & 0x0F))) & 0x0F) << 4);
  return f;
}

double feedUntilFirstMat(CDVDAudioCodecPassthrough& c, int leadNonMajor, int ratebits,
                         double basePts, uint16_t startTime = 0, int splitBytes = 0,
                         int garbagePrefix = 0)
{
  const int scale = 1 << (ratebits & 7);
  const uint16_t frameSamples = static_cast<uint16_t>(40 * scale);
  const double auUs = 1000000.0 / 1200.0;
  uint16_t ft = startTime;
  uint16_t ot = static_cast<uint16_t>(ft + 1840 * scale);

  for (int i = 0; i < leadNonMajor + 48; ++i)
  {
    const bool isMajor = (i >= leadNonMajor) && ((i - leadNonMajor) % 16 == 0);
    Bytes au = isMajor ? makeMajorAU(ft, ot, ratebits) : makeMinorAU(ft);
    const double pts = basePts + i * auUs;
    if (splitBytes > 0 && i == leadNonMajor)
    {
      Bytes head(garbagePrefix, 0xAA);
      head.insert(head.end(), au.begin(), au.begin() + splitBytes);
      DemuxPacket p1{head.data(), static_cast<int>(head.size()), pts};
      DemuxPacket p2{au.data() + splitBytes, static_cast<int>(au.size()) - splitBytes, pts + auUs * 0.5};
      check(c.AddData(p1), "AddData split 1");
      DVDAudioFrame f1;
      c.GetData(f1);
      check(f1.nb_frames == 0, "split 1 emitted early");
      check(c.AddData(p2), "AddData split 2");
    }
    else
    {
      DemuxPacket p{au.data(), static_cast<int>(au.size()), pts};
      check(c.AddData(p), "AddData");
    }
    DVDAudioFrame frame;
    c.GetData(frame);
    if (frame.nb_frames > 0)
      return frame.pts;
    ft = static_cast<uint16_t>(ft + frameSamples);
    ot = static_cast<uint16_t>(ot + frameSamples);
  }
  check(false, "never emitted MAT frame");
  return -1.0;
}

int main()
{
  const double auUs = 1000000.0 / 1200.0;

  // 1. Fresh codec (clean start + mid-stream track switch) across rates and LAV on/off.
  for (bool lav : {false, true})
  for (int ratebits : {0, 1, 2}) // 48, 96, 192 kHz
  for (int lead : {0, 1, 7, 15, 63})
  {
    CDVDAudioCodecPassthrough c(lav);
    const double base = 10000000.0;
    const double got = feedUntilFirstMat(c, lead, ratebits, base);
    nearPts(got, base + lead * auUs, 1.0, "fresh codec mid-stream TrueHD PTS");
  }

  // 2. Mid-stream seek: Reset() on an already-synced codec followed by non-major-sync AUs.
  //    In LAV mode, Reset() resets PackerMAT so the first major sync at `lead` starts the MAT frame.
  //    In non-LAV mode, Reset() leaves PackerMAT to detect the frameTime jump via padding overflow,
  //    discarding `lead` through `lead + 15` and starting cleanly on the next major sync (`lead + 16`).
  for (bool lav : {false, true})
  for (int ratebits : {0, 1, 2})
  for (int lead : {0, 1, 7, 15, 63})
  {
    CDVDAudioCodecPassthrough c(lav);
    const double first = feedUntilFirstMat(c, 0, ratebits, 1000000.0);
    nearPts(first, 1000000.0, 1.0, "pre-seek initial PTS");
    c.Reset();
    const double seekBase = 50000000.0;
    const double got = feedUntilFirstMat(c, lead, ratebits, seekBase, 30000);
    const int expectedAu = lav ? lead : (lead + 16);
    nearPts(got, seekBase + expectedAu * auUs, 1.0, "post-Reset mid-stream TrueHD PTS");
  }

  // 3. Split major sync header (16 bytes) and leading garbage + split header (64 + 16 bytes)
  //    across two demux packets must keep packet 1's PTS.
  for (bool lav : {false, true})
  for (int lead : {0, 10})
  for (int garbage : {0, 64})
  {
    CDVDAudioCodecPassthrough c(lav);
    const double base = 20000000.0;
    const double got = feedUntilFirstMat(c, lead, 1, base, 0, 16, garbage);
    nearPts(got, base + lead * auUs, 1.0, "split major sync PTS");
  }

  // 4. Tiny initial fragment (4 bytes of a valid major sync AU at stream start):
  //    parser discarded zero bytes, so packet 0's PTS must be preserved.
  for (bool lav : {false, true})
  {
    CDVDAudioCodecPassthrough c(lav);
    const double base = 25000000.0;
    const double got = feedUntilFirstMat(c, 0, 0, base, 0, 4, 0);
    nearPts(got, base, 1.0, "tiny 4-byte initial fragment PTS");
  }

  // 5. Corrupt-CRC major sync AU followed by a valid major sync AU:
  //    the corrupt packet is discarded without sync, so the valid major sync supplies the PTS.
  for (bool lav : {false, true})
  {
    CDVDAudioCodecPassthrough c(lav);
    Bytes bad = makeMajorAU(0, 1840, 0);
    bad[30] ^= 0xFF; // break major sync CRC
    DemuxPacket pBad{bad.data(), static_cast<int>(bad.size()), 30000000.0};
    check(c.AddData(pBad), "AddData corrupt major");
    DVDAudioFrame fBad;
    c.GetData(fBad);
    check(fBad.nb_frames == 0, "corrupt major emitted frame");
    const double validBase = 30000000.0 + 5 * auUs;
    const double got = feedUntilFirstMat(c, 0, 0, validBase, 200);
    nearPts(got, validBase, 1.0, "post-corrupt-CRC major sync PTS");
  }

  // 6. PackerMAT padding-overflow reset mid-stream while parser stays synced:
  //    subsequent non-major-sync AUs are discarded by PackerMAT until the next
  //    major sync AU; the recovered MAT frame must use that major sync's PTS.
  for (bool lav : {false, true})
  {
    CDVDAudioCodecPassthrough c(lav);
    const int ratebits = 0;
    const uint16_t step = 40;
    uint16_t ft = 0, ot = 1840;
    for (int i = 0; i < 30; ++i)
    {
      Bytes au = (i % 16 == 0) ? makeMajorAU(ft, ot, ratebits) : makeMinorAU(ft);
      DemuxPacket p{au.data(), static_cast<int>(au.size()), 1000000.0 + i * auUs};
      c.AddData(p);
      DVDAudioFrame f;
      c.GetData(f);
      ft += step;
      ot += step;
    }
    check(c.m_parser.IsValid() && c.m_packerMAT->IsSynced(), "must be synced before jump");
    if (lav)
    {
      c.m_needsResync = true;
      c.m_internalClock = LOCAL_NOPTS;
    }
    // Huge frameTime jump triggers PackerMAT padding overflow while parser keeps sync.
    ft += 10000;
    ot += 10000;
    {
      Bytes jump = makeMinorAU(ft);
      DemuxPacket p{jump.data(), static_cast<int>(jump.size()), 90000000.0};
      c.AddData(p);
      DVDAudioFrame f;
      c.GetData(f);
      check(f.nb_frames == 0, "overflow packet emitted frame");
      check(c.m_parser.IsValid() && !c.m_packerMAT->IsSynced(), "PackerMAT must reset on overflow");
    }
    const double postBase = 90000000.0 + auUs;
    const int discarded = 12;
    double recoveredPts = -1.0;
    for (int i = 0; i < discarded + 48; ++i)
    {
      ft += step;
      ot += step;
      const bool isMajor = (i >= discarded) && ((i - discarded) % 16 == 0);
      Bytes au = isMajor ? makeMajorAU(ft, ot, ratebits) : makeMinorAU(ft);
      DemuxPacket p{au.data(), static_cast<int>(au.size()), postBase + i * auUs};
      c.AddData(p);
      DVDAudioFrame f;
      c.GetData(f);
      if (f.nb_frames > 0)
      {
        recoveredPts = f.pts;
        break;
      }
    }
    nearPts(recoveredPts, postBase + discarded * auUs, 1.0, "post-overflow major sync PTS");
  }

  std::cout << "PASS: TrueHD pre-sync PTS (fresh, post-Reset, split/fragmented/corrupt headers, PackerMAT overflow; LAV on/off; 48/96/192 kHz)\n";
  return 0;
}
'''


def build_and_run(root, work, info_h, info_cpp, codec_cpp, sanitize, expect_fail=False):
    work.mkdir()
    (work / 'AEStreamInfo.h').write_text(info_h)
    (work / 'AEStreamInfo.cpp').write_text(info_cpp)
    shutil.copyfile(UTILS / 'PackerMAT.h', work / 'PackerMAT.h')
    shutil.copyfile(UTILS / 'PackerMAT.cpp', work / 'PackerMAT.cpp')
    src = HARNESS
    for k, v in {
        '@ADDDATA@': extract(codec_cpp, 'bool CDVDAudioCodecPassthrough::AddData('),
        '@GETDATA_FRAME@': extract(codec_cpp, 'void CDVDAudioCodecPassthrough::GetData(DVDAudioFrame'),
        '@GETDATA_RAW@': extract(codec_cpp, 'int CDVDAudioCodecPassthrough::GetData(uint8_t'),
        '@RESET@': extract(codec_cpp, 'void CDVDAudioCodecPassthrough::Reset('),
        '@PACKTRUEHD@': extract(codec_cpp, 'unsigned int CDVDAudioCodecPassthrough::PackTrueHD('),
    }.items():
        src = src.replace(k, v)
    (work / 'main.cpp').write_text(src)
    cmd = [
        'g++', '-std=c++17', '-O1', '-g', '-Wall', '-Wextra', '-Wno-sign-compare',
        '-I' + str(work), '-I' + str(root), '-I' + str(UTILS), '-I' + str(ROOT / 'xbmc'),
        str(UTILS / 'AEChannelInfo.cpp'),
        str(work / 'AEStreamInfo.cpp'), str(work / 'PackerMAT.cpp'), str(work / 'main.cpp'),
        '-o', str(work / 'test')
    ]
    if sanitize:
        cmd[1:1] = ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']
    compiled = subprocess.run(cmd, capture_output=True, text=True)
    if compiled.returncode:
        raise RuntimeError(compiled.stderr)
    env = {**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:halt_on_error=1',
           'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}
    res = subprocess.run([str(work / 'test')], env=env, capture_output=True, text=True, timeout=30)
    if expect_fail:
        assert res.returncode != 0 and 'CHECK FAILED:' in res.stderr, (res.returncode, res.stdout, res.stderr)
        return res.stderr.strip().splitlines()[-1]
    if res.returncode:
        raise RuntimeError(res.stderr)
    print(res.stdout, end='')
    return res.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--negative-control', action='store_true')
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()

    info_h = (UTILS / 'AEStreamInfo.h').read_text()
    info_cpp = (UTILS / 'AEStreamInfo.cpp').read_text()
    codec_cpp = CODEC.read_text()

    with tempfile.TemporaryDirectory(prefix='truehd-presync-') as tmp:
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

        build_and_run(root, root / 'current', info_h, info_cpp, codec_cpp, args.sanitize)

        if args.negative_control:
            mutants = [
                ('drop-parser-presync-clear', info_h, info_cpp,
                 codec_cpp.replace('if (!m_backlogSize && m_parser.DiscardedPreSync())', 'if (false)', 1)),
                ('drop-synctruehd-hasSync-guard', info_h,
                 info_cpp.replace('if (m_hasSync)\n        m_needBytes = 8;', 'm_needBytes = 8;', 1),
                 codec_cpp),
                ('drop-packer-unsynced-clear', info_h, info_cpp,
                 codec_cpp.replace('if (!m_packerMAT->IsSynced())', 'if (false)', 1)),
                ('clear-even-when-pending-sync',
                 info_h.replace('m_preSyncDiscarded && !m_hasSync && m_needBytes == 0', '!m_hasSync', 1),
                 info_cpp, codec_cpp),
                ('clear-tiny-initial-fragment',
                 info_h.replace('m_preSyncDiscarded && !m_hasSync && m_needBytes == 0', '!m_hasSync && m_needBytes == 0', 1),
                 info_cpp, codec_cpp),
            ]
            for name, m_h, m_info, m_codec in mutants:
                assert (m_h, m_info, m_codec) != (info_h, info_cpp, codec_cpp), name
                msg = build_and_run(root, root / name, m_h, m_info, m_codec, args.sanitize, expect_fail=True)
                print(f'Rejected {name}: {msg}')


if __name__ == '__main__':
    main()
