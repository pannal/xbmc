#!/usr/bin/env python3
"""Host ASan/UBSan tests for VC-1 disc input, headers, rate scoping, and force_frameint."""

import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']


def extract_between(text, start_marker, end_marker):
    i = text.index(start_marker)
    j = text.index(end_marker, i)
    return text[i:j]


def vc1_unit(suffix, bits):
    """One EBDU from a bit string, with trailing bits and emulation prevention."""
    bits += '1'
    bits += '0' * (-len(bits) % 8)
    out, zeros = bytearray((0, 0, 1, suffix)), 0
    for i in range(0, len(bits), 8):
        value = int(bits[i:i + 8], 2)
        if zeros >= 2 and value <= 3:
            out.append(3)
            zeros = 0
        out.append(value)
        zeros = zeros + 1 if value == 0 else 0
    return bytes(out)


def vc1_sequence(height=1080, interlace=0, profile=3, chroma=1, postproc=0, pulldown=1, tfcntr=0,
                 finterp=0, buckets=1):
    bits = f'{profile:02b}011{chroma:02b}101' + '11111' + f'{postproc}'
    bits += f'{1920 // 2 - 1:012b}{height // 2 - 1:012b}{pulldown}{interlace}{tfcntr}{finterp}' + '10'
    bits += '1' + f'{1919:014b}{height - 1:014b}' + '1' + '1111' + '0' * 16
    bits += '10' + f'{1:08b}{2:04b}' + '1' + f'{1:08b}{1:08b}{1:08b}'
    bits += '1' + f'{buckets:05b}' + '0' * 8 + ('1' * 32) * buckets if buckets else '0'
    return vc1_unit(0x0F, bits)


def vc1_entry(panscan=0, extmv=1, dquant=1, vstransform=1, quantizer=3, buckets=1, height=None):
    bits = f'01{panscan}110{extmv}{dquant:02b}{vstransform}0{quantizer:02b}' + '00000000' * buckets
    bits += '0' if height is None else f'1{1920 // 2 - 1:012b}{height // 2 - 1:012b}'
    if extmv:
        bits += '0'  # EXTENDED_DMV
    return vc1_unit(0x0E, bits + '00')


def vc1_skip(tfcntr=None, rptfrm=0):
    return vc1_unit(0x0D, '1111' + ('' if tfcntr is None else f'{tfcntr:08b}') +
                    ('' if rptfrm is None else f'{rptfrm:02b}'))


def vc1_copy(rows=68, tfcntr=None, rptfrm=0, finterp=0, postproc=0, extmv=1, dquant=1,
             vstransform=1, quantizer=3):
    """The P picture expected for a skip, written from SMPTE 421M 7.1.1 field by field."""
    return vc1_unit(0x0D, ''.join((
        '0', '' if tfcntr is None else f'{tfcntr:08b}', '' if rptfrm is None else f'{rptfrm:02b}',
        '0', '0' * finterp, '00101', '0', '1' if quantizer == 1 else '', '00' * postproc,
        '0' * extmv, '1', '1' + '010' + '0' * rows, '00', '00', ('', '0', '000')[dquant],
        '100' * vstransform, '0', '0')))


def skip_tests():
    def array(name, data):
        return f'const std::vector<uint8_t> {name}{{{",".join(str(b) for b in data)}}};\n'

    out = array('seq', vc1_sequence()) + array('entry', vc1_entry())
    out += array('skipped', vc1_skip()) + array('copied', vc1_copy())
    out += array('entry720', vc1_entry(height=720)) + array('copied720', vc1_copy(rows=45))
    out += array('panscan', vc1_entry(panscan=1)) + array('dquant3', vc1_entry(dquant=3))
    out += array('interlaced', vc1_sequence(interlace=1)) + array('mainProfile', vc1_sequence(profile=1))
    out += array('chroma', vc1_sequence(chroma=2))
    out += 'struct Combination { std::vector<uint8_t> extradata, skip, copy; };\n'
    out += 'const std::vector<Combination> combinations{\n'
    braces = lambda data: '{' + ','.join(str(b) for b in data) + '}'
    for value in range(4 * 3 * 64):
        value, quantizer = divmod(value, 4)
        flags, dquant = divmod(value, 3)
        postproc, pulldown, has_tfcntr, finterp, extmv, vstransform = ((flags >> i) & 1 for i in range(6))
        height, buckets = ((480, 0), (1080, 1), (1080, 31), (816, 2))[(flags + dquant + quantizer) % 4]
        tfcntr = (flags * 37 + 1) % 256 if has_tfcntr else None
        rptfrm = flags % 4 if pulldown else None
        extradata = vc1_sequence(height, postproc=postproc, pulldown=pulldown, tfcntr=has_tfcntr,
                                 finterp=finterp, buckets=buckets)
        extradata += vc1_entry(extmv=extmv, dquant=dquant, vstransform=vstransform,
                               quantizer=quantizer, buckets=buckets)
        copy = vc1_copy((height + 15) // 16, tfcntr, rptfrm, finterp, postproc, extmv, dquant,
                        vstransform, quantizer)
        out += '{' + ','.join(map(braces, (extradata, vc1_skip(tfcntr, rptfrm), copy))) + '},\n'
    return out + '};\n' + SKIP_TESTS


SKIP_TESTS = r'''
using Bytes = std::vector<uint8_t>;
static Bytes operator+(Bytes a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); return a; }
static const Bytes intra{0, 0, 1, 0x0D, 0xC1, 0x40, 0x11, 0x22};
static const Bytes predicted{0, 0, 1, 0x0D, 0x0A, 0x40, 0x11, 0x22};
static const Bytes bidirectional{0, 0, 1, 0x0D, 0x82, 0x40, 0x11, 0x22};

struct SkipFeed
{
  CAMLCodec c;
  double t = 1000000.0;
  explicit SkipFeed(const Bytes& extradata, int codec = AV_CODEC_ID_VC1, bool repair = true)
  {
    c.m_hints.codec = codec;
    c.m_hints.extradata.buf = extradata;
    c.m_repairTimestamps = repair;
    c.am_private->video_rate = 4004;
    c.m_vc1Interlace =
        repair ? vc1_sequence_interlace(extradata.data(), extradata.size(), extradata.size()) : -1;
    c.RestartVc1Headers(c.m_hints);
    g_written_avpts.clear();
  }
  // Exact-size heap copy, so ASan sees any read past the packet.
  Bytes Feed(const Bytes& packet, bool ok = true, bool pts = true)
  {
    Bytes input(packet);
    input.shrink_to_fit();
    c.dll.writes.clear();
    assert(c.FeedAddData(input.data(), input.size(), t, pts ? t : DVD_NOPTS_VALUE) == ok);
    if (!ok)
      return {};
    t += 41708.0;
    assert(input == packet && c.dll.writes.size() == 1);
    return c.dll.writes[0];
  }
};

static void SkipTests()
{
  const Bytes headers = seq + entry;
  // The replacement is an ordinary picture: own timestamp, no skip slot, and a
  // failed write followed by a retry sends it once.
  for (bool pts : {true, false})
  {
    SkipFeed f(headers);
    f.c.m_hints.ptsinvalid = !pts;
    assert(f.Feed(intra) == intra);
    const double due = f.t;
    g_write_fail_once = 1;
    f.Feed(skipped, false, pts);
    assert(f.c.m_vc1InputIndex == 1 && f.c.m_vc1SkipSlots.empty());
    assert(f.Feed(skipped, true, pts) == copied);
    assert(f.c.m_vc1InputIndex == 2 && f.c.m_vc1SkipSlots.empty());
    assert(g_written_avpts.size() == 2);
    assert(g_written_avpts[1] == (pts ? static_cast<uint64_t>(due) : UINT64_0));
    // Consecutive skips, and skips as references between B pictures.
    for (int i = 0; i < 30; ++i)
    {
      assert(f.Feed(skipped, true, pts) == copied);
      if (i % 2)
        assert(f.Feed(bidirectional, true, pts) == bidirectional);
      if (i % 5 == 0)
        assert(f.Feed(predicted, true, pts) == predicted);
    }
    assert(f.c.m_vc1SkipSlots.empty());
  }
  for (const auto& combination : combinations)
  {
    SkipFeed f(combination.extradata);
    f.Feed(intra);
    assert(f.Feed(combination.skip) == combination.copy);
  }
  // Without a start code the packet stays without one; headers stay in front.
  {
    SkipFeed f(headers);
    f.Feed(intra);
    assert(f.Feed(Bytes(skipped.begin() + 4, skipped.end())) == Bytes(copied.begin() + 4, copied.end()));
    assert(f.Feed(entry + skipped) == entry + copied);
    // An in-band entry point changes the coded size until the next reset.
    assert(f.Feed(entry720 + intra) == entry720 + intra);
    assert(f.Feed(skipped) == copied720);
    f.c.RestartVc1Headers(f.c.m_hints);
    f.c.m_vc1SkipSlots.clear();
    // Nothing to copy before the first I picture: the packet goes in as it was.
    for (const auto& packet : {skipped, bidirectional, predicted, skipped})
      assert(f.Feed(packet) == packet);
    assert(f.c.m_vc1SkipSlots.size() == 2);
    f.Feed(intra);
    assert(f.Feed(skipped) == copied);
  }
  // An in-band header ends at the next start code, even when it is empty.
  for (const Bytes& cut : {Bytes{0, 0, 1, 0x0E}, Bytes{0, 0, 1, 0x0E, 0},
                           Bytes(seq.begin(), seq.begin() + 9) + entry})
  {
    SkipFeed f(headers);
    f.Feed(intra);
    const Bytes packet = cut + skipped;
    assert(f.Feed(packet) == packet);
    assert(!f.c.m_vc1Headers.entry);
    assert(f.Feed(skipped) == skipped);
    assert(f.Feed(headers + intra) == headers + intra);
    assert(f.Feed(skipped) == copied);
  }
  // The next prefix can straddle the header scan limit. Neither of its
  // leading zero bytes may supply the last fields of a short entry point.
  for (size_t padding : {1016, 1017})
  {
    SkipFeed f(headers);
    f.Feed(intra);
    f.Feed(Bytes(padding, 0x55) + Bytes{0, 0, 1, 0x0E, 0x40, 0} + skipped);
    assert(!f.c.m_vc1Headers.entry);
    assert(f.Feed(skipped) == skipped);
  }
  // A long user-data unit can hide a size change past the scan limit.
  for (size_t offset : {1021, 1024, 1028})
  {
    SkipFeed f(headers);
    f.Feed(intra);
    f.Feed(Bytes{0, 0, 1, 0x1F} + Bytes(offset - 4, 0x55) + entry720 + intra);
    assert(f.Feed(skipped) == skipped);
    f.Feed(seq + entry720 + intra);
    assert(f.Feed(skipped) == copied720);
  }
  // Large pictures, with or without a start code, keep the current headers.
  for (const Bytes& prefix : {intra, Bytes(intra.begin() + 4, intra.end())})
  {
    SkipFeed f(headers);
    f.Feed(intra);
    f.Feed(prefix + Bytes(2048, 0x55));
    assert(f.Feed(skipped) == copied);
  }
  // Headers only in the first packet.
  {
    SkipFeed f({});
    f.Feed(headers + intra);
    assert(f.Feed(skipped) == copied);
    // They do not outlive a reset either.
    f.c.RestartVc1Headers(f.c.m_hints);
    f.Feed(intra);
    assert(f.Feed(skipped) == skipped);
  }
  // Picture types are read with the first INTERLACE flag seen, the fields with
  // the latest. Both have to be progressive.
  for (const auto& [first, second] : {std::pair(seq, interlaced), std::pair(interlaced, seq)})
  {
    SkipFeed f(first + entry);
    const Bytes skip{0, 0, 1, 0x0D, static_cast<uint8_t>(first == seq ? 0xF2 : 0x79)};
    f.Feed(first == seq ? intra : Bytes{0, 0, 1, 0x0D, 0x60, 0x40, 0x11, 0x22});
    f.Feed(second + entry + (first == seq ? intra : Bytes{0, 0, 1, 0x0D, 0x60, 0x40, 0x11, 0x22}));
    assert(f.Feed(skip) == skip);
  }
  // Everything else keeps the old path byte for byte, slot included.
  auto untouched = [](SkipFeed&& f, size_t slots) {
    f.Feed(intra);
    assert(f.Feed(skipped) == skipped && f.c.m_vc1SkipSlots.size() == slots);
  };
  untouched(SkipFeed(seq + panscan), 1);
  untouched(SkipFeed(seq + dquant3), 1);
  untouched(SkipFeed(seq), 1);
  untouched(SkipFeed(entry), 0);
  untouched(SkipFeed(chroma + entry), 1);
  untouched(SkipFeed(mainProfile + entry), 0);
  untouched(SkipFeed(headers, AV_CODEC_ID_WMV3), 1);
  untouched(SkipFeed(headers, AV_CODEC_ID_VC1, false), 0);
  for (int codec : {AV_CODEC_ID_H264, AV_CODEC_ID_MPEG2VIDEO})
    untouched(SkipFeed(headers, codec, false), 0);
  {
    SkipFeed f(interlaced + entry);
    const Bytes progressive{0, 0, 1, 0x0D, 0x60, 0x40, 0x11, 0x22}, skip{0, 0, 1, 0x0D, 0x79};
    f.Feed(progressive);
    assert(f.Feed(skip) == skip && f.c.m_vc1SkipSlots.size() == 1);
  }
  // Truncated extradata never reads out of bounds. A cut entry point may only
  // be used once every field the picture depends on is there.
  for (size_t size = 0; size < headers.size(); ++size)
  {
    Bytes cut(headers.begin(), headers.begin() + size);
    cut.shrink_to_fit();
    SkipFeed f(cut);
    f.Feed(intra);
    const Bytes written = f.Feed(skipped);
    assert(written == skipped || written == copied);
    assert(size >= seq.size() + 4 || written == skipped);
  }
}
'''


def build_source():
    codec = (ROOT / 'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.cpp').read_text()

    codec_h = (ROOT / 'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.h').read_text()
    vc1_enum = extract_between(codec_h, 'struct AMLVc1Headers', 'class CAMLCodec')
    vc1_parse = extract_between(codec, 'static size_t vc1_find_ebdu', 'static int wvc1_write_header')
    write_hdr = function(codec, 'static int write_header(')
    wvc1_hdr = function(codec, 'static int wvc1_write_header(')
    vrate_fn = function(codec, 'unsigned int VideoRateFromHints(')
    note_vc1 = function(codec, 'void CAMLCodec::NoteVc1Input(')
    replace_skip = function(codec, 'void CAMLCodec::RestartVc1Headers(')
    replace_skip += function(codec, 'bool CAMLCodec::ReplaceVc1Skip(')
    restore_ff = function(codec, 'void CAMLCodec::RestoreVc1ForceFrameint(')

    # Extract the exact production rate-scoping + force_frameint + failure/close blocks
    open_full = function(codec, 'bool CAMLCodec::OpenDecoderInternal(')
    rate_block = open_full[open_full.index('  am_private->video_rate = VideoRateFromHints'):open_full.index('  // SD H.264')]
    ff_guard_block = open_full[open_full.index('  const bool isVc1 ='):open_full.index('  if (isVc1)')]
    close_full = function(codec, 'void CAMLCodec::CloseDecoderInternal(')
    close_restore_block = close_full[close_full.index('  RestoreVc1ForceFrameint();'):close_full.index('  am_packet_release(')]

    # Extract AddData() VC-1 classification + PTS suppression + NoteVc1Input
    add_full = function(codec, 'bool CAMLCodec::AddData(')
    add_vc1_classify = add_full[add_full.index('  if (m_repairTimestamps && m_vc1Interlace < 0)'):add_full.index('  int data_len, free_len;')]
    add_pts_block = add_full[add_full.index('    // handle pts'):add_full.index('    // handle dts')]
    add_note_block = add_full[add_full.index('  if (m_repairTimestamps && m_vc1Interlace >= 0)'):add_full.index('  if (timedFEL && !continuousFEL)')]

    # Extract write_codec_header VC-1 branch
    wch_full = function(codec, 'static int write_codec_header(')
    wch_vc1_branch = wch_full[wch_full.index('        } else if (CODEC_TAG_WMV3 == para->video_codec_tag)'):wch_full.index('        } else if (VFORMAT_MJPEG')]

    return f"""
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#define DVD_TIME_BASE 1000000.0
#define DVD_NOPTS_VALUE (-1.0)
#define UNIT_FREQ 96000
#define UINT64_0 (0x8000000000000000ULL)
#define AVERROR(e) (-(e))

#define AV_CODEC_ID_H264 27
#define AV_CODEC_ID_MPEG2VIDEO 2
#define AV_CODEC_ID_VC1 70
#define AV_CODEC_ID_WMV3 71
#define CODEC_TAG_WMV3 0x33564D57
#define CODEC_TAG_WVC1 0x31435657
#define CODEC_TAG_VC_1 0x312D4356
#define CODEC_TAG_WMVA 0x41564D57
#define CODEC_INTERLACED 0x01

#define VFORMAT_VC1 5
#define VIDEO_DEC_FORMAT_WVC1 10
#define STATE_HASPTS 2
#define AML_SC2 1
#define PLAYER_SUCCESS 0
#define PLAYER_FAILED -1
#define PLAYER_EMPTY_P -2
#define PLAYER_WR_FAILED -3
#define LOGDEBUG 0
#define LOGINFO 1
#define LOGERROR 2
static int g_errors = 0;
#define LOGVIDEO 0

namespace CLog {{
template <typename... Args>
void Log(int level, const char*, Args&&...) {{ if (level == LOGERROR) ++g_errors; }}
template <typename... Args>
void Log(int, int, const char*, Args&&...) {{}}
}}

static std::map<std::string, int> g_sysfs_int;
static bool g_fail_read = false;
static std::optional<int> g_fail_write;
static std::vector<int> g_writes;
static bool g_force_frameint_exists = true;
static bool g_vc1_repair_setting = true;

struct CSysfsPath {{
  std::string path;
  explicit CSysfsPath(std::string p) : path(std::move(p)) {{}}
  CSysfsPath(std::string p, int v) : path(std::move(p)) {{ Set(v); }}
  CSysfsPath(std::string p, const char*) : path(std::move(p)) {{}}
  bool Exists() const {{
    return path.find("force_frameint") != std::string::npos && g_force_frameint_exists;
  }}
  template <typename T>
  std::optional<T> Get() const {{
    if (g_fail_read) return std::nullopt;
    auto it = g_sysfs_int.find(path);
    return it == g_sysfs_int.end() ? std::optional<T>{{}} : std::optional<T>{{it->second}};
  }}
  void Set(int v) const {{
    g_writes.push_back(v);
    if (g_fail_write == v)
      throw std::runtime_error("sysfs write failed");
    g_sysfs_int[path] = v;
  }}
}};

struct CSettings {{
  static constexpr const char* SETTING_COREELEC_AMLOGIC_VC1_REPAIR_TIMESTAMPS = "vc1";
  bool GetBool(const char*) const {{ return g_vc1_repair_setting; }}
}};
struct CServiceBroker {{
  static CServiceBroker* GetSettingsComponent() {{ static CServiceBroker b; return &b; }}
  static CSettings* GetSettings() {{ static CSettings s; return &s; }}
}};

static int aml_get_cpufamily_id() {{ return AML_SC2; }}

struct FFmpegExtraData {{
  std::vector<uint8_t> buf;
  size_t GetSize() const {{ return buf.size(); }}
  const uint8_t* GetData() const {{ return buf.empty() ? nullptr : buf.data(); }}
}};

struct CDVDStreamInfo {{
  int codec = AV_CODEC_ID_VC1;
  uint32_t codec_tag = CODEC_TAG_WVC1;
  int fpsrate = 24000, fpsscale = 1001;
  bool interlaced = false;
  bool ptsinvalid = false;
  int codecOptions = 0;
  FFmpegExtraData extradata;
}};

struct hdr_buf_t {{
  uint8_t* data = nullptr;
  int size = 0;
  size_t cap = 0;
  ~hdr_buf_t() {{ free(data); }}
}};

struct codec_para_t {{
  int has_video = 1;
}};

struct am_packet_t {{
  codec_para_t* codec = nullptr;
  hdr_buf_t* hdr = nullptr;
  const uint8_t* data = nullptr;
  int data_size = 0;
  uint64_t avpts = UINT64_0;
  uint64_t avdts = UINT64_0;
  int newflag = 0;
}};

constexpr int RW_WAIT_TIME = 5000;
static int g_waits = 0;
static void usleep(int us) {{ assert(us == RW_WAIT_TIME); ++g_waits; }}

struct DllLibAmCodec {{
  std::vector<std::vector<uint8_t>> writes;
  int busy = 0; // refuse this many writes first
  int limit = 0; // take at most this many bytes a write
  int tries = 0;
  int codec_write(codec_para_t*, uint8_t* d, int sz) {{
    ++tries;
    if (busy > 0) {{
      --busy;
      errno = EAGAIN;
      return -1;
    }}
    if (limit)
      sz = std::min(sz, limit);
    writes.emplace_back(d, d + sz);
    return sz;
  }}
}};

struct am_private_t {{
  DllLibAmCodec* m_dll = nullptr;
  codec_para_t vcodec{{}};
  am_packet_t am_pkt{{}};
  hdr_buf_t hdr_buf{{}};
  int video_format = 0;
  int video_codec_type = 0;
  uint32_t video_codec_tag = 0;
  std::atomic<unsigned int> video_rate{{0}};
  FFmpegExtraData extradata;
}};

static bool reserve_codec_header(hdr_buf_t* hdr, size_t size) {{
  if (size > hdr->cap) {{
    uint8_t* p = static_cast<uint8_t*>(realloc(hdr->data, size));
    if (!p) return false;
    hdr->data = p;
    hdr->cap = size;
  }}
  return true;
}}

static std::vector<std::string> g_header_calls;
static std::vector<uint64_t> g_written_avpts;
static int g_write_fail_once = 0;

static void dumpfile_write(am_private_t*, uint8_t*, int) {{}}
static int write_av_packet(am_private_t* para, am_packet_t* pkt) {{
  if (g_write_fail_once > 0) {{
    --g_write_fail_once;
    return PLAYER_WR_FAILED;
  }}
  if (pkt->newflag && pkt->data && pkt->data_size > 0) {{
    para->m_dll->writes.emplace_back(pkt->data, pkt->data + pkt->data_size);
    g_written_avpts.push_back(pkt->avpts);
  }} else if (pkt->hdr && pkt->hdr->size > 0) {{
    para->m_dll->writes.emplace_back(pkt->hdr->data, pkt->hdr->data + pkt->hdr->size);
  }}
  pkt->newflag = 0;
  return PLAYER_SUCCESS;
}}

{vc1_enum}
{vc1_parse}
{write_hdr}

static int wmv3_write_header(am_private_t* para, am_packet_t* pkt) {{
  g_header_calls.push_back("wmv3_write_header");
  return write_av_packet(para, pkt);
}}

{wvc1_hdr.replace('CLog::Log(LOGDEBUG, "wvc1_write_header");', 'CLog::Log(LOGDEBUG, "wvc1_write_header"); g_header_calls.push_back("wvc1_write_header");')}

static int write_codec_header_vc1(am_private_t* para, am_packet_t* pkt) {{
  int ret = PLAYER_SUCCESS;
  if (false) {{
{wch_vc1_branch}
  }}
  return ret;
}}
{vrate_fn}

class CAMLCodec {{
public:
  am_private_t* am_private = nullptr;
  DllLibAmCodec dll;
  CDVDStreamInfo m_hints;
  bool m_repairTimestamps = false;
  bool m_vc1RestoreForceFrameint = false;
  int m_vc1PrevForceFrameint = 0;
  int m_vc1Interlace = -1;
  bool m_vc1HasPts = false, m_vc1DtsOnly = false;
  uint32_t m_state = 0;
  unsigned m_vc1DtsOutputs = 0;
  uint64_t m_vc1PendingAnchor = UINT64_MAX;
  double m_repairFrameDuration = 0.0;
  double m_vc1DtsRemainder = 0.0;
  struct Vc1SkipSlot {{ uint64_t pts; uint64_t index; bool reordered; uint64_t inputTime = 0; }};
  std::mutex m_vc1SkipMutex;
  std::deque<Vc1SkipSlot> m_vc1SkipSlots;
  uint64_t m_vc1InputIndex = 0;
  uint64_t m_vc1LastReorderIndex = UINT64_MAX;
  AMLVc1Headers m_vc1Headers;
  bool m_vc1HaveReference = false;
  std::vector<uint8_t> m_vc1CopyPicture;

  CAMLCodec() {{
    am_private = new am_private_t();
    am_private->m_dll = &dll;
  }}
  ~CAMLCodec() {{ delete am_private; }}

  void RestoreVc1ForceFrameint() noexcept;
  void NoteVc1Input(int picture, double dts, double pts);
  void RestartVc1Headers(const CDVDStreamInfo& hints);
  bool ReplaceVc1Skip(const uint8_t* data, size_t size);

  bool RunOpen(const CDVDStreamInfo& hints, int failStep = 0) {{
    m_hints = hints;
    am_private->video_format = (hints.codec == AV_CODEC_ID_VC1 || hints.codec == AV_CODEC_ID_WMV3) ? VFORMAT_VC1 : 0;
{rate_block}
{ff_guard_block}
    if (failStep != 0)
      return false;
    forceFrameintGuard.armed = false;
    return true;
  }}

  void RunClose() {{
{close_restore_block}
  }}

  bool FeedAddData(uint8_t* pData, size_t iSize, double dts, double pts) {{
{add_vc1_classify}
    am_private->am_pkt.data = pData;
    am_private->am_pkt.data_size = static_cast<int>(iSize);
    am_private->am_pkt.newflag = 1;
    am_private->am_pkt.avpts = UINT64_0;
    am_private->am_pkt.avdts = static_cast<uint64_t>(dts);
{add_pts_block}
    if (write_av_packet(am_private, &am_private->am_pkt) != PLAYER_SUCCESS)
      return false;
{add_note_block}
  return true;
  }}
}};

{restore_ff}
{note_vc1}
{replace_skip}
{skip_tests()}

int main() {{
  SkipTests();

  // 1. AddData() skip-frame PTS suppression + single-slot recording + retry safety
  {{
    CAMLCodec c;
    c.m_repairTimestamps = true;
    c.m_vc1Interlace = 0;
    g_written_avpts.clear();

    uint8_t coded[] = {{0x00, 0x00, 0x01, 0x0D, 0x7A, 0x00, 0x11, 0x22}};
    uint8_t skip[]  = {{0x00, 0x00, 0x01, 0x0D, 0xF2}};
    assert(c.FeedAddData(coded, sizeof(coded), 1000000.0, 1000000.0));
    g_write_fail_once = 1;
    assert(!c.FeedAddData(skip, sizeof(skip), 1041708.0, 1041708.0));
    assert(c.m_vc1SkipSlots.empty());
    assert(c.FeedAddData(skip, sizeof(skip), 1041708.0, 1041708.0));
    assert(c.m_vc1SkipSlots.size() == 1);
    assert(c.FeedAddData(coded, sizeof(coded), 1083416.0, 1083416.0));
    assert(g_written_avpts.size() == 3);
    assert(g_written_avpts[0] == 1000000ULL);
    assert(g_written_avpts[1] == UINT64_0);
    assert(g_written_avpts[2] == 1083416ULL);
  }}

  // Read-ahead can queue 354 skipped pictures before the first is due.
  // Check both retention and the hard bound, including duplicate packets.
  auto checkQueue = [](int codec, int interlace, bool hasPts, unsigned limit) {{
    CAMLCodec c;
    c.m_hints.codec = codec;
    c.am_private->video_rate = 4004;
    c.m_vc1Interlace = interlace;
    c.m_vc1HasPts = hasPts;
    const auto skip = static_cast<int>(Vc1Picture::SKIPPED);
    for (unsigned i = 0; i < 1100; ++i) {{
      const double t = 23314956.0 + i * 83416.0;
      c.NoteVc1Input(skip, t, hasPts ? t : DVD_NOPTS_VALUE);
      c.NoteVc1Input(skip, t, hasPts ? t : DVD_NOPTS_VALUE);
      assert(c.m_vc1SkipSlots.size() == std::min(i + 1, limit));
      if (i == 353 && limit > 353)
        assert(c.m_vc1SkipSlots.front().pts == 23314956);
    }}
    assert(c.m_vc1SkipSlots.front().pts == 23314956ULL + (1100 - limit) * 83416ULL);
  }};
  checkQueue(AV_CODEC_ID_VC1, 0, true, 1024);
  checkQueue(AV_CODEC_ID_VC1, 1, true, 256);
  checkQueue(AV_CODEC_ID_VC1, 0, false, 1024);
  checkQueue(AV_CODEC_ID_VC1, 1, false, 256);
  checkQueue(AV_CODEC_ID_WMV3, 0, false, 256);
  checkQueue(AV_CODEC_ID_H264, 0, false, 256);
  checkQueue(AV_CODEC_ID_WMV3, 0, true, 256);
  checkQueue(AV_CODEC_ID_H264, 0, true, 256);

  // A skip can fall on the next input key. Keep both, even on resubmission.
  auto anchor = [](unsigned outputs, unsigned distance, int error, bool eligible) {{
    CAMLCodec c;
    c.m_hints.codec = AV_CODEC_ID_VC1;
    c.am_private->video_rate = 3840;
    c.m_vc1Interlace = 0;
    c.m_vc1DtsOnly = true;
    c.m_vc1DtsOutputs = outputs;
    const int skip = static_cast<int>(Vc1Picture::SKIPPED);
    c.NoteVc1Input(skip, 1000000, DVD_NOPTS_VALUE);
    for (unsigned i = 1; i < distance; ++i)
      c.NoteVc1Input(static_cast<int>(Vc1Picture::B), 1000000 + i * 40000, DVD_NOPTS_VALUE);
    const double next = 1000000.0 + distance * 40000 + error;
    c.NoteVc1Input(skip, next, DVD_NOPTS_VALUE);
    c.NoteVc1Input(skip, next, DVD_NOPTS_VALUE);
    assert(c.m_vc1SkipSlots.size() == 2);
    assert(c.m_vc1SkipSlots.front().pts == (eligible ? next : 1000000.0));
    assert(c.m_vc1SkipSlots.back().pts == next);
  }};
  anchor(31, 2, 0, false);
  anchor(32, 1, 0, true);
  anchor(32, 2, 0, true);
  anchor(32, 4, 0, true);
  anchor(32, 5, 0, false);
  for (int sign : {{-1, 1}}) {{
    anchor(32, 2, sign * 9999, true);
    anchor(32, 2, sign * 10000, false);
  }}

  // 2. Raw Annex-B 00 00 01 0F vs ASF-prefixed headers + Annex-E EBDUs
  {{
    am_private_t para;
    DllLibAmCodec dll;
    para.m_dll = &dll;
    para.video_format = VFORMAT_VC1;
    para.video_codec_type = VIDEO_DEC_FORMAT_WVC1;
    para.video_codec_tag = CODEC_TAG_WVC1;
    am_packet_t pkt{{}};
    pkt.hdr = &para.hdr_buf;

    para.extradata.buf = {{0x00, 0x00, 0x01, 0x0F, 0xC3, 0x1A, 0x2B}};
    g_header_calls.clear();
    dll.writes.clear();
    assert(write_codec_header_vc1(&para, &pkt) == PLAYER_SUCCESS);
    assert(g_header_calls.size() == 1 && g_header_calls[0] == "wvc1_write_header");
    assert(dll.writes.size() == 1 && dll.writes[0] == para.extradata.buf);

    para.extradata.buf = {{0x41, 0x00, 0x00, 0x01, 0x0F, 0xDB}};
    dll.writes.clear();
    assert(wvc1_write_header(&para, &pkt) == PLAYER_SUCCESS);
    assert(dll.writes.size() == 1 && dll.writes[0].size() == 5 && dll.writes[0][0] == 0x00);

    const uint8_t ebdus[] = {{0x0C, 0x0D, 0x0E, 0x0F, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F}};
    reserve_codec_header(pkt.hdr, 4);
    pkt.hdr->size = 4;
    for (uint8_t eb : ebdus) {{
      uint8_t frame[] = {{0x00, 0x00, 0x01, eb, 0x55}};
      pkt.data = frame;
      pkt.data_size = sizeof(frame);
      dll.writes.clear();
      assert(write_header(&para, &pkt) == PLAYER_SUCCESS);
      assert(dll.writes.empty());
    }}
    uint8_t rawFrame[] = {{0xAA, 0xBB, 0xCC, 0xDD}};
    pkt.data = rawFrame;
    pkt.data_size = sizeof(rawFrame);
    dll.writes.clear();
    assert(write_header(&para, &pkt) == PLAYER_SUCCESS);
    assert(dll.writes.size() == 1);

    // A busy driver needs a pause between tries, or it cannot free a buffer.
    // The header still goes out whole and once.
    const std::vector<uint8_t> header(pkt.hdr->data, pkt.hdr->data + pkt.hdr->size);
    for (int limit : {{0, 1, 3}})
      for (int busy : {{0, 1, 100}}) {{
        dll.writes.clear();
        dll.limit = limit;
        dll.busy = busy;
        g_waits = 0;
        assert(write_header(&para, &pkt) == PLAYER_SUCCESS);
        assert(g_waits == busy);
        std::vector<uint8_t> written;
        for (const auto& w : dll.writes)
          written.insert(written.end(), w.begin(), w.end());
        assert(written == header);
      }}
    // A driver that never recovers is reported instead of waited for for ever.
    dll.writes.clear();
    dll.limit = 0;
    dll.busy = 1000;
    dll.tries = g_waits = 0;
    assert(write_header(&para, &pkt) == PLAYER_WR_FAILED);
    assert(dll.writes.empty() && dll.tries == 101 && g_waits == 100);
    dll.busy = 0;
  }}

  // 3. force_frameint restored on normal close AND failed open
  {{
    g_force_frameint_exists = true;
    g_vc1_repair_setting = true;
    CDVDStreamInfo vc1i;
    vc1i.codec = AV_CODEC_ID_VC1;
    vc1i.codecOptions = CODEC_INTERLACED;
    vc1i.fpsrate = 60000;
    vc1i.fpsscale = 1001;

    g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] = 2;
    CAMLCodec c1;
    assert(c1.RunOpen(vc1i, 0));
    assert(g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] == 1);
    c1.RunClose();
    assert(g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] == 2);

    g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] = 0;
    CAMLCodec c2;
    assert(!c2.RunOpen(vc1i, 1));
    assert(g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] == 0);

    g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] = 2;
    CAMLCodec c3;
    assert(!c3.RunOpen(vc1i, 2));
    assert(g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] == 2);

    const char* path = "/sys/module/amvdec_vc1/parameters/force_frameint";
    for (int failStep : {{1, 0}}) {{
      g_sysfs_int[path] = 0;
      g_writes.clear();
      g_errors = 0;
      g_fail_write = 0;
      CAMLCodec codec;
      assert(codec.RunOpen(vc1i, failStep) == (failStep == 0));
      if (!failStep)
        codec.RunClose();
      assert((g_writes == std::vector<int>{{1, 0}}));
      assert(g_errors == 1 && !codec.m_vc1RestoreForceFrameint);
      assert(g_sysfs_int[path] == 1);
      g_fail_write.reset();
    }}

    // An unreadable parameter is not equivalent to an original value of zero.
    g_sysfs_int[path] = 2;
    g_writes.clear();
    g_fail_read = true;
    CAMLCodec unreadable;
    assert(unreadable.RunOpen(vc1i));
    assert(!unreadable.m_repairTimestamps && !unreadable.m_vc1RestoreForceFrameint);
    unreadable.RunClose();
    assert(g_writes.empty() && g_sysfs_int[path] == 2);
    g_fail_read = false;

    g_fail_write = 1;
    g_errors = 0;
    CAMLCodec unwritable;
    assert(unwritable.RunOpen(vc1i));
    assert(!unwritable.m_repairTimestamps && !unwritable.m_vc1RestoreForceFrameint);
    unwritable.RunClose();
    assert((g_writes == std::vector<int>{{1, 2}}));
    assert(g_errors == 1 && g_sysfs_int[path] == 2);
    g_fail_write.reset();
  }}

  // 4. CODEC_INTERLACED video_rate halving scoped strictly to VC-1/WMV3
  {{
    g_sysfs_int["/sys/module/amvdec_vc1/parameters/force_frameint"] = 0;
    CDVDStreamInfo vc1;
    vc1.codec = AV_CODEC_ID_VC1;
    vc1.codecOptions = CODEC_INTERLACED;
    vc1.fpsrate = 50;
    vc1.fpsscale = 1;
    CAMLCodec cv;
    assert(cv.RunOpen(vc1, 0));
    assert(cv.am_private->video_rate.load() == 3840);
    cv.RunClose();

    CDVDStreamInfo h264;
    h264.codec = AV_CODEC_ID_H264;
    h264.codecOptions = CODEC_INTERLACED;
    h264.fpsrate = 60000;
    h264.fpsscale = 1001;
    CAMLCodec ch;
    assert(ch.RunOpen(h264, 0));
    assert(ch.am_private->video_rate.load() == 1602);
    ch.RunClose();

    CDVDStreamInfo mpeg2;
    mpeg2.codec = AV_CODEC_ID_MPEG2VIDEO;
    mpeg2.codecOptions = CODEC_INTERLACED;
    mpeg2.fpsrate = 50;
    mpeg2.fpsscale = 1;
    CAMLCodec cm;
    assert(cm.RunOpen(mpeg2, 0));
    assert(cm.am_private->video_rate.load() == 1920);
    cm.RunClose();
  }}

  std::cout << "PASS: VC-1 disc AddData skip-PTS and replacement, Annex-B/E headers, force_frameint close/fail restore, and rate scoping\\n";
  return 0;
}}
"""


def main():
    src = build_source()
    with tempfile.TemporaryDirectory(prefix='vc1-disc-input-') as tmp:
        cpp = Path(tmp) / 'test.cpp'
        exe = Path(tmp) / 'test'
        cpp.write_text(src)
        cmd = [
            os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra',
            '-Wno-unused-parameter', '-Wno-unused-variable', '-Wno-unused-function',
            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
            str(cpp), '-o', str(exe),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
