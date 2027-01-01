#!/usr/bin/env python3
"""Exercise source speaker labels with host libavutil and optional p3i.Estuary XML.

Requires AVChannelLayout headers. Set CPLUS_INCLUDE_PATH to a compatible FFmpeg
source tree if the host only has the runtime library.
"""
import argparse
import ctypes.util
from pathlib import Path
import re
import subprocess
import tempfile
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1] / 'xbmc'
PLAYER = ROOT / 'cores/VideoPlayer'


def section(text, start, end):
    pos = text.index(start)
    return text[pos:text.index(end, pos)]


def harness():
    demux = (PLAYER / 'DVDDemuxers/DVDDemuxFFmpeg.cpp').read_text()
    player = (PLAYER / 'VideoPlayer.cpp').read_text()
    gui = (ROOT / 'guilib/guiinfo/VideoGUIInfo.cpp').read_text()
    assert re.search(r'"audiochannellayout",\s+VIDEOPLAYER_AUDIO_CHANNEL_LAYOUT\b',
                     (ROOT / 'GUIInfoManager.cpp').read_text())
    return r"""
#include <cassert>
#include <string>
#include "guilib/guiinfo/GUIInfoLabels.h"
extern "C" {
#include <libavutil/channel_layout.h>
}
struct Demux {
  int iChannels = 0;
  uint64_t iChannelLayout = 0;
  std::string m_channelLayoutName;
};
struct Info { int channels = 0; std::string channelLayout; };
std::string label(const Info& m_audioInfo, int id) {
  std::string value;
  auto get = [&]() {
    switch (id) {
@labels@
    }
    return false;
  };
  return get() ? value : "";
}
int main() {
  Info info;
  auto check = [&](AVChannelLayout ch_layout, uint64_t mask, const char* name) {
    struct Params { AVChannelLayout ch_layout; } params{ch_layout};
    struct Stream { Params* codecpar; } stream{&params};
    auto* pStream = &stream;
    Demux demux;
    auto* st = &demux;
@demux@
    assert(st->iChannelLayout == mask);
    Info s;
    auto* audio = st;
@select@
@publish@
    assert(label(info, VIDEOPLAYER_AUDIO_CHANNELS) == "6");
    assert(label(info, VIDEOPLAYER_AUDIO_CHANNEL_LAYOUT) == name);
  };
  check(AV_CHANNEL_LAYOUT_6POINT0, 0x707, "6.0");
  check(AV_CHANNEL_LAYOUT_5POINT1, 0x60f, "5.1(side)");
  check(AV_CHANNEL_LAYOUT_5POINT1_BACK, 0x3f, "5.1");
  check(AV_CHANNEL_LAYOUT_HEXAGONAL, 0x137, "hexagonal");
  check(AV_CHANNEL_LAYOUT_6POINT0_FRONT, 0x6c3, "6.0(front)");
  AVChannelLayout wide = AV_CHANNEL_LAYOUT_6POINT0;
  wide.u.mask = AV_CH_LAYOUT_SURROUND | AV_CH_BACK_CENTER | AV_CH_WIDE_LEFT | AV_CH_WIDE_RIGHT;
  char description[128];
  assert(av_channel_layout_describe(&wide, description, sizeof(description)) > 0);
  check(wide, wide.u.mask, description);
  AVChannelLayout unknown = AV_CHANNEL_LAYOUT_6POINT0;
  unknown.order = AV_CHANNEL_ORDER_UNSPEC;
  check(unknown, 0, "");
  unknown.order = AV_CHANNEL_ORDER_CUSTOM;
  check(unknown, 0, "");
  unknown.order = AV_CHANNEL_ORDER_NATIVE;
  unknown.u.mask = AV_CH_LAYOUT_STEREO;
  check(unknown, 0, "");
}
""".replace('@demux@', section(demux, 'const AVChannelLayout& layout = pStream->codecpar',
                               'st->iSampleRate =')).replace(
        '@select@', section(player, 's.channels = audio->iChannels;', 's.samplerate =')).replace(
        '@publish@', section(player, 'info.channels = s.channels;', 'info.samplerate =')).replace(
        '@labels@', section(gui, 'case VIDEOPLAYER_AUDIO_CHANNEL_LAYOUT:', 'case VIDEOPLAYER_AUDIO_BITRATE:'))


def check_skin(skin):
    variables = ET.parse(skin / 'xml/Variables.xml')

    def display(variable, layout):
        # Resolve the first matching six-channel rule with no object renderer.
        for item in variables.findall(f".//variable[@name='{variable}']/value"):
            condition = item.get('condition', '')
            channels = 'Integer.IsEqual(VideoPlayer.AudioChannels,6)'
            if condition in (channels, channels + ' | Integer.IsEqual(MusicPlayer.Channels,6)',
                              channels + f' + String.IsEqual(VideoPlayer.AudioChannelLayout,{layout})'):
                return item.text
        raise AssertionError(variable)

    for name, badge, speakers in [
            ('6.0', '6.0', 'FL, FR, FC, BC, SL, SR'),
            ('hexagonal', '6.0', 'FL, FR, FC, BL, BR, BC'),
            ('6.0(front)', '6.0', 'FL, FR, FLC, FRC, SL, SR'),
            ('5.1(side)', '5.1', 'FL, FR, FC, LFE, SL, SR'),
            ('5.1', '5.1', 'FL, FR, FC, LFE, BL, BR'),
            ('', '5.1', 'FL, FR, FC, LFE, SL, SR')]:
        assert display('AudioChannelsPlayVar', name) == badge, name
        assert display('AudioLayoutVar', name) == speakers, name
    rules = variables.findall(".//variable[@name='AudioLayoutVar']/value")
    assert 'omniphony.input' in rules[0].get('condition')
    assert 'audio.object.layout' in rules[1].get('condition')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--skin', type=Path, help='p3i.Estuary source directory')
    args = parser.parse_args()
    library = ctypes.util.find_library('avutil')
    if not library:
        raise RuntimeError('Host libavutil is required')
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'layout'
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT),
                        '-x', 'c++', '-', '-o', str(exe), '-l:' + library],
                       input=harness(), text=True, check=True)
        subprocess.run([exe], check=True)
        print('Source audio layout and numeric channel count passed')
    if args.skin:
        check_skin(args.skin)
        print('p3i.Estuary channel badge and speaker list passed')


if __name__ == '__main__':
    main()
