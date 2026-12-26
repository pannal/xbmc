/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <vector>

/*!
 * \brief Keeps float PCM within full scale without audible distortion.
 *
 * It delays the audio by 1.5 ms, so that it can turn a peak down before the peak is there. All
 * channels get the same gain. Audio within full scale is delayed, but not changed. While it is on,
 * a sample that is not a number becomes silence.
 */
class CAELookAheadLimiter
{
public:
  void SetFormat(unsigned int sampleRate, unsigned int channels);

  /*!
   * \brief The audio to come does not continue the audio so far, and is limited or not from its
   * first sample.
   */
  void Reset(bool on);

  /*!
   * \brief Limit \p frames frames, interleaved or with one plane per channel. When \p on changes,
   * the delayed and the direct audio are faded into each other.
   */
  void Process(
      float** data, unsigned int planes, unsigned int channels, unsigned int frames, bool on);

private:
  struct Peak
  {
    uint64_t frame;
    double gain; //!< what brings it to full scale
  };

  double GetGain(float peak);

  unsigned int m_channels{0};
  unsigned int m_length{0}; //!< of the look-ahead, in frames
  unsigned int m_hold{0}; //!< how long a peak counts, in frames
  double m_release{0.0};
  unsigned int m_fadeLength{0};
  unsigned int m_fade{0}; //!< 0 is off, m_fadeLength is on

  uint64_t m_frame{0};
  unsigned int m_position{0}; //!< in both of the next two
  std::vector<float> m_delay;
  std::vector<double> m_gains;
  double m_gainSum{0.0};
  unsigned int m_reduced{0}; //!< how many of m_gains are below 1
  double m_gain{1.0};

  std::vector<Peak> m_peaks; //!< a ring of m_hold, with the peaks that count, the highest first
  unsigned int m_firstPeak{0};
  unsigned int m_peakCount{0};
};
