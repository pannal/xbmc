/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ActiveAESink.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "ActiveAE.h"
#include "cores/AudioEngine/AEResampleFactory.h"
#include "cores/AudioEngine/Utils/AEBitstreamPacker.h"
#include "cores/AudioEngine/Utils/AEBitstreamSilence.h"
#include "cores/AudioEngine/Utils/AEStartupPrime.h"
#include "cores/AudioEngine/Utils/AEStreamInfo.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/AudioEngine/Utils/PackerMAT.h"
#include "ServiceBroker.h"
#include "filesystem/SpecialProtocol.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/EndianSwap.h"
#include "utils/MemUtils.h"
#include "utils/log.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <new> // for std::bad_alloc
#include <sstream>
#include <string_view>

using namespace AE;
using namespace ActiveAE;
using namespace std::chrono_literals;

CActiveAESink::CActiveAESink(CEvent* inMsgEvent)
  : CThread("AESink"),
    m_controlPort("SinkControlPort", inMsgEvent, &m_outMsgEvent),
    m_dataPort("SinkDataPort", inMsgEvent, &m_outMsgEvent),
    m_sink(nullptr),
    m_packer(nullptr)
{
  m_inMsgEvent = inMsgEvent;
  m_stats = nullptr;
  m_volume = 0.0;
  m_streamNoise = true;
}

// Silent TrueHD carried across a pause. The content's MAT frames are walked to follow the
// input_timing of its last access unit, so the silence continues that timeline.
struct CActiveAESink::TrueHDPause
{
  void Track(const uint8_t* frame, unsigned int size);
  void Untrack()
  {
    synced = valid = false;
    hdrHave = 0;
    left = 0;
  }
  //! The last content frame ended inside an access unit; its rest is in the next frame.
  bool MidUnit() const { return left > 0 || hdrHave > 0; }
  bool splitLogged{false};

  bool synced{false};
  bool valid{false};
  uint8_t hdr[4]{};
  unsigned int hdrHave{0};
  size_t left{0};
  uint16_t last{0};
  //! The content's layout, from its latest major sync, for silence with more than 5.1
  AEStartupPrime::TrueHDLayout layout;
  bool hasLayout{false};

  bool active{false};
  size_t next{0};
  uint16_t timing{0};
  CPackerMAT mat;
};

CActiveAESink::~CActiveAESink()
{
  if (m_earlySaver.joinable())
    m_earlySaver.join();
}

void CActiveAESink::Start()
{
  if (!IsRunning())
  {
    Create();
    SetPriority(ThreadPriority::ABOVE_NORMAL);
  }
}

void CActiveAESink::Dispose()
{
  m_bStop = true;
  m_outMsgEvent.Set();
  StopThread();
  m_controlPort.Purge();
  m_dataPort.Purge();
  if (m_earlySaver.joinable())
    m_earlySaver.join();

  if (m_sink)
  {
    m_sink->Drain();
    m_sink->Deinitialize();
    m_sink.reset();
  }

  m_sampleOfSilence.pkt.reset();

  m_packer.reset();

  CAESinkFactory::Cleanup();
}

AEDeviceType CActiveAESink::GetDeviceType(const std::string &device)
{
  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    for (AEDeviceInfoList::iterator itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& info = *itt2;
      if (info.m_deviceName == dev.name)
        return info.m_deviceType;
    }
  }
  return AE_DEVTYPE_PCM;
}

bool CActiveAESink::HasPassthroughDevice()
{
  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    for (AEDeviceInfoList::iterator itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& info = *itt2;
      if (info.m_deviceType != AE_DEVTYPE_PCM && !info.m_streamTypes.empty())
        return true;
    }
  }
  return false;
}

bool CActiveAESink::SupportsFormat(const std::string &device, AEAudioFormat &format)
{
  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (dev.driver == itt->m_sinkName)
    {
      for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
      {
        CAEDeviceInfo& info = *itt2;
        if (info.m_deviceName == dev.name)
        {
          bool isRaw = format.m_dataFormat == AE_FMT_RAW;
          bool formatExists = false;

          // PCM sample rate
          unsigned int samplerate = format.m_sampleRate;

          if (isRaw && info.m_wantsIECPassthrough)
          {
            switch (format.m_streamInfo.m_type)
            {
              case CAEStreamInfo::STREAM_TYPE_EAC3:
                samplerate = 192000;
                break;

              case CAEStreamInfo::STREAM_TYPE_TRUEHD:
                if (format.m_streamInfo.m_sampleRate == 48000 || format.m_streamInfo.m_sampleRate == 96000 || format.m_streamInfo.m_sampleRate == 192000)
                  samplerate = 192000;
                else
                  samplerate = 176400;
                break;

              case CAEStreamInfo::STREAM_TYPE_DTSHD:
              case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
                samplerate = 192000;
                break;

              default:
                break;
            }
            AEDataTypeList::iterator iit3;
            iit3 = find(info.m_streamTypes.begin(), info.m_streamTypes.end(), format.m_streamInfo.m_type);
            formatExists = (iit3 != info.m_streamTypes.end());
          }
          else if (isRaw && !info.m_wantsIECPassthrough)
          {
            samplerate = 48000;
            AEDataTypeList::iterator iit3;
            iit3 = find(info.m_streamTypes.begin(), info.m_streamTypes.end(), format.m_streamInfo.m_type);
            formatExists = (iit3 != info.m_streamTypes.end());
          }
          else // PCM case
          {
            AEDataFormatList::iterator itt3;
            itt3 = find(info.m_dataFormats.begin(), info.m_dataFormats.end(), format.m_dataFormat);
            formatExists = (itt3 != info.m_dataFormats.end());
          }

          // check if samplerate is available
          if (formatExists)
          {
            AESampleRateList::iterator itt4;
            itt4 = find(info.m_sampleRates.begin(), info.m_sampleRates.end(), samplerate);
            return itt4 != info.m_sampleRates.end();
          }
          else // format is not existent
          {
            return false;
          }
        }
      }
    }
  }
  return false;
}

bool CActiveAESink::NeedIECPacking()
{
  const AESinkDevice dev = CAESinkFactory::ParseDevice(m_device);

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (dev.driver == itt->m_sinkName)
    {
      for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
      {
        CAEDeviceInfo& info = *itt2;
        if (info.m_deviceName == dev.name)
        {
          return info.m_wantsIECPassthrough;
        }
      }
    }
  }
  return true;
}

bool CActiveAESink::DeviceExist(std::string driver, const std::string& device)
{
  if (driver.empty() && m_sink)
    driver = m_sink->GetName();

  for (const auto& itt : m_sinkInfoList)
  {
    if (itt.m_sinkName != driver)
      continue;

    for (const CAEDeviceInfo& info : itt.m_deviceInfoList)
    {
      if (info.m_deviceName == device)
        return true;
    }
  }
  return false;
}

enum SINK_STATES
{
  S_TOP = 0,                      // 0
  S_TOP_UNCONFIGURED,             // 1
  S_TOP_CONFIGURED,               // 2
  S_TOP_CONFIGURED_SUSPEND,       // 3
  S_TOP_CONFIGURED_IDLE,          // 4
  S_TOP_CONFIGURED_PLAY,          // 5
  S_TOP_CONFIGURED_SILENCE,       // 6
  S_TOP_CONFIGURED_PRIMED,
};

int SINK_parentStates[] = {
    -1,
    0, //TOP_UNCONFIGURED
    0, //TOP_CONFIGURED
    2, //TOP_CONFIGURED_SUSPEND
    2, //TOP_CONFIGURED_IDLE
    2, //TOP_CONFIGURED_PLAY
    2, //TOP_CONFIGURED_SILENCE
    2, //TOP_CONFIGURED_PRIMED
};

namespace ActiveAE
{
// Set by CActiveAE::OnLostDisplay before the sink is unconfigured: a prime written
// now would be discarded by the modeset and only delays it.
std::atomic<bool> g_startupPrimeAbort{false};
// Bumped by CActiveAE before a synchronous sink PAUSE/FLUSH/UNCONFIGURE so a running
// prime yields within one burst instead of outlasting the sender's 2 s timeout.
std::atomic<unsigned int> g_startupPrimeCancel{0};
} // namespace ActiveAE

namespace
{
bool g_startupPrimePending = false;

struct SilenceParams
{
  AVCodecID codec = AV_CODEC_ID_NONE;
  uint64_t layout = 0;
  int64_t bitrate = 0;
};

uint64_t Ac3Layout(unsigned int acmod, bool lfe)
{
  static const uint64_t layouts[8] = {AV_CH_LAYOUT_STEREO,  AV_CH_LAYOUT_MONO,
                                      AV_CH_LAYOUT_STEREO,  AV_CH_LAYOUT_SURROUND,
                                      AV_CH_LAYOUT_2_1,     AV_CH_LAYOUT_4POINT0,
                                      AV_CH_LAYOUT_2_2,     AV_CH_LAYOUT_5POINT0};
  return layouts[acmod & 7] | (lfe ? AV_CH_LOW_FREQUENCY : 0);
}

// Silence parameters matching the first (independent) AC-3/E-AC-3 frame of the payload.
bool ParseSilenceParams(const uint8_t* d, unsigned int size, unsigned int rate, SilenceParams& out)
{
  if (size < 8 || d[0] != 0x0B || d[1] != 0x77)
    return false;
  const unsigned int bsid = d[5] >> 3;
  if (bsid <= 10)
  {
    static const int kbps[19] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                 192, 224, 256, 320, 384, 448, 512, 576, 640};
    const unsigned int frmsizecod = d[4] & 0x3F;
    if (frmsizecod >= 38)
      return false;
    const unsigned int acmod = d[6] >> 5;
    unsigned int bit = 3; // bits consumed in d[6]
    if ((acmod & 1) && acmod != 1)
      bit += 2;
    if (acmod & 4)
      bit += 2;
    if (acmod == 2)
      bit += 2;
    const uint16_t w = (d[6] << 8) | d[7];
    const bool lfe = (w >> (15 - bit)) & 1;
    out = {AV_CODEC_ID_AC3, Ac3Layout(acmod, lfe), kbps[frmsizecod >> 1] * 1000LL};
    return true;
  }
  if (bsid > 16)
    return false;
  const unsigned int frmsiz = ((d[2] & 0x07) << 8) | d[3];
  const unsigned int fscod = d[4] >> 6;
  const unsigned int numblkscod = (d[4] >> 4) & 3;
  static const int blocks[4] = {1, 2, 3, 6};
  const int nblk = fscod == 3 ? 6 : blocks[numblkscod];
  const unsigned int acmod = (d[4] >> 1) & 7;
  const bool lfe = d[4] & 1;
  const int64_t bytes = (frmsiz + 1) * 2LL;
  out = {AV_CODEC_ID_EAC3, Ac3Layout(acmod, lfe), bytes * 8 * rate / (256 * nblk)};
  return true;
}

std::vector<std::vector<uint8_t>> EncodeSilence(const SilenceParams& p, unsigned int rate,
                                                unsigned int count)
{
  std::vector<std::vector<uint8_t>> frames;
  const AVCodec* codec = avcodec_find_encoder(p.codec);
  AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
  AVFrame* frame = av_frame_alloc();
  AVPacket* pkt = av_packet_alloc();
  if (ctx && frame && pkt)
  {
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ctx->sample_rate = rate;
    ctx->bit_rate = p.bitrate;
    av_channel_layout_from_mask(&ctx->ch_layout, p.layout);
    if (avcodec_open2(ctx, codec, nullptr) != 0)
      CLog::Log(LOGWARNING, "ActiveAESink - startup silence encoder open failed");
    else if (p.codec == AV_CODEC_ID_EAC3 && ctx->frame_size != 6 * 256)
      CLog::Log(LOGWARNING,
                "ActiveAESink - startup E-AC-3 silence encoder produced {} samples per frame; "
                "six blocks are required",
                ctx->frame_size);
    else
    {
      frame->nb_samples = ctx->frame_size;
      frame->format = ctx->sample_fmt;
      frame->sample_rate = rate;
      av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout);
      if (av_frame_get_buffer(frame, 0) == 0)
      {
        av_samples_set_silence(frame->extended_data, 0, frame->nb_samples,
                               ctx->ch_layout.nb_channels, ctx->sample_fmt);
        for (int64_t i = 0; frames.size() < count && i < count + 8; ++i)
        {
          frame->pts = i * frame->nb_samples;
          if (avcodec_send_frame(ctx, frame) < 0)
            break;
          while (frames.size() < count && avcodec_receive_packet(ctx, pkt) == 0)
          {
            frames.emplace_back(pkt->data, pkt->data + pkt->size);
            av_packet_unref(pkt);
          }
        }
      }
    }
  }
  av_packet_free(&pkt);
  av_frame_free(&frame);
  avcodec_free_context(&ctx);

  // The encoder codes zero-bit mantissas with dither on, so decoders play its silence as
  // low-level noise. The pause rewriter recodes each frame as digital silence with dither
  // off; a frame it can't rewrite keeps the encoder's coding.
  CAEStreamInfo info;
  info.m_type = p.codec == AV_CODEC_ID_AC3 ? CAEStreamInfo::STREAM_TYPE_AC3
                                           : CAEStreamInfo::STREAM_TYPE_EAC3;
  info.m_repeat = 1;
  std::vector<uint8_t> silent;
  unsigned int kept = 0;
  for (auto& f : frames)
  {
    if (CAEBitstreamSilence::Generate(info, f.data(), static_cast<unsigned int>(f.size()), silent))
      f.swap(silent);
    else
      ++kept;
  }
  if (kept)
    CLog::Log(LOGWARNING, "ActiveAESink - {} of {} encoded silence frames keep dither", kept,
              frames.size());
  return frames;
}
// TrueHD has no on-device encoder, so its silence is built from silent 48 kHz 5.1 TrueHD
// access units and assembled into MAT frames exactly as the passthrough codec does.

constexpr uint8_t MAT_START_CODE[20] = {0x07, 0x9E, 0x00, 0x03, 0x84, 0x01, 0x01,
                                        0x01, 0x80, 0x00, 0x56, 0xA5, 0x3B, 0xF4,
                                        0x81, 0x83, 0x49, 0x80, 0x77, 0xE0};

// Timeline used when the content's first access unit cannot be found.
constexpr uint16_t TRUEHD_SILENCE_TIMING = 0xFFD8;
// 2.2 s, the length of the silence the prime was first measured with.
constexpr size_t TRUEHD_SILENCE_UNITS = 2640;

// Reads input_timing of the first access unit in the content's first MAT frame, and the
// offset of that unit. content starts with the IEC 61937 burst header the passthrough
// codec reserves.
bool FindTrueHDContentTiming(const uint8_t* content,
                             unsigned int contentSize,
                             uint16_t& first,
                             unsigned int& unit)
{
  constexpr unsigned int mat = 8;
  if (!content || contentSize < mat + 28 ||
      memcmp(content + mat, MAT_START_CODE, sizeof(MAT_START_CODE)) != 0)
    return false;
  // A frame that is not the stream's first may begin with padding of the previous unit.
  unsigned int au = mat + sizeof(MAT_START_CODE);
  while (au + 8 <= contentSize && content[au] == 0 && content[au + 1] == 0)
    au += 2;
  if (au + 8 > contentSize || memcmp(content + au + 4, "\xF8\x72\x6F\xBA", 4) != 0)
    return false;
  first = static_cast<uint16_t>(content[au + 2] << 8 | content[au + 3]);
  unit = au;
  return true;
}

std::vector<std::vector<uint8_t>> LoadTrueHDSilence(std::string& source,
                                                    const uint8_t* content,
                                                    unsigned int contentSize,
                                                    unsigned int codecMs,
                                                    unsigned int channels)
{
  std::vector<std::vector<uint8_t>> out;
  // TrueHD decoders restart (re-muting for most of a second) at the content's first restart
  // header unless the silence ran on the same timeline, so the units sent end one unit
  // before the content's first unit, with input and output timing both on that timeline.
  // Each 20 ms MAT frame carries 24 units of 40 samples (48 kHz); only whole MAT bursts
  // are written, and the packer needs the next frame's units to emit the last one.
  const size_t sent = AEStartupPrime::TrueHDPrimeUnits(codecMs);
  uint16_t first = 0;
  unsigned int unit = 0;
  const bool timed = FindTrueHDContentTiming(content, contentSize, first, unit);
  const size_t units = timed ? sent : 0;
  const size_t total = std::max(TRUEHD_SILENCE_UNITS, sent + 24);
  const uint16_t start = timed ? static_cast<uint16_t>(first - 40 * sent) : TRUEHD_SILENCE_TIMING;
  // The built-in units are 5.1. Content with more substreams (7.1, Atmos) gets silence in
  // its own layout, or receivers relock when the content's own layout arrives.
  AEStartupPrime::TrueHDLayout layout;
  const bool own = timed &&
                   AEStartupPrime::ParseTrueHDLayout(content + unit, contentSize - unit, layout) &&
                   layout.substreams.size() > 2;
  // Other layouts (stereo) would see the built-in 5.1 silence change to their own layout
  // when the content starts, which relocks the receiver, so they are not primed.
  if (!own && channels != 6)
  {
    source = fmt::format("truehd-layout-unsupported channels={}", channels);
    return out;
  }
  std::vector<uint8_t> data;
  if (own)
  {
    for (size_t k = 0; k < total; ++k)
      AEStartupPrime::AppendTrueHDSilenceUnit(data, layout, k,
                                              static_cast<uint16_t>(start + 40 * k));
  }
  else
    data = AEStartupPrime::MakeTrueHDSilence(total, start);
  source = own ? fmt::format("generated layout substreams={}", layout.substreams.size())
               : "generated";
  CAEStreamParser parser;
  parser.SetSyncFamily(CAEStreamParser::SyncFamily::TrueHD);
  CPackerMAT mat;
  uint8_t* buf = nullptr;
  unsigned int cap = 0;
  size_t off = 0;
  while (off < data.size())
  {
    unsigned int size = cap;
    // The parser emits at most one packet per call, so feed no more than the
    // smallest unit per call or it buffers units it never returns.
    const unsigned int chunk = static_cast<unsigned int>(std::min<size_t>(16, data.size() - off));
    const int used = parser.AddData(data.data() + off, chunk, &buf, &size);
    cap = std::max(cap, size);
    if (used <= 0 && size == 0)
      break;
    off += std::max(used, 0);
    if (size > 0 && mat.PackTrueHD(buf, size))
      out.push_back(mat.GetOutputFrame());
  }
  delete[] buf;
  source += fmt::format(" bytes={} retimed_to={} units={}", data.size(),
                        units ? std::to_string(first) : "none", units);
  return out;
}
} // unnamed namespace

void CActiveAESink::TrueHDPause::Track(const uint8_t* f, unsigned int size)
{
  // Payload regions of a MAT frame behind the IEC header: start code, middle code, end code.
  constexpr unsigned int start = 8 + 20, middle = 30708 + 8, end = 61440 - 24;
  splitLogged = false;
  if (size != 61440 || memcmp(f + 8, MAT_START_CODE, sizeof(MAT_START_CODE)) != 0)
  {
    Untrack();
    return;
  }
  unsigned int from = start;
  if (!synced)
  {
    // Resynchronise on a major sync unit.
    unsigned int p = start;
    for (; p + 8 <= end; p += 2)
      if (!(p >= middle - 4 && p < middle + 12) && f[p + 4] == 0xF8 && f[p + 5] == 0x72 &&
          f[p + 6] == 0x6F && f[p + 7] == 0xBA)
        break;
    if (p + 8 > end)
      return;
    synced = true;
    hdrHave = 0;
    left = 0;
    from = p;
  }
  const unsigned int regions[2][2] = {{start, middle}, {middle + 12, end}};
  for (const auto& r : regions)
  {
    unsigned int p = std::max(r[0], from);
    while (p < r[1])
    {
      if (left > 0)
      {
        const size_t n = std::min<size_t>(left, r[1] - p);
        p += static_cast<unsigned int>(n);
        left -= n;
        continue;
      }
      if (hdrHave == 0 && p + 1 < r[1] && f[p] == 0 && f[p + 1] == 0)
      {
        p += 2;
        continue;
      }
      hdr[hdrHave++] = f[p++];
      if (hdrHave < 4)
        continue;
      hdrHave = 0;
      // The header check nibble also covers the substream directory, so units are validated
      // by their length and by input_timing moving forward by a plausible step (~40 at 48 kHz).
      const size_t len = static_cast<size_t>((hdr[0] << 8 | hdr[1]) & 0xfff) * 2;
      const uint16_t timing = static_cast<uint16_t>(hdr[2] << 8 | hdr[3]);
      const uint16_t step = static_cast<uint16_t>(timing - last);
      if (len < 8 || (valid && (step == 0 || step > 255)))
      {
        Untrack();
        return;
      }
      last = timing;
      valid = true;
      left = len - 4;
      // A major sync unit wholly inside this region gives the layout pause silence uses.
      if (p >= r[0] + 4 && p + 4 <= r[1] && f[p] == 0xF8 && f[p + 1] == 0x72 &&
          f[p + 2] == 0x6F && f[p + 3] == 0xBA)
      {
        AEStartupPrime::TrueHDLayout l;
        if (AEStartupPrime::ParseTrueHDLayout(f + p - 4, r[1] - (p - 4), l))
        {
          layout = std::move(l);
          hasLayout = true;
        }
      }
    }
  }
}

bool CActiveAESink::PackTrueHDPauseSilence()
{
  // The built-in silence is 48 kHz 5.1, and content with more substreams (7.1, Atmos) gets
  // silence in its own layout. Receivers relock when the layout changes (with 7.1 and Atmos
  // that loses more audio on resume than the pause bursts do), so other content keeps those.
  if (!m_thdPause || m_sinkFormat.m_streamInfo.m_sampleRate != 48000)
    return false;
  TrueHDPause& t = *m_thdPause;
  const bool own = t.hasLayout && t.layout.substreams.size() > 2;
  if (!own && m_sinkFormat.m_streamInfo.m_channels != 6)
    return false;
  if (!t.active && !t.valid)
    return false;
  // Silence after a split unit would cut it in two, so that pause keeps the pause bursts.
  // MAT frames hold units on a fixed grid, so this is rare (oversized units, branches).
  if (!t.active && t.MidUnit())
  {
    if (!t.splitLogged)
      CLog::Log(LOGINFO,
                "ActiveAESink - pause truehd silence skipped: split unit left={} hdr={}",
                t.left, t.hdrHave);
    t.splitLogged = true;
    return false;
  }
  if (!t.active)
  {
    t.active = true;
    t.mat.Reset();
    t.next = 0;
    t.timing = t.last;
    CLog::Log(LOGINFO,
              "ActiveAESink - pause truehd silence from timing={} channels={} substreams={}",
              t.timing, m_sinkFormat.m_streamInfo.m_channels,
              own ? t.layout.substreams.size() : 2);
  }
  std::vector<uint8_t> frame = t.mat.GetOutputFrame();
  for (int i = 0; frame.empty() && i < 256; ++i)
  {
    // Built per unit so restart output_timing follows the content's timeline too.
    std::vector<uint8_t> unit;
    t.timing += 40;
    if (own)
      AEStartupPrime::AppendTrueHDSilenceUnit(unit, t.layout, t.next, t.timing);
    else
      AEStartupPrime::AppendTrueHDSilenceUnit(unit, t.next, t.timing);
    t.next = (t.next + 1) % 16;
    if (t.mat.PackTrueHD(unit.data(), static_cast<int>(unit.size())))
      frame = t.mat.GetOutputFrame();
  }
  if (frame.empty())
    return false;
  m_packer->Reset();
  m_packer->Pack(m_sinkFormat.m_streamInfo, frame.data(), static_cast<int>(frame.size()));
  return m_packer->GetSize() > 0;
}

bool CActiveAESink::StartBridge(unsigned int streamId)
{
  using namespace std::chrono;
  if (m_bridgeActive)
    return true;
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings || !settings->GetBool(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME))
  {
    ClearBridgeSource();
    return false;
  }
  // The display reset waits videoscreen.delayrefreshchange (tenths of a second); the bridge
  // runs at least that long plus a margin, and never less than 8 s.
  m_bridgeCap = std::max<milliseconds>(
      8s, milliseconds(std::max(0, settings->GetInt("videoscreen.delayrefreshchange")) * 100) +
              2s);
  const auto age = steady_clock::now() - m_bridgeSaved;
  const bool sameStream = m_bridgeStreamId == streamId;
  // The bridge packs with the requested stream info, so the saved silence must match all of
  // it, not just the codec: a different rate, layout, E-AC-3 repeat or DTS period would
  // pack bursts of the wrong size and timing.
  const bool frameUsable = sameStream && !m_bridgeFrame.empty() &&
                           SameBridgeInfo(m_requestedFormat.m_streamInfo, m_bridgeFrameInfo) &&
                           steady_clock::now() - m_bridgeFrameSaved < 10s;
  const bool silenceUsable = sameStream && !m_bridgeSilence.empty() &&
                             SameBridgeInfo(m_requestedFormat.m_streamInfo, m_bridgeInfo) &&
                             age <= 5s;
  // The bridge packs IEC 61937 bursts; a sink that takes native RAW has no packer.
  if ((!silenceUsable && !frameUsable) || m_sink || m_state != S_TOP_UNCONFIGURED ||
      m_requestedFormat.m_dataFormat != AE_FMT_RAW || !NeedIECPacking())
  {
    CLog::Log(LOGINFO,
              "ActiveAESink - display-switch bridge unavailable (silence={} state={} "
              "same_stream={})",
              m_bridgeSilence.size(), m_state, sameStream);
    if (sameStream)
      m_bridgeSilence.clear();
    else
      ClearBridgeSource();
    return false;
  }
  m_extError = false;
  OpenSink();
  // A sink opened on the fallback device is not the passthrough output the bursts are for.
  if (m_extError || !m_sink || !m_needIecPack || !m_packer || m_sinkFallback)
  {
    CLog::Log(LOGWARNING, "ActiveAESink - display-switch bridge could not open the sink");
    m_bridgeSilence.clear();
    if (m_sink)
    {
      m_sink->Deinitialize();
      m_sink.reset();
    }
    m_state = S_TOP_UNCONFIGURED;
    return false;
  }
  std::string source = "prime";
  if (!silenceUsable)
  {
    m_bridgeSilence = MakeBridgeSilence(source);
    m_bridgeInfo = m_bridgeFrameInfo;
    if (m_bridgeSilence.empty())
    {
      CLog::Log(LOGINFO, "ActiveAESink - display-switch bridge unavailable (source={})", source);
      m_sink->Deinitialize();
      m_sink.reset();
      m_state = S_TOP_UNCONFIGURED;
      return false;
    }
  }
  m_bridgeActive = true;
  m_bridgeKept = false;
  m_bridgeIndex = 0;
  m_bridgeFrames = 0;
  m_bridgeStart = steady_clock::now();
  m_state = S_TOP_CONFIGURED_IDLE;
  m_extTimeout = 0ms;
  CLog::Log(LOGINFO,
            "ActiveAESink - display-switch bridge started type={} frames={} source={} saved_ago_ms={}",
            static_cast<int>(m_bridgeInfo.m_type), m_bridgeSilence.size(), source,
            duration_cast<milliseconds>(silenceUsable ? age : steady_clock::now() - m_bridgeFrameSaved)
                .count());
  return true;
}

std::vector<std::vector<uint8_t>> CActiveAESink::MakeBridgeSilence(std::string& source)
{
  std::vector<std::vector<uint8_t>> silence;
  constexpr unsigned int ms = 1000;
  const unsigned int rate = m_sinkFormat.m_streamInfo.m_sampleRate;
  uint8_t* frame = m_bridgeFrame.data();
  const unsigned int bytes = static_cast<unsigned int>(m_bridgeFrame.size());
  if (AEStartupPrime::IsDtsType(m_bridgeFrameInfo.m_type))
  {
    std::vector<uint8_t> f;
    if (AEStartupPrime::MakeDtsSilence(frame, bytes, m_bridgeFrameInfo.m_dataIsLE, f))
    {
      silence.assign(AEStartupPrime::DtsPrimeFrames(rate, ms), f);
      source = "frame-dts";
    }
    else
      source = "frame-dts-unsupported";
  }
  else if (m_bridgeFrameInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
  {
    if (rate == 48000)
      silence = LoadTrueHDSilence(source, frame, bytes, ms, m_sinkFormat.m_streamInfo.m_channels);
    else
      source = "frame-truehd-rate";
  }
  else if (m_bridgeFrameInfo.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 &&
           m_sinkFormat.m_streamInfo.m_repeat > 1)
  {
    source = "frame-eac3-repeat";
  }
  else
  {
    SilenceParams params;
    if (ParseSilenceParams(frame, bytes, rate, params))
    {
      silence = EncodeSilence(params, rate, (ms + 31) / 32);
      source = "frame-encoder";
    }
    else
      source = "frame-unparsed";
  }
  return silence;
}

bool CActiveAESink::WriteBridgeBurst()
{
  using namespace std::chrono;
  if (!m_sink || !m_packer || m_bridgeSilence.empty() ||
      steady_clock::now() - m_bridgeStart > m_bridgeCap)
  {
    const bool kept = m_bridgeKept;
    StopBridge("timeout");
    if (!kept && m_sink)
    {
      // No display reset took the sink over: release the device the bridge was holding.
      m_sink->Deinitialize();
      m_sink.reset();
    }
    return false;
  }
  auto& frame = m_bridgeSilence[m_bridgeIndex++ % m_bridgeSilence.size()];
  m_packer->Reset();
  m_packer->Pack(m_sinkFormat.m_streamInfo, frame.data(), static_cast<int>(frame.size()));
  const unsigned int bytes = m_packer->GetSize();
  if (bytes == 0)
    return true; // E-AC-3 accumulates frames into one burst
  uint8_t* packed = m_packer->GetBuffer();
  if (m_swapState == CHECK_SWAP)
    SwapInit(&m_sampleOfSilence);
  if (m_swapState == NEED_BYTESWAP)
    Endian_Swap16_buf(reinterpret_cast<uint16_t*>(packed), reinterpret_cast<uint16_t*>(packed),
                      bytes / 2);
  const unsigned int total = bytes / m_sinkFormat.m_frameSize;
  if (m_bridgeKept && m_bridgeFrames > m_bridgeFramesAtKeep)
  {
    AEDelayStatus status;
    m_sink->GetDelay(status);
    if (status.delay <= 0)
    {
      // The device ran dry and restarts with this burst, so the receiver may have lost the
      // stream: only the silence written from here on counts against the prime.
      CLog::Log(LOGWARNING, "ActiveAESink - display-switch bridge ran dry, credit restarts");
      m_bridgeFramesAtKeep = m_bridgeFrames;
    }
  }
  unsigned int offset = 0;
  unsigned int credited = 0;
  bool ranDry = false;
  int retry = 0;
  while (offset < total)
  {
    const unsigned int n = std::min(total - offset, m_sinkFormat.m_frames);
    const unsigned int w = m_sink->AddPackets(&packed, n, offset);
    if (w < n)
    {
      // A short write means the sink recovered the device from an underrun, so nothing
      // written before it is known to have reached the receiver.
      ranDry = true;
      credited = 0;
    }
    else
      credited += w;
    if (w > n || (w == 0 && ++retry > 4))
    {
      CLog::Log(LOGERROR, "ActiveAESink - display-switch bridge write failed");
      StopBridge("write-failed");
      m_packer->Reset();
      m_sink->Deinitialize();
      m_sink.reset();
      return false;
    }
    if (w == 0)
    {
      CThread::Sleep(milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      continue;
    }
    offset += w;
  }
  m_packer->Reset();
  m_queuedAudio.OnSilenceWrite();
  m_bridgeFrames += total;
  if (ranDry && m_bridgeKept)
  {
    if (m_bridgeFrames - credited > m_bridgeFramesAtKeep)
      CLog::Log(LOGWARNING, "ActiveAESink - display-switch bridge ran dry during a burst, credit restarts");
    m_bridgeFramesAtKeep = m_bridgeFrames - credited;
  }
  return true;
}

void CActiveAESink::CloseUnkeptBridge(const char* reason)
{
  // No reset took the bridge over (e.g. playback paused or stopped during the wait): it
  // must not turn into pause silence on a device the engine considers closed.
  StopBridge(reason);
  if (m_sink)
  {
    m_sink->Deinitialize();
    m_sink.reset();
  }
  m_state = S_TOP_UNCONFIGURED;
  m_extTimeout = 1s;
}

void CActiveAESink::StopBridge(const char* reason)
{
  if (!m_bridgeActive)
    return;
  m_bridgeActive = false;
  m_bridgeKept = false;
  ClearBridgeSource();
  CLog::Log(LOGINFO, "ActiveAESink - display-switch bridge stopped ({}) after {} ms, wrote {} ms",
            reason,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_bridgeStart)
                .count(),
            m_bridgeFrames * 1000 / std::max(1u, m_sinkFormat.m_sampleRate));
}

bool CActiveAESink::SameBridgeInfo(const CAEStreamInfo& a, const CAEStreamInfo& b)
{
  return a.m_type == b.m_type && a.m_sampleRate == b.m_sampleRate &&
         a.m_channels == b.m_channels && a.m_repeat == b.m_repeat &&
         a.m_dtsPeriod == b.m_dtsPeriod && a.m_dataIsLE == b.m_dataIsLE;
}

void CActiveAESink::ReturnKeptBridgeEmpty(Message* msg, CSampleBuffer* samples)
{
  // The engine counted this empty buffer as queued; take it off as OutputSamples() would,
  // or the engine's buffered time keeps it until the next reset.
  AEDelayStatus status;
  if (m_sink)
    m_sink->GetDelay(status);
  m_stats->UpdateSinkDelay(status, samples->pool ? 1 : 0);
  msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
}

SinkReply CActiveAESink::MakeConfigureReply()
{
  SinkReply reply;
  reply.format = m_sinkFormat;
  //! @todo
  //! use max raw packet size, for now use max size of an IEC packed packet
  //! maxIECPpacket > maxRawPacket
  //! for raw packets frameSize is set to 1
  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
  {
    reply.format.m_frames = MAX_IEC61937_PACKET;
  }
  reply.cacheTotal = m_sink->GetCacheTotal();
  reply.latency = m_sink->GetLatency();
  reply.hasVolume = m_sink->HasVolume();
  m_sinkLatency = (int64_t)(reply.latency * 1000);
  return reply;
}

namespace
{
std::mutex g_earlyMutex;
std::mutex g_earlyFileMutex;
std::string g_earlyKey;
std::string g_earlyDefault;
// Playback that published g_earlyKey; only its streams may consume the key.
uint64_t g_earlyKeyGen{0};
// Per-item files; a TrueHD entry holds a few MB of MAT silence.
constexpr size_t EARLY_CACHE_ITEMS = 8;
constexpr uint64_t EARLY_CACHE_BYTES = 32ull << 20;

std::string EarlyDir()
{
  return CSpecialProtocol::TranslatePath("special://temp/startupprime");
}
std::string EarlyFile(const std::string& name)
{
  return EarlyDir() + "/" + name + ".bin";
}
std::string EarlyKeyName(const std::string& key)
{
  return fmt::format("item-{:016x}", static_cast<uint64_t>(std::hash<std::string>{}(key)));
}
void PutU32(std::string& o, uint32_t v) { o.append(reinterpret_cast<const char*>(&v), 4); }
bool GetU32(FILE* f, uint32_t& v) { return fread(&v, 4, 1, f) == 1; }

bool WriteEarly(const std::string& path, const AEAudioFormat& fmt_,
                const std::vector<std::vector<uint8_t>>& silence)
{
  std::string o = "EPC1";
  const CAEStreamInfo& si = fmt_.m_streamInfo;
  for (uint32_t v : {static_cast<uint32_t>(fmt_.m_dataFormat), fmt_.m_sampleRate, fmt_.m_frames,
                     fmt_.m_frameSize, static_cast<uint32_t>(si.m_type), si.m_sampleRate,
                     si.m_bitDepth, si.m_channels, static_cast<uint32_t>(si.m_dataIsLE),
                     si.m_dtsPeriod, si.m_repeat, si.m_ac3FrameSize, si.m_dtsSamplesPerFrame,
                     static_cast<uint32_t>(si.m_hasAtmos), si.m_atmosChannels,
                     fmt_.m_channelLayout.Count()})
    PutU32(o, v);
  for (unsigned int i = 0; i < fmt_.m_channelLayout.Count(); ++i)
    PutU32(o, static_cast<uint32_t>(fmt_.m_channelLayout[i]));
  PutU32(o, static_cast<uint32_t>(silence.size()));
  for (const auto& f : silence)
  {
    PutU32(o, static_cast<uint32_t>(f.size()));
    o.append(reinterpret_cast<const char*>(f.data()), f.size());
  }
  std::error_code ec;
  std::filesystem::create_directories(EarlyDir(), ec);
  const std::string tmp = path + ".tmp";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f)
    return false;
  const bool ok = fwrite(o.data(), 1, o.size(), f) == o.size();
  fclose(f);
  if (ok)
    std::filesystem::rename(tmp, path, ec);
  else
    std::filesystem::remove(tmp, ec);
  return ok && !ec;
}

void PruneEarly()
{
  std::error_code ec;
  std::vector<std::filesystem::path> paths;
  std::vector<AEStartupPrime::EarlyCacheEntry> entries;
  const auto now = std::filesystem::file_time_type::clock::now();
  for (const auto& entry : std::filesystem::directory_iterator(EarlyDir(), ec))
  {
    const std::string name = entry.path().filename().string();
    if (entry.path().extension() != ".bin")
      continue;
    paths.push_back(entry.path());
    entries.push_back({static_cast<int64_t>((now - entry.last_write_time(ec)).count()),
                       static_cast<uint64_t>(entry.file_size(ec)), name.rfind("item-", 0) == 0});
  }
  for (size_t i : AEStartupPrime::EarlyCacheVictims(entries, EARLY_CACHE_ITEMS, EARLY_CACHE_BYTES))
    std::filesystem::remove(paths[i], ec);
}

bool ReadEarly(const std::string& path, EarlyPrimeData& d)
{
  FILE* f = fopen(path.c_str(), "rb");
  if (!f)
    return false;
  char magic[4];
  uint32_t v[16];
  bool ok = fread(magic, 1, 4, f) == 4 && memcmp(magic, "EPC1", 4) == 0;
  for (int i = 0; ok && i < 16; ++i)
    ok = GetU32(f, v[i]);
  if (ok)
  {
    d.format.m_dataFormat = static_cast<AEDataFormat>(v[0]);
    d.format.m_sampleRate = v[1];
    d.format.m_frames = v[2];
    d.format.m_frameSize = v[3];
    CAEStreamInfo& si = d.format.m_streamInfo;
    si.m_type = static_cast<CAEStreamInfo::DataType>(v[4]);
    si.m_sampleRate = v[5];
    si.m_bitDepth = v[6];
    si.m_channels = v[7];
    si.m_dataIsLE = v[8] != 0;
    si.m_dtsPeriod = v[9];
    si.m_repeat = v[10];
    si.m_ac3FrameSize = v[11];
    si.m_dtsSamplesPerFrame = v[12];
    si.m_hasAtmos = v[13] != 0;
    si.m_atmosChannels = v[14];
    d.format.m_channelLayout.Reset();
    ok = v[15] <= 32;
    for (uint32_t i = 0; ok && i < v[15]; ++i)
    {
      uint32_t c;
      ok = GetU32(f, c) && c < AE_CH_MAX;
      if (ok)
        d.format.m_channelLayout += static_cast<AEChannel>(c);
    }
  }
  uint32_t n = 0;
  uint64_t total = 0;
  ok = ok && GetU32(f, n) && n > 0 && n < 20000;
  for (uint32_t i = 0; ok && i < n; ++i)
  {
    uint32_t len;
    // A file over the whole cache budget would have been pruned; don't allocate for it.
    ok = GetU32(f, len) && len > 0 && len < 65536 && (total += len) <= EARLY_CACHE_BYTES;
    if (ok)
    {
      std::vector<uint8_t> fr(len);
      ok = fread(fr.data(), 1, len, f) == len;
      d.silence.push_back(std::move(fr));
    }
  }
  fclose(f);
  if (!ok || d.format.m_dataFormat != AE_FMT_RAW ||
      !AEStartupPrime::IsPrimeType(d.format.m_streamInfo.m_type))
    return false;

  const CAEStreamInfo& info = d.format.m_streamInfo;
  if (info.m_type == CAEStreamInfo::STREAM_TYPE_AC3 ||
      info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3)
  {
    // Older caches can contain dither or short E-AC-3 frames. Never play them unchanged.
    std::vector<uint8_t> silent;
    for (auto& frame : d.silence)
    {
      if (!CAEBitstreamSilence::Generate(info, frame.data(),
                                         static_cast<unsigned int>(frame.size()), silent))
      {
        CLog::Log(LOGWARNING, "ActiveAESink - early Dolby prime cache cannot be made silent");
        return false;
      }
      frame.swap(silent);
    }
  }
  return true;
}

bool ShouldWriteEarlyDefault(const std::string& path, const AEAudioFormat& format)
{
  std::error_code ec;
  if (!std::filesystem::exists(path, ec))
    return !ec;
  const auto type = format.m_streamInfo.m_type;
  if (type != CAEStreamInfo::STREAM_TYPE_AC3 && type != CAEStreamInfo::STREAM_TYPE_EAC3)
    return false;
  EarlyPrimeData existing;
  return !ReadEarly(path, existing);
}
} // namespace

uint64_t ActiveAE::SetEarlyPrimeKey(const std::string& key, const std::string& defName)
{
  std::lock_guard<std::mutex> lock(g_earlyMutex);
  g_earlyKey = key;
  g_earlyDefault = defName;
  return ++g_earlyKeyGen;
}

uint64_t ActiveAE::EarlyPrimeKeyGeneration()
{
  std::lock_guard<std::mutex> lock(g_earlyMutex);
  return g_earlyKeyGen;
}

bool ActiveAE::LoadEarlyPrime(const std::string& key, const std::string& defName, EarlyPrimeData& data)
{
  data = EarlyPrimeData{};
  if (ReadEarly(EarlyFile(EarlyKeyName(key)), data))
  {
    data.source = "cache";
    data.file = EarlyFile(EarlyKeyName(key));
    return true;
  }
  data = EarlyPrimeData{};
  if (!defName.empty() && ReadEarly(EarlyFile(defName), data))
  {
    data.source = "default:" + defName;
    data.file = EarlyFile(defName);
    return true;
  }
  return false;
}

CActiveAESink::EarlyCache CActiveAESink::GetEarlyCacheState() const
{
  std::lock_guard<std::mutex> lock(g_earlyMutex);
  // A stream created before the current playback published its key belongs to an older one.
  if (g_earlyKey.empty() || m_startupRequest.earlyGen != g_earlyKeyGen)
    return EarlyCache::NONE;
  // The early prime matched this item's own file: the cache already holds its silence.
  if (!m_earlyMatchedFile.empty() && m_earlyMatchedFile == EarlyFile(EarlyKeyName(g_earlyKey)))
    return EarlyCache::FRESH;
  return EarlyCache::SAVE;
}

bool CActiveAESink::SameEarlyInfo(const CAEStreamInfo& a, const CAEStreamInfo& b)
{
  return a.m_type == b.m_type && a.m_sampleRate == b.m_sampleRate &&
         a.m_channels == b.m_channels && a.m_repeat == b.m_repeat &&
         a.m_dtsPeriod == b.m_dtsPeriod && a.m_dataIsLE == b.m_dataIsLE;
}

void CActiveAESink::SaveEarlyCache(std::vector<std::vector<uint8_t>> silence)
{
  const EarlyCache state = GetEarlyCacheState();
  const std::string matched = std::move(m_earlyMatchedFile);
  m_earlyMatchedFile.clear();
  if (state == EarlyCache::NONE)
    return;
  // An empty or PCM prime leaves the key for a later prime of the same playback.
  if (state == EarlyCache::SAVE &&
      (silence.empty() || m_lastConfigFormat.m_dataFormat != AE_FMT_RAW))
    return;
  std::string key, def;
  {
    std::lock_guard<std::mutex> lock(g_earlyMutex);
    if (m_startupRequest.earlyGen != g_earlyKeyGen)
      return;
    key.swap(g_earlyKey);
    def.swap(g_earlyDefault);
  }
  if (key.empty())
    return;
  if (state == EarlyCache::FRESH)
  {
    // Only mark it recently used; rewriting it would wear the flash for nothing.
    std::lock_guard<std::mutex> lock(g_earlyFileMutex);
    std::error_code ec;
    std::filesystem::last_write_time(matched, std::filesystem::file_time_type::clock::now(), ec);
    CLog::Log(LOGDEBUG, "ActiveAESink - early prime cache {} still current", EarlyKeyName(key));
    return;
  }
  // def is "def-<library codec>-<channels>"; another track's silence must not fill it.
  const size_t dash = def.rfind('-');
  if (def.size() > 4 && dash > 4 &&
      !AEStartupPrime::LibraryCodecMatches(std::string_view(def).substr(4, dash - 4),
                                          m_lastConfigFormat.m_streamInfo.m_type))
    def.clear();
  if (m_earlySaving.exchange(true))
  {
    CLog::Log(LOGDEBUG, "ActiveAESink - early prime cache busy, not saved");
    return;
  }
  if (m_earlySaver.joinable())
    m_earlySaver.join();
  const AEAudioFormat format = m_lastConfigFormat;
  m_earlySaver = std::thread([this, key, def, format, silence = std::move(silence)]
  {
    {
      std::lock_guard<std::mutex> lock(g_earlyFileMutex);
      const bool ok = WriteEarly(EarlyFile(EarlyKeyName(key)), format, silence);
      bool wroteDef = false;
      if (!def.empty() && ShouldWriteEarlyDefault(EarlyFile(def), format))
        wroteDef = WriteEarly(EarlyFile(def), format, silence);
      PruneEarly();
      CLog::Log(LOGDEBUG, "ActiveAESink - early prime cache saved={} {} frames={} default={}{}",
                ok, EarlyKeyName(key), silence.size(), def, wroteDef ? " (new)" : "");
    }
    m_earlySaving = false;
  });
}

void CActiveAESink::DropEarlyFile()
{
  if (m_earlyFile.empty())
    return;
  std::lock_guard<std::mutex> lock(g_earlyFileMutex);
  std::error_code ec;
  std::filesystem::remove(m_earlyFile, ec);
  CLog::Log(LOGINFO, "ActiveAESink - early prime dropped mismatched cache {}", m_earlyFile);
  m_earlyFile.clear();
}

namespace
{
const char* PrimeCustomSetting(AEStartupPrime::PrimeFamily family)
{
  using F = AEStartupPrime::PrimeFamily;
  switch (family)
  {
    case F::AC3:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_AC3;
    case F::EAC3:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_EAC3;
    case F::DTS:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTS;
    case F::DTSHD:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSHD;
    case F::DTSX:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSX;
    case F::TRUEHD:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_TRUEHD;
    case F::PCM:
      return CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_PCM;
    default:
      return nullptr;
  }
}
} // namespace

bool CActiveAESink::StartEarlyPrime()
{
  if (m_earlySilence.empty() || m_sink || m_state != S_TOP_UNCONFIGURED ||
      m_requestedFormat.m_dataFormat != AE_FMT_RAW)
    return false;
  m_extError = false;
  OpenSink();
  // The early prime packs IEC 61937 bursts; a sink that takes native RAW has no packer.
  if (m_extError || !m_sink || !m_needIecPack || !m_packer)
  {
    CLog::Log(LOGWARNING, "ActiveAESink - early prime could not open the sink");
    if (m_sink)
    {
      m_sink->Deinitialize();
      m_sink.reset();
    }
    m_state = S_TOP_UNCONFIGURED;
    return false;
  }
  m_earlyInfo = m_sinkFormat.m_streamInfo;
  m_earlyActive = true;
  m_earlyUnconfirmed = true;
  m_earlyIndex = 0;
  m_earlyFrames = 0;
  m_earlyStart = std::chrono::steady_clock::now();
  m_state = S_TOP_CONFIGURED_IDLE;
  m_extTimeout = 0ms;
  return true;
}

bool CActiveAESink::WriteEarlyBurst()
{
  using namespace std::chrono;
  if (!m_sink || !m_packer || m_earlySilence.empty() ||
      steady_clock::now() - m_earlyStart > 8s)
  {
    // Nothing configured the stream in time: release the device it was holding.
    const bool unconfirmed = m_earlyUnconfirmed;
    StopEarlyPrime("timeout");
    if (unconfirmed && m_sink)
    {
      m_sink->Deinitialize();
      m_sink.reset();
    }
    return false;
  }
  auto& frame = m_earlySilence[m_earlyIndex++ % m_earlySilence.size()];
  m_packer->Reset();
  m_packer->Pack(m_earlyInfo, frame.data(), static_cast<int>(frame.size()));
  const unsigned int bytes = m_packer->GetSize();
  if (bytes == 0)
    return true; // E-AC-3 accumulates frames into one burst
  uint8_t* packed = m_packer->GetBuffer();
  if (m_swapState == CHECK_SWAP)
    SwapInit(&m_sampleOfSilence);
  if (m_swapState == NEED_BYTESWAP)
    Endian_Swap16_buf(reinterpret_cast<uint16_t*>(packed), reinterpret_cast<uint16_t*>(packed),
                      bytes / 2);
  const unsigned int total = bytes / m_sinkFormat.m_frameSize;
  if (m_earlyFrames > 0)
  {
    AEDelayStatus status;
    m_sink->GetDelay(status);
    if (status.delay <= 0)
    {
      // The device ran dry and restarts with this burst, so the receiver may have lost the
      // stream: only the silence written from here on counts against the prime.
      CLog::Log(LOGWARNING, "ActiveAESink - early prime ran dry after {} ms, credit restarts",
                m_earlyFrames * 1000 / std::max(1u, m_sinkFormat.m_sampleRate));
      m_earlyFrames = 0;
    }
  }
  unsigned int offset = 0;
  unsigned int credited = 0;
  int retry = 0;
  while (offset < total)
  {
    const unsigned int n = std::min(total - offset, m_sinkFormat.m_frames);
    const unsigned int w = m_sink->AddPackets(&packed, n, offset);
    if (w < n)
    {
      // A short write means the sink recovered the device from an underrun, so nothing
      // written before it is known to have reached the receiver.
      if (m_earlyFrames > 0 || credited > 0)
        CLog::Log(LOGWARNING, "ActiveAESink - early prime ran dry during a burst, credit restarts");
      m_earlyFrames = 0;
      credited = 0;
    }
    else
      credited += w;
    if (w > n || (w == 0 && ++retry > 4))
    {
      CLog::Log(LOGERROR, "ActiveAESink - early prime write failed");
      StopEarlyPrime("write-failed");
      m_packer->Reset();
      m_sink->Deinitialize();
      m_sink.reset();
      return false;
    }
    if (w == 0)
    {
      CThread::Sleep(milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      continue;
    }
    offset += w;
  }
  m_packer->Reset();
  m_queuedAudio.OnSilenceWrite();
  m_earlyFrames += credited;
  return true;
}

void CActiveAESink::StopEarlyPrime(const char* reason)
{
  if (!m_earlyActive)
    return;
  m_earlyActive = false;
  m_earlyUnconfirmed = false;
  m_earlySilence.clear();
  m_earlyFile.clear();
  CLog::Log(LOGINFO, "ActiveAESink - early prime stopped ({}) after {} ms, wrote {} ms", reason,
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - m_earlyStart)
                .count(),
            m_earlyFrames * 1000 / std::max(1u, m_sinkFormat.m_sampleRate));
}
void CActiveAESink::FailStartupHandoff()
{
  g_startupPrimePending = false;
  m_bridgeCreditMs = 0;
  m_earlyCreditMs = 0;
  if (!m_startupHold)
    return;
  m_controlPort.SendInMessage(CSinkControlProtocol::STARTUPFAILED,
                             &m_startupRequest, sizeof(m_startupRequest));
  m_startupHold = false;
  if (m_state == S_TOP_CONFIGURED_PRIMED)
  {
    m_state = S_TOP_CONFIGURED_PLAY;
    m_extTimeout = 0ms;
  }
}

void CActiveAESink::StateMachine(int signal, Protocol *port, Message *msg)
{
  for (int state = m_state; ; state = SINK_parentStates[state])
  {
    switch (state)
    {
    case S_TOP: // TOP
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::CONFIGURE:
          FailStartupHandoff();
          SinkConfig *data;
          data = reinterpret_cast<SinkConfig*>(msg->data);
          bool earlyMatch;
          // The prime's format came from an earlier start. Keep the sink only for the same
          // stream layout: another DTS period or E-AC-3 repeat changes the burst framing
          // the sink was opened and the pause bursts were sized for.
          earlyMatch = m_earlyUnconfirmed && m_earlyActive && m_sink && data &&
                       data->format.m_dataFormat == AE_FMT_RAW &&
                       SameEarlyInfo(data->format.m_streamInfo, m_requestedFormat.m_streamInfo) &&
                       *(data->device) == m_device;
          if (m_earlyUnconfirmed && data && !earlyMatch)
          {
            CLog::Log(LOGINFO,
                      "ActiveAESink - early prime mismatch, reopening (early type={} rate={} ch={} "
                      "-> type={} rate={} ch={})",
                      static_cast<int>(m_requestedFormat.m_streamInfo.m_type),
                      m_requestedFormat.m_streamInfo.m_sampleRate,
                      m_requestedFormat.m_streamInfo.m_channels,
                      static_cast<int>(data->format.m_streamInfo.m_type),
                      data->format.m_streamInfo.m_sampleRate, data->format.m_streamInfo.m_channels);
            // A stale item entry or a default from another track: let this start replace it.
            // A PCM configure is a cancelled start or the GUI, not evidence against the file.
            if (data->format.m_dataFormat == AE_FMT_RAW)
              DropEarlyFile();
            else
              m_earlyFile.clear();
          }
          if (earlyMatch)
          {
            CLog::Log(LOGINFO,
                      "ActiveAESink - early prime match, keeping sink (type={} rate={} ch={} "
                      "atmos={} -> rate={} ch={} atmos={})",
                      static_cast<int>(m_requestedFormat.m_streamInfo.m_type),
                      m_requestedFormat.m_streamInfo.m_sampleRate,
                      m_requestedFormat.m_streamInfo.m_channels,
                      m_requestedFormat.m_streamInfo.m_hasAtmos,
                      data->format.m_streamInfo.m_sampleRate, data->format.m_streamInfo.m_channels,
                      data->format.m_streamInfo.m_hasAtmos);
            m_requestedFormat.m_streamInfo = data->format.m_streamInfo;
            m_sinkFormat.m_streamInfo = data->format.m_streamInfo;
            // Pause bursts follow the confirmed stream rather than the cached one.
            m_sampleOfSilence.pkt->pause_burst_ms = m_sinkFormat.m_streamInfo.GetDuration();
            m_earlyUnconfirmed = false;
            m_earlyMatchedFile = m_earlyFile;
            m_lastConfigFormat = data->format;
            m_stats = data->stats;
            m_extError = false;
            m_extSilenceTimer.Set(0ms);
            m_extStreaming = false;
            SetPaused(false);
            ReturnBuffers();
            SinkReply reply;
            reply.format = m_sinkFormat;
            reply.format.m_frames = MAX_IEC61937_PACKET;
            reply.cacheTotal = m_sink->GetCacheTotal();
            reply.latency = m_sink->GetLatency();
            reply.hasVolume = m_sink->HasVolume();
            m_state = S_TOP_CONFIGURED_IDLE;
            m_extTimeout = 0ms;
            m_sinkLatency = (int64_t)(reply.latency * 1000);
            msg->Reply(CSinkControlProtocol::ACC, &reply, sizeof(SinkReply));
            return;
          }
          if (m_earlyActive)
          {
            StopEarlyPrime("reconfigure");
            // Only queued silence: do not wait for it to play out before the real format.
            if (m_sink)
            {
              m_sink->Deinitialize();
              m_sink.reset();
            }
          }
          m_earlyCreditMs = 0;
          m_earlyMatchedFile.clear();
          if (m_bridgeActive && m_sink && data && !m_sinkFallback &&
              data->format.m_dataFormat == AE_FMT_RAW &&
              SameBridgeInfo(data->format.m_streamInfo, m_requestedFormat.m_streamInfo) &&
              *(data->device) == m_device)
          {
            // The display reset reconfigures the format the bridge already carries.
            m_bridgeKept = true;
            m_bridgeFramesAtKeep = m_bridgeFrames;
            m_requestedFormat.m_streamInfo = data->format.m_streamInfo;
            m_sinkFormat.m_streamInfo = data->format.m_streamInfo;
            m_sampleOfSilence.pkt->pause_burst_ms = m_sinkFormat.m_streamInfo.GetDuration();
            m_lastConfigFormat = data->format;
            m_stats = data->stats;
            m_extError = false;
            m_extSilenceTimer.Set(0ms);
            m_extStreaming = false;
            SetPaused(false);
            ReturnBuffers();
            SinkReply reply = MakeConfigureReply();
            m_state = S_TOP_CONFIGURED_IDLE;
            m_extTimeout = 0ms;
            CLog::Log(LOGINFO, "ActiveAESink - display reset keeps the bridged sink");
            msg->Reply(CSinkControlProtocol::ACC, &reply, sizeof(SinkReply));
            return;
          }
          m_bridgeCreditMs = 0;
          if (m_bridgeActive)
          {
            StopBridge("reconfigure");
            if (m_sink)
            {
              // The bridge only queued silence; OpenSink would drain it.
              m_sink->Deinitialize();
              m_sink.reset();
            }
          }
          // Saved silence and frames belong to the stream being replaced. A reconfigure of
          // the same passthrough format (as between the two lost-display events of a switch)
          // keeps them for the bridge.
          if (!data || data->format.m_dataFormat != AE_FMT_RAW ||
              m_requestedFormat.m_dataFormat != AE_FMT_RAW ||
              data->format.m_streamInfo.m_type != m_requestedFormat.m_streamInfo.m_type ||
              CAEBitstreamPacker::GetOutputRate(data->format.m_streamInfo) !=
                  CAEBitstreamPacker::GetOutputRate(m_requestedFormat.m_streamInfo) ||
              CAEBitstreamPacker::GetOutputChannelMap(data->format.m_streamInfo).Count() !=
                  CAEBitstreamPacker::GetOutputChannelMap(m_requestedFormat.m_streamInfo).Count())
            ClearBridgeSource();
          if (data)
          {
            m_lastConfigFormat = data->format;
            m_requestedFormat = data->format;
            m_stats = data->stats;
            m_device = *(data->device);
          }
          m_extError = false;
          m_extSilenceTimer.Set(0ms);
          m_extStreaming = false;
          SetPaused(false);
          ReturnBuffers();
          OpenSink();

          if (!m_extError)
          {
            SinkReply reply = MakeConfigureReply();
            m_state = S_TOP_CONFIGURED_IDLE;
            m_extTimeout = 10s;
            msg->Reply(CSinkControlProtocol::ACC, &reply, sizeof(SinkReply));
          }
          else
          {
            m_state = S_TOP_UNCONFIGURED;
            msg->Reply(CSinkControlProtocol::ERR);
          }
          return;

        case CSinkControlProtocol::UNCONFIGURE:
        {
          FailStartupHandoff();
          SetPaused(false);
          ReturnBuffers();
          m_bridgeCreditMs = 0;
          const bool bridging = m_bridgeActive;
          if (bridging)
            StopBridge("unconfigure");
          m_earlyCreditMs = 0;
          m_earlyMatchedFile.clear();
          const bool early = m_earlyActive;
          if (early)
            StopEarlyPrime("unconfigure");
          if (m_sink)
          {
            // A bridge or an early prime only queued silence.
            if (!bridging && !early)
              m_sink->Drain();
            m_sink->Deinitialize();
            m_sink.reset();
          }
          m_queuedAudio.Reset();
          m_state = S_TOP_UNCONFIGURED;
          msg->Reply(CSinkControlProtocol::ACC);
          return;
        }

        case CSinkControlProtocol::BRIDGE:
          if (!msg->data)
            return;
          StartBridge(*reinterpret_cast<const unsigned int*>(msg->data));
          return;

        case CSinkControlProtocol::EARLYPRIME:
        {
          auto* wrap = dynamic_cast<CPayloadWrap<EarlyPrimeData>*>(msg->payloadObj.get());
          EarlyPrimeData* d = wrap ? wrap->GetPlayload() : nullptr;
          if (!d)
            return;
          {
            // Only an IEC 61937 sink can play the cached bursts; check before closing the
            // normal sink.
            const std::string device = m_device;
            m_device = d->device;
            const bool iec = NeedIECPacking();
            m_device = device;
            if (!iec)
            {
              CLog::Log(LOGINFO, "ActiveAESink - early prime unavailable: {} takes native RAW",
                        d->device);
              return;
            }
          }
          FailStartupHandoff();
          if (m_earlyActive)
            StopEarlyPrime("early");
          // A display-switch bridge of the previous file must not write into or cap the early
          // prime that replaces its sink; FailStartupHandoff() already dropped its credit.
          StopBridge("early");
          SetPaused(false);
          ReturnBuffers();
          if (m_sink)
          {
            m_sink->Deinitialize();
            m_sink.reset();
          }
          m_state = S_TOP_UNCONFIGURED;
          m_earlyCreditMs = 0;
          m_earlyMatchedFile.clear();
          m_requestedFormat = d->format;
          m_lastConfigFormat = d->format;
          m_device = d->device;
          m_earlySilence = std::move(d->silence);
          m_earlyFile = d->file;
          m_extSilenceTimer.Set(0ms);
          m_extStreaming = false;
          const size_t frames = m_earlySilence.size();
          const bool ok = StartEarlyPrime();
          CLog::Log(LOGINFO,
                    "ActiveAESink - early prime {} source={} type={} rate={} ch={} atmos={} frames={}",
                    ok ? "started" : "unavailable", d->source,
                    static_cast<int>(m_requestedFormat.m_streamInfo.m_type),
                    m_requestedFormat.m_streamInfo.m_sampleRate,
                    m_requestedFormat.m_streamInfo.m_channels,
                    m_requestedFormat.m_streamInfo.m_hasAtmos, frames);
          if (!ok)
          {
            m_earlySilence.clear();
            m_state = S_TOP_UNCONFIGURED;
          }
          return;
        }

        case CSinkControlProtocol::FLUSH:
          FailStartupHandoff();
          if (m_state == S_TOP_CONFIGURED_PRIMED)
          {
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          ReturnBuffers();
          msg->Reply(CSinkControlProtocol::ACC);
          return;

        case CSinkControlProtocol::PAUSE:
          FailStartupHandoff();
          if (m_state == S_TOP_CONFIGURED_PRIMED)
          {
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          ReturnBuffers(true);
          // Arm before STREAMING(false) and PAUSED(true) follow, so no gap precedes the bridge.
          m_pauseBridge = true;
          msg->Reply(CSinkControlProtocol::ACC);
          return;

        case CSinkControlProtocol::APPFOCUSED:
          m_extAppFocused = *(bool*)msg->data;
          SetSilenceTimer();
          m_extTimeout = 0ms;
          return;

        case CSinkControlProtocol::STREAMING:
          if (*(bool*)msg->data && !m_extPaused)
            ResetStreamState();
          m_extStreaming = *(bool*)msg->data;
          if (m_extStreaming)
            m_extPaused = false;
          return;

        case CSinkControlProtocol::PAUSED:
          SetPaused(*(bool*)msg->data);
          return;

        case CSinkControlProtocol::SETSILENCETIMEOUT:
          m_silenceTimeOut = std::chrono::minutes(*reinterpret_cast<int*>(msg->data));
          if (m_extPaused)
          {
            SetSilenceTimer();
            // Re-evaluate the open transport now. An idle device keeps its normal close
            // grace, unless the new keep-alive owns the paused transport again.
            if (m_state == S_TOP_CONFIGURED_PLAY || m_state == S_TOP_CONFIGURED_SILENCE)
              m_extTimeout = 0ms;
            else if (m_state == S_TOP_CONFIGURED_IDLE && !m_extSilenceTimer.IsTimePast())
            {
              m_state = S_TOP_CONFIGURED_PLAY;
              m_extTimeout = 0ms;
            }
          }
          return;

        case CSinkControlProtocol::SETNOISETYPE:
          m_streamNoise = *(bool*)msg->data;
          return;

        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::DRAIN:
          msg->Reply(CSinkDataProtocol::ACC);
          m_state = S_TOP_UNCONFIGURED;
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      {
        std::string portName = port == nullptr ? "timer" : port->portName;
        CLog::Log(LOGWARNING,
                  "CActiveAESink::{} - signal: {} form port: {} not handled for state: {}",
                  __FUNCTION__, signal, portName, m_state);
      }
      return;

    case S_TOP_UNCONFIGURED:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          m_extTimeout = 1000ms;
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          CSampleBuffer *samples;
          samples = *((CSampleBuffer**)msg->data);
          CThread::Sleep(std::chrono::milliseconds(1000 * samples->pkt->nb_samples /
                                                   samples->pkt->config.sample_rate));
          msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::STARTUPDELAY:
        {
          // A bridge the display reset kept has carried the receiver on the new mode since
          // the reset: credit only that part against the prime. The receiver can re-acquire
          // the stream when the video mode changes, so bridging before the reset doesn't
          // count. A bridge that was not kept carried a link the reset broke again. The
          // credit is the silence written since the reset, and is dropped below
          // when the transport is not running at the handoff. TrueHD gets no credit: the
          // bridge loops its silence, so the restarted stream's timeline jumps and the
          // decoder mutes while it restarts, which the full prime covers.
          if (m_bridgeActive && m_bridgeKept &&
              m_sinkFormat.m_streamInfo.m_type != CAEStreamInfo::STREAM_TYPE_TRUEHD)
          {
            m_bridgeCreditMs = static_cast<unsigned int>(
                (m_bridgeFrames - m_bridgeFramesAtKeep) * 1000ULL /
                std::max(1u, m_sinkFormat.m_sampleRate));
          }
          StopBridge("startup");
          // TrueHD gets no credit: the cached silence repeats an earlier start's timestamps,
          // so the content's timeline jumps and the decoder mutes while it restarts, which
          // only the full, content-aligned prime covers.
          if (m_earlyActive &&
              m_sinkFormat.m_streamInfo.m_type != CAEStreamInfo::STREAM_TYPE_TRUEHD)
          {
            // Credit all the silence the early prime wrote. The frames still queued in the
            // device play out before the prime's, so the receiver hears exactly the configured
            // length of silence ahead of the content.
            m_earlyCreditMs = static_cast<unsigned int>(
                m_earlyFrames * 1000ULL / std::max(1u, m_sinkFormat.m_sampleRate));
          }
          StopEarlyPrime("startup");
          const auto& request = *reinterpret_cast<const StartupRequest*>(msg->data);
          if (m_requestedFormat.m_dataFormat != AE_FMT_RAW && !m_pcmPrimeOutput)
          {
            // Analog, USB and Bluetooth outputs have no receiver to lock; priming them only
            // delays the start. A suspended sink is left for the first sample to reopen.
            CLog::Log(LOGINFO, "ActiveAESink - PCM output needs no prime, startup prime skipped");
            m_bridgeCreditMs = 0;
            m_earlyCreditMs = 0;
            msg->Reply(CSinkControlProtocol::STARTUPNOTNEEDED);
            return;
          }
          bool reopened = false;
          AEDelayStatus status;
          if (!m_sink && m_state == S_TOP_CONFIGURED_SUSPEND)
          {
            // A sink suspended after idling is reopened here, as the first sample would
            // reopen it; the transport is then started below.
            CLog::Log(LOGINFO, "ActiveAESink - reopening suspended sink for startup");
            m_extError = false;
            OpenSink();
            if (m_extError)
            {
              m_bridgeCreditMs = 0;
              m_earlyCreditMs = 0;
              m_state = S_TOP_UNCONFIGURED;
              CLog::Log(LOGWARNING, "ActiveAESink - startup handoff unavailable");
              msg->Reply(CSinkControlProtocol::ERR);
              return;
            }
            reopened = true;
            m_state = S_TOP_CONFIGURED_IDLE;
            m_extTimeout = 0ms;
          }
          // A PCM sink is primed with PCM silence; a bitstream needs the IEC packer.
          const bool native =
              m_sink && (m_requestedFormat.m_dataFormat != AE_FMT_RAW || m_needIecPack);
          bool ready = native && m_sink->GetStartupDelay(status);
          const bool formatChanged = AEStartupPrime::BitstreamChanged(
              request.formatChanged, m_requestedFormat.m_dataFormat == AE_FMT_RAW,
              m_sinkFormat.m_streamInfo.m_dtsX, request.dtsX);
          if (AEStartupPrime::CanSkipPrime(ready, reopened, formatChanged,
                                           m_bridgeCreditMs + m_earlyCreditMs,
                                           ready ? m_sink->GetRunningMs() : 0))
          {
            // The receiver has been getting this format without a break, so it is locked.
            CLog::Log(LOGINFO, "ActiveAESink - output format unchanged, startup prime skipped");
            msg->Reply(CSinkControlProtocol::STARTUPNOTNEEDED);
            return;
          }
          if (ready && !reopened && !formatChanged && m_bridgeCreditMs == 0 &&
              m_earlyCreditMs == 0)
            CLog::Log(LOGINFO,
                      "ActiveAESink - transport running for only {} ms, priming the receiver",
                      m_sink->GetRunningMs());
          if (!ready)
            // The bridge's link was lost, or its position is unknown.
            m_bridgeCreditMs = 0;
          if (!ready)
            // The early prime's transport stopped, or its position is unknown.
            m_earlyCreditMs = 0;
          if (native && !ready)
          {
            // A sink configured again during startup - after a display reset - may not have
            // started its transport yet, or let it run dry. One burst of silence restarts it,
            // as when the first sample reaches an idle sink.
            CLog::Log(LOGINFO, "ActiveAESink - restarting transport for startup, state {}",
                      m_state);
            OutputSamples(&m_sampleOfSilence);
            if (m_extError)
            {
              m_sink->Deinitialize();
              m_sink.reset();
              m_state = S_TOP_CONFIGURED_SUSPEND;
              m_extTimeout = 0ms;
            }
            else
            {
              if (m_state == S_TOP_CONFIGURED_IDLE || m_state == S_TOP_CONFIGURED_SILENCE)
              {
                m_state = S_TOP_CONFIGURED_PLAY;
                m_extTimeout = 0ms;
              }
              ready = m_sink->GetStartupDelay(status);
            }
          }
          if (ready)
          {
            // Keep this native queue position stable until the first real burst is submitted.
            m_startupHold = true;
            g_startupPrimePending = true;
            m_startupRequest = *reinterpret_cast<const StartupRequest*>(msg->data);
            // The format comparison ignores DTS:X, so a sink kept from another stream can
            // carry the other stream's flag; the prime length follows this stream's.
            m_sinkFormat.m_streamInfo.m_dtsX = m_startupRequest.dtsX;
            m_startupDeadline.Set(2s);
            m_state = S_TOP_CONFIGURED_PRIMED;
            m_extTimeout = m_startupDeadline.GetTimeLeft();
            msg->Reply(CSinkControlProtocol::ACC);
          }
          else
          {
            m_bridgeCreditMs = 0;
            m_earlyCreditMs = 0;
            CLog::Log(LOGWARNING, "ActiveAESink - startup handoff unavailable");
            msg->Reply(CSinkControlProtocol::ERR);
          }
          return;
        }
        case CSinkControlProtocol::CANCELSTARTUP:
          if (*reinterpret_cast<const uint64_t*>(msg->data) != m_startupRequest.epoch)
            return;
          g_startupPrimePending = false;
          m_bridgeCreditMs = 0;
          m_earlyCreditMs = 0;
          // Only a live hold returns to PLAY: after a failed handoff the sink may already
          // be suspended without m_sink, or idle/silent, and must keep that state.
          if (m_startupHold && m_state == S_TOP_CONFIGURED_PRIMED)
          {
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
          }
          m_startupHold = false;
          return;
        case CSinkControlProtocol::STREAMING:
          if (*(bool*)msg->data && !m_extPaused)
            ResetStreamState();
          m_extStreaming = *(bool*)msg->data;
          if (!m_extStreaming)
            FailStartupHandoff();
          if (m_extStreaming)
            m_extPaused = false;
          SetSilenceTimer();
          // A bridge the display reset kept carries the receiver until the restarted
          // startup credits it. An active early prime keeps writing codec silence from IDLE
          // until startup.
          if (!m_extSilenceTimer.IsTimePast() &&
              !(m_bridgeActive && m_bridgeKept && m_state == S_TOP_CONFIGURED_IDLE) &&
              !(m_earlyActive && m_state == S_TOP_CONFIGURED_IDLE))
          {
            if (m_bridgeActive && !m_bridgeKept)
            {
              CloseUnkeptBridge("streaming");
              return;
            }
            StopBridge("streaming");
            m_state = S_TOP_CONFIGURED_SILENCE;
          }
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::PAUSED:
          if (m_bridgeActive && !m_bridgeKept)
          {
            SetPaused(*(bool*)msg->data);
            CloseUnkeptBridge("paused");
            return;
          }
          SetPaused(*(bool*)msg->data);
          if (m_extPaused)
            FailStartupHandoff();
          SetSilenceTimer();
          if (!m_extSilenceTimer.IsTimePast() &&
              !(m_bridgeActive && m_bridgeKept && m_state == S_TOP_CONFIGURED_IDLE) &&
              !(m_earlyActive && m_state == S_TOP_CONFIGURED_IDLE))
            m_state = S_TOP_CONFIGURED_SILENCE;
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::VOLUME:
          m_volume = *(float*)msg->data;
          m_sink->SetVolume(m_volume);
          return;

        case CSinkControlProtocol::SETNOISETYPE:
        {
          bool streamNoise = *(bool*)msg->data;
          if (streamNoise != m_streamNoise)
          {
            m_streamNoise = streamNoise;
            GenerateNoise();
          }
        }
        return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::DRAIN:
          m_sink->Drain();
          m_queuedAudio.Reset();
          msg->Reply(CSinkDataProtocol::ACC);
          m_state = S_TOP_CONFIGURED_IDLE;
          m_extTimeout = 10s;
          return;
        case CSinkDataProtocol::SAMPLE:
          CSampleBuffer *samples;
          unsigned int delay;
          double delaySeconds;
          samples = *((CSampleBuffer**)msg->data);
          // A kept bridge waits for the restarted stream's STARTUPDELAY. The muted,
          // empty buffers the engine flushes out first carry no audio and must not end it.
          if (m_bridgeActive && m_bridgeKept && samples->pkt->nb_samples == 0)
          {
            ReturnKeptBridgeEmpty(msg, samples);
            return;
          }
          StopBridge("sample");
          delay = OutputSamples(samples, &delaySeconds);
          m_queuedAudio.OnRealWrite(CAEQueuedAudioTracker::Clock::now(),
                                    std::chrono::duration<double>(delaySeconds));
          msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &samples, sizeof(CSampleBuffer*));
          if (m_extError)
          {
            m_sink->Deinitialize();
            m_sink.reset();
            m_state = S_TOP_CONFIGURED_SUSPEND;
            m_extTimeout = 0ms;
          }
          else
          {
            m_state = m_startupHold ? S_TOP_CONFIGURED_PRIMED : S_TOP_CONFIGURED_PLAY;
            m_extTimeout = m_startupHold ? m_startupDeadline.GetTimeLeft()
                                        : std::chrono::milliseconds(delay / 2);
            m_extSilenceTimer.Set(m_extSilenceTimeout);
          }
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_SUSPEND:
      if (port == &m_controlPort)
      {
        switch (signal)
        {
        case CSinkControlProtocol::STREAMING:
          if (*(bool*)msg->data && !m_extPaused)
            ResetStreamState();
          m_extStreaming = *(bool*)msg->data;
          if (m_extStreaming)
            m_extPaused = false;
          SetSilenceTimer();
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::PAUSED:
          SetPaused(*(bool*)msg->data);
          SetSilenceTimer();
          m_extTimeout = 0ms;
          return;
        case CSinkControlProtocol::VOLUME:
          m_volume = *(float*)msg->data;
          return;
        default:
          break;
        }
      }
      else if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          m_extError = false;
          OpenSink();
          if (!m_extError)
          {
            OutputSamples(&m_sampleOfSilence);
            m_state = S_TOP_CONFIGURED_PLAY;
            m_extTimeout = 0ms;
            m_bStateMachineSelfTrigger = true;
          }
          else
          {
            m_state = S_TOP_UNCONFIGURED;
          }
          return;
        case CSinkDataProtocol::DRAIN:
          msg->Reply(CSinkDataProtocol::ACC);
          return;
        default:
          break;
        }
      }
      else if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          m_extTimeout = 10s;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_IDLE:
      if (port == &m_dataPort)
      {
        switch (signal)
        {
        case CSinkDataProtocol::SAMPLE:
          if (m_bridgeActive && m_bridgeKept &&
              (*reinterpret_cast<CSampleBuffer**>(msg->data))->pkt->nb_samples == 0)
          {
            // See S_TOP_CONFIGURED: an empty buffer must not end a kept bridge.
            ReturnKeptBridgeEmpty(msg, *reinterpret_cast<CSampleBuffer**>(msg->data));
            return;
          }
          if (m_bridgeActive)
            StopBridge("sample");
          if (m_earlyUnconfirmed && m_earlyActive)
          {
            CSampleBuffer* gui = *reinterpret_cast<CSampleBuffer**>(msg->data);
            CLog::Log(LOGINFO, "ActiveAESink - early prime dropped a GUI sample");
            msg->Reply(CSinkDataProtocol::RETURNSAMPLE, &gui, sizeof(CSampleBuffer*));
            return;
          }
          if (m_earlyActive)
            StopEarlyPrime("sample");
          OutputSamples(&m_sampleOfSilence);
          m_state = S_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          m_bStateMachineSelfTrigger = true;
          return;
        default:
          break;
        }
      }
      else if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          if (m_bridgeActive)
          {
            const bool kept = m_bridgeKept;
            if (WriteBridgeBurst())
            {
              m_extTimeout = 0ms;
              return;
            }
            if (!m_sink)
            {
              // A kept bridge's sink is configured for the stream: reopen it as after idling,
              // so samples and the startup handoff are still handled.
              m_state = kept ? S_TOP_CONFIGURED_SUSPEND : S_TOP_UNCONFIGURED;
              m_extTimeout = kept ? 0ms : 1s;
              return;
            }
            // A pause during the kept bridge keeps its transport, as a pause does.
            SetSilenceTimer();
            if (!m_extSilenceTimer.IsTimePast())
            {
              m_state = S_TOP_CONFIGURED_SILENCE;
              m_extTimeout = 0ms;
              return;
            }
            m_extTimeout = 10s;
            return;
          }
          if (m_earlyActive)
          {
            const bool confirmed = !m_earlyUnconfirmed;
            if (WriteEarlyBurst())
            {
              m_extTimeout = 0ms;
              return;
            }
            if (!m_sink)
            {
              // Once a stream took the sink over, recover like any other write error: the
              // next sample or the startup reopens it.
              m_state = confirmed ? S_TOP_CONFIGURED_SUSPEND : S_TOP_UNCONFIGURED;
              m_extTimeout = confirmed ? 0ms : 1s;
              return;
            }
            // A pause during the confirmed early prime keeps its transport, as a pause does.
            SetSilenceTimer();
            if (!m_extSilenceTimer.IsTimePast())
            {
              m_state = S_TOP_CONFIGURED_SILENCE;
              m_extTimeout = 0ms;
              return;
            }
            m_extTimeout = 10s;
            return;
          }
          m_sink->Deinitialize();
          m_sink.reset();
          m_state = S_TOP_CONFIGURED_SUSPEND;
          m_extTimeout = 10s;
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_PLAY:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          if (!m_extSilenceTimer.IsTimePast())
          {
            m_state = S_TOP_CONFIGURED_SILENCE;
            m_extTimeout = 0ms;
          }
          else
          {
            m_sink->Drain();
            m_queuedAudio.Reset();
            m_state = S_TOP_CONFIGURED_IDLE;
            if (m_extAppFocused)
              m_extTimeout = 10s;
            else
              m_extTimeout = 0ms;
          }
          return;
        default:
          break;
        }
      }
      break;

    case S_TOP_CONFIGURED_PRIMED:
      if (port == nullptr && signal == CSinkControlProtocol::TIMEOUT)
      {
        if (!m_startupDeadline.IsTimePast())
        {
          m_extTimeout = m_startupDeadline.GetTimeLeft();
          return;
        }
        CLog::Log(LOGERROR, "ActiveAESink - startup payload handoff timed out");
        FailStartupHandoff();
        m_state = S_TOP_CONFIGURED_SILENCE;
        m_extTimeout = 0ms;
        return;
      }
      break;

    case S_TOP_CONFIGURED_SILENCE:
      if (port == nullptr) // timeout
      {
        switch (signal)
        {
        case CSinkControlProtocol::TIMEOUT:
          OutputSamples(&m_sampleOfSilence);
          if (m_extError)
          {
            m_sink->Deinitialize();
            m_sink.reset();
            m_state = S_TOP_CONFIGURED_SUSPEND;
          }
          else
            m_state = S_TOP_CONFIGURED_PLAY;
          m_extTimeout = 0ms;
          return;
        default:
          break;
        }
      }
      break;

    default: // we are in no state, should not happen
      CLog::Log(LOGERROR, "CActiveAESink::{} - no valid state: {}", __FUNCTION__, m_state);
      return;
    }
  } // for
}

void CActiveAESink::Process()
{
  Message *msg = nullptr;
  Protocol *port = nullptr;
  bool gotMsg;
  XbmcThreads::EndTime<> timer;

  m_state = S_TOP_UNCONFIGURED;
  m_extTimeout = 1000ms;
  m_bStateMachineSelfTrigger = false;
  m_extAppFocused = true;

  while (!m_bStop)
  {
    gotMsg = false;
    timer.Set(m_extTimeout);

    if (m_bStateMachineSelfTrigger)
    {
      m_bStateMachineSelfTrigger = false;
      // self trigger state machine
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = nullptr;
      }
      continue;
    }
    // check control port
    else if (m_controlPort.ReceiveOutMessage(&msg))
    {
      gotMsg = true;
      port = &m_controlPort;
    }
    // check data port
    else if (m_dataPort.ReceiveOutMessage(&msg))
    {
      gotMsg = true;
      port = &m_dataPort;
    }

    if (gotMsg)
    {
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = nullptr;
      }
      continue;
    }

    // wait for message
    else if (m_outMsgEvent.Wait(m_extTimeout))
    {
      m_extTimeout = timer.GetTimeLeft();
      continue;
    }
    // time out
    else
    {
      msg = m_controlPort.GetMessage();
      msg->signal = CSinkControlProtocol::TIMEOUT;
      port = 0;
      // signal timeout to state machine
      StateMachine(msg->signal, port, msg);
      if (!m_bStateMachineSelfTrigger)
      {
        msg->Release();
        msg = nullptr;
      }
    }
  }
}

void CActiveAESink::EnumerateSinkList(bool force, std::string driver)
{
  if (!m_sinkInfoList.empty() && !force)
    return;

  if (!CAESinkFactory::HasSinks())
    return;

  std::vector<AE::AESinkInfo> tmpList(m_sinkInfoList);

  unsigned int c_retry = 4;
  m_sinkInfoList.clear();

  if (!driver.empty())
  {
    for (auto const& info : tmpList)
    {
      if (info.m_sinkName != driver)
        m_sinkInfoList.push_back(info);
    }
  }

  CAESinkFactory::EnumerateEx(m_sinkInfoList, false, driver);
  while (m_sinkInfoList.empty() && c_retry > 0)
  {
    CLog::Log(LOGINFO, "No Devices found - retry: {}", c_retry);
    CThread::Sleep(1500ms);
    c_retry--;
    // retry the enumeration
    CAESinkFactory::EnumerateEx(m_sinkInfoList, true, driver);
  }
  CLog::Log(LOGINFO, "Found {} Lists of Devices", m_sinkInfoList.size());
  PrintSinks(driver);
}

void CActiveAESink::PrintSinks(std::string& driver)
{
  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    if (!driver.empty() && itt->m_sinkName != driver)
      continue;

    CLog::Log(LOGINFO, "Enumerated {} devices:", itt->m_sinkName);
    int count = 0;
    for (auto itt2 = itt->m_deviceInfoList.begin(); itt2 != itt->m_deviceInfoList.end(); ++itt2)
    {
      CLog::Log(LOGINFO, "    Device {}", ++count);
      CAEDeviceInfo& info = *itt2;
      std::stringstream ss((std::string)info);
      std::string line;
      while(std::getline(ss, line, '\n'))
        CLog::Log(LOGINFO, "        {}", line);
    }
  }
}

std::string CActiveAESink::ValidateOuputDevice(const std::string& device, bool passthrough) const
{
  if (m_sinkInfoList.empty())
    return {};

  const AESinkDevice dev = CAESinkFactory::ParseDevice(device);

  // find exact match of deviceName in same driver
  if (!dev.driver.empty() && !dev.name.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        if (d.m_deviceName == dev.name)
          return d.ToDeviceString(sink.m_sinkName);
      }
    }
  }

  // find same friendly name on other device in same driver
  if (!dev.driver.empty() && !dev.friendlyName.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        if (d.GetFriendlyName() == dev.friendlyName)
          return d.ToDeviceString(sink.m_sinkName);
      }
    }
  }

  std::string firstDevice;

  // find default device of same driver or first device of same driver
  if (!dev.driver.empty())
  {
    for (const auto& sink : m_sinkInfoList)
    {
      if (sink.m_sinkName != dev.driver)
        continue;

      for (const auto& d : sink.m_deviceInfoList)
      {
        if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
          continue;

        if (!passthrough && d.m_onlyPassthrough)
          continue;

        if (firstDevice.empty())
          firstDevice = d.ToDeviceString(sink.m_sinkName);

        if (d.m_deviceName.find("default") != std::string::npos)
          return d.ToDeviceString(sink.m_sinkName);
      }

      if (!firstDevice.empty())
        break;
    }
  }

  // return first device of same driver
  if (!firstDevice.empty())
    return firstDevice;

  firstDevice.clear();

  // find the default of any driver or first of any driver
  for (const auto& sink : m_sinkInfoList)
  {
    for (const auto& d : sink.m_deviceInfoList)
    {
      if (passthrough && (d.m_deviceType == AE_DEVTYPE_PCM || d.m_onlyPCM))
        continue;

      if (!passthrough && d.m_onlyPassthrough)
        continue;

      if (firstDevice.empty())
        firstDevice = d.ToDeviceString(sink.m_sinkName);

      if (d.m_deviceName.find("default") != std::string::npos)
        return d.ToDeviceString(sink.m_sinkName);
    }
  }

  // return first device of any driver or empty
  return firstDevice;
}

void CActiveAESink::EnumerateOutputDevices(AEDeviceList &devices, bool passthrough)
{
  EnumerateSinkList(false, "");

  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    AESinkInfo sinkInfo = *itt;
    for (AEDeviceInfoList::iterator itt2 = sinkInfo.m_deviceInfoList.begin(); itt2 != sinkInfo.m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo devInfo = *itt2;
      if (passthrough && devInfo.m_deviceType == AE_DEVTYPE_PCM)
        continue;

      // filters devices that should not be shown in the list
      // of AUDIO DEVICES or AUDIO PASSTHROUGH DEVICES
      // according to the capabilities informed by each sink
      if (devInfo.m_onlyPassthrough && !passthrough)
        continue;

      if (devInfo.m_onlyPCM && passthrough)
        continue;

      const std::string device = devInfo.ToDeviceString(sinkInfo.m_sinkName);

      std::stringstream ss;

      /* add the sink name if we have more then one sink type */
      if (m_sinkInfoList.size() > 1)
        ss << sinkInfo.m_sinkName << ": ";

      ss << devInfo.m_displayName;
      if (!devInfo.m_displayNameExtra.empty())
        ss << ", " << devInfo.m_displayNameExtra;

      devices.emplace_back(ss.str(), device);
    }
  }
}

void CActiveAESink::GetDeviceFriendlyName(const std::string& device)
{
  m_deviceFriendlyName = "Device not found";
  /* Match the device and find its friendly name */
  for (auto itt = m_sinkInfoList.begin(); itt != m_sinkInfoList.end(); ++itt)
  {
    AESinkInfo sinkInfo = *itt;
    for (AEDeviceInfoList::iterator itt2 = sinkInfo.m_deviceInfoList.begin(); itt2 != sinkInfo.m_deviceInfoList.end(); ++itt2)
    {
      CAEDeviceInfo& devInfo = *itt2;
      if (devInfo.m_deviceName == device)
      {
        m_deviceFriendlyName = devInfo.m_displayName;
        break;
      }
    }
  }
}

void CActiveAESink::OpenSink()
{
  bool passthrough = (m_requestedFormat.m_dataFormat == AE_FMT_RAW);

  AESinkDevice dev = CAESinkFactory::ParseDevice(m_device);

  if (dev.driver.empty() && m_sink)
    dev.driver = m_sink->GetName();

  // iec packing or raw
  if (passthrough)
  {
    m_needIecPack = NeedIECPacking();
    if (m_needIecPack)
    {
      m_packer = std::make_unique<CAEBitstreamPacker>();
      const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
      InitPauseSilence(settings &&
                       settings->GetBool(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME));
      m_requestedFormat.m_sampleRate = CAEBitstreamPacker::GetOutputRate(m_requestedFormat.m_streamInfo);
      m_requestedFormat.m_channelLayout = CAEBitstreamPacker::GetOutputChannelMap(m_requestedFormat.m_streamInfo);
    }
  }

  CLog::Log(LOGINFO, "CActiveAESink::OpenSink - initialize sink");

  if (m_sink)
  {
    // Some reopen paths (new stream, gapless format change) don't drain first, so real audio
    // may still be queued and must be played out. If only keep-alive silence remains (e.g. an
    // idle GUI with streamsilence), playing it out just delays the new stream. Only ALSA keeps
    // playing between writes; e.g. AudioTrack passthrough pauses on keep-alive, so its queued
    // real audio would not have played out by the tracked deadline.
    if (std::string_view(m_sink->GetName()) == "ALSA" &&
        m_queuedAudio.CanDropQueue(CAEQueuedAudioTracker::Clock::now()))
      CLog::Log(LOGDEBUG, "CActiveAESink::OpenSink - dropping queued keep-alive silence");
    else
      m_sink->Drain();
    m_sink->Deinitialize();
    m_sink.reset();
  }
  m_queuedAudio.Reset();

  // get the display name of the device
  GetDeviceFriendlyName(dev.name);

  // if we already have a driver, prepend it to the device string
  std::string device = dev.driver.empty() ? dev.name : dev.driver + ":" + dev.name;

  // WARNING: this changes format and does not use passthrough
  m_sinkFormat = m_requestedFormat;
  CLog::Log(LOGDEBUG, "CActiveAESink::OpenSink - trying to open device {}", device);
  m_sink = CAESinkFactory::Create(device, m_sinkFormat);

  m_sinkFallback = false;
  // try first device in out list
  if (!m_sink && !m_sinkInfoList.empty())
  {
    m_sinkFallback = true;
    dev.driver = m_sinkInfoList.front().m_sinkName;
    dev.name = m_sinkInfoList.front().m_deviceInfoList.front().m_deviceName;
    GetDeviceFriendlyName(dev.name);
    device = dev.driver.empty() ? dev.name : dev.driver + ":" + dev.name;
    m_sinkFormat = m_requestedFormat;
    CLog::Log(LOGDEBUG, "CActiveAESink::OpenSink - trying to open device {}", device);
    m_sink = CAESinkFactory::Create(device, m_sinkFormat);
  }

  if (!m_sink)
  {
    CLog::Log(LOGERROR, "CActiveAESink::OpenSink - no sink was returned");
    m_extError = true;
    return;
  }

  {
    const AEDeviceType type = GetDeviceType(dev.name);
    m_pcmPrimeOutput = AEStartupPrime::IsPcmPrimeOutput(
        m_sink->GetName(), dev.name,
        type == AE_DEVTYPE_HDMI || type == AE_DEVTYPE_IEC958 || type == AE_DEVTYPE_DP);
    if (!m_pcmPrimeOutput)
      CLog::Log(LOGDEBUG, "CActiveAESink::OpenSink - PCM starts on {} are not primed", device);
  }

  m_sink->SetVolume(m_volume);

#ifdef WORDS_BIGENDIAN
  if (m_sinkFormat.m_dataFormat == AE_FMT_S16BE)
    m_sinkFormat.m_dataFormat = AE_FMT_S16NE;
  else if (m_sinkFormat.m_dataFormat == AE_FMT_S32BE)
    m_sinkFormat.m_dataFormat = AE_FMT_S32NE;
#else
  if (m_sinkFormat.m_dataFormat == AE_FMT_S16LE)
    m_sinkFormat.m_dataFormat = AE_FMT_S16NE;
  else if (m_sinkFormat.m_dataFormat == AE_FMT_S32LE)
    m_sinkFormat.m_dataFormat = AE_FMT_S32NE;
#endif

  CLog::Log(LOGDEBUG, "CActiveAESink::OpenSink - {} Initialized:", m_sink->GetName());
  CLog::Log(LOGDEBUG, "  Output Device : {}", m_deviceFriendlyName);
  CLog::Log(LOGDEBUG, "  Sample Rate   : {}", m_sinkFormat.m_sampleRate);
  CLog::Log(LOGDEBUG, "  Sample Format : {}", CAEUtil::DataFormatToStr(m_sinkFormat.m_dataFormat));
  CLog::Log(LOGDEBUG, "  Channel Count : {}", m_sinkFormat.m_channelLayout.Count());
  CLog::Log(LOGDEBUG, "  Channel Layout: {}", ((std::string)m_sinkFormat.m_channelLayout));
  CLog::Log(LOGDEBUG, "  Frames        : {}", m_sinkFormat.m_frames);
  CLog::Log(LOGDEBUG, "  Frame Size    : {}", m_sinkFormat.m_frameSize);

  // init sample of silence
  SampleConfig config;
  config.fmt = CAEUtil::GetAVSampleFormat(m_sinkFormat.m_dataFormat);
  config.bits_per_sample = CAEUtil::DataFormatToUsedBits(m_sinkFormat.m_dataFormat);
  config.dither_bits = CAEUtil::DataFormatToDitherBits(m_sinkFormat.m_dataFormat);
  config.channel_layout = CAEUtil::GetAVChannelLayout(m_sinkFormat.m_channelLayout);
  config.channels = m_sinkFormat.m_channelLayout.Count();
  config.sample_rate = m_sinkFormat.m_sampleRate;

  // init sample of silence/noise
  m_sampleOfSilence.pkt = std::make_unique<CSoundPacket>(config, m_sinkFormat.m_frames);
  m_sampleOfSilence.pkt->nb_samples = m_sampleOfSilence.pkt->max_nb_samples;
  if (!passthrough)
    GenerateNoise();
  else
  {
    m_sampleOfSilence.pkt->nb_samples = 0;
    m_sampleOfSilence.pkt->pause_burst_ms = m_sinkFormat.m_streamInfo.GetDuration();
  }

  m_swapState = CHECK_SWAP;
}

void CActiveAESink::ReturnBuffers(bool preserve)
{
  Message *msg = nullptr;
  CSampleBuffer *samples;
  while (m_dataPort.ReceiveOutMessage(&msg))
  {
    if (msg->signal == CSinkDataProtocol::SAMPLE)
    {
      samples = *((CSampleBuffer**)msg->data);
      msg->Reply(preserve ? CSinkDataProtocol::PAUSEDSAMPLE : CSinkDataProtocol::RETURNSAMPLE,
                 &samples, sizeof(CSampleBuffer*));
    }
    msg->Release();
  }
}

void CActiveAESink::PrimePcm()
{
  // Planar PCM would need one buffer per channel; no HDMI sink opens it.
  if (AE_IS_PLANAR(m_sinkFormat.m_dataFormat) || m_sinkFormat.m_frames == 0 ||
      m_sinkFormat.m_frameSize == 0)
  {
    CLog::Log(LOGWARNING, "ActiveAESink - startup PCM prime unavailable for format {}",
              CAEUtil::DataFormatToStr(m_sinkFormat.m_dataFormat));
    FailStartupHandoff();
    return;
  }
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const int profile =
      settings ? settings->GetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE)
               : AEStartupPrime::DEFAULT_PRIME_PROFILE;
  const unsigned int primeMs = AEStartupPrime::ProfilePrimeMs(
      profile, AEStartupPrime::PrimeFamily::PCM,
      settings ? settings->GetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_PCM)
               : static_cast<int>(
                     AEStartupPrime::DefaultCustomMs(AEStartupPrime::PrimeFamily::PCM)));
  const unsigned int chunk = m_sinkFormat.m_frames;
  const uint64_t maxFrames = AEStartupPrime::MaxPrimeFrames(m_sinkFormat.m_sampleRate, primeMs);
  // Digital silence, not the keep-alive noise in m_sampleOfSilence.
  std::vector<uint8_t> zeros(static_cast<size_t>(chunk) * m_sinkFormat.m_frameSize, 0);
  const unsigned int cancelSeq = g_startupPrimeCancel.load();
  const auto start = std::chrono::steady_clock::now();
  const auto result = AEStartupPrime::WritePrimeBursts(
      static_cast<size_t>((maxFrames + chunk - 1) / chunk), maxFrames,
      [cancelSeq]
      { return g_startupPrimeAbort.load() || g_startupPrimeCancel.load() != cancelSeq; },
      [chunk](size_t) { return chunk; },
      [this, &zeros](unsigned int, unsigned int remaining) -> unsigned int
      {
        uint8_t* data = zeros.data();
        const unsigned int n = std::min(remaining, m_sinkFormat.m_frames);
        for (int retry = 0;; ++retry)
        {
          const unsigned int w = m_sink->AddPackets(&data, n, 0);
          if (w > n)
            return 0;
          if (w > 0 || retry >= 4)
            return w;
          CThread::Sleep(
              std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
        }
      });
  // PCM has no bursts to misframe: after a cancelled or refused write the content just
  // follows without the startup hold.
  if (result.stop != AEStartupPrime::PrimeStop::Complete)
    FailStartupHandoff();
  CLog::Log(LOGINFO,
            "ActiveAESink - startup PCM prime epoch={} length {} ms (profile {}) channels={} "
            "rate={} written_ms={:.1f} elapsed_ms={:.1f}{}",
            m_startupRequest.epoch, primeMs, profile, m_sinkFormat.m_channelLayout.Count(),
            m_sinkFormat.m_sampleRate, result.sinkFrames * 1000.0 / m_sinkFormat.m_sampleRate,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count(),
            result.stop == AEStartupPrime::PrimeStop::Cancelled     ? " aborted=cancelled"
            : result.stop == AEStartupPrime::PrimeStop::Complete    ? ""
                                                                    : " aborted=write-failed");
}

unsigned int CActiveAESink::OutputSamples(CSampleBuffer* samples, double* delaySeconds)
{
  // Keep-alive silence is always written from m_sampleOfSilence; stream buffers never alias it.
  if (samples == &m_sampleOfSilence)
    m_queuedAudio.OnSilenceWrite();
  if (delaySeconds)
    *delaySeconds = 0.0;
  uint8_t **buffer = samples->pkt->data;
  uint8_t *packBuffer;
  unsigned int frames = samples->pkt->nb_samples;
  unsigned int totalFrames = frames;
  unsigned int maxFrames;
  int retry = 0;
  unsigned int written = 0;
  AEDelayStatus status;

  if (m_requestedFormat.m_dataFormat != AE_FMT_RAW && m_startupHold && g_startupPrimePending &&
      frames > 0 && samples != &m_sampleOfSilence)
  {
    g_startupPrimePending = false;
    PrimePcm();
  }

  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW && m_needIecPack && m_startupHold &&
      g_startupPrimePending && frames > 0)
  {
    g_startupPrimePending = false;
    // The player only arms the hold for AC-3/E-AC-3/DTS/TrueHD when the setting is on;
    // the sink re-checks the type so no other format is ever primed.
    unsigned int codecMs = 0;
    if (AEStartupPrime::IsPrimeType(m_sinkFormat.m_streamInfo.m_type))
    {
      const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
      const AEStartupPrime::PrimeFamily family =
          AEStartupPrime::FamilyOf(m_sinkFormat.m_streamInfo);
      const char* customSetting = PrimeCustomSetting(family);
      const int profile =
          settings ? settings->GetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE)
                   : AEStartupPrime::DEFAULT_PRIME_PROFILE;
      codecMs = AEStartupPrime::ProfilePrimeMs(
          profile, family,
          settings && customSetting
              ? settings->GetInt(customSetting)
              : static_cast<int>(AEStartupPrime::DefaultCustomMs(family)));
      CLog::Log(LOGINFO, "ActiveAESink - startup prime length {} ms for {} (profile {})", codecMs,
                AEStartupPrime::FamilyName(family), profile);
      // A display switch that closes the sink later in this start can bridge from it.
      m_bridgeFrame.assign(buffer[0], buffer[0] + frames);
      m_bridgeFrameInfo = m_sinkFormat.m_streamInfo;
      m_bridgeFrameSaved = std::chrono::steady_clock::now();
      if (m_bridgeStreamId != m_startupRequest.streamId)
        m_bridgeSilence.clear();
      m_bridgeStreamId = m_startupRequest.streamId;
    }
    if (m_bridgeCreditMs > 0)
    {
      AEDelayStatus status;
      m_sink->GetDelay(status);
      if (status.delay <= 0)
      {
        // The device ran dry between the handoff and this prime: the credited silence is gone.
        CLog::Log(LOGWARNING,
                  "ActiveAESink - display-switch bridge ran dry before the prime, {} ms credit dropped",
                  m_bridgeCreditMs);
        m_bridgeCreditMs = 0;
      }
    }
    unsigned int primeMs = codecMs;
    if (m_bridgeCreditMs > 0)
    {
      // The kept display-switch bridge has carried the receiver on the new mode, so the prime
      // writes only the rest of the configured length.
      primeMs = codecMs > m_bridgeCreditMs ? codecMs - m_bridgeCreditMs : 0u;
      CLog::Log(LOGINFO, "ActiveAESink - startup prime {} ms after a {} ms display-switch bridge",
                primeMs, m_bridgeCreditMs);
      m_bridgeCreditMs = 0;
    }
    if (m_earlyCreditMs > 0)
    {
      AEDelayStatus status;
      m_sink->GetDelay(status);
      if (status.delay <= 0)
      {
        // The device ran dry between the handoff and this prime: the credited silence is gone.
        CLog::Log(LOGWARNING, "ActiveAESink - early prime ran dry before the prime, {} ms credit dropped",
                  m_earlyCreditMs);
        m_earlyCreditMs = 0;
      }
    }
    if (m_earlyCreditMs > 0)
    {
      // Every frame the early prime wrote plays before the prime's: the frames still queued in
      // the device play out first. So the prime writes only the rest of the configured length,
      // and the receiver hears exactly that much silence ahead of the content. Silence from
      // another file (a library default) can differ from the content in bitrate or layout, so
      // the prime then still writes its minimum in the content's own format.
      const bool ownSilence = GetEarlyCacheState() == EarlyCache::FRESH;
      primeMs = AEStartupPrime::RemainingPrimeMs(primeMs, m_earlyCreditMs, !ownSilence);
      CLog::Log(LOGINFO, "ActiveAESink - startup prime {} ms after a {} ms early prime{}", primeMs,
                m_earlyCreditMs, ownSilence ? "" : " of other silence");
      m_earlyCreditMs = 0;
    }
    // The silence covers the full length: the device can still run dry while it is prepared,
    // and then the credit is dropped. TrueHD silence is retimed to end at the content, so it
    // only covers what is written.
    if (m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
      codecMs = primeMs;
    // The early prime cache is refreshed from this prime's silence, unless the early prime
    // already played this item's current file; a type with no prime of its own still makes
    // a second of silence for it.
    unsigned int genMs = primeMs > 0 ? codecMs : 0;
    if (genMs == 0 && GetEarlyCacheState() == EarlyCache::SAVE)
      genMs = 1000;
    const unsigned int contentRate = m_sinkFormat.m_streamInfo.m_sampleRate;
    std::vector<std::vector<uint8_t>> silence;
    std::string source;
    // Captured before preparation: a command issued while encoding must still cancel.
    const unsigned int cancelSeq = g_startupPrimeCancel.load();
    auto primeCancelled = [cancelSeq]
    { return g_startupPrimeAbort.load() || g_startupPrimeCancel.load() != cancelSeq; };
    const auto codecStart = std::chrono::steady_clock::now();
    if (genMs > 0 && g_startupPrimeAbort.load())
    {
      source = "display-lost";
    }
    else if (genMs > 0 && m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 &&
             m_sinkFormat.m_streamInfo.m_repeat > 1)
    {
      // The packer gathers several E-AC-3 frames into one burst; the per-frame prime cannot.
      source = fmt::format("eac3-repeat-{}", m_sinkFormat.m_streamInfo.m_repeat);
    }
    else if (genMs > 0 && AEStartupPrime::IsDtsType(m_sinkFormat.m_streamInfo.m_type))
    {
      std::vector<uint8_t> frame;
      if (AEStartupPrime::MakeDtsSilence(buffer[0], frames, m_sinkFormat.m_streamInfo.m_dataIsLE,
                                         frame))
      {
        source = fmt::format("dts-silence type={} frame_bytes={}",
                             static_cast<int>(m_sinkFormat.m_streamInfo.m_type), frame.size());
        silence.assign(AEStartupPrime::DtsPrimeFrames(contentRate, genMs), frame);
      }
      else
        source = "dts-frame-unsupported";
    }
    else if (genMs > 0 && m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
    {
      // The silence and its retiming are 48 kHz only.
      if (contentRate == 48000)
        silence = LoadTrueHDSilence(source, buffer[0], frames, genMs,
                                    m_sinkFormat.m_streamInfo.m_channels);
      else
        source = fmt::format("truehd-rate-{}", contentRate);
    }
    else if (genMs > 0)
    {
      SilenceParams params;
      if (ParseSilenceParams(buffer[0], frames, contentRate, params))
      {
        silence = EncodeSilence(params, contentRate, (genMs + 31) / 32);
        source = fmt::format("encoder codec={} layout=0x{:x} bitrate={}",
                             avcodec_get_name(params.codec), params.layout, params.bitrate);
      }
      else
        source = "not-ac3-eac3-frame";
    }
    const double encodeMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - codecStart)
            .count();
    if (primeMs > 0 && silence.empty())
      CLog::Log(LOGWARNING, "ActiveAESink - startup codec silence epoch={} unavailable source={}",
                m_startupRequest.epoch, source);
    if (!silence.empty() && primeMs > 0)
    {
      const uint64_t fullFrames = AEStartupPrime::MaxPrimeFrames(m_sinkFormat.m_sampleRate, codecMs);
      uint64_t maxFrames = AEStartupPrime::MaxPrimeFrames(m_sinkFormat.m_sampleRate, primeMs);
      if (maxFrames < fullFrames)
      {
        AEDelayStatus status;
        m_sink->GetDelay(status);
        if (status.delay <= 0)
        {
          CLog::Log(LOGWARNING, "ActiveAESink - startup prime credit ran dry while the prime was prepared, "
                                "credit dropped");
          maxFrames = fullFrames;
        }
      }
      auto prepareBurst = [this, &silence](size_t i) -> unsigned int
      {
        m_packer->Reset();
        m_packer->Pack(m_sinkFormat.m_streamInfo, silence[i].data(),
                       static_cast<unsigned int>(silence[i].size()));
        const unsigned int bytes = m_packer->GetSize();
        if (bytes == 0)
          return 0; // E-AC-3 accumulates frames into one burst
        uint8_t* packed = m_packer->GetBuffer();
        if (m_swapState == CHECK_SWAP)
          SwapInit(&m_sampleOfSilence);
        if (m_swapState == NEED_BYTESWAP)
          Endian_Swap16_buf(reinterpret_cast<uint16_t*>(packed), reinterpret_cast<uint16_t*>(packed),
                            bytes / 2);
        return bytes / m_sinkFormat.m_frameSize;
      };
      auto writeBurst = [this, &maxFrames, fullFrames](unsigned int offset, unsigned int remaining) -> unsigned int
      {
        uint8_t* packed = m_packer->GetBuffer();
        const unsigned int n = std::min(remaining, m_sinkFormat.m_frames);
        for (int retry = 0;; ++retry)
        {
          const unsigned int w = m_sink->AddPackets(&packed, n, offset);
          if (w > n)
            return 0;
          if (w < n && maxFrames < fullFrames)
          {
            // A short write means the device ran dry and was recovered: the credited silence
            // is gone, so the prime writes its full length.
            CLog::Log(LOGWARNING, "ActiveAESink - device ran dry during the startup prime, "
                                  "credit dropped");
            maxFrames = fullFrames;
          }
          if (w > 0 || retry >= 4)
            return w;
          CThread::Sleep(
              std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
        }
      };
      const auto result = AEStartupPrime::WritePrimeBursts(
          silence.size(), maxFrames, primeCancelled,
          prepareBurst, writeBurst);
      size_t bytes = 0;
      for (size_t i = 0; i < result.codecFrames; ++i)
        bytes += silence[i].size();
      m_packer->Reset();
      if (result.stop == AEStartupPrime::PrimeStop::Cancelled && g_startupPrimeAbort.load())
      {
        m_bridgeSilence = silence;
        m_bridgeInfo = m_sinkFormat.m_streamInfo;
        m_bridgeSaved = std::chrono::steady_clock::now();
        m_bridgeStreamId = m_startupRequest.streamId;
      }
      if (result.stop != AEStartupPrime::PrimeStop::Complete)
        // Release the hold now; a modeset, a pending sink command or the content's own
        // write takes over.
        FailStartupHandoff();
      if (result.stop == AEStartupPrime::PrimeStop::Truncated)
      {
        // Content after a partial IEC burst would be misframed; recover the sink.
        m_extError = true;
        CLog::Log(LOGERROR,
                  "ActiveAESink - startup codec silence write failed mid-burst epoch={} "
                  "bursts={}",
                  m_startupRequest.epoch, result.bursts);
        SaveEarlyCache(std::move(silence));
        return 0;
      }
      // A refused first write releases the hold and continues with the content; a sink
      // that is really broken fails that write through the normal error path.
      CLog::Log(LOGINFO,
                "ActiveAESink - startup codec silence epoch={} source={} bursts={} frames={}/{} "
                "bytes={} written_ms={:.1f} encode_ms={:.1f} elapsed_ms={:.1f} "
                "content_channels={} content_atmos={}{}",
                m_startupRequest.epoch, source, result.bursts, result.codecFrames, silence.size(),
                bytes, result.sinkFrames * 1000.0 / m_sinkFormat.m_sampleRate, encodeMs,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - codecStart)
                    .count(),
                m_sinkFormat.m_streamInfo.m_channels, m_sinkFormat.m_streamInfo.m_hasAtmos,
                result.stop == AEStartupPrime::PrimeStop::Cancelled     ? " aborted=cancelled"
                : result.stop == AEStartupPrime::PrimeStop::WriteFailed ? " aborted=write-failed"
                                                                        : "");
    }
    // After the prime, so copying it to the save thread doesn't delay the receiver.
    SaveEarlyCache(std::move(silence));
  }

  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
  {
    bool skipSwap = false;
    if (m_needIecPack)
    {
      if (frames > 0)
      {
        m_packer->Reset();
        m_packer->Pack(m_sinkFormat.m_streamInfo, buffer[0], frames);
        TrackPausePacket(buffer[0], frames);
        // Resume padding is queued ahead of the first packet that plays after a pause.
        if (!m_extPaused)
          m_pauseBridge = false;
      }
      else if (samples->pkt->pause_burst_ms > 0)
      {
        // Across a pause, whole-packet gaps carry silent packets of the same format, because
        // some receivers discard the audio they still hold when the bitstream stops.
        // TrueHD carries silent access units in MAT frames that continue the content's timing.
        const bool silence =
            m_pauseBridge &&
            samples->pkt->pause_burst_ms ==
                static_cast<int>(m_sinkFormat.m_streamInfo.GetDuration()) &&
            (m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD
                 ? PackTrueHDPauseSilence()
                 : m_packer->PackSilence(m_sinkFormat.m_streamInfo, m_keepDtsXOnPause));
        if (!silence)
        {
          // construct a pause burst if we have already output valid audio
          bool burst = m_extStreaming && (m_packer->GetBuffer()[0] != 0);
          if (!m_packer->PackPause(m_sinkFormat.m_streamInfo, samples->pkt->pause_burst_ms, burst))
            skipSwap = true;
        }
      }
      else
        m_packer->Reset();

      unsigned int size = m_packer->GetSize();
      packBuffer = m_packer->GetBuffer();
      buffer = &packBuffer;
      totalFrames = size / m_sinkFormat.m_frameSize;
      frames = totalFrames;

      switch(m_swapState)
      {
        case SKIP_SWAP:
          break;
        case NEED_BYTESWAP:
          if (!skipSwap)
            Endian_Swap16_buf((uint16_t *)buffer[0], (uint16_t *)buffer[0], size / 2);
          break;
        case CHECK_SWAP:
          SwapInit(samples);
          if (m_swapState == NEED_BYTESWAP)
            Endian_Swap16_buf((uint16_t *)buffer[0], (uint16_t *)buffer[0], size / 2);
          break;
        default:
          break;
      }
    }
    else // Android IEC packer (RAW)
    {
      if (samples->pkt->pause_burst_ms > 0)
      {
        m_sink->AddPause(samples->pkt->pause_burst_ms);
        m_sink->GetDelay(status);
        m_stats->UpdateSinkDelay(status, samples->pool ? 1 : 0);
        if (delaySeconds)
          *delaySeconds = status.delay;
        return status.delay * 1000;
      }
    }
  }

  int framesOrPackets;
  StartupCommit startupCommit{};
  bool haveStartupCommit = false;

  while (frames > 0)
  {
    maxFrames = std::min(frames, m_sinkFormat.m_frames);
    written = m_sink->AddPackets(buffer, maxFrames, totalFrames - frames);
    if (written == 0)
    {
      CThread::Sleep(
          std::chrono::milliseconds(500 * m_sinkFormat.m_frames / m_sinkFormat.m_sampleRate));
      retry++;
      if (retry > 4)
      {
        FailStartupHandoff();
        m_extError = true;
        CLog::Log(LOGERROR, "CActiveAESink::OutputSamples - failed");
        status.SetDelay(0);
        framesOrPackets = frames;
        if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
          framesOrPackets = 1;
        m_stats->UpdateSinkDelay(status, samples->pool ? framesOrPackets : 0);
        return 0;
      }
      else
        continue;
    }
    else if (written > maxFrames)
    {
      FailStartupHandoff();
      m_extError = true;
      CLog::Log(LOGERROR, "CActiveAESink::OutputSamples - sink returned error");
      status.SetDelay(0);
      framesOrPackets = frames;
      if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
        framesOrPackets = 1;
      m_stats->UpdateSinkDelay(status, samples->pool ? framesOrPackets : 0);
      return 0;
    }
    frames -= written;

    if (m_startupHold && !haveStartupCommit && samples->pkt->nb_samples > 0 &&
        samples != &m_sampleOfSilence)
    {
      if (!m_sink->GetStartupDelay(status))
      {
        FailStartupHandoff();
        m_extError = true;
        CLog::Log(LOGERROR, "ActiveAESink - first payload native delay could not be verified");
        return 0;
      }
      // Remove the newly accepted segment to locate its first carrier sample, not its tail.
      status.delay -= static_cast<double>(written) / m_sinkFormat.m_sampleRate;
      startupCommit = {m_startupRequest, status};
      haveStartupCommit = true;
    }

    m_sink->GetDelay(status);

    if (m_requestedFormat.m_dataFormat != AE_FMT_RAW)
      m_stats->UpdateSinkDelay(status, samples->pool ? written : 0);
  }

  if (haveStartupCommit)
  {
    m_controlPort.SendInMessage(CSinkControlProtocol::STARTUPCOMMIT,
                               &startupCommit, sizeof(startupCommit));
    CLog::Log(LOGINFO,
              "ActiveAESink - startup native write epoch={} pts={:.3f} frames={} head_ms={:.3f}",
              m_startupRequest.epoch, m_startupRequest.pts, totalFrames,
              startupCommit.status.delay * 1000);
    m_startupHold = false;
  }

  if (m_requestedFormat.m_dataFormat == AE_FMT_RAW)
  {
    // A dropped burst skips the write loop, but earlier bursts may still be queued.
    if (totalFrames == 0)
      m_sink->GetDelay(status);
    m_stats->UpdateSinkDelay(status, samples->pool ? 1 : 0);
  }

  if (delaySeconds)
    *delaySeconds = status.delay;
  return status.delay * 1000;
}

void CActiveAESink::SwapInit(CSampleBuffer* samples)
{
  if ((m_requestedFormat.m_dataFormat == AE_FMT_RAW) && CAEUtil::S16NeedsByteSwap(AE_FMT_S16NE, m_sinkFormat.m_dataFormat))
  {
    m_swapState = NEED_BYTESWAP;
  }
  else
    m_swapState = SKIP_SWAP;
}

#define PI 3.1415926536f

void CActiveAESink::GenerateNoise()
{
  int nb_floats = m_sampleOfSilence.pkt->max_nb_samples;
  nb_floats *= m_sampleOfSilence.pkt->config.channels;
  size_t size = nb_floats*sizeof(float);

  float *noise = static_cast<float*>(KODI::MEMORY::AlignedMalloc(size, 32));
  if (!noise)
    throw std::bad_alloc();

  if (!m_streamNoise)
    memset(noise, 0, size);
  else
  {
    float R1, R2;
    for(int i = 0; i < nb_floats; i++)
    {
      do
      {
        R1 = (float) rand() / (float) RAND_MAX;
        R2 = (float) rand() / (float) RAND_MAX;
      }
      while(R1 == 0.0f);

      noise[i] = sqrt( -2.0f * log( R1 )) * cos( 2.0f * PI * R2 ) * 0.00001f;
    }
  }

  SampleConfig config = m_sampleOfSilence.pkt->config;
  std::unique_ptr<IAEResample> resampler =
      CAEResampleFactory::Create(AERESAMPLEFACTORY_QUICK_RESAMPLE);

  SampleConfig dstConfig, srcConfig;
  dstConfig.channel_layout = config.channel_layout;
  dstConfig.channels = config.channels;
  dstConfig.sample_rate = config.sample_rate;
  dstConfig.fmt = config.fmt;
  dstConfig.bits_per_sample = config.bits_per_sample;
  dstConfig.dither_bits = config.dither_bits;

  srcConfig.channel_layout = config.channel_layout;
  srcConfig.channels = config.channels;
  srcConfig.sample_rate = config.sample_rate;
  srcConfig.fmt = AV_SAMPLE_FMT_FLT;
  srcConfig.bits_per_sample = CAEUtil::DataFormatToUsedBits(m_sinkFormat.m_dataFormat);
  srcConfig.dither_bits = CAEUtil::DataFormatToDitherBits(m_sinkFormat.m_dataFormat);

  resampler->Init(dstConfig, srcConfig, false, false, M_SQRT1_2, M_SQRT1_2, nullptr,
                  AE_QUALITY_UNKNOWN, false, 0.0);

  resampler->Resample(m_sampleOfSilence.pkt->data, m_sampleOfSilence.pkt->max_nb_samples,
                     (uint8_t**)&noise, m_sampleOfSilence.pkt->max_nb_samples, 1.0);

  KODI::MEMORY::AlignedFree(noise);
}

void CActiveAESink::InitPauseSilence(bool formatMatched)
{
  // TrueHD pause silence in the content's layout comes with receiver priming. With
  // priming off, nothing here runs: pauses use the pause silence and pause bursts of
  // the plain passthrough pause handling. The setting is read when the sink opens.
  if (formatMatched)
    m_thdPause = std::make_unique<TrueHDPause>();
  else
    m_thdPause.reset();
}

void CActiveAESink::TrackPausePacket(const uint8_t* data, unsigned int size)
{
  if (m_thdPause && m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD)
  {
    m_thdPause->active = false;
    m_thdPause->Track(data, size);
  }
}

void CActiveAESink::ResetStreamState()
{
  // Streaming that starts other than by resuming a pause is a new stream: per-stream
  // findings must not carry over from the previous title in the same format.
  if (m_thdPause)
    m_thdPause->hasLayout = false;
}

void CActiveAESink::SetPaused(bool paused)
{
  m_extPaused = paused;
  m_pauseBridge = paused;
  if (!paused && m_packer)
    m_packer->ResetSilence();
}

void CActiveAESink::SetSilenceTimer()
{
  if (m_extStreaming)
    m_extSilenceTimeout = XbmcThreads::EndTime<decltype(m_extSilenceTimeout)>::Max();
  else if (m_extAppFocused) // handles no playback/GUI and playback in pause and seek
  {
    // A paused stream still owns the transport, unlike GUI idle. Keep it for the whole
    // pause so resuming does not reopen the device and make the receiver lock on again.
    // AudioTrack RAW passthrough (no IEC packing) keeps its own pause policy.
    const bool keepPausedTransport =
        m_extPaused && m_silenceTimeOut > std::chrono::minutes::zero() &&
        (m_requestedFormat.m_dataFormat != AE_FMT_RAW || m_needIecPack);

    // only true with AudioTrack RAW + passthrough + TrueHD
    const bool noSilenceOnPause =
        !m_needIecPack && m_requestedFormat.m_dataFormat == AE_FMT_RAW &&
        m_sinkFormat.m_streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_TRUEHD;

    if (keepPausedTransport)
      m_extSilenceTimeout = XbmcThreads::EndTime<decltype(m_extSilenceTimeout)>::Max();
    else
      m_extSilenceTimeout = (noSilenceOnPause) ? 0ms : m_silenceTimeOut;
  }
  else
  {
    m_extSilenceTimeout = 0ms;
  }

  m_extSilenceTimer.Set(m_extSilenceTimeout);
}
