#!/usr/bin/env python3
"""Host regression for source HDR labels when installing a decoder."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1] / 'xbmc'


def section(path, start, end):
    source = (ROOT / path).read_text()
    first = source.index(start)
    return source[first:source.index(end, first)]


def main():
    hdr = section('cores/VideoPlayer/Interface/StreamInfo.h', 'enum class StreamHdrType',
                  'struct StreamInfo')
    label = section('guilib/guiinfo/PlayerGUIInfo.cpp', 'std::string HdrTypeToString(',
                    'std::string DoViELTypeToString(')
    install = section('cores/VideoPlayer/VideoPlayerVideo.cpp', '  m_pVideoCodec = std::move(codec);',
                      '  m_mpeg2SourceRate =')
    picture = section('cores/VideoPlayer/VideoPlayerVideo.cpp',
                      '    if (m_picture.hasHdr10Plus', '    bool hasTimestamp =')
    test = r'''
#include <cassert>
#include <memory>
#include <string>
@HDR@
@LABEL@
using Hdr = StreamHdrType;
enum Codec { AV_CODEC_ID_AV1, AV_CODEC_ID_VP9, AV_CODEC_ID_HEVC, AV_CODEC_ID_H264, AV_CODEC_ID_PRORES, AV_CODEC_ID_VVC };
struct Hints { Codec codec; Hdr hdrType; };
struct Cache
{
  Hdr source = Hdr::HDR_TYPE_NONE;
  Hdr GetVideoSourceHdrType() const { return source; }
  void SetVideoSourceHdrType(Hdr type) { source = type; }
};
struct Player
{
  Cache m_dataCacheCore;
  std::unique_ptr<int> m_pVideoCodec;
  int m_hwDataLevel = 0;
  Hints m_hints{};
  void Install(Hints hint, std::unique_ptr<int> codec = std::make_unique<int>())
  {
@INSTALL@
  }
  void Frame(bool plus)
  {
    struct { bool hasHdr10Plus; } m_picture{plus};
@PICTURE@
  }
};
int main()
{
  Player player;
  auto& source = player.m_dataCacheCore.source;
  player.Install({AV_CODEC_ID_AV1, Hdr::HDR_TYPE_HDR10});
  player.Frame(false);
  assert(HdrTypeToString(source) == "HDR10");
  player.Frame(true);
  assert(HdrTypeToString(source) == "HDR10+");
  player.Frame(false);
  assert(source == Hdr::HDR_TYPE_HDR10PLUS);
  assert(player.m_hints.hdrType == Hdr::HDR_TYPE_HDR10);
  player.Install({AV_CODEC_ID_AV1, Hdr::HDR_TYPE_DOLBYVISION});
  player.Frame(true);
  assert(source == Hdr::HDR_TYPE_DOLBYVISION);
  player.Install({AV_CODEC_ID_AV1, Hdr::HDR_TYPE_HLG});
  assert(HdrTypeToString(source) == "HLG HDR");
  player.Install({AV_CODEC_ID_AV1, Hdr::HDR_TYPE_NONE});
  assert(HdrTypeToString(source) == "SDR");

  for (auto codec : {AV_CODEC_ID_H264, AV_CODEC_ID_PRORES, AV_CODEC_ID_VVC})
  {
    player.Install({codec, Hdr::HDR_TYPE_HLG});
    assert(source == Hdr::HDR_TYPE_HLG);
    player.Install({codec, Hdr::HDR_TYPE_HDR10}, nullptr);
    assert(source == Hdr::HDR_TYPE_HLG);
    player.Install({codec, Hdr::HDR_TYPE_HDR10});
    assert(source == Hdr::HDR_TYPE_HDR10);
    player.Install({codec, Hdr::HDR_TYPE_NONE});
    assert(source == Hdr::HDR_TYPE_NONE);
  }
  // A failed open must not publish the rejected stream's hints.
  player.Install({AV_CODEC_ID_AV1, Hdr::HDR_TYPE_HDR10}, nullptr);
  assert(source == Hdr::HDR_TYPE_NONE);

  // Other decoders can already have published a more specific source type.
  source = Hdr::HDR_TYPE_HDR10PLUS;
  player.Install({AV_CODEC_ID_HEVC, Hdr::HDR_TYPE_HDR10});
  assert(source == Hdr::HDR_TYPE_HDR10PLUS);
  source = Hdr::HDR_TYPE_HLG;
  player.Install({AV_CODEC_ID_VP9, Hdr::HDR_TYPE_NONE});
  assert(source == Hdr::HDR_TYPE_HLG);
}
'''
    test = test.replace('@HDR@', hdr).replace('@LABEL@', label).replace('@INSTALL@', install)
    test = test.replace('@PICTURE@', picture)
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'av1-source-hdr'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-x', 'c++', '-', '-o', exe], input=test, text=True, check=True)
        subprocess.run([exe], cwd=tmp, check=True)
    print('PASS: AV1 HDR10+, DV, HLG, SDR, AVC/ProRes/VVC, failed open and HEVC/VP9 preservation')


if __name__ == '__main__':
    main()
