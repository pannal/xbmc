/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <string>
#include <vector>

/*!
 * \brief The channels a filter or a gain applies to, by their Equalizer APO names (L, R, C, LFE,
 * RL, RR, RC, SL, SR) or 1-based numbers. Empty means every channel.
 */
using AEEqualizerChannels = std::vector<std::string>;

/*!
 * \brief One filter of a parametric equalizer.
 */
struct AEEqualizerBand
{
  enum class Type
  {
    PEAKING,
    LOW_SHELF,
    HIGH_SHELF,
    LOW_PASS,
    HIGH_PASS,
    FIRST_ORDER_LOW_PASS,
    FIRST_ORDER_HIGH_PASS,
    BAND_PASS,
    NOTCH,
    ALL_PASS,
  };

  bool enabled{true};
  Type type{Type::PEAKING};
  double frequency{1000.0}; //!< Hz; the centre of a shelf's slope, never its corner
  double gain{0.0}; //!< dB; only used if \ref HasGain
  double width{1.0}; //!< Q, or the bandwidth in octaves; only used if \ref HasWidth
  bool octaves{false}; //!< \ref width is a bandwidth; never set for a shelf
  AEEqualizerChannels channels;

  bool IsShelf() const { return type == Type::LOW_SHELF || type == Type::HIGH_SHELF; }
  bool HasGain() const { return type == Type::PEAKING || IsShelf(); }
  bool HasWidth() const
  {
    return type != Type::FIRST_ORDER_LOW_PASS && type != Type::FIRST_ORDER_HIGH_PASS;
  }

  bool operator==(const AEEqualizerBand& rhs) const
  {
    return enabled == rhs.enabled && type == rhs.type && frequency == rhs.frequency &&
           gain == rhs.gain && width == rhs.width && octaves == rhs.octaves &&
           channels == rhs.channels;
  }
  bool operator!=(const AEEqualizerBand& rhs) const { return !(*this == rhs); }
};

/*!
 * \brief A complete equalizer setup. Handed to the audio engine as an immutable object.
 */
struct AEEqualizerConfig
{
  struct ChannelGain
  {
    double gain{0.0}; //!< dB
    AEEqualizerChannels channels;

    bool operator==(const ChannelGain& rhs) const
    {
      return gain == rhs.gain && channels == rhs.channels;
    }
  };

  double preamp{0.0}; //!< dB, on every channel
  std::vector<ChannelGain> channelPreamps; //!< in addition to \ref preamp
  std::vector<AEEqualizerBand> bands;

  bool operator==(const AEEqualizerConfig& rhs) const
  {
    return preamp == rhs.preamp && channelPreamps == rhs.channelPreamps && bands == rhs.bands;
  }
  bool operator!=(const AEEqualizerConfig& rhs) const { return !(*this == rhs); }
};
