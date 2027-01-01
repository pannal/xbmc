/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AELookAheadLimiter.h"

#include <algorithm>
#include <cmath>

namespace
{
constexpr double LOOK_AHEAD = 0.0015; // seconds, as all of these
constexpr double HOLD = 0.03; // longer than half a period of 20 Hz: the gain does not follow a wave
constexpr double RELEASE = 0.2;
constexpr double FADE = 0.02;
} // unnamed namespace

void CAELookAheadLimiter::SetFormat(unsigned int sampleRate, unsigned int channels)
{
  m_channels = channels;
  m_length = std::max(1u, static_cast<unsigned int>(sampleRate * LOOK_AHEAD));
  m_hold = m_length + static_cast<unsigned int>(sampleRate * HOLD);
  m_release = 1.0 - std::exp(-1.0 / (sampleRate * RELEASE));
  m_fadeLength = std::max(1u, static_cast<unsigned int>(sampleRate * FADE));
  m_peaks.resize(m_hold);
  Reset(false);
}

void CAELookAheadLimiter::Reset(bool on)
{
  m_fade = on ? m_fadeLength : 0;
  m_frame = 0;
  m_position = 0;
  m_delay.assign(static_cast<size_t>(m_length) * m_channels, 0.0f);
  m_gains.assign(m_length, 1.0);
  m_gainSum = m_length;
  m_reduced = 0;
  m_gain = 1.0;
  m_firstPeak = 0;
  m_peakCount = 0;
}

/*!
 * \brief The gain for the oldest frame in the delay, given the peak of the newest one.
 *
 * It is the mean of the last m_length values of m_gain. Each of those is low enough for that
 * oldest frame, because its peak counted for all of them. So is their mean, and it moves smoothly.
 */
double CAELookAheadLimiter::GetGain(float peak)
{
  const auto at = [this](unsigned int index) -> Peak&
  { return m_peaks[(m_firstPeak + index) % m_hold]; };

  // First make room: with the new one there can be as many as frames that count.
  if (m_peakCount > 0 && at(0).frame + m_hold <= m_frame)
  {
    m_firstPeak = (m_firstPeak + 1) % m_hold;
    --m_peakCount;
  }
  if (peak > 1.0f)
  {
    // A lower peak before this one never matters again.
    const double gain = 1.0 / static_cast<double>(peak);
    while (m_peakCount > 0 && at(m_peakCount - 1).gain >= gain)
      --m_peakCount;
    at(m_peakCount++) = {m_frame, gain};
  }
  ++m_frame;

  const double target = m_peakCount > 0 ? at(0).gain : 1.0;
  if (target <= m_gain || target - m_gain < 1e-6)
    m_gain = target;
  else
    m_gain += (target - m_gain) * m_release;

  double& oldest = m_gains[m_position];
  m_reduced += m_gain < 1.0 ? 1 : 0;
  m_reduced -= oldest < 1.0 ? 1 : 0;
  m_gainSum += m_gain - oldest;
  oldest = m_gain;
  if (m_reduced == 0)
    m_gainSum = m_length; // forget the rounding errors
  return m_gainSum / m_length;
}

void CAELookAheadLimiter::Process(
    float** data, unsigned int planes, unsigned int channels, unsigned int frames, bool on)
{
  if ((!on && m_fade == 0) || planes == 0 || channels != m_channels)
    return;

  const unsigned int stride = channels / planes;
  for (unsigned int i = 0; i < frames; ++i)
  {
    const auto sample = [&](unsigned int channel) -> float&
    { return planes > 1 ? data[channel][i] : data[0][i * stride + channel]; };

    float peak = 0.0f;
    for (unsigned int c = 0; c < channels; ++c)
    {
      // Silence instead of a broken sample, which would break others through the gain.
      float& current = sample(c);
      if (!std::isfinite(current))
        current = 0.0f;
      peak = std::max(peak, std::fabs(current));
    }
    const double gain = GetGain(peak);

    float* newest = &m_delay[static_cast<size_t>(m_position) * channels];
    m_position = m_position + 1 < m_length ? m_position + 1 : 0;
    const float* oldest = &m_delay[static_cast<size_t>(m_position) * channels];

    if (on && m_fade < m_fadeLength)
      ++m_fade;
    else if (!on && m_fade > 0)
      --m_fade;
    const bool fading = m_fade < m_fadeLength;
    const double x = static_cast<double>(m_fade) / m_fadeLength;
    const double weight = x * x * (3.0 - 2.0 * x);

    for (unsigned int c = 0; c < channels; ++c)
    {
      float& current = sample(c);
      newest[c] = current;
      // Not touched while there is nothing to turn down, to the last bit.
      const double direct = static_cast<double>(current);
      const double late = static_cast<double>(oldest[c]) * gain;
      if (fading)
        current = static_cast<float>(direct + weight * (late - direct));
      else
        current = gain < 1.0 ? std::clamp(static_cast<float>(late), -1.0f, 1.0f) : oldest[c];
    }

    if (m_fade == 0)
    {
      Reset(false);
      return;
    }
  }
}
