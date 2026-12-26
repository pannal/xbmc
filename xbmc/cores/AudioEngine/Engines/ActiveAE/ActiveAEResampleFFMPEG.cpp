/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/Utils/AEUtil.h"
#include "ActiveAEResampleFFMPEG.h"
#include "ServiceBroker.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/log.h"

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

using namespace ActiveAE;

CActiveAEResampleFFMPEG::CActiveAEResampleFFMPEG()
{
  m_pContext = NULL;
  m_doesResample = false;
}

CActiveAEResampleFFMPEG::~CActiveAEResampleFFMPEG()
{
  swr_free(&m_pContext);
}

void CActiveAEResampleFFMPEG::BuildStereoUpmixMatrix(const AVChannel* outChannels,
                                                     int dstChannels,
                                                     double (&matrix)[AE_CH_MAX][AE_CH_MAX])
{
  std::memset(matrix, 0, sizeof(matrix));
  if (!outChannels || dstChannels <= 0)
    return;

  const int count = std::min(dstChannels, static_cast<int>(AE_CH_MAX));
  bool hasFrontLeft = false;
  bool hasFrontRight = false;
  bool hasCenter = false;
  int leftSurrounds = 0;
  int rightSurrounds = 0;

  for (int out = 0; out < count; ++out)
  {
    switch (outChannels[out])
    {
      case AV_CHAN_FRONT_LEFT:
        hasFrontLeft = true;
        break;
      case AV_CHAN_FRONT_RIGHT:
        hasFrontRight = true;
        break;
      case AV_CHAN_FRONT_CENTER:
        hasCenter = true;
        break;
      case AV_CHAN_SIDE_LEFT:
      case AV_CHAN_BACK_LEFT:
        ++leftSurrounds;
        break;
      case AV_CHAN_SIDE_RIGHT:
      case AV_CHAN_BACK_RIGHT:
        ++rightSurrounds;
        break;
      default:
        break;
    }
  }

  // Conserve acoustic power per stereo side (sum of squared gains == 1.0) and
  // leave LFE at 0.0 so receiver/soundbar bass management drives the subwoofer
  // without +10 dB LFE gain or unfiltered full-band injection. When surrounds
  // exist (4.x-7.x), split power 60% front / 40% surrounds and leave Center at
  // 0.0 to preserve stereo imaging and avoid soundbar comb-filtering. On 3.0/3.1
  // (no surrounds), use a passive constant-power LCR split instead.
  constexpr double kFrontPowerShare = 0.60;
  constexpr double kSurroundPowerShare = 0.40;

  double frontLeftGain = 0.0;
  double surrLeftGain = 0.0;
  if (hasFrontLeft && leftSurrounds > 0)
  {
    frontLeftGain = std::sqrt(kFrontPowerShare);
    surrLeftGain = std::sqrt(kSurroundPowerShare / leftSurrounds);
  }
  else if (hasFrontLeft)
  {
    frontLeftGain = 1.0;
  }
  else if (leftSurrounds > 0)
  {
    surrLeftGain = std::sqrt(1.0 / leftSurrounds);
  }

  double frontRightGain = 0.0;
  double surrRightGain = 0.0;
  if (hasFrontRight && rightSurrounds > 0)
  {
    frontRightGain = std::sqrt(kFrontPowerShare);
    surrRightGain = std::sqrt(kSurroundPowerShare / rightSurrounds);
  }
  else if (hasFrontRight)
  {
    frontRightGain = 1.0;
  }
  else if (rightSurrounds > 0)
  {
    surrRightGain = std::sqrt(1.0 / rightSurrounds);
  }

  double centerGain = 0.0;
  if (leftSurrounds == 0 && rightSurrounds == 0 && hasCenter && hasFrontLeft && hasFrontRight)
  {
    centerGain = 0.5 * std::sqrt(0.5);
    const double frontLcrGain = std::sqrt(1.0 - centerGain * centerGain);
    frontLeftGain = frontLcrGain;
    frontRightGain = frontLcrGain;
  }

  for (int out = 0; out < count; ++out)
  {
    switch (outChannels[out])
    {
      case AV_CHAN_FRONT_LEFT:
        matrix[out][0] = frontLeftGain;
        break;
      case AV_CHAN_FRONT_RIGHT:
        matrix[out][1] = frontRightGain;
        break;
      case AV_CHAN_SIDE_LEFT:
      case AV_CHAN_BACK_LEFT:
        matrix[out][0] = surrLeftGain;
        break;
      case AV_CHAN_SIDE_RIGHT:
      case AV_CHAN_BACK_RIGHT:
        matrix[out][1] = surrRightGain;
        break;
      case AV_CHAN_FRONT_CENTER:
        matrix[out][0] = centerGain;
        matrix[out][1] = centerGain;
        break;
      default:
        break;
    }
  }
}

bool CActiveAEResampleFFMPEG::Init(SampleConfig dstConfig,
                                   SampleConfig srcConfig,
                                   bool upmix,
                                   bool normalize,
                                   double centerMix,
                                   double surroundMix,
                                   CAEChannelInfo* remapLayout,
                                   AEQuality quality,
                                   bool force_resample,
                                   float sublevel)
{
  m_dst_chan_layout = dstConfig.channel_layout;
  m_dst_channels = dstConfig.channels;
  m_dst_rate = dstConfig.sample_rate;
  m_dst_fmt = dstConfig.fmt;
  m_dst_bits = dstConfig.bits_per_sample;
  m_dst_dither_bits = dstConfig.dither_bits;
  m_src_chan_layout = srcConfig.channel_layout;
  m_src_channels = srcConfig.channels;
  m_src_rate = srcConfig.sample_rate;
  m_src_fmt = srcConfig.fmt;
  m_src_bits = srcConfig.bits_per_sample;
  m_src_dither_bits = srcConfig.dither_bits;

  if (m_src_rate != m_dst_rate)
    m_doesResample = true;

  if (m_dst_chan_layout == 0)
  {
    AVChannelLayout layout = {};
    av_channel_layout_default(&layout, m_dst_channels);
    m_dst_chan_layout = layout.u.mask;
    av_channel_layout_uninit(&layout);
  }
  if (m_src_chan_layout == 0)
  {
    AVChannelLayout layout = {};
    av_channel_layout_default(&layout, m_src_channels);
    m_src_chan_layout = layout.u.mask;
    av_channel_layout_uninit(&layout);
  }

  // fold the centre boost into centerMix before any matrix construction;
  // swresample ignores center_mix_level once a custom matrix has been set
  // via swr_set_matrix, so the LFE-redirect matrix below must see it too
  double boost_center = CServiceBroker::GetSettingsComponent()->GetSettings()->GetNumber(
      CSettings::SETTING_AUDIOOUTPUT_BOOSTCENTER);
  if (boost_center > 0.0)
    centerMix = pow(10.0, (boost_center - 3.0) / 20.0);

  AVChannelLayout dstChLayout = {};
  AVChannelLayout srcChLayout = {};

  bool hasMatrix = false;
  if (remapLayout)
  {
    // one-to-one mapping of channels
    // remapLayout is the layout of the sink, if the channel is in our src layout
    // the channel is mapped by setting coef 1.0
    memset(m_rematrix, 0, sizeof(m_rematrix));
    m_dst_chan_layout = 0;
    for (unsigned int out=0; out<remapLayout->Count(); out++)
    {
      m_dst_chan_layout += static_cast<uint64_t>(1) << out;
      int idx = CAEUtil::GetAVChannelIndex((*remapLayout)[out], m_src_chan_layout);
      if (idx >= 0)
      {
        m_rematrix[out][idx] = 1.0;
      }
    }
    hasMatrix = true;
  }
  // stereo upmix
  else if (upmix && m_src_channels == 2 && m_dst_channels > 2)
  {
    av_channel_layout_from_mask(&dstChLayout, m_dst_chan_layout);
    const int dstChannels = std::min(m_dst_channels, static_cast<int>(AE_CH_MAX));
    AVChannel outChannels[AE_CH_MAX];
    for (int out = 0; out < dstChannels; ++out)
      outChannels[out] = av_channel_layout_channel_from_index(&dstChLayout, out);
    BuildStereoUpmixMatrix(outChannels, dstChannels, m_rematrix);

    hasMatrix = true;
    av_channel_layout_uninit(&dstChLayout);
  }
  // LFE downmix redirect to Front L/R
  else if (sublevel > 0.0f &&
           (m_src_chan_layout & AV_CH_LOW_FREQUENCY) &&
           !(m_dst_chan_layout & AV_CH_LOW_FREQUENCY))
  {
    int lfeMixTo = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
        CSettings::SETTING_AUDIOOUTPUT_LFEMIXTO);
    if (lfeMixTo == 1)
    {
      memset(m_rematrix, 0, sizeof(m_rematrix));
      av_channel_layout_from_mask(&dstChLayout, m_dst_chan_layout);
      av_channel_layout_from_mask(&srcChLayout, m_src_chan_layout);

      for (int out = 0; out < m_dst_channels; out++)
      {
        AVChannel outChan = av_channel_layout_channel_from_index(&dstChLayout, out);
        for (int in = 0; in < m_src_channels; in++)
        {
          AVChannel inChan = av_channel_layout_channel_from_index(&srcChLayout, in);

          if (inChan == outChan)
          {
            m_rematrix[out][in] = 1.0;
          }
          else if (av_channel_layout_index_from_channel(&dstChLayout, inChan) >= 0)
          {
            // input channel exists in output, handled by its own output row
          }
          else if (inChan == AV_CHAN_LOW_FREQUENCY)
          {
            // Duplicate the LFE into both fronts at the standard -3 dB
            // (1/sqrt(2)) per-speaker weight, matching the auto-matrix
            // "Default" path (swresample build_matrix) and the surround
            // channels above, so the slider means the same thing in both
            // LFE-downmix-target modes.
            if (outChan == AV_CHAN_FRONT_LEFT || outChan == AV_CHAN_FRONT_RIGHT)
              m_rematrix[out][in] = static_cast<double>(sublevel) * M_SQRT1_2;
          }
          else
          {
            // standard downmix for other orphaned input channels
            switch (inChan)
            {
              case AV_CHAN_FRONT_CENTER:
                if (outChan == AV_CHAN_FRONT_LEFT || outChan == AV_CHAN_FRONT_RIGHT)
                  m_rematrix[out][in] = centerMix;
                break;
              case AV_CHAN_BACK_LEFT:
              case AV_CHAN_SIDE_LEFT:
                if (outChan == AV_CHAN_FRONT_LEFT)
                  m_rematrix[out][in] = surroundMix;
                break;
              case AV_CHAN_BACK_RIGHT:
              case AV_CHAN_SIDE_RIGHT:
                if (outChan == AV_CHAN_FRONT_RIGHT)
                  m_rematrix[out][in] = surroundMix;
                break;
              default:
                break;
            }
          }
        }
      }

      // swresample only normalizes its own auto matrix, not one supplied
      // through swr_set_matrix; mirror the rematrix_maxval handling below
      if ((m_dst_fmt == AV_SAMPLE_FMT_FLT || m_dst_fmt == AV_SAMPLE_FMT_FLTP) && normalize)
      {
        double maxRowSum = 0.0;
        for (int out = 0; out < m_dst_channels; out++)
        {
          double sum = 0.0;
          for (int in = 0; in < m_src_channels; in++)
            sum += fabs(m_rematrix[out][in]);
          if (sum > maxRowSum)
            maxRowSum = sum;
        }
        if (maxRowSum > 1.0)
        {
          for (int out = 0; out < m_dst_channels; out++)
            for (int in = 0; in < m_src_channels; in++)
              m_rematrix[out][in] /= maxRowSum;
        }
      }

      hasMatrix = true;
      av_channel_layout_uninit(&dstChLayout);
      av_channel_layout_uninit(&srcChLayout);
    }
  }

  av_channel_layout_from_mask(&dstChLayout, m_dst_chan_layout);
  av_channel_layout_from_mask(&srcChLayout, m_src_chan_layout);

  int ret = swr_alloc_set_opts2(&m_pContext, &dstChLayout, m_dst_fmt, m_dst_rate, &srcChLayout,
                                m_src_fmt, m_src_rate, 0, NULL);

  if (ret)
  {
    CLog::Log(LOGERROR, "CActiveAEResampleFFMPEG::Init - create context failed");
    return false;
  }

  if (sublevel > 0.0f)
    av_opt_set_double(m_pContext, "lfe_mix_level", static_cast<double>(sublevel), 0);

  if (hasMatrix)
  {
    if (swr_set_matrix(m_pContext, reinterpret_cast<const double*>(m_rematrix), AE_CH_MAX) < 0)
    {
      CLog::Log(LOGERROR, "CActiveAEResampleFFMPEG::Init - setting channel matrix failed");
      return false;
    }
  }

  if (quality == AE_QUALITY_HIGH)
  {
    av_opt_set_double(m_pContext, "cutoff", 1.0, 0);
    av_opt_set_int(m_pContext, "filter_size", 256, 0);
  }
  else if (quality == AE_QUALITY_MID)
  {
    // 0.97 is default cutoff so use (1.0 - 0.97) / 2.0 + 0.97
    av_opt_set_double(m_pContext, "cutoff", 0.985, 0);
    av_opt_set_int(m_pContext, "filter_size", 64, 0);
  }
  else if (quality == AE_QUALITY_LOW)
  {
    av_opt_set_double(m_pContext, "cutoff", 0.97, 0);
    av_opt_set_int(m_pContext, "filter_size", 32, 0);
  }

  if (m_dst_fmt == AV_SAMPLE_FMT_S32 || m_dst_fmt == AV_SAMPLE_FMT_S32P)
  {
    av_opt_set_int(m_pContext, "output_sample_bits", m_dst_bits, 0);
  }

  // tell resampler to normalize downmix matrix so output does not exceed 1.0
  // not required for sink stage (remapLayout == true)
  if ((m_dst_fmt == AV_SAMPLE_FMT_FLT || m_dst_fmt == AV_SAMPLE_FMT_FLTP) &&
      !remapLayout && normalize)
  {
    av_opt_set_double(m_pContext, "rematrix_maxval", 1.0, 0);
  }

  av_opt_set_double(m_pContext, "center_mix_level", centerMix, 0);

  av_opt_set_double(m_pContext, "surround_mix_level", surroundMix, 0);

  if(swr_init(m_pContext) < 0)
  {
    CLog::Log(LOGERROR, "CActiveAEResampleFFMPEG::Init - init resampler failed");
    return false;
  }
  return true;
}

int CActiveAEResampleFFMPEG::Resample(uint8_t **dst_buffer, int dst_samples, uint8_t **src_buffer, int src_samples, double ratio)
{
  int delta = 0;
  int distance = 0;
  if (ratio != 1.0)
  {
    delta = (src_samples*ratio-src_samples)*m_dst_rate/m_src_rate;
    distance = src_samples*m_dst_rate/m_src_rate;
    m_doesResample = true;
  }

  if (m_doesResample)
  {
    if (swr_set_compensation(m_pContext, delta, distance) < 0)
    {
      CLog::Log(LOGERROR, "CActiveAEResampleFFMPEG::Resample - set compensation failed");
      return -1;
    }
  }

  //! @bug libavresample isn't const correct
  int ret = swr_convert(m_pContext, dst_buffer, dst_samples, const_cast<const uint8_t**>(src_buffer), src_samples);
  if (ret < 0)
  {
    CLog::Log(LOGERROR, "CActiveAEResampleFFMPEG::Resample - resample failed");
    return -1;
  }

  // special handling for S24 formats which are carried in S32
  if (m_dst_fmt == AV_SAMPLE_FMT_S32 || m_dst_fmt == AV_SAMPLE_FMT_S32P)
  {
    // S24NE3
    if (m_dst_bits == 24 && m_dst_dither_bits == -8)
    {
      int planes = av_sample_fmt_is_planar(m_dst_fmt) ? m_dst_channels : 1;
      int samples = ret * m_dst_channels / planes;
      uint8_t *src, *dst;
      for (int i=0; i<planes; i++)
      {
        src = dst = dst_buffer[i];
        for (int j=0; j<samples; j++)
        {
#ifndef WORDS_BIGENDIAN
          src++;
#endif
          *dst++ = *src++;
          *dst++ = *src++;
          *dst++ = *src++;
#ifdef WORDS_BIGENDIAN
          src++;
#endif
        }
      }
    }
    // shift bits if destination format requires it, swr_resamples aligns to the left
    // Example:
    // ALSA uses SNE24NE that means 24 bit load in 32 bit package and 0 dither bits
    // WASAPI uses SNE24NEMSB which is 24 bit load in 32 bit package and 8 dither bits
    // dither bits are always assumed from the right
    // FFmpeg internally calculates with S24NEMSB which means, that we need to shift the
    // data 8 bits to the right in order to get the correct alignment of 0 dither bits
    // if we want to use ALSA as output. For WASAPI nothing had to be done.
    // SNE24NEMSB 1 1 1 0 >> 8 = 0 1 1 1 = SNE24NE
    else if (m_dst_bits != 32 && (m_dst_dither_bits + m_dst_bits) != 32)
    {
      int planes = av_sample_fmt_is_planar(m_dst_fmt) ? m_dst_channels : 1;
      int samples = ret * m_dst_channels / planes;
      for (int i=0; i<planes; i++)
      {
        uint32_t* buf = (uint32_t*)dst_buffer[i];
        for (int j=0; j<samples; j++)
        {
          *buf = *buf >> (32 - m_dst_bits - m_dst_dither_bits);
          buf++;
        }
      }
    }
  }
  return ret;
}

int64_t CActiveAEResampleFFMPEG::GetDelay(int64_t base)
{
  return swr_get_delay(m_pContext, base);
}

int CActiveAEResampleFFMPEG::GetBufferedSamples()
{
  return av_rescale_rnd(swr_get_delay(m_pContext, m_src_rate),
                                    m_dst_rate, m_src_rate, AV_ROUND_UP);
}

int CActiveAEResampleFFMPEG::CalcDstSampleCount(int src_samples, int dst_rate, int src_rate)
{
  return av_rescale_rnd(src_samples, dst_rate, src_rate, AV_ROUND_UP);
}

int CActiveAEResampleFFMPEG::GetSrcBufferSize(int samples)
{
  return av_samples_get_buffer_size(NULL, m_src_channels, samples, m_src_fmt, 1);
}

int CActiveAEResampleFFMPEG::GetDstBufferSize(int samples)
{
  return av_samples_get_buffer_size(NULL, m_dst_channels, samples, m_dst_fmt, 1);
}
