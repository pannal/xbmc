/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "StreamUtils.h"

#include "utils/StringUtils.h"

extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavcodec/defs.h>
#include <libavutil/channel_layout.h>
}

namespace
{
/*
 * The DTS:X alternate-profile syncwords that carry an object declaration are
 * 0xF14000D0 through 0xF14000D4, and ffmpeg reports the low nibble of whichever
 * one it saw. Those five values are the whole range a declaration can arrive in.
 */
constexpr int DTSX_SYNCWORD_NIBBLE_MIN = 0;
constexpr int DTSX_SYNCWORD_NIBBLE_MAX = 4;
constexpr int DTSX_LEVEL_NIBBLE_MASK = 0x0F;

/*
 * Above the nibble goes what the element's own payload says about the channel
 * sets it carries: 0x10 that the byte naming them was read, 0x20 that the
 * height quartet is among them. These are dca.h's DCA_X_LEVEL_SETS_READ and
 * DCA_X_LEVEL_HEIGHTS, which ffmpeg does not install.
 */
constexpr int DTSX_LEVEL_SETS_READ = 0x10;
constexpr int DTSX_LEVEL_HEIGHTS = 0x20;
constexpr int DTSX_LEVEL_KNOWN_BITS =
    DTSX_LEVEL_NIBBLE_MASK | DTSX_LEVEL_SETS_READ | DTSX_LEVEL_HEIGHTS;

// The heights DTS:X puts over its bed when it puts any: four, top front and top
// back pairs, in every presentation read so far.
constexpr int DTSX_HEIGHT_CHANNELS = 4;

/*
 * An Auro-3D level is the mask of streams its layout places. Stream 3 is the
 * LFE and streams 9 through 14 are the heights, so everything else set is the
 * floor - which is all it takes to count the channels and name the
 * presentation.
 */
constexpr int AURO3D_LFE_STREAM_MASK = 1 << 3;
constexpr int AURO3D_HEIGHT_STREAM_MASK = 0x3F << 9;

// The LFE and height speakers of an ffmpeg channel mask.
constexpr uint64_t CHANNEL_MASK_LFE = AV_CH_LOW_FREQUENCY | AV_CH_LOW_FREQUENCY_2;
constexpr uint64_t CHANNEL_MASK_HEIGHTS =
#ifdef AV_CH_TOP_SURROUND_LEFT
    AV_CH_TOP_SURROUND_LEFT | AV_CH_TOP_SURROUND_RIGHT |
#endif
    AV_CH_TOP_CENTER | AV_CH_TOP_FRONT_LEFT | AV_CH_TOP_FRONT_CENTER | AV_CH_TOP_FRONT_RIGHT |
    AV_CH_TOP_BACK_LEFT | AV_CH_TOP_BACK_CENTER | AV_CH_TOP_BACK_RIGHT | AV_CH_TOP_SIDE_LEFT |
    AV_CH_TOP_SIDE_RIGHT;

int CountBits(uint64_t mask)
{
  int bits = 0;
  for (; mask; mask &= mask - 1)
    ++bits;
  return bits;
}

/*
 * The layout mask, or 0 when the stream named no Auro presentation.
 *
 * A level is only ever a layout when the profile says Auro-3D: every codec is
 * free to report whatever it likes there, and DTS:X reports its object count in
 * the same field. A layout with nothing overhead is rejected too - an
 * Auro-Codec frame can carry an ordinary 5.1 with no height layer, and that is
 * not a presentation to name.
 */
int Auro3DLayoutMask(int profile, int level)
{
  if (!StreamUtils::IsAuro3DProfile(profile) || level <= 0)
    return 0;

  return (level & AURO3D_HEIGHT_STREAM_MASK) ? level : 0;
}
} // unnamed namespace

int StreamUtils::GetCodecPriority(const std::string &codec)
{
  /*
   * Technically flac, truehd, and dtshd_ma are equivalently good as they're all lossless. However,
   * ffmpeg can't decode dtshd_ma losslessy yet.
   *
   * The DTS extensions sit either side of Dolby Digital Plus: extended surround and 96kHz/24-bit
   * outrank it at the bitrates they ship at, while DTS Express was built for low bitrate secondary
   * audio and ranks below Dolby Digital. A name with no entry here scores 0, which is meant for a
   * codec nobody listed rather than a common one, so every name GetCodecName() returns wants an
   * entry - the AAC profiles it returns still have none and fall into that 0.
   *
   * Auro-3D and the MA form of DTS:X are spatial extensions over the same lossless carrier and
   * tie. The HRA form of DTS:X remains at its lossy carrier's priority: spatial metadata does not
   * turn High Resolution Audio into Master Audio.
   */
  if (codec == "truehd_atmos") // Dolby TrueHD with Atmos
    return 13;
  if (codec == "dtshd_ma_x_imax") // DTS:X IMAX Enhanced
    return 12;
  if (codec == "dtshd_ma_x") // DTS:X
    return 11;
  if (codec == "dtshd_ma_auro3d") // Auro-3D carried in DTS-HD MA
    return 11;
  if (codec == "flac") // Lossless FLAC
    return 10;
  if (codec == "truehd") // Dolby TrueHD
    return 9;
  if (codec == "dtshd_ma") // DTS-HD Master Audio (previously known as DTS++)
    return 8;
  if (codec == "dtshd_hra") // DTS-HD High Resolution Audio
    return 7;
  if (codec == "dtshd_hra_x") // DTS:X carried in DTS-HD High Resolution Audio
    return 7;
  if (codec == "eac3_ddp_atmos") // Dolby Digital Plus with Atmos
    return 6;
  if (codec == "dts_es") // DTS Extended Surround
    return 5;
  if (codec == "dts_96_24") // DTS 96kHz/24-bit
    return 5;
  if (codec == "eac3") // Dolby Digital Plus
    return 4;
  if (codec == "dca") // DTS
    return 3;
  if (codec == "ac3") // Dolby Digital
    return 2;
  if (codec == "dts_express") // DTS Express, low bitrate secondary audio
    return 1;
  return 0;
}

std::string StreamUtils::GetCodecName(int codecId, int profile)
{
  std::string codecName;

  if (codecId == AV_CODEC_ID_DTS)
  {
    if (profile == AV_PROFILE_DTS_HD_MA)
      codecName = "dtshd_ma";
    else if (profile == AV_PROFILE_DTS_HD_MA_X)
      codecName = "dtshd_ma_x";
    else if (profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
      codecName = "dtshd_ma_x_imax";
    else if (profile == AV_PROFILE_DTS_HD_MA_AURO3D)
      codecName = "dtshd_ma_auro3d";
    else if (profile == AV_PROFILE_DTS_HD_HRA_X)
      codecName = "dtshd_hra_x";
    else if (profile == AV_PROFILE_DTS_HD_HRA)
      codecName = "dtshd_hra";
    else if (profile == AV_PROFILE_DTS_ES)
      codecName = "dts_es";
    else if (profile == AV_PROFILE_DTS_96_24)
      codecName = "dts_96_24";
    else if (profile == AV_PROFILE_DTS_EXPRESS)
      codecName = "dts_express";
    else
      codecName = "dca";

    return codecName;
  }

  if (codecId == AV_CODEC_ID_AAC)
  {
    switch (profile)
    {
      case AV_PROFILE_AAC_LOW:
      case AV_PROFILE_MPEG2_AAC_LOW:
        codecName = "aac_lc";
        break;
      case AV_PROFILE_AAC_HE:
      case AV_PROFILE_MPEG2_AAC_HE:
        codecName = "he_aac";
        break;
      case AV_PROFILE_AAC_HE_V2:
        codecName = "he_aac_v2";
        break;
      case AV_PROFILE_AAC_SSR:
        codecName = "aac_ssr";
        break;
      case AV_PROFILE_AAC_LTP:
        codecName = "aac_ltp";
        break;
      default:
        codecName = "aac";
    }
    return codecName;
  }

  if (codecId == AV_CODEC_ID_EAC3 && profile == AV_PROFILE_EAC3_DDP_ATMOS)
    return "eac3_ddp_atmos";

  if (codecId == AV_CODEC_ID_TRUEHD && profile == AV_PROFILE_TRUEHD_ATMOS)
    return "truehd_atmos";

  const AVCodec* codec = avcodec_find_decoder(static_cast<AVCodecID>(codecId));
  if (codec)
    codecName = avcodec_get_name(codec->id);

  return codecName;
}

std::string StreamUtils::GetAudioLayoutName(uint64_t channelMask)
{
  if (!channelMask)
    return {};

  const int lfe = CountBits(channelMask & CHANNEL_MASK_LFE);
  const int heights = CountBits(channelMask & CHANNEL_MASK_HEIGHTS);

  std::string name =
      std::to_string(CountBits(channelMask) - lfe - heights) + "." + std::to_string(lfe);
  if (heights > 0)
    name += "." + std::to_string(heights);
  return name;
}

bool StreamUtils::IsDTSXProfile(int profile)
{
  return profile == AV_PROFILE_DTS_HD_MA_X || profile == AV_PROFILE_DTS_HD_MA_X_IMAX ||
         profile == AV_PROFILE_DTS_HD_HRA_X;
}

int StreamUtils::GetDTSXObjectCount(int profile, int level)
{
  // The level says which variant, the profile says of what, and the level means
  // nothing on its own: every codec is free to report whatever it likes there,
  // and an Auro-3D carrier will report its layout in the very same field.
  if (!IsDTSXProfile(profile))
    return -1;

  // Outside that range the stream carried no object declaration - the older
  // 0x02000850 form, or an ffmpeg without this tree's dca_xll patch, which
  // leaves the level at the AV_LEVEL_UNKNOWN it starts at. Nor is a level with
  // bits set that the patch never sets.
  if (level < 0 || (level & ~DTSX_LEVEL_KNOWN_BITS))
    return -1;

  const int nibble = level & DTSX_LEVEL_NIBBLE_MASK;
  if (nibble < DTSX_SYNCWORD_NIBBLE_MIN || nibble > DTSX_SYNCWORD_NIBBLE_MAX)
    return -1;

  // The nibble is the declaration count less one, as transmitted.
  return nibble + 1;
}

int StreamUtils::GetDTSXHeightCount(int profile, int level)
{
  if (!IsDTSXProfile(profile))
    return -1;

  // No object element at all: the 0x02000850 form, very nearly every DTS:X
  // release, whose matrix puts the two height pairs over the bed.
  if (level == AV_LEVEL_UNKNOWN)
    return DTSX_HEIGHT_CHANNELS;

  // An element, but no word on what it carries. The same object count arrives
  // over 7.1.4 and over a 5.1 with no heights at all, so it is left unsaid.
  if (GetDTSXObjectCount(profile, level) < 0 || !(level & DTSX_LEVEL_SETS_READ))
    return -1;

  return (level & DTSX_LEVEL_HEIGHTS) ? DTSX_HEIGHT_CHANNELS : 0;
}

bool StreamUtils::IsAuro3DProfile(int profile)
{
  return profile == AV_PROFILE_DTS_HD_MA_AURO3D;
}

int StreamUtils::GetAuro3DChannelCount(int profile, int level)
{
  const int mask = Auro3DLayoutMask(profile, level);

  return mask ? CountBits(mask) : -1;
}

std::string StreamUtils::GetAuro3DLayoutName(int profile, int level)
{
  const int mask = Auro3DLayoutMask(profile, level);
  if (!mask)
    return {};

  // Auro's number counts the speakers a room needs: the floor and the heights
  // together before the dot, the LFE after it. So 5.1 with six heights is Auro
  // 11.1, and so is 7.1 with four.
  const int lfe = (mask & AURO3D_LFE_STREAM_MASK) ? 1 : 0;

  return StringUtils::Format("Auro {}.{}", CountBits(mask) - lfe, lfe);
}
