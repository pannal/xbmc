/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEDtsLsbDetector.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}

CAEDtsLsbDetector::CAEDtsLsbDetector() = default;

CAEDtsLsbDetector::~CAEDtsLsbDetector()
{
  CloseDecoder();
}

void CAEDtsLsbDetector::Reset()
{
  CloseDecoder();
  m_result = Result::UNKNOWN;
  m_score = std::numeric_limits<double>::quiet_NaN();
  m_packets = 0;
  m_unjudged = 0;
  m_lsb.clear();
  m_audible = false;
  m_lsbUsed = false;
  m_blockActive.clear();
  m_hasSilence.clear();
  m_decoderFailed = false;
}

bool CAEDtsLsbDetector::OpenDecoder()
{
  if (m_codec)
    return true;
  if (m_decoderFailed)
    return false;
  const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_DTS);
  if (codec)
    m_codec = avcodec_alloc_context3(codec);
  if (m_codec)
  {
    m_codec->request_sample_fmt = AV_SAMPLE_FMT_S32P;
    if (avcodec_open2(m_codec, codec, nullptr) == 0)
    {
      m_avPacket = av_packet_alloc();
      m_frame = av_frame_alloc();
    }
  }
  if (!m_codec || !m_avPacket || !m_frame)
  {
    CloseDecoder();
    m_decoderFailed = true;
    return false;
  }
  return true;
}

void CAEDtsLsbDetector::CloseDecoder()
{
  av_frame_free(&m_frame);
  av_packet_free(&m_avPacket);
  avcodec_free_context(&m_codec);
}

CAEDtsLsbDetector::Result CAEDtsLsbDetector::Feed(const uint8_t* data, unsigned int size)
{
  if (m_result != Result::UNKNOWN || !data || size == 0)
    return m_result;
  if (++m_packets > MAX_PACKETS || !OpenDecoder())
  {
    m_result = Result::ABSENT;
    CloseDecoder();
    return m_result;
  }

  m_packet.assign(data, data + size);
  m_packet.resize(size + AV_INPUT_BUFFER_PADDING_SIZE, 0);
  m_avPacket->data = m_packet.data();
  m_avPacket->size = static_cast<int>(size);
  if (avcodec_send_packet(m_codec, m_avPacket) < 0)
    return m_result; // the decoder resyncs on a later packet

  while (m_result == Result::UNKNOWN && avcodec_receive_frame(m_codec, m_frame) == 0)
  {
    // Lossy output, 16-bit lossless output and anything above 48 kHz cannot be judged
    if (m_frame->format != AV_SAMPLE_FMT_S32P || m_codec->bits_per_raw_sample != 24 ||
        m_frame->sample_rate != 48000)
    {
      av_frame_unref(m_frame);
      if (++m_unjudged > MAX_UNJUDGED)
        m_result = Result::ABSENT;
      continue;
    }
    const int channels = m_frame->ch_layout.nb_channels;
    std::vector<const int32_t*> planes(channels);
    for (int i = 0; i < channels; i++)
      planes[i] = reinterpret_cast<const int32_t*>(m_frame->extended_data[i]);
    // s32p carries 24-bit samples in the top bits
    std::vector<std::vector<int32_t>> values(channels);
    for (int i = 0; i < channels; i++)
    {
      values[i].resize(m_frame->nb_samples);
      for (int s = 0; s < m_frame->nb_samples; s++)
        values[i][s] = planes[i][s] >> 8;
      planes[i] = values[i].data();
    }
    AddSamples(planes.data(), static_cast<unsigned int>(channels),
               static_cast<unsigned int>(m_frame->nb_samples));
    av_frame_unref(m_frame);
  }

  if (m_result != Result::UNKNOWN)
    CloseDecoder();
  return m_result;
}

CAEDtsLsbDetector::Result CAEDtsLsbDetector::AddSamples(const int32_t* const* channels,
                                                         unsigned int count,
                                                         unsigned int samples)
{
  if (m_result != Result::UNKNOWN || count == 0)
    return m_result;
  if (m_lsb.size() != count)
  {
    m_lsb.assign(count, {});
    m_blockActive.assign(count, false);
    m_hasSilence.assign(count, false);
  }

  unsigned int offset = 0;
  while (offset < samples && m_result == Result::UNKNOWN)
  {
    const unsigned int filled = static_cast<unsigned int>(m_lsb[0].size());
    const unsigned int take = std::min({samples - offset, WINDOW - filled,
                                        BLOCK - filled % BLOCK});
    for (unsigned int c = 0; c < count; c++)
      for (unsigned int s = 0; s < take; s++)
      {
        const int32_t sample = channels[c][offset + s];
        m_lsb[c].push_back(static_cast<uint8_t>(sample & 1));
        m_audible |= (sample >> 1) != 0 && (sample >> 1) != -1;
        m_lsbUsed |= (sample & 1) != 0;
        if (sample != 0)
          m_blockActive[c] = true;
      }
    offset += take;
    const unsigned int size = static_cast<unsigned int>(m_lsb[0].size());
    if (size % BLOCK == 0 || size >= WINDOW)
      EndBlock();
    if (!m_lsb[0].empty() && m_lsb[0].size() >= WINDOW)
      Evaluate();
  }
  return m_result;
}

void CAEDtsLsbDetector::EndBlock()
{
  bool any = false;
  for (size_t c = 0; c < m_blockActive.size(); c++)
  {
    any |= m_blockActive[c];
    if (!m_blockActive[c])
      m_hasSilence[c] = true;
    m_blockActive[c] = false;
  }
  // A window mixing digital silence with audio has a lowest bit that is zero for a stretch
  // and random after it, which looks correlated at any lag; start again after the silence
  if (!any)
    ClearWindow();
}

void CAEDtsLsbDetector::ClearWindow()
{
  for (auto& lsb : m_lsb)
    lsb.clear();
  m_blockActive.assign(m_lsb.size(), false);
  m_hasSilence.assign(m_lsb.size(), false);
  m_audible = false;
  m_lsbUsed = false;
}

void CAEDtsLsbDetector::Evaluate()
{
  // channels that were digitally silent for part of the window are left out of the score
  for (size_t c = 0; c < m_lsb.size(); c++)
    if (m_hasSilence[c])
      m_lsb[c].clear();
  m_score = std::numeric_limits<double>::quiet_NaN();
  for (unsigned int lag : LAGS)
    m_score = std::fmax(m_score, Score(m_lsb, lag));
  const bool padded = m_audible && !m_lsbUsed;
  ClearWindow();
  // Audio whose lowest bit is always zero has a shorter source word length and no layer
  if (padded)
  {
    m_result = Result::ABSENT;
    return;
  }
  // Digital silence or a quiet start scores nothing; try the next window
  if (std::isnan(m_score))
    return;
  m_result = m_score > THRESHOLD ? Result::PRESENT : Result::ABSENT;
}

double CAEDtsLsbDetector::Score(const std::vector<std::vector<uint8_t>>& lsb, unsigned int lag)
{
  std::vector<double> scores;
  for (const auto& bits : lsb)
  {
    const size_t n = bits.size();
    if (n <= std::max(lag, BASELINE_LAGS[std::size(BASELINE_LAGS) - 1]) * 2)
      continue;
    // with x = 2 * bit - 1: mean(x) = 2 * p - 1 and mean(x[i] * x[i + lag]) = 1 - 2 * P(differ)
    size_t ones = 0;
    for (uint8_t b : bits)
      ones += b;
    const double mean = 2.0 * static_cast<double>(ones) / n - 1.0;
    const double variance = 1.0 - mean * mean;
    if (variance < 0.05)
      continue;
    auto correlation = [&](unsigned int l) {
      size_t differ = 0;
      for (size_t i = 0; i + l < n; i++)
        differ += bits[i] ^ bits[i + l];
      const double product = 1.0 - 2.0 * static_cast<double>(differ) / (n - l);
      return (product - mean * mean) / variance;
    };
    // A lowest bit whose statistics change within the window (silence giving way to audio)
    // correlates at every lag; only the excess over unrelated lags counts
    double baseline[std::size(BASELINE_LAGS)];
    for (size_t i = 0; i < std::size(BASELINE_LAGS); i++)
      baseline[i] = correlation(BASELINE_LAGS[i]);
    std::sort(std::begin(baseline), std::end(baseline));
    scores.push_back(correlation(lag) - baseline[std::size(BASELINE_LAGS) / 2]);
  }
  // most channels must be scorable, so a single noisy channel cannot decide
  if (scores.empty() || scores.size() * 2 < lsb.size())
    return std::numeric_limits<double>::quiet_NaN();
  std::sort(scores.begin(), scores.end());
  const size_t m = scores.size();
  return m % 2 ? scores[m / 2] : (scores[m / 2 - 1] + scores[m / 2]) / 2.0;
}