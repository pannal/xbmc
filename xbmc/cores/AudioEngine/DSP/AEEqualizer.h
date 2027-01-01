/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AEEqualizerConfig.h"
#include "AELookAheadLimiter.h"
#include "cores/AudioEngine/Utils/AEChannelInfo.h"

#include <memory>
#include <vector>

/*!
 * \brief A parametric equalizer for float PCM, with a limiter for what it adds.
 *
 * A setup that would raise the level at any frequency is turned down until it does not. The
 * limiter is for the rest: filters shift the phases of a sound, which can make its peaks higher.
 *
 * A new setup is faded in over the old one while the audio runs, so it can be changed at any time.
 * An object is not thread safe, it belongs to the audio engine's thread. The static functions can
 * be called from any thread.
 */
class CAEEqualizer
{
public:
  /*!
   * \brief Use another setup, or none with a null pointer. During a fade it waits for that fade
   * to end, and only the newest one waits.
   */
  void SetConfig(std::shared_ptr<const AEEqualizerConfig> config);

  /*!
   * \brief The format of the audio to come. Does nothing when it is the current one.
   */
  void SetFormat(unsigned int sampleRate, const CAEChannelInfo& layout);

  /*!
   * \brief The audio to come does not continue the audio so far.
   */
  void Reset();

  /*!
   * \brief Filter \p frames frames, interleaved or with one plane per channel.
   */
  void Process(float** data, unsigned int planes, unsigned int channels, unsigned int frames);

  /*!
   * \brief Keep what \ref Process returned, and any gain applied to it since, within full scale.
   */
  void Limit(float** data, unsigned int planes, unsigned int channels, unsigned int frames);

  /*!
   * \brief The gains in dB that \p config gives each channel of \p layout at \p frequencies,
   * without what \ref GetHeadroom takes away. One is minus infinity where nothing gets through.
   */
  static std::vector<std::vector<double>> GetResponse(const AEEqualizerConfig& config,
                                                      unsigned int sampleRate,
                                                      const CAEChannelInfo& layout,
                                                      const std::vector<double>& frequencies);

  /*!
   * \brief How many dB all channels are turned down, so that \p config raises the level nowhere.
   */
  static double GetHeadroom(const AEEqualizerConfig& config,
                            unsigned int sampleRate,
                            const CAEChannelInfo& layout);

  /*!
   * \brief How many dB louder films and music get on average with \p config, \ref GetHeadroom
   * included. It depends on the sound: about 1 dB more or less is usual.
   */
  static double GetLoudness(const AEEqualizerConfig& config,
                            unsigned int sampleRate,
                            const CAEChannelInfo& layout);

  /*!
   * \brief The names one more filter in \p config can use for the channels of \p layout. The back
   * pair of 5.1 sound goes by SL and SR if \p config has anything for those, because what is for
   * RL and RR is ignored then.
   */
  static AEEqualizerChannels GetChannelNames(const AEEqualizerConfig& config,
                                             const CAEChannelInfo& layout);

private:
  struct Filter
  {
    AEEqualizerBand band;
    double b0, b1, b2, a1, a2; // normalized to a0 = 1
    double s1{0.0};
    double s2{0.0};
  };

  struct Channel
  {
    double gain{1.0};
    std::vector<Filter> filters;
  };

  struct Chain
  {
    std::shared_ptr<const AEEqualizerConfig> config;
    std::vector<Channel> channels;
  };

  class Response;

  static Chain MakeChain(std::shared_ptr<const AEEqualizerConfig> config,
                         unsigned int sampleRate,
                         const CAEChannelInfo& layout,
                         const Chain& old);
  static Chain MakeChainToPlay(std::shared_ptr<const AEEqualizerConfig> config,
                               unsigned int sampleRate,
                               const CAEChannelInfo& layout,
                               const Chain& old = {});
  static const Filter* FindFilter(const Chain& chain, const AEEqualizerBand& band);
  static bool MakeFilter(const AEEqualizerBand& band, unsigned int sampleRate, Filter& filter);
  static void MatchDesign(unsigned int sampleRate, Filter& filter);
  static bool HasSameResponse(const Channel& a, const Channel& b);
  static double GetPeakGain(const Chain& chain, unsigned int sampleRate);
  static void KeepMemory(const std::vector<Filter>& from, std::vector<Filter>& to);
  static void Run(Channel& channel, const double* in, double* out, unsigned int frames);

  void StartFade(std::shared_ptr<const AEEqualizerConfig> config);

  unsigned int m_sampleRate{0};
  CAEChannelInfo m_layout;

  Chain m_chain;
  Chain m_oldChain; //!< what the current one is faded in over
  unsigned int m_fadeLength{0}; //!< in frames
  unsigned int m_fadePosition{0};
  bool m_fading{false};
  bool m_hasNext{false};
  std::shared_ptr<const AEEqualizerConfig> m_next;

  CAELookAheadLimiter m_limiter;
};
