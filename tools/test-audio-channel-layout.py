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
    audio = (PLAYER / 'VideoPlayerAudio.cpp').read_text()
    # With every frame and not only at the start, because ActiveAE empties the label in between.
    frame = section(audio, 'int framesOutput = m_audioSink.AddPackets(audioframe);', '\n}')
    assert 'SetAudioChannels(' in frame.split('if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)')[0]
    util = (ROOT / 'cores/AudioEngine/Utils/AEUtil.cpp').read_text()
    names = (ROOT / 'utils/StreamUtils.cpp').read_text()
    probe = (PLAYER / 'DVDFileInfo.cpp').read_text()
    gui = (ROOT / 'guilib/guiinfo/VideoGUIInfo.cpp').read_text()
    manager = (ROOT / 'GUIInfoManager.cpp').read_text()
    assert re.search(r'"audiolayout",\s+VIDEOPLAYER_AUDIO_LAYOUT\b', manager)
    assert re.search(r'"audiolayout",\s+LISTITEM_AUDIO_LAYOUT\b', manager)
    return r"""
#include <algorithm>
#include <cassert>
#include <string>
#include "cores/AudioEngine/Utils/AEChannelInfo.h"
#include "guilib/guiinfo/GUIInfoLabels.h"
extern "C" {
#include <libavutil/channel_layout.h>
}
struct CAEUtil { static CAEChannelInfo GetAEChannelLayout(uint64_t layout); };
@util@
struct StreamUtils { static std::string GetAudioLayoutName(uint64_t channelMask); };
@names@
@list@
// Player.Process(AudioChannels) for a file with this mask and a frame with these channels.
std::string speakers(bool passthrough, uint64_t mask, const CAEChannelInfo& channels) {
  struct { uint64_t channellayout; } m_streaminfo{mask};
  struct {
    std::string text;
    void SetAudioChannels(const std::string& value) { text = value; }
  } m_processInfo;
  struct {
    bool passthrough;
    struct { CAEChannelInfo m_channelLayout; } format;
  } audioframe{passthrough, {channels}};
@speakers@
  return m_processInfo.text;
}
struct Demux {
  int iChannels = 0;
  uint64_t iChannelLayout = 0;
  std::string m_channelLayoutName; // for the codec description, not for the label
};
struct Info { int channels = 0; std::string channelLayout; };
// What the scanner stores in the library.
struct Detail { int m_iChannels = -1; std::string m_strLayout; };
Detail stored(Demux* stream) {
  using CDemuxStreamAudio = Demux;
  Detail detail;
  auto* p = &detail;
@probe@
  return detail;
}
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
    assert(label(info, VIDEOPLAYER_AUDIO_CHANNELS) == std::to_string(ch_layout.nb_channels));
    assert(label(info, VIDEOPLAYER_AUDIO_LAYOUT) == name);
    assert(stored(st).m_iChannels == ch_layout.nb_channels && stored(st).m_strLayout == name);
  };
  check(AV_CHANNEL_LAYOUT_STEREO, 0x3, "2.0");
  check(AV_CHANNEL_LAYOUT_SURROUND, 0x7, "3.0");
  check(AV_CHANNEL_LAYOUT_2POINT1, 0xb, "2.1");
  check(AV_CHANNEL_LAYOUT_3POINT1, 0xf, "3.1");
  check(AV_CHANNEL_LAYOUT_4POINT0, 0x107, "4.0");
  check(AV_CHANNEL_LAYOUT_QUAD, 0x33, "4.0");
  check(AV_CHANNEL_LAYOUT_4POINT1, 0x10f, "4.1");
  check(AV_CHANNEL_LAYOUT_6POINT0, 0x707, "6.0");
  check(AV_CHANNEL_LAYOUT_5POINT1, 0x60f, "5.1");
  check(AV_CHANNEL_LAYOUT_5POINT1_BACK, 0x3f, "5.1");
  check(AV_CHANNEL_LAYOUT_HEXAGONAL, 0x137, "6.0");
  check(AV_CHANNEL_LAYOUT_6POINT0_FRONT, 0x6c3, "6.0");
  check(AV_CHANNEL_LAYOUT_7POINT0, 0x637, "7.0");
  check(AV_CHANNEL_LAYOUT_7POINT1, 0x63f, "7.1");
  AVChannelLayout eight = AV_CHANNEL_LAYOUT_7POINT1;
  eight.u.mask = AV_CH_LAYOUT_5POINT1 | AV_CH_TOP_SIDE_LEFT | AV_CH_TOP_SIDE_RIGHT;
  check(eight, eight.u.mask, "5.1.2");
#ifdef AV_CH_TOP_SURROUND_LEFT
  eight.u.mask = AV_CH_LAYOUT_5POINT1 | AV_CH_TOP_SURROUND_LEFT | AV_CH_TOP_SURROUND_RIGHT;
  check(eight, eight.u.mask, "5.1.2");
#endif
#ifdef AV_CH_SIDE_SURROUND_LEFT
  eight.u.mask = AV_CH_LAYOUT_5POINT1 | AV_CH_SIDE_SURROUND_LEFT | AV_CH_SIDE_SURROUND_RIGHT;
  check(eight, eight.u.mask, "7.1");
#endif
  AVChannelLayout wide = AV_CHANNEL_LAYOUT_6POINT0;
  wide.u.mask = AV_CH_LAYOUT_SURROUND | AV_CH_BACK_CENTER | AV_CH_WIDE_LEFT | AV_CH_WIDE_RIGHT;
  check(wide, wide.u.mask, "6.0");
  AVChannelLayout unknown = AV_CHANNEL_LAYOUT_6POINT0;
  unknown.order = AV_CHANNEL_ORDER_UNSPEC;
  check(unknown, 0, "");
  unknown.order = AV_CHANNEL_ORDER_CUSTOM;
  check(unknown, 0, "");
  unknown.order = AV_CHANNEL_ORDER_NATIVE;
  unknown.u.mask = AV_CH_LAYOUT_STEREO;
  check(unknown, 0, "");

  CAEChannelInfo raw;
  raw += AE_CH_RAW;
  raw += AE_CH_RAW;
  assert(speakers(true, AV_CH_LAYOUT_6POINT0, raw) == "FL, FR, FC, BC, SL, SR");
  assert(speakers(true, AV_CH_LAYOUT_5POINT1, raw) == "FL, FR, FC, LFE, SL, SR");
  assert(speakers(true, AV_CH_LAYOUT_5POINT1_BACK, raw) == "FL, FR, FC, LFE, BL, BR");
  assert(speakers(true, AV_CH_LAYOUT_QUAD, raw) == "FL, FR, BL, BR");
  assert(speakers(true, 0, raw) == "RAW, RAW");
  // The names of decoded sound, and FFmpeg's for the speakers that routing leaves out.
  assert(speakers(true, AV_CH_LAYOUT_6POINT0_FRONT, raw) == "FL, FR, FLOC, FROC, SL, SR");
  assert(speakers(true, wide.u.mask, raw) == "FL, FR, FC, BC, WL, WR");
  assert(speakers(true, AV_CH_LAYOUT_5POINT1 | AV_CH_TOP_SIDE_LEFT | AV_CH_TOP_SIDE_RIGHT, raw) ==
         "FL, FR, FC, LFE, SL, SR, TSL, TSR");
  assert(speakers(true, AV_CH_LAYOUT_5POINT1 | AV_CH_LOW_FREQUENCY_2, raw) ==
         "FL, FR, FC, LFE, SL, SR, LFE2");
  // No layout has fewer speakers in the list than in its number of channels.
  void* next = nullptr;
  while (const AVChannelLayout* layout = av_channel_layout_standard(&next)) {
    const std::string list = speakers(true, layout->u.mask, raw);
    assert(std::count(list.begin(), list.end(), ',') + 1 == layout->nb_channels);
  }
  // A decoder that renders to other speakers than the file's has the last word.
  assert(speakers(false, AV_CH_LAYOUT_5POINT1, AE_CH_LAYOUT_2_0) == "FL, FR");
}
""".replace('@demux@', section(demux, 'const AVChannelLayout& layout = pStream->codecpar',
                               'st->iSampleRate =')).replace(
        '@select@', section(player, 's.channels = audio->iChannels;', 's.samplerate =')).replace(
        '@publish@', section(player, 'info.channels = s.channels;', 'info.samplerate =')).replace(
        '@labels@', section(gui, 'case VIDEOPLAYER_AUDIO_LAYOUT:', 'case VIDEOPLAYER_AUDIO_BITRATE:')).replace(
        '@probe@', section(probe, 'p->m_iChannels = static_cast<CDemuxStreamAudio*>(stream)',
                           'p->m_strLanguage = stream->language;')).replace(
        '@names@', section(names, 'constexpr uint64_t CHANNEL_MASK_LFE', '\n/*') +
        section(names, 'std::string StreamUtils::GetAudioLayoutName(uint64_t channelMask)', '\n}') + '\n}').replace(
        '@util@', section(util, 'CAEChannelInfo CAEUtil::GetAEChannelLayout(uint64_t layout)', '\n}') + '\n}').replace(
        '@list@', section(audio, 'std::string DescribeSpeakers(uint64_t channelMask)', '\n}') + '\n}').replace(
        '@speakers@', section(audio, 'if (audioframe.passthrough && m_streaminfo.channellayout)', '\n\n'))


def check_skin(skin):
    variables = ET.parse(skin / 'xml/Variables.xml')

    def holds(condition, labels):
        name, _, args = condition.lower().partition('(')
        if name.startswith('!'):
            return not holds(condition[1:], labels)
        if name == 'string.isempty':
            return not labels.get(args[:-1])
        if not args:
            return name in labels
        label, text = args[:-1].rsplit(',', 1)
        value = labels.get(label, '').lower()
        return {'string.contains': text in value, 'integer.isequal': text == value}[name]

    def show(variable, labels):
        # The first value that applies. These variables have no brackets in their conditions.
        for item in variables.findall(f".//variable[@name='{variable}']/value"):
            if any(all(holds(part, labels) for part in either.split(' + '))
                   for either in item.get('condition').split(' | ')):
                return re.sub(r'\$INFO\[(.+)\]', lambda info: labels[info[1].lower()], item.text)
        return ''

    for layout, speakers in [
            ('2.0', 'FL, FR'), ('2.1', 'FL, FR, LFE'), ('3.0', 'FL, FR, FC'), ('3.0', 'FL, FR, BC'),
            ('3.1', 'FL, FR, FC, LFE'), ('4.0', 'FL, FR, FC, BC'), ('4.0', 'FL, FR, BL, BR'),
            ('4.1', 'FL, FR, FC, LFE, BC'), ('5.0', 'FL, FR, FC, SL, SR'),
            ('5.1', 'FL, FR, FC, LFE, SL, SR'), ('5.1', 'FL, FR, FC, LFE, BL, BR'),
            ('6.0', 'FL, FR, FC, BC, SL, SR'), ('6.0', 'FL, FR, FC, BL, BR, BC'),
            ('6.0', 'FL, FR, FLOC, FROC, SL, SR'), ('6.1', 'FL, FR, FC, LFE, BC, SL, SR'),
            ('7.0', 'FL, FR, FC, BL, BR, SL, SR'), ('7.1', 'FL, FR, FC, LFE, BL, BR, SL, SR'),
            ('5.1.2', 'FL, FR, FC, LFE, SL, SR, TFL, TFR')]:
        channels = str(speakers.count(',') + 1)
        file = {'player.hasvideo': '1', 'videoplayer.audiochannels': channels,
                'videoplayer.audiolayout': layout, 'player.process(audiochannels)': speakers}
        assert show('AudioChannelsPlayVar', file) == layout, speakers
        assert show('AudioChannelsVar', {'listitem.audiochannels': channels,
                                         'listitem.audiolayout': layout}) == layout, speakers
        assert show('AudioLayoutVar', file) == speakers, speakers

    # By the number of channels: a file that names no speakers, an older Kodi, the moment before the
    # sound starts, and music, where the speakers can still be those of the last film.
    for channels, (badge, speakers) in enumerate([
            ('1.0', 'Mono'), ('2.0', 'FL, FR'), ('2.1', 'FL, FR, LFE'), ('4.0', 'FL, FR, BL, BR'),
            ('5.0', 'FL, FR, FC, SL, SR'), ('5.1', 'FL, FR, FC, LFE, SL, SR'),
            ('6.1', 'FL, FR, FC, LFE, BC, SL, SR'), ('7.1', 'FL, FR, FC, LFE, BL, BR, SL, SR')], 1):
        for other in [{'player.hasvideo': '1', 'player.process(audiochannels)': ', '.join(['RAW'] * channels)},
                      {'player.hasvideo': '1', 'player.process(audiochannels)': 'unknown'},
                      {'musicplayer.channels': str(channels), 'player.process(audiochannels)': 'FL, FR, BC'}]:
            labels = {'videoplayer.audiochannels': str(channels), **other}
            assert show('AudioChannelsPlayVar', labels) == badge, labels
            assert show('AudioLayoutVar', labels) == speakers, labels
        assert show('AudioChannelsVar', {'listitem.audiochannels': str(channels)}) == badge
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
                        '-x', 'c++', '-', str(ROOT / 'cores/AudioEngine/Utils/AEChannelInfo.cpp'),
                        '-o', str(exe), '-l:' + library],
                       input=harness(), text=True, check=True)
        subprocess.run([exe], check=True)
        print('Source audio layout, numeric channel count and speaker list passed')
    if args.skin:
        check_skin(args.skin)
        print('p3i.Estuary media flags, channel badge and speaker list passed')


if __name__ == '__main__':
    main()
