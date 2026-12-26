/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/DSP/AEEqualizer.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

using Type = AEEqualizerBand::Type;

namespace
{
constexpr double PI = 3.14159265358979323846;
constexpr unsigned int PACKET = 1024;

AEEqualizerBand Band(Type type, double frequency, double gain, double width, bool octaves = false)
{
  AEEqualizerBand band;
  band.type = type;
  band.frequency = frequency;
  band.gain = gain;
  band.width = width;
  band.octaves = octaves;
  return band;
}

std::shared_ptr<const AEEqualizerConfig> Config(double preamp, std::vector<AEEqualizerBand> bands)
{
  auto config = std::make_shared<AEEqualizerConfig>();
  config->preamp = preamp;
  config->bands = std::move(bands);
  return config;
}

//! \brief Run interleaved samples through an equalizer in packets of an odd size.
void Process(CAEEqualizer& equalizer,
             std::vector<float>& samples,
             unsigned int channels,
             unsigned int packet = PACKET - 1)
{
  const unsigned int frames = static_cast<unsigned int>(samples.size()) / channels;
  for (unsigned int done = 0; done < frames; done += packet)
  {
    float* data[] = {samples.data() + done * channels};
    equalizer.Process(data, 1, channels, std::min(packet, frames - done));
  }
}

//! \brief The gain in dB one channel gets at one frequency.
double Response(const AEEqualizerConfig& config,
                unsigned int rate,
                const CAEChannelInfo& layout,
                unsigned int channel,
                double frequency)
{
  return CAEEqualizer::GetResponse(config, rate, layout, {frequency})[channel][0];
}

void Limit(CAEEqualizer& equalizer, std::vector<float>& samples, unsigned int channels)
{
  float* data[] = {samples.data()};
  equalizer.Limit(data, 1, channels, static_cast<unsigned int>(samples.size()) / channels);
}

std::vector<float> Sine(double frequency, double level, unsigned int rate, unsigned int frames)
{
  std::vector<float> samples(frames);
  for (unsigned int i = 0; i < frames; ++i)
    samples[i] = static_cast<float>(level * std::sin(2.0 * PI * frequency * i / rate));
  return samples;
}

CAEChannelInfo Mono()
{
  CAEChannelInfo layout;
  layout += AE_CH_FC;
  return layout;
}

//! \brief The gain an equalizer has at a frequency, from its impulse response.
double Measure(const std::vector<float>& impulse, double frequency, unsigned int rate)
{
  std::complex<double> sum;
  for (size_t i = 0; i < impulse.size(); ++i)
    sum += static_cast<double>(impulse[i]) * std::polar(1.0, -2.0 * PI * frequency * i / rate);
  return 20.0 * std::log10(std::abs(sum));
}
} // unnamed namespace

TEST(TestAEEqualizer, MatchesEqualizerApo)
{
  // dB at 31, 100, 1000 and 10000 Hz, calculated with Equalizer APO's own BiQuad.cpp. It has no
  // first-order filters; theirs are 1 / (1 + (tan(w/2) / tan(w0/2))^2) and the rest up to 1.
  const struct
  {
    AEEqualizerBand band;
    unsigned int rate;
    double gains[4];
  } cases[] = {
      {Band(Type::PEAKING, 100.0, 6.0, 1.0), 48000, {0.6668, 6.0000, 0.0652, 0.0005}},
      {Band(Type::PEAKING, 1200.0, -9.5, 3.0), 44100, {-0.0009, -0.0090, -4.3208, -0.0128}},
      {Band(Type::PEAKING, 900.0, 4.0, 1.5, true), 96000, {0.0058, 0.0610, 3.8500, 0.0371}},
      {Band(Type::PEAKING, 9000.0, -5.0, 0.7), 48000, {-0.0001, -0.0010, -0.1033, -4.8090}},
      {Band(Type::LOW_SHELF, 105.0, 6.4, 0.7), 48000, {6.3361, 3.4925, 0.0023, 0.0000}},
      {Band(Type::LOW_SHELF, 60.0, -8.0, 0.5), 192000, {-6.2875, -2.1432, -0.0297, -0.0003}},
      {Band(Type::HIGH_SHELF, 8000.0, -5.0, 0.7), 44100, {0.0000, 0.0000, -0.0021, -3.7895}},
      {Band(Type::LOW_PASS, 5000.0, 0.0, 0.7), 48000, {0.0000, -0.0001, -0.0126, -14.3645}},
      {Band(Type::HIGH_PASS, 80.0, 0.0, 0.7), 96000, {-16.5919, -1.5707, -0.0013, 0.0000}},
      {Band(Type::FIRST_ORDER_LOW_PASS, 500.0, 0.0, 1.0),
       48000,
       {-0.0167, -0.1702, -6.9972, -27.4068}},
      {Band(Type::FIRST_ORDER_HIGH_PASS, 63.0, 0.0, 1.0),
       96000,
       {-7.1012, -1.4516, -0.0172, -0.0002}},
      {Band(Type::BAND_PASS, 700.0, 0.0, 0.5), 48000, {-21.0772, -11.0626, -0.5433, -18.4837}},
      {Band(Type::NOTCH, 120.0, 0.0, 2.0), 48000, {-0.0824, -4.5627, -0.0160, -0.0001}},
      {Band(Type::ALL_PASS, 900.0, 0.0, 0.7), 48000, {0.0000, 0.0000, 0.0000, 0.0000}},
  };
  const std::vector<double> frequencies{31.0, 100.0, 1000.0, 10000.0};

  for (const auto& test : cases)
  {
    CAEEqualizer equalizer;
    equalizer.SetFormat(test.rate, Mono());
    equalizer.SetConfig(Config(0.0, {test.band}));
    std::vector<float> samples(test.rate / 10); // past the fade
    Process(equalizer, samples, 1);
    samples.assign(test.rate / 2, 0.0f);
    samples[0] = 1.0f;
    Process(equalizer, samples, 1);
    const AEEqualizerConfig config = *Config(0.0, {test.band});
    const double headroom = CAEEqualizer::GetHeadroom(config, test.rate, Mono());
    const auto response = CAEEqualizer::GetResponse(config, test.rate, Mono(), frequencies);

    for (size_t i = 0; i < frequencies.size(); ++i)
    {
      EXPECT_NEAR(response[0][i], test.gains[i], 0.0005);
      EXPECT_NEAR(Measure(samples, frequencies[i], test.rate) + headroom, test.gains[i], 0.01)
          << "type " << static_cast<int>(test.band.type) << " at " << frequencies[i];
    }
  }
}

TEST(TestAEEqualizer, AnAllPassFilterShiftsThePhase)
{
  // At its frequency it is half a wave.
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {Band(Type::ALL_PASS, 1000.0, 0.0, 0.7)}));
  equalizer.SetFormat(48000, Mono());
  const std::vector<float> source = Sine(1000.0, 0.5, 48000, 9600);
  std::vector<float> samples = source;
  Process(equalizer, samples, 1);
  for (size_t i = 4800; i < samples.size(); ++i)
    ASSERT_NEAR(static_cast<double>(samples[i]), static_cast<double>(-source[i]), 1e-6) << i;
}

TEST(TestAEEqualizer, KnowsWhereNothingGetsThrough)
{
  // Rounding must not turn it into something that is not a number.
  for (double frequency = 20.0; frequency < 20000.0; frequency *= 1.01)
  {
    const auto notch = Config(0.0, {Band(Type::NOTCH, frequency, 0.0, 30.0)});
    EXPECT_LT(Response(*notch, 48000, Mono(), 0, frequency), -60.0) << frequency;
  }
}

TEST(TestAEEqualizer, LeavesTheAudioAloneWhenOff)
{
  std::vector<float> samples = Sine(440.0, 3.0, 48000, 48000);
  samples[7] = std::numeric_limits<float>::denorm_min();
  const std::vector<float> original = samples;

  CAEEqualizer equalizer;
  equalizer.SetFormat(48000, AE_CH_LAYOUT_2_0);
  Process(equalizer, samples, 2);
  Limit(equalizer, samples, 2);
  EXPECT_TRUE(samples == original);

  // Also once it was on and has faded out.
  equalizer.SetConfig(Config(-6.0, {Band(Type::PEAKING, 440.0, 5.0, 1.0)}));
  std::vector<float> other(9600);
  Process(equalizer, other, 2);
  Limit(equalizer, other, 2);
  equalizer.SetConfig(nullptr);
  other.assign(9600, 0.0f);
  Process(equalizer, other, 2);
  Limit(equalizer, other, 2);
  Process(equalizer, samples, 2);
  Limit(equalizer, samples, 2);
  EXPECT_TRUE(samples == original);
}

TEST(TestAEEqualizer, PlanarAndInterleavedAreTheSame)
{
  auto config = std::make_shared<AEEqualizerConfig>();
  config->preamp = -3.0;
  config->bands = {Band(Type::LOW_SHELF, 105.0, 6.0, 0.7), Band(Type::PEAKING, 3000.0, -4.0, 2.0)};
  config->bands[1].channels = {"R"};

  CAEEqualizer interleaved;
  CAEEqualizer planar;
  for (CAEEqualizer* equalizer : {&interleaved, &planar})
  {
    equalizer->SetConfig(config); // before the format: nothing to fade over
    equalizer->SetFormat(48000, AE_CH_LAYOUT_2_0);
  }

  const std::vector<float> source = Sine(700.0, 0.5, 48000, 4800);
  std::vector<float> left = source;
  std::vector<float> right = source;
  std::vector<float> both;
  for (float sample : source)
    both.insert(both.end(), 2, sample);

  float* planes[] = {left.data(), right.data()};
  planar.Process(planes, 2, 2, 4800);
  Process(interleaved, both, 2);
  bool same = true;
  bool differs = false;
  for (size_t i = 0; i < source.size(); ++i)
  {
    same = same && both[2 * i] == left[i] && both[2 * i + 1] == right[i];
    differs = differs || left[i] != right[i];
  }
  EXPECT_TRUE(same);
  EXPECT_TRUE(differs); // the second filter is on the right channel only
}

TEST(TestAEEqualizer, SelectsChannels)
{
  const auto gain = [](const AEEqualizerChannels& names, const CAEChannelInfo& layout)
  {
    AEEqualizerConfig config;
    config.channelPreamps.push_back({6.0, names});
    std::string on;
    for (unsigned int i = 0; i < layout.Count(); ++i)
      on += Response(config, 48000, layout, i, 1000.0) > 5.9 ? '1' : '0';
    return on;
  };
  const CAEChannelInfo five(AE_CH_LAYOUT_5_1); // FL FR FC LFE BL BR
  const CAEChannelInfo seven(AE_CH_LAYOUT_7_1);

  EXPECT_EQ(gain({"L", "R"}, five), "110000");
  EXPECT_EQ(gain({"C"}, AE_CH_LAYOUT_2_0), "00");
  EXPECT_EQ(gain({"RL"}, five), gain({"SL"}, five)); // only one pair there: it is either
  EXPECT_NE(gain({"RL"}, seven), gain({"SL"}, seven));
  EXPECT_EQ(gain({"9"}, five), "000000");

  // Numbers follow the WAVE order, wherever the layout has the channel.
  CAEChannelInfo swapped;
  swapped += AE_CH_FR;
  swapped += AE_CH_LFE;
  swapped += AE_CH_FL;
  EXPECT_EQ(gain({"1"}, swapped), "001");
  EXPECT_EQ(gain({"3"}, swapped), "010");
}

TEST(TestAEEqualizer, UsesTheSideFiltersForTheOnlyPair)
{
  AEEqualizerConfig config;
  config.channelPreamps = {{2.0, {"SL", "SR"}}, {-4.0, {"RL", "RR"}}};
  config.bands = {Band(Type::PEAKING, 1000.0, 3.0, 1.0), Band(Type::PEAKING, 1000.0, -5.0, 1.0)};
  config.bands[0].channels = {"SL", "SR"};
  config.bands[1].channels = {"RL", "RR"};

  const CAEChannelInfo both(AE_CH_LAYOUT_7_1); // FL FR FC LFE BL BR SL SR
  const CAEChannelInfo back(AE_CH_LAYOUT_5_1); // FL FR FC LFE BL BR
  CAEChannelInfo side(back);
  side.ReplaceChannel(AE_CH_BL, AE_CH_SL);
  side.ReplaceChannel(AE_CH_BR, AE_CH_SR);
  for (unsigned int i : {4, 5})
  {
    EXPECT_NEAR(Response(config, 48000, both, i, 1000.0), -9.0, 1e-9);
    EXPECT_NEAR(Response(config, 48000, both, i + 2, 1000.0), 5.0, 1e-9);
    EXPECT_NEAR(Response(config, 48000, back, i, 1000.0), 5.0, 1e-9);
    EXPECT_NEAR(Response(config, 48000, side, i, 1000.0), 5.0, 1e-9);
  }

  // Switching those off does not bring in the others.
  config.channelPreamps.clear();
  config.bands[0].enabled = false;
  EXPECT_NEAR(Response(config, 48000, back, 4, 1000.0), 0.0, 1e-9);
}

TEST(TestAEEqualizer, NamesEveryChannel)
{
  CAEChannelInfo many(AE_CH_LAYOUT_7_1);
  many += AE_CH_TFL;
  many += AE_CH_TFR;
  // What the setup already has decides which names reach the only surround pair of 5.1 sound.
  std::vector<AEEqualizerConfig> configs(5);
  configs[1].bands = {Band(Type::PEAKING, 1000.0, 3.0, 1.0)};
  configs[2] = configs[1];
  configs[1].bands[0].channels = {"SL", "SR"};
  configs[2].bands[0].channels = {"RL", "RR"};
  configs[3] = configs[1];
  configs[3].bands[0].enabled = false;
  configs[4].channelPreamps = {{-2.0, {"SL"}}};
  for (const CAEChannelInfo& layout :
       {CAEChannelInfo(AE_CH_LAYOUT_2_0), CAEChannelInfo(AE_CH_LAYOUT_5_1), many})
  {
    for (const AEEqualizerConfig& config : configs)
    {
      const AEEqualizerChannels names = CAEEqualizer::GetChannelNames(config, layout);
      ASSERT_EQ(names.size(), layout.Count());
      for (unsigned int named = 0; named < layout.Count(); ++named)
      {
        AEEqualizerConfig more = config;
        more.channelPreamps.push_back({6.0, {names[named]}});
        for (unsigned int i = 0; i < layout.Count(); ++i)
          EXPECT_NEAR(Response(more, 48000, layout, i, 1000.0),
                      Response(config, 48000, layout, i, 1000.0) + (i == named ? 6.0 : 0.0), 1e-9)
              << names[named];
      }
    }
  }
}

TEST(TestAEEqualizer, SkipsDisabledFilters)
{
  std::vector<AEEqualizerBand> bands(2, Band(Type::PEAKING, 1000.0, 6.0, 1.0));
  bands[0].enabled = false;
  EXPECT_NEAR(Response(*Config(0.0, bands), 48000, Mono(), 0, 1000.0), 6.0, 1e-9);
}

TEST(TestAEEqualizer, SkipsWhatTheRateCannotCarry)
{
  const auto config = Config(
      0.0, {Band(Type::PEAKING, 24000.0, 12.0, 1.0), Band(Type::PEAKING, 30000.0, 12.0, 1.0)});
  EXPECT_NEAR(Response(*config, 48000, Mono(), 0, 20000.0), 0.0, 1e-9);
  EXPECT_GT(Response(*config, 96000, Mono(), 0, 20000.0), 3.0);

  // Wide bands close to the limit stay finite.
  for (double frequency = 23000.0; frequency < 24000.0; frequency += 99.99)
  {
    for (const Type type : {Type::PEAKING, Type::BAND_PASS, Type::NOTCH, Type::ALL_PASS})
    {
      const auto edge = Config(0.0, {Band(type, frequency, 12.0, 20.0, true)});
      EXPECT_TRUE(std::isfinite(Response(*edge, 48000, Mono(), 0, 1000.0)));
    }
  }
}

TEST(TestAEEqualizer, FadesWithoutAClick)
{
  // A 100 Hz tone, and the steepest step between two samples it can have on its own.
  const double level = 0.25;
  const double step = level * 2.0 * PI * 100.0 / 48000.0;
  const auto low = Config(-6.0, {Band(Type::PEAKING, 100.0, 0.0, 1.0)});
  const auto high = Config(0.0, {Band(Type::PEAKING, 100.0, 6.0, 1.0)});
  const auto other =
      Config(-6.0, {Band(Type::LOW_SHELF, 200.0, 6.0, 0.7), Band(Type::PEAKING, 3000.0, 6.0, 1.0)});

  CAEEqualizer equalizer;
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples = Sine(100.0, level, 48000, 48000);
  const std::shared_ptr<const AEEqualizerConfig> configs[] = {low, high, other, nullptr, high};
  std::vector<float> all;
  for (int part = 0; part < 5; ++part)
  {
    equalizer.SetConfig(configs[part]);
    std::vector<float> piece(samples.begin() + part * 9600, samples.begin() + (part + 1) * 9600);
    Process(equalizer, piece, 1);
    all.insert(all.end(), piece.begin(), piece.end());
  }
  double steepest = 0.0;
  for (size_t i = 1; i < all.size(); ++i)
    steepest = std::max(steepest, static_cast<double>(std::fabs(all[i] - all[i - 1])));
  EXPECT_LT(steepest, step * 1.1); // a little for the fade
}

TEST(TestAEEqualizer, AFilterThatJumpsDoesNotThump)
{
  // With the memory of the filter it was, each of these gets much louder than the tone.
  const std::pair<AEEqualizerBand, AEEqualizerBand> jumps[] = {
      {Band(Type::PEAKING, 1000.0, 6.0, 1.0), Band(Type::PEAKING, 40.0, 6.0, 1.0)},
      {Band(Type::LOW_PASS, 1000.0, 0.0, 0.7), Band(Type::LOW_PASS, 40.0, 0.0, 0.7)},
      {Band(Type::PEAKING, 40.0, 15.0, 5.0), Band(Type::PEAKING, 40.0, 0.0, 5.0)},
      {Band(Type::LOW_PASS, 40.0, 0.0, 10.0), Band(Type::LOW_PASS, 40.0, 0.0, 0.7)},
      {Band(Type::LOW_PASS, 40.0, 0.0, 5.0), Band(Type::NOTCH, 40.0, 0.0, 5.0)}};
  for (const auto& [from, to] : jumps)
  {
    float highest = 0.0f;
    for (unsigned int phase = 0; phase < 48; ++phase)
    {
      CAEEqualizer equalizer;
      equalizer.SetConfig(Config(0.0, {from}));
      equalizer.SetFormat(48000, Mono());
      std::vector<float> samples = Sine(from.frequency, 0.1, 48000, 24000 + phase * 25);
      Process(equalizer, samples, 1);
      equalizer.SetConfig(Config(0.0, {to}));
      const std::vector<float> all = Sine(from.frequency, 0.1, 48000, 48000);
      samples.assign(all.begin() + samples.size(), all.end());
      Process(equalizer, samples, 1);
      for (float sample : samples)
        highest = std::max(highest, std::fabs(sample));
    }
    EXPECT_LT(highest, 0.1f * 1.03f) << "from " << from.frequency << " to " << to.frequency;
  }
}

TEST(TestAEEqualizer, ASmallStepOfAFilterKeepsTheLevel)
{
  // It takes four times as long as the fade to build up. Starting empty, the tone would dip.
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {Band(Type::PEAKING, 40.0, 12.0, 5.0)}));
  equalizer.SetFormat(48000, Mono());
  const std::vector<float> source = Sine(40.0, 0.5, 48000, 96000);
  std::vector<float> samples(source.begin(), source.begin() + 48000);
  Process(equalizer, samples, 1);
  equalizer.SetConfig(Config(0.0, {Band(Type::PEAKING, 40.5, 12.1, 5.05)}));
  samples.assign(source.begin() + 48000, source.end());
  Process(equalizer, samples, 1);
  for (size_t i = 0; i + 1200 <= samples.size(); i += 1200) // one wave
    EXPECT_GT(*std::max_element(samples.begin() + i, samples.begin() + i + 1200), 0.48f) << i;
}

TEST(TestAEEqualizer, TheNewestSetupWinsDuringAFade)
{
  CAEEqualizer equalizer;
  equalizer.SetFormat(48000, Mono());
  equalizer.SetConfig(Config(-3.0, {}));
  std::vector<float> samples(100, 1.0f);
  Process(equalizer, samples, 1);
  equalizer.SetConfig(Config(-40.0, {}));
  equalizer.SetConfig(Config(-6.0, {}));

  samples.assign(4800, 1.0f);
  Process(equalizer, samples, 1);
  EXPECT_NEAR(static_cast<double>(samples.back()), std::pow(10.0, -0.3), 1e-6);
  // The one in between was never heard.
  EXPECT_GT(*std::min_element(samples.begin(), samples.end()), 0.5f);

  // A discontinuity ends the fade at once.
  equalizer.SetConfig(Config(-12.0, {}));
  equalizer.SetConfig(Config(0.0, {}));
  equalizer.Reset();
  samples.assign(10, 1.0f);
  Process(equalizer, samples, 1);
  EXPECT_EQ(samples[0], 1.0f);
}

TEST(TestAEEqualizer, ForgetsWhatItPlayedAfterAReset)
{
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {Band(Type::PEAKING, 50.0, 12.0, 5.0)}));
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples = Sine(50.0, 0.2, 48000, 4800);
  Process(equalizer, samples, 1);
  samples.assign(4800, 0.0f);
  equalizer.Reset();
  Process(equalizer, samples, 1);
  EXPECT_TRUE(samples == std::vector<float>(4800, 0.0f));
}

TEST(TestAEEqualizer, RecoversFromBrokenSamples)
{
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(-6.0, {Band(Type::PEAKING, 1000.0, 6.0, 1.0)}));
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples(PACKET, 0.1f);
  samples[5] = std::numeric_limits<float>::quiet_NaN();
  samples[500] = std::numeric_limits<float>::infinity();
  Process(equalizer, samples, 1, PACKET);
  samples.assign(48000, 0.1f);
  Process(equalizer, samples, 1);
  EXPECT_NEAR(static_cast<double>(samples.back()), 0.1 * std::pow(10.0, -0.3), 1e-4);
}

TEST(TestAEEqualizer, ReturnsValidNumbersOnly)
{
  // Gains of thousands of dB, more than a double can hold in the second case.
  for (size_t bands : {30, 64})
  {
    const std::vector<AEEqualizerBand> loud(bands, Band(Type::PEAKING, 1000.0, 120.0, 1.0));
    CAEEqualizer equalizer;
    equalizer.SetConfig(Config(0.0, loud));
    equalizer.SetFormat(48000, Mono());
    std::vector<float> samples = Sine(1000.0, 0.5, 48000, 9600);
    Process(equalizer, samples, 1);
    Limit(equalizer, samples, 1);
    for (float sample : samples)
      ASSERT_TRUE(std::isfinite(sample));
  }

  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {Band(Type::PEAKING, 1000.0, 6.0, 1.0)}));
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples = Sine(1000.0, 0.5, 48000, 9600);
  samples[1000] = std::numeric_limits<float>::quiet_NaN();
  samples[5000] = std::numeric_limits<float>::infinity();
  Process(equalizer, samples, 1);
  Limit(equalizer, samples, 1);
  for (float sample : samples)
    ASSERT_TRUE(std::isfinite(sample));
}

TEST(TestAEEqualizer, SoundsTheSameAtEveryRate)
{
  // The formulas alone are off by up to 2.6 dB here.
  const auto config = Config(
      -6.0, {Band(Type::PEAKING, 9500.0, -9.0, 1.2), Band(Type::PEAKING, 6000.0, 5.0, 4.0),
             Band(Type::PEAKING, 14000.0, 6.0, 0.6), Band(Type::PEAKING, 8000.0, 4.0, 0.8, true),
             Band(Type::LOW_SHELF, 3000.0, 4.0, 0.7), Band(Type::HIGH_SHELF, 10000.0, -7.0, 0.7)});
  for (unsigned int rate : {88200, 96000, 176400, 192000})
  {
    for (double frequency = 20.0; frequency <= 20000.0; frequency *= 1.05)
      EXPECT_NEAR(Response(*config, rate, Mono(), 0, frequency),
                  Response(*config, 44100, Mono(), 0, frequency), 0.25)
          << frequency << " Hz at a rate of " << rate;
  }
}

TEST(TestAEEqualizer, AnEditedSetupIsTheSameAsANewOne)
{
  std::vector<AEEqualizerBand> bands = {
      Band(Type::LOW_SHELF, 105.0, 6.4, 0.7), Band(Type::PEAKING, 3000.0, -4.0, 2.0),
      Band(Type::PEAKING, 9500.0, -9.0, 1.2), Band(Type::NOTCH, 60.0, 0.0, 8.0)};
  for (unsigned int rate : {48000, 96000})
  {
    CAEEqualizer edited;
    edited.SetFormat(rate, Mono());
    edited.SetConfig(Config(-6.0, bands));
    std::vector<float> before = Sine(60.0, 0.5, rate, rate / 10); // leaves something in the filters
    Process(edited, before, 1);

    std::vector<AEEqualizerBand> others = bands;
    others[2].frequency = 8000.0; // moved
    std::swap(others[0], others[3]);
    others.erase(others.begin() + 1);
    others.push_back(Band(Type::HIGH_SHELF, 10000.0, -7.0, 0.7));
    CAEEqualizer fresh;
    fresh.SetFormat(rate, Mono());
    for (CAEEqualizer* equalizer : {&edited, &fresh})
    {
      equalizer->SetConfig(Config(-3.0, others));
      std::vector<float> fade(rate / 10);
      Process(*equalizer, fade, 1);
    }

    std::vector<float> a = Sine(440.0, 0.5, rate, rate / 10);
    a[7] = 1.0f;
    std::vector<float> b = a;
    Process(edited, a, 1);
    Process(fresh, b, 1);
    EXPECT_EQ(a, b);
  }
}

TEST(TestAEEqualizer, EstimatesTheLoudness)
{
  // Calculated on its own with 200,000 frequencies.
  const CAEChannelInfo five(AE_CH_LAYOUT_5_1);
  for (const auto& layout : {Mono(), five})
  {
    const auto loudness = [&](double preamp, const std::vector<AEEqualizerBand>& bands)
    { return CAEEqualizer::GetLoudness(*Config(preamp, bands), 48000, layout); };
    EXPECT_NEAR(loudness(-4.0, {}), -4.0, 1e-9);
    EXPECT_NEAR(loudness(0.0, {Band(Type::LOW_SHELF, 105.0, 6.4, 0.7)}), -3.98, 0.03);
    EXPECT_NEAR(loudness(0.0, {Band(Type::PEAKING, 1000.0, -9.0, 0.5)}), -1.83, 0.03);
    EXPECT_NEAR(loudness(-6.1, {Band(Type::LOW_SHELF, 105.0, 6.4, 0.7),
                                Band(Type::PEAKING, 8800.0, 5.1, 1.42)}),
                -3.71, 0.03);
  }

  // The LFE channel does not count, all others count the same.
  AEEqualizerConfig config;
  config.channelPreamps.push_back({-20.0, {"LFE"}});
  EXPECT_EQ(CAEEqualizer::GetLoudness(config, 48000, five), 0.0);
  EXPECT_EQ(CAEEqualizer::GetLoudness(config, 48000, CAEChannelInfo()), 0.0);
  config.channelPreamps.front().channels = {"R"};
  EXPECT_NEAR(CAEEqualizer::GetLoudness(config, 48000, AE_CH_LAYOUT_2_0),
              10.0 * std::log10((1.0 + 0.01) / 2.0), 1e-9);
}

TEST(TestAEEqualizer, RaisesTheLevelNowhere)
{
  // Two bands that add up, and a narrow one between the points a coarse search would look at.
  const auto sum =
      Config(0.0, {Band(Type::PEAKING, 100.0, 6.0, 6.0), Band(Type::PEAKING, 110.0, 6.0, 6.0)});
  double highest = 0.0;
  for (double frequency = 90.0; frequency < 120.0; frequency += 0.01)
    highest = std::max(highest, Response(*sum, 48000, Mono(), 0, frequency));
  EXPECT_GT(highest, 8.0);
  EXPECT_NEAR(CAEEqualizer::GetHeadroom(*sum, 48000, Mono()), highest, 0.0005);
  const auto narrow = Config(-2.0, {Band(Type::PEAKING, 1234.5, 9.0, 60.0)});
  EXPECT_NEAR(CAEEqualizer::GetHeadroom(*narrow, 48000, Mono()), 7.0, 0.0005);

  // As many filters on one channel as on the other, but not the same.
  AEEqualizerConfig sides;
  sides.bands = {Band(Type::PEAKING, 100.0, 2.0, 1.0), Band(Type::PEAKING, 1000.0, 9.0, 1.0)};
  sides.bands[0].channels = {"L"};
  sides.bands[1].channels = {"R"};
  EXPECT_NEAR(CAEEqualizer::GetHeadroom(sides, 48000, AE_CH_LAYOUT_2_0), 9.0, 0.0005);
  EXPECT_NEAR(Response(sides, 48000, AE_CH_LAYOUT_2_0, 1, 1000.0), 9.0, 0.0005);

  // The preamp of the file is enough, or more than that: it stays as it is.
  EXPECT_EQ(CAEEqualizer::GetHeadroom(*Config(-9.5, {Band(Type::PEAKING, 50.0, 9.0, 1.0)}), 48000,
                                      Mono()),
            0.0);

  // One channel needs it, all of them get it: the balance stays.
  auto config = std::make_shared<AEEqualizerConfig>();
  config->bands = {Band(Type::PEAKING, 1000.0, 8.0, 1.0)};
  config->bands[0].channels = {"R"};
  CAEEqualizer equalizer;
  equalizer.SetConfig(config);
  equalizer.SetFormat(48000, AE_CH_LAYOUT_2_0);
  std::vector<float> samples(48000 * 2, 0.0f);
  samples[0] = samples[1] = 1.0f;
  Process(equalizer, samples, 2);
  std::vector<float> left;
  std::vector<float> right;
  for (size_t i = 0; i < samples.size(); i += 2)
  {
    left.push_back(samples[i]);
    right.push_back(samples[i + 1]);
  }
  EXPECT_NEAR(Measure(left, 1000.0, 48000), -8.0, 0.01);
  EXPECT_NEAR(Measure(right, 1000.0, 48000), 0.0, 0.01);
}

TEST(TestAEEqualizer, LimitsWhatIsLeft)
{
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {}));
  equalizer.SetFormat(48000, AE_CH_LAYOUT_2_0);

  // Bass with a tone on it, 3 dB over full scale.
  const std::vector<float> bass = Sine(40.0, 0.8 * 1.41, 48000, 96000);
  const std::vector<float> tone = Sine(1000.0, 0.2 * 1.41, 48000, 96000);
  std::vector<float> samples;
  for (size_t i = 0; i < bass.size(); ++i)
    samples.insert(samples.end(), 2, bass[i] + tone[i]);
  Process(equalizer, samples, 2);
  Limit(equalizer, samples, 2);
  float highest = 0.0f;
  for (float sample : samples)
    highest = std::max(highest, std::fabs(sample));
  EXPECT_LE(highest, 1.0f);
  EXPECT_GT(highest, 0.99f);

  // What is left without the two tones is distortion.
  std::vector<double> rest;
  for (size_t i = 48000; i < 96000; ++i)
    rest.push_back(samples[2 * i]);
  for (double frequency : {40.0, 1000.0})
  {
    std::complex<double> sum;
    for (size_t i = 0; i < rest.size(); ++i)
      sum += rest[i] * std::polar(2.0 / rest.size(), -2.0 * PI * frequency * i / 48000.0);
    for (size_t i = 0; i < rest.size(); ++i)
      rest[i] -= std::real(sum * std::polar(1.0, 2.0 * PI * frequency * i / 48000.0));
  }
  double power = 0.0;
  for (double sample : rest)
    power += sample * sample;
  EXPECT_LT(10.0 * std::log10(power / rest.size()), -100.0);

  // Once the limiter has let go, what stays below full scale is only delayed.
  samples.assign(48000 * 2 * 4, 0.1f);
  Limit(equalizer, samples, 2);
  samples.assign({0.7f, -0.7f});
  samples.resize(200, 0.1f);
  Limit(equalizer, samples, 2);
  EXPECT_EQ(samples[2 * 71], 0.7f); // 1.5 ms
  EXPECT_EQ(samples[2 * 71 + 1], -0.7f);
  EXPECT_EQ(samples.back(), 0.1f);
}

TEST(TestAEEqualizer, StopsEveryPeak)
{
  // Clicks of any height at any distance, on either channel, in packets of any size.
  std::mt19937 random(1);
  for (unsigned int rate : {8000, 44100, 192000})
  {
    CAEEqualizer equalizer;
    equalizer.SetConfig(Config(0.0, {}));
    equalizer.SetFormat(rate, AE_CH_LAYOUT_2_0);
    for (int packet = 0; packet < 300; ++packet)
    {
      std::vector<float> samples(2 * (1 + random() % 3000), 0.5f);
      for (int clicks = random() % 20; clicks > 0; --clicks)
        samples[random() % samples.size()] = (random() % 2001 - 1000.0f) / 100.0f;
      Limit(equalizer, samples, 2);
      for (float sample : samples)
        ASSERT_LE(std::fabs(sample), 1.0f);
    }
  }
}

TEST(TestAEEqualizer, TurnsDownSmoothlyBeforeAPeak)
{
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {}));
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples(9600, 0.5f);
  samples[4800] = 2.0f;
  Limit(equalizer, samples, 1);
  EXPECT_NEAR(static_cast<double>(samples[4800 + 71]), 1.0, 1e-6);
  EXPECT_NEAR(static_cast<double>(samples[4800 + 70]), 0.25, 0.01);

  // Around it the level goes from 0.5 to 0.25 in 1.5 ms, in equal steps.
  samples[4800 + 71] = samples[4800 + 70];
  float steepest = 0.0f;
  for (size_t i = 200; i < samples.size(); ++i)
    steepest = std::max(steepest, std::fabs(samples[i] - samples[i - 1]));
  EXPECT_LT(steepest, 0.25f / 72.0f * 1.01f);
}

TEST(TestAEEqualizer, RecoversFromALongFall)
{
  // Every sample is a peak that counts, because none after it is as high.
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(0.0, {}));
  equalizer.SetFormat(48000, Mono());
  std::vector<float> samples(4 * 48000, 0.5f);
  for (size_t i = 0; i < 48000; ++i)
    samples[i] = 4.0f - 2.9f * static_cast<float>(i) / 48000.0f;
  Limit(equalizer, samples, 1);
  EXPECT_LT(samples[48000 + 71], 0.5f);
  // The last peak counts for 31.5 ms. The gain is back, but for 0.3%, a second after the fall.
  EXPECT_NEAR(static_cast<double>(samples[2 * 48000]), 0.4986, 0.0005);
  EXPECT_EQ(samples.back(), 0.5f);
}

TEST(TestAEEqualizer, TurnsTheLimiterOnAndOffWithoutAClick)
{
  const std::vector<float> source = Sine(100.0, 0.5, 48000, 48000);
  CAEEqualizer equalizer;
  equalizer.SetFormat(48000, Mono());
  std::vector<float> all;
  for (int part = 0; part < 5; ++part)
  {
    equalizer.SetConfig(part % 2 ? Config(0.0, {}) : nullptr);
    std::vector<float> piece(source.begin() + part * 9600, source.begin() + (part + 1) * 9600);
    Process(equalizer, piece, 1);
    Limit(equalizer, piece, 1);
    all.insert(all.end(), piece.begin(), piece.end());
  }
  double steepest = 0.0;
  for (size_t i = 1; i < all.size(); ++i)
    steepest = std::max(steepest, static_cast<double>(std::fabs(all[i] - all[i - 1])));
  EXPECT_LT(steepest, 0.5 * 2.0 * PI * 100.0 / 48000.0 * 1.1);
  EXPECT_EQ(all[9600 + 9000], source[9600 + 9000 - 71]); // on: 1.5 ms late
  EXPECT_EQ(all[2 * 9600 + 9000], source[2 * 9600 + 9000]); // off: on time
}

TEST(TestAEEqualizer, IgnoresAudioOfAnotherLayout)
{
  CAEEqualizer equalizer;
  equalizer.SetConfig(Config(-6.0, {}));
  equalizer.SetFormat(48000, AE_CH_LAYOUT_5_1);
  std::vector<float> samples(200, 0.5f);
  Process(equalizer, samples, 2);
  EXPECT_TRUE(samples == std::vector<float>(200, 0.5f));
}
