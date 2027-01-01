/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/DSP/AEEqualizerFile.h"

#include <cmath>
#include <iterator>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using Error = CAEEqualizerFile::Error;
using Type = AEEqualizerBand::Type;

namespace
{
AEEqualizerBand OnlyBand(const std::string& line)
{
  const auto result = CAEEqualizerFile::Parse(line + "\n");
  EXPECT_TRUE(result.error == Error::NONE) << line;
  EXPECT_EQ(result.config.bands.size(), 1u) << line;
  return result.config.bands.empty() ? AEEqualizerBand{} : result.config.bands[0];
}

void ExpectRefused(const std::string& content, Error error, unsigned int line)
{
  const auto result = CAEEqualizerFile::Parse(content);
  EXPECT_TRUE(result.error == error) << content;
  EXPECT_EQ(result.line, line) << content;
  EXPECT_TRUE(result.config == AEEqualizerConfig()) << content;
}
} // unnamed namespace

TEST(TestAEEqualizerFile, ReadsAutoEq)
{
  const auto result = CAEEqualizerFile::Parse("Preamp: -6.1 dB\n"
                                              "Filter 1: ON LSC Fc 105 Hz Gain 6.4 dB Q 0.70\n"
                                              "Filter 2: ON PK Fc 8800 Hz Gain -5.1 dB Q 1.42\n"
                                              "Filter 3: ON HSC Fc 10000 Hz Gain -2.0 dB Q 0.70\n");
  EXPECT_TRUE(result.error == Error::NONE);
  EXPECT_DOUBLE_EQ(result.config.preamp, -6.1);
  ASSERT_EQ(result.config.bands.size(), 3u);

  const auto& bands = result.config.bands;
  EXPECT_TRUE(bands[0].type == Type::LOW_SHELF);
  EXPECT_DOUBLE_EQ(bands[0].frequency, 105.0); // LSC gives the centre: nothing to convert
  EXPECT_DOUBLE_EQ(bands[0].gain, 6.4);
  EXPECT_DOUBLE_EQ(bands[0].width, 0.7);
  EXPECT_TRUE(bands[1].type == Type::PEAKING);
  EXPECT_DOUBLE_EQ(bands[1].frequency, 8800.0);
  EXPECT_DOUBLE_EQ(bands[1].gain, -5.1);
  EXPECT_TRUE(bands[2].type == Type::HIGH_SHELF);
  for (const auto& band : bands)
  {
    EXPECT_TRUE(band.enabled);
    EXPECT_FALSE(band.octaves);
    EXPECT_TRUE(band.channels.empty());
  }
}

TEST(TestAEEqualizerFile, ReadsRoomEqWizard)
{
  const auto result = CAEEqualizerFile::Parse(
      "Filter Settings file\r\n\r\nRoom EQ V5.20\r\nDated: Jul 7, 2021 6:58:16 PM\r\n\r\n"
      "Notes:left\r\nFilter hint: on the left speaker\r\n\r\nEqualiser: Generic\r\n"
      "Jul 7 18:48:15\r\n"
      "Filter  1: ON  PK       Fc    77.5 Hz  Gain -15.7 dB  Q 7.064\r\n"
      "Filter  2: ON  Modal    Fc     100 Hz  Gain   3.0 dB  Q  5.41  T60 target   100 ms\r\n"
      "Filter  3: OFF PK       Fc     376 Hz  Gain  -4.6 dB  Q 0.700\r\n"
      "Filter  4: ON  None\r\n"
      "Filter  5: OFF None   \r\n");
  EXPECT_TRUE(result.error == Error::NONE);
  EXPECT_DOUBLE_EQ(result.config.preamp, 0.0);
  ASSERT_EQ(result.config.bands.size(), 3u);
  EXPECT_DOUBLE_EQ(result.config.bands[0].frequency, 77.5);
  EXPECT_DOUBLE_EQ(result.config.bands[0].width, 7.064);
  EXPECT_DOUBLE_EQ(result.config.bands[1].width, 5.41);
  EXPECT_FALSE(result.config.bands[2].enabled);
}

TEST(TestAEEqualizerFile, ReadsAllTypesOfRoomEqWizard)
{
  // Version 5.40, equaliser "Generic". It has new names for some types and numbers its last two
  // filters 1 and 2 again.
  const struct
  {
    const char* line;
    Type type;
    double frequency;
    double width;
  } cases[] = {
      {"  1: ON  PK       Fc   20.00 Hz  Gain   -7.0 dB  Q 27.585", Type::PEAKING, 20.0, 27.585},
      {"  2: ON  Modal    Fc   25.00 Hz  Gain  27.00 dB  Q 16.139  T60 target   300 ms",
       Type::PEAKING, 25.0, 16.139},
      {"  3: ON  LP       Fc   31.50 Hz ", Type::LOW_PASS, 31.5, std::sqrt(0.5)},
      {"  4: ON  HP       Fc   40.00 Hz ", Type::HIGH_PASS, 40.0, std::sqrt(0.5)},
      {"  5: ON  LP1      Fc   50.00 Hz ", Type::FIRST_ORDER_LOW_PASS, 50.0, 1.0},
      {"  6: ON  HP1      Fc   63.00 Hz ", Type::FIRST_ORDER_HIGH_PASS, 63.0, 1.0},
      {"  7: ON  LP Q     Fc   80.00 Hz  Q   0.61", Type::LOW_PASS, 80.0, 0.61},
      {"  8: ON  HP Q     Fc  100.00 Hz  Q   0.61", Type::HIGH_PASS, 100.0, 0.61},
      // With a Q the frequency is the centre of the slope, with a slope of 6 or 12 dB its corner.
      {"  9: ON  LS Q     Fc  500.00 Hz  Gain   -8.0 dB Q   0.71", Type::LOW_SHELF, 500.0, 0.71},
      {" 10: ON  HS Q     Fc  630.00 Hz  Gain    8.0 dB Q   0.71", Type::HIGH_SHELF, 630.0, 0.71},
      {" 11: ON  LS 12dB  Fc  315.00 Hz  Gain   -8.0 dB", Type::LOW_SHELF,
       315.0 * std::pow(10.0, 0.1), std::sqrt(0.5)},
      {" 12: ON  HS 12dB  Fc  400.00 Hz  Gain    8.0 dB", Type::HIGH_SHELF,
       400.0 / std::pow(10.0, 0.1), std::sqrt(0.5)},
      {" 19: ON  Notch    Fc 1000.00 Hz ", Type::NOTCH, 1000.0, 30.0},
      {" 20: ON  Notch Q  Fc 1250.00 Hz  Q   0.61", Type::NOTCH, 1250.0, 0.61},
      {"  1: ON  All pass  Fc 1600.00 Hz  Q   0.61", Type::ALL_PASS, 1600.0, 0.61},
  };
  std::string text =
      "Filter Settings file\r\n\r\nRoom EQ V5.40 Beta 125\r\n\r\nEqualiser: Generic\r\n";
  for (const auto& test : cases)
    text += std::string("Filter") + test.line + "\r\n";
  text += "Filter  2: OFF None      \r\n";

  const auto result = CAEEqualizerFile::Parse(text);
  EXPECT_TRUE(result.error == Error::NONE) << result.text;
  ASSERT_EQ(result.config.bands.size(), std::size(cases));
  for (size_t i = 0; i < std::size(cases); ++i)
  {
    const AEEqualizerBand& band = result.config.bands[i];
    EXPECT_TRUE(band.enabled);
    EXPECT_TRUE(band.type == cases[i].type) << cases[i].line;
    EXPECT_NEAR(band.frequency, cases[i].frequency, 1e-9) << cases[i].line;
    EXPECT_NEAR(band.width, cases[i].width, 1e-9) << cases[i].line;
  }
}

TEST(TestAEEqualizerFile, ReadsNumbersOfOtherLocales)
{
  // Room EQ Wizard writes thousands separators and decimals the way the computer's locale does.
  for (const char* frequency : {"1234", "1,234", "1.234", "1'234",
                                "1\xC2\xA0"
                                "234",
                                "1\xE2\x80\xAF"
                                "234",
                                "1\xE2\x80\x99"
                                "234",
                                "1\xA0"
                                "234",
                                "1,234.0", "1.234,0", "1.234e3"})
  {
    const AEEqualizerBand band =
        OnlyBand(std::string("Filter 1: ON PK Fc ") + frequency + " Hz Gain -6,5 dB Q 0,71");
    EXPECT_DOUBLE_EQ(band.frequency, 1234.0) << frequency;
    EXPECT_DOUBLE_EQ(band.gain, -6.5) << frequency;
    EXPECT_DOUBLE_EQ(band.width, 0.71) << frequency;
  }
}

TEST(TestAEEqualizerFile, ConvertsShelves)
{
  // Without C, a shelf with a Q or a slope gives its corner, not its centre. The values follow
  // from Equalizer APO's BiQuadFilter.cpp.
  AEEqualizerBand band = OnlyBand("Filter: ON LS 12dB Fc 100 Hz Gain 8 dB");
  EXPECT_NEAR(band.frequency, 100.0 * std::pow(10.0, 0.1), 1e-9);
  EXPECT_NEAR(band.width, std::sqrt(0.5), 1e-9);

  band = OnlyBand("Filter: ON HS 6dB Fc 1000 Hz Gain -8 dB");
  const double a = std::pow(10.0, -0.2);
  EXPECT_NEAR(band.frequency, 1000.0 / std::pow(10.0, 0.2), 1e-9);
  EXPECT_NEAR(band.width, 1.0 / std::sqrt(a + 1.0 / a + 2.0), 1e-9);

  band = OnlyBand("Filter: ON LS Fc 100 Hz Gain 8 dB Q 0.70710678118654752");
  EXPECT_NEAR(band.frequency, 100.0 * std::pow(10.0, 0.1), 1e-9);

  // The centre, all of them.
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON LS Fc 100 Hz Gain 8 dB").frequency, 100.0);
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON LSC 6 dB Fc 100 Hz Gain 8 dB").frequency, 100.0);
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON LSQ Fc 100 Hz Gain 8 dB Q 0.7").frequency, 100.0);
}

TEST(TestAEEqualizerFile, ReadsWidths)
{
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON LP Fc 100 Hz").width, std::sqrt(0.5));
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON HPQ Fc 100 Hz Q 0.5").width, 0.5);
  EXPECT_DOUBLE_EQ(OnlyBand("Filter: ON NO Fc 100 Hz").width, 30.0);
  const AEEqualizerBand band = OnlyBand("Filter: ON PEQ Fc 100 Hz Gain 1 dB BW Oct 0.167");
  EXPECT_TRUE(band.octaves);
  EXPECT_DOUBLE_EQ(band.width, 0.167);
}

TEST(TestAEEqualizerFile, ReadsChannels)
{
  const auto result = CAEEqualizerFile::Parse("\xEF\xBB\xBFPreamp: -3 dB\n"
                                              "Channel: L r\n"
                                              "Preamp: -1 dB\n"
                                              "Preamp: -1,5 dB\n"
                                              "Filter 1: ON PK Fc 100 Hz Gain 1 dB Q 1\n"
                                              "Channel: SUB 7\n"
                                              "Filter 2: ON PK Fc 50 Hz Gain 1 dB Q 1\n"
                                              "Channel: all\n"
                                              "Preamp: -2 dB\n"
                                              "Filter 3: ON PK Fc 200 Hz Gain 1 dB Q 1\n");
  EXPECT_TRUE(result.error == Error::NONE);
  EXPECT_DOUBLE_EQ(result.config.preamp, -5.0);
  ASSERT_EQ(result.config.channelPreamps.size(), 1u);
  EXPECT_DOUBLE_EQ(result.config.channelPreamps[0].gain, -2.5);
  ASSERT_EQ(result.config.bands.size(), 3u);
  EXPECT_TRUE(result.config.bands[0].channels == AEEqualizerChannels({"L", "R"}));
  EXPECT_TRUE(result.config.bands[1].channels == AEEqualizerChannels({"LFE", "7"}));
  EXPECT_TRUE(result.config.bands[2].channels.empty());
}

TEST(TestAEEqualizerFile, RefusesWhatItCannotPlay)
{
  const std::string good = "Preamp: -3 dB\nFilter 1: ON PK Fc 100 Hz Gain 1 dB Q 1\n";
  for (const char* line : {"Include: other.txt",
                           "Device: Speakers",
                           "Copy: L=R",
                           "Delay: 5 ms",
                           "If: true",
                           "Convolution: a.wav",
                           "Stage: post-mix",
                           "Channel: XYZ",
                           "Channel: 0",
                           "Channel:",
                           "Preamp: loud",
                           "Preamp: `x` dB",
                           "Filter 2: ON LP 24dB Fc 100 Hz",
                           "Filter 2: ON LP BU24 Fc 100 Hz",
                           "Filter 2: ON HP2 Fc 100 Hz",
                           "Filter 2: ON L-T Fc 100 Hz Q 0.7",
                           "Filter 2: ON LS 24dB Fc 100 Hz Gain 3 dB",
                           "Filter 2: ON IIR Order 2 Coefficients 1 0 0 1 0 0",
                           "Filter 2: ON PA Fc 129.1Hz Gain -18.5dB",
                           "Filter 2: PK Fc 100 Hz Gain 1 dB Q 1",
                           "Filter 2: ON PK Fc 100 Hz Gain 1 dB",
                           "Filter 2: ON PK Gain 1 dB Q 1",
                           "Filter 2: ON PK Fc 100 Hz Q 1",
                           "Filter 2: ON PK Fc -100 Hz Gain 1 dB Q 1",
                           "Filter 2: ON PK Fc 0 Hz Gain 1 dB Q 1",
                           "Filter 2: ON PK Fc 100 Hz Gain 1e9 dB Q 1",
                           "Filter 2: ON PK Fc 100 Hz Gain 1 dB Q -1",
                           "Filter 2: ON PK Fc 100 Hz Gain 1 dB BW Oct 1e-9",
                           "Filter 2: ON PK Fc 1e999 Hz Gain 1 dB Q 1",
                           "Filter 2: ON PK Fc 1-2 Hz Gain 1 dB Q 1",
                           "Filter 2: ON LS 24dB Fc 100 Hz Gain 30 dB"})
    ExpectRefused(good + line + "\n", Error::UNSUPPORTED_LINE, 3);

  ExpectRefused(good + "GraphicEQ: 20 0; 100 1\n", Error::GRAPHIC_EQ, 3);
  ExpectRefused("", Error::NO_FILTERS, 0);
  ExpectRefused("Just: some\ntext", Error::NO_FILTERS, 0);
  ExpectRefused(std::string("P\0r\0e\0", 6), Error::NOT_TEXT, 0);

  std::string many;
  for (size_t i = 0; i < CAEEqualizerFile::MAX_BANDS; ++i)
    many += "Filter: ON PK Fc 100 Hz Gain 1 dB Q 1\n";
  EXPECT_TRUE(CAEEqualizerFile::Parse(many).error == Error::NONE);
  ExpectRefused(many + "Filter: ON PK Fc 100 Hz Gain 1 dB Q 1\n", Error::TOO_MANY_FILTERS,
                CAEEqualizerFile::MAX_BANDS + 1);
}

TEST(TestAEEqualizerFile, NamesTheRefusedLine)
{
  const auto result =
      CAEEqualizerFile::Parse("Preamp: 0 dB\r\n Include: \xC3\xA9t\xC3\xA9.txt\r\n");
  EXPECT_EQ(result.line, 2u);
  EXPECT_EQ(result.text, "Include: ??t??.txt");
}

TEST(TestAEEqualizerFile, WritesWhatItReads)
{
  AEEqualizerConfig config;
  config.preamp = -6.25;
  config.channelPreamps.push_back({1.5, {"L", "R"}});
  const Type types[] = {Type::PEAKING,
                        Type::LOW_SHELF,
                        Type::HIGH_SHELF,
                        Type::LOW_PASS,
                        Type::HIGH_PASS,
                        Type::FIRST_ORDER_LOW_PASS,
                        Type::FIRST_ORDER_HIGH_PASS,
                        Type::BAND_PASS,
                        Type::NOTCH,
                        Type::ALL_PASS};
  for (const Type type : types)
  {
    AEEqualizerBand band;
    band.type = type;
    band.frequency = 12.345; // three decimals, which must not come back as 12345
    band.gain = band.HasGain() ? -0.125 : 0.0;
    band.width = band.HasWidth() ? 0.731 : 1.0;
    config.bands.push_back(band);
  }
  config.bands[0].octaves = true;
  config.bands[1].enabled = false;
  config.bands[2].channels = {"LFE"};
  config.bands[3].channels = {"LFE"};

  const std::string text = CAEEqualizerFile::Write(config);
  const auto result = CAEEqualizerFile::Parse(text);
  EXPECT_TRUE(result.error == Error::NONE) << text;
  EXPECT_TRUE(result.config == config) << text;
  EXPECT_EQ(CAEEqualizerFile::Write(result.config), text);

  // A preset whose filters were all deleted stays a preset.
  EXPECT_TRUE(CAEEqualizerFile::Parse(CAEEqualizerFile::Write({})).error == Error::NONE);
}

TEST(TestAEEqualizerFile, WritesEqualizerApoText)
{
  const std::string text = "Preamp: -6.1 dB\n"
                           "Filter 1: ON LSC Fc 105 Hz Gain 6.4 dB Q 0.7\n"
                           "Channel: L\n"
                           "Filter 2: OFF PK Fc 8800.5 Hz Gain -5 dB Q 1.42\n"
                           "Channel: ALL\n"
                           "Filter 3: ON NO Fc 50 Hz Q 30\n"
                           "Filter 4: ON HP1 Fc 20 Hz\n";
  EXPECT_EQ(CAEEqualizerFile::Write(CAEEqualizerFile::Parse(text).config), text);
}
