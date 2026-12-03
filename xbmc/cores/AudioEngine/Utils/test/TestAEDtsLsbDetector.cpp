/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/Utils/AEDtsLsbDetector.h"

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using Result = CAEDtsLsbDetector::Result;

// 24-bit audio: a tone plus random low bits; with layer set, part of the lowest bit
// repeats every 1024 samples like an embedded data stream.
std::vector<std::vector<int32_t>> MakeAudio(unsigned int channels,
                                            unsigned int samples,
                                            bool layer,
                                            uint32_t seed = 1)
{
  std::mt19937 rng(seed);
  std::vector<uint8_t> pattern(CAEDtsLsbDetector::LAG);
  for (auto& b : pattern)
    b = rng() & 1;
  std::vector<std::vector<int32_t>> audio(channels, std::vector<int32_t>(samples));
  for (unsigned int c = 0; c < channels; c++)
    for (unsigned int s = 0; s < samples; s++)
    {
      int32_t v = static_cast<int32_t>(400000.0 * ((s * (c + 3)) % 97) / 97.0) & ~1;
      const bool repeat = layer && rng() % 3 == 0;
      v |= repeat ? pattern[s % CAEDtsLsbDetector::LAG] : (rng() & 1);
      audio[c][s] = v;
    }
  return audio;
}

Result FeedAudio(CAEDtsLsbDetector& detector,
                 const std::vector<std::vector<int32_t>>& audio,
                 unsigned int block = 512)
{
  std::vector<const int32_t*> planes(audio.size());
  const unsigned int samples = static_cast<unsigned int>(audio[0].size());
  for (unsigned int offset = 0; offset < samples; offset += block)
  {
    for (size_t c = 0; c < audio.size(); c++)
      planes[c] = audio[c].data() + offset;
    detector.AddSamples(planes.data(), static_cast<unsigned int>(audio.size()),
                        std::min(block, samples - offset));
  }
  return detector.GetResult();
}
} // namespace

TEST(TestAEDtsLsbDetector, FindsPeriodicLowBitLayer)
{
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, MakeAudio(6, CAEDtsLsbDetector::WINDOW, true)), Result::PRESENT);
  EXPECT_GT(detector.GetScore(), 0.08);
}

TEST(TestAEDtsLsbDetector, ShorterSourceWordIsAbsent)
{
  // 16-bit audio in a 24-bit stream: the lowest bit never changes
  auto audio = MakeAudio(6, CAEDtsLsbDetector::WINDOW, false);
  for (auto& channel : audio)
    for (auto& sample : channel)
      sample &= ~0xFF;
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, audio), Result::ABSENT);
}

TEST(TestAEDtsLsbDetector, PlainAudioHasNoLayer)
{
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, MakeAudio(8, CAEDtsLsbDetector::WINDOW, false)), Result::ABSENT);
  EXPECT_LT(detector.GetScore(), 0.02);
}

TEST(TestAEDtsLsbDetector, WaitsForAFullWindow)
{
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, MakeAudio(6, CAEDtsLsbDetector::WINDOW - 512, true)), Result::UNKNOWN);
}

TEST(TestAEDtsLsbDetector, SkipsSilenceUntilAudioStarts)
{
  CAEDtsLsbDetector detector;
  // digital silence and 16-bit audio in a 24-bit container have constant low bits
  std::vector<std::vector<int32_t>> silence(6, std::vector<int32_t>(CAEDtsLsbDetector::WINDOW, 0));
  EXPECT_EQ(FeedAudio(detector, silence), Result::UNKNOWN);
  EXPECT_EQ(FeedAudio(detector, MakeAudio(6, CAEDtsLsbDetector::WINDOW, true)), Result::PRESENT);
}

TEST(TestAEDtsLsbDetector, AudioStartingMidWindowIsNotALayer)
{
  // A quiet opening whose audio begins late in a window: the lowest bit is zero, then random,
  // which correlates at every lag unless the silence is kept out of the window
  const unsigned int start = CAEDtsLsbDetector::WINDOW - 4000;
  auto audio = MakeAudio(8, start + 2 * CAEDtsLsbDetector::WINDOW, false);
  for (auto& channel : audio)
    std::fill(channel.begin(), channel.begin() + start, 0);
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, audio, 1000), Result::ABSENT);
  EXPECT_LT(detector.GetScore(), 0.02);
}

TEST(TestAEDtsLsbDetector, OneChannelCannotDecide)
{
  // a layer in one channel only, the others silent, is not enough
  auto audio = MakeAudio(6, CAEDtsLsbDetector::WINDOW, true);
  for (unsigned int c = 1; c < 6; c++)
    std::fill(audio[c].begin(), audio[c].end(), 0);
  CAEDtsLsbDetector detector;
  EXPECT_EQ(FeedAudio(detector, audio), Result::UNKNOWN);
}

TEST(TestAEDtsLsbDetector, ResetStartsOver)
{
  CAEDtsLsbDetector detector;
  ASSERT_EQ(FeedAudio(detector, MakeAudio(6, CAEDtsLsbDetector::WINDOW, true)), Result::PRESENT);
  detector.Reset();
  EXPECT_EQ(detector.GetResult(), Result::UNKNOWN);
  EXPECT_EQ(FeedAudio(detector, MakeAudio(6, CAEDtsLsbDetector::WINDOW, false, 7)), Result::ABSENT);
}