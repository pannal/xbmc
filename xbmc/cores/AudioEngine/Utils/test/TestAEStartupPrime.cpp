/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/Utils/AEStartupPrime.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/VideoPlayer/AudioSinkAE.h"
#include "cores/VideoPlayer/DVDClock.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "settings/Settings.h"
#include "test/TestUtils.h"
#include "utils/XBMCTinyXML2.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstring>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace
{
const tinyxml2::XMLElement* FindSetting(const tinyxml2::XMLElement* element, const char* id)
{
  for (; element; element = element->NextSiblingElement())
  {
    const char* attr = element->Attribute("id");
    if (std::strcmp(element->Name(), "setting") == 0 && attr && std::strcmp(attr, id) == 0)
      return element;
    if (const auto* found = FindSetting(element->FirstChildElement(), id))
      return found;
  }
  return nullptr;
}
} // namespace

TEST(TestAEStartupPrime, SettingIsVisibleAndDefaultsOn)
{
  CXBMCTinyXML2 doc;
  ASSERT_TRUE(doc.LoadFile(XBMC_REF_FILE_PATH("system/settings/settings.xml")));
  const auto* setting =
      FindSetting(doc.RootElement(), CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME);
  ASSERT_NE(nullptr, setting);
  EXPECT_STREQ("boolean", setting->Attribute("type"));
  const auto* def = setting->FirstChildElement("default");
  ASSERT_NE(nullptr, def);
  EXPECT_STREQ("true", def->GetText());
  EXPECT_NE(nullptr, setting->FirstChildElement("control"));
}

TEST(TestAEStartupPrime, ReceiverProfileOffersEveryProfileAndDefaultsToCustom)
{
  CXBMCTinyXML2 doc;
  ASSERT_TRUE(doc.LoadFile(XBMC_REF_FILE_PATH("system/settings/settings.xml")));
  const auto* setting =
      FindSetting(doc.RootElement(), CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE);
  ASSERT_NE(nullptr, setting);
  EXPECT_STREQ("integer", setting->Attribute("type"));
  EXPECT_STREQ(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME, setting->Attribute("parent"));
  const auto* def = setting->FirstChildElement("default");
  ASSERT_NE(nullptr, def);
  EXPECT_EQ(std::to_string(AEStartupPrime::PRIME_PROFILE_CUSTOM), def->GetText());
  EXPECT_EQ(AEStartupPrime::PRIME_PROFILE_CUSTOM, AEStartupPrime::DEFAULT_PRIME_PROFILE);
  const auto* options = setting->FirstChildElement("constraints")->FirstChildElement("options");
  ASSERT_NE(nullptr, options);
  std::vector<std::string> values;
  for (const auto* option = options->FirstChildElement("option"); option;
       option = option->NextSiblingElement("option"))
    values.emplace_back(option->GetText());
  EXPECT_EQ((std::vector<std::string>{std::to_string(AEStartupPrime::PRIME_PROFILE_FAST_LOCK),
                                      std::to_string(AEStartupPrime::PRIME_PROFILE_MEDIUM_LOCK),
                                      std::to_string(AEStartupPrime::PRIME_PROFILE_SLOW_LOCK),
                                      std::to_string(AEStartupPrime::PRIME_PROFILE_CUSTOM)}),
            values);
}

TEST(TestAEStartupPrime, OnlyAc3Eac3DtsAndTrueHDCodecsArePrimed)
{
  for (AVCodecID codec : {AV_CODEC_ID_AC3, AV_CODEC_ID_EAC3, AV_CODEC_ID_DTS, AV_CODEC_ID_TRUEHD})
    EXPECT_TRUE(AEStartupPrime::IsPrimeCodec(codec)) << static_cast<int>(codec);
  for (AVCodecID codec : {AV_CODEC_ID_MLP, AV_CODEC_ID_PCM_S16LE, AV_CODEC_ID_AAC, AV_CODEC_ID_NONE})
    EXPECT_FALSE(AEStartupPrime::IsPrimeCodec(codec)) << static_cast<int>(codec);
}

TEST(TestAEStartupPrime, OnlyAc3Eac3DtsAndTrueHDStreamsArePrimed)
{
  for (CAEStreamInfo::DataType type :
       {CAEStreamInfo::STREAM_TYPE_AC3, CAEStreamInfo::STREAM_TYPE_EAC3,
        CAEStreamInfo::STREAM_TYPE_DTS_512, CAEStreamInfo::STREAM_TYPE_DTS_1024,
        CAEStreamInfo::STREAM_TYPE_DTS_2048, CAEStreamInfo::STREAM_TYPE_DTSHD_CORE,
        CAEStreamInfo::STREAM_TYPE_DTSHD, CAEStreamInfo::STREAM_TYPE_DTSHD_MA,
        CAEStreamInfo::STREAM_TYPE_TRUEHD})
    EXPECT_TRUE(AEStartupPrime::IsPrimeType(type)) << static_cast<int>(type);
  for (CAEStreamInfo::DataType type :
       {CAEStreamInfo::STREAM_TYPE_NULL, CAEStreamInfo::STREAM_TYPE_MLP})
    EXPECT_FALSE(AEStartupPrime::IsPrimeType(type)) << static_cast<int>(type);
}

namespace
{
class BitWriter
{
public:
  explicit BitWriter(std::vector<uint8_t>& out) : m_out(out) {}
  void Put(unsigned int bits, uint32_t value)
  {
    for (; bits > 0; --bits, ++m_pos)
    {
      if ((value >> (bits - 1)) & 1)
        m_out[m_pos >> 3] |= 0x80 >> (m_pos & 7);
    }
  }

private:
  std::vector<uint8_t>& m_out;
  unsigned int m_pos = 0;
};

// 48 kHz, 512-sample DTS core frame; the audio data after the header is filler.
std::vector<uint8_t> DtsCoreFrame(unsigned int amode = 2,
                                  unsigned int lfe = 0,
                                  bool extAudio = false,
                                  unsigned int size = 1006)
{
  std::vector<uint8_t> frame(size, 0x5A);
  std::fill_n(frame.begin(), 14, 0);
  BitWriter w(frame);
  w.Put(32, 0x7FFE8001);
  w.Put(1, 1); // FTYPE
  w.Put(5, 31); // SHORT
  w.Put(1, 0); // CPF
  w.Put(7, 15); // NBLKS
  w.Put(14, size - 1); // FSIZE
  w.Put(6, amode);
  w.Put(4, 13); // SFREQ 48 kHz
  w.Put(5, 15); // RATE
  w.Put(8, 0); // FixedBit .. EXT_AUDIO_ID
  w.Put(1, extAudio ? 1 : 0);
  w.Put(1, 1); // ASPF
  w.Put(2, lfe);
  w.Put(1, 0); // HFLAG
  w.Put(1, 0); // FILTS
  w.Put(4, 7); // VERNUM
  return frame;
}

// The first DTS-HD MA + DTS:X extension substream of a 7.1 encode, which the encoder
// already made silent, with 8 filler bytes added to the first XLL segment. The asset
// descriptor's DTS:X start moves with them (21 -> 23 four-byte units), so the silence
// must move it back.
const std::vector<uint8_t> PaddedSilentDtsXExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x04, 0xE0, 0x16, 0x78, 0x00, 0x80, 0x80,
    0x22, 0xC2, 0xC0, 0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x04, 0x02, 0x01, 0x17,
    0x80, 0x00, 0x00, 0x00, 0x30, 0x05, 0xC0, 0x01, 0x14, 0x50, 0x03, 0x00,
    0x20, 0x00, 0x40, 0xF2, 0x41, 0xA2, 0x95, 0x47, 0x00, 0xC3, 0xC5, 0x88,
    0xC1, 0x8A, 0x80, 0xBD, 0x16, 0x05, 0x94, 0x0B, 0xDF, 0x02, 0xF1, 0x3C,
    0x86, 0xAC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x92, 0xE3, 0x08, 0x47, 0xBD, 0xF0, 0x1F, 0xB3, 0x00, 0x80,
    0x76, 0x60, 0x10, 0x0E, 0xCC, 0x02, 0x01, 0xD9, 0x80, 0x40, 0x3B, 0x3D,
    0x98, 0x07, 0x66, 0x01, 0xD9, 0x98, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2B, 0x2C, 0x12, 0x04, 0x00, 0x00, 0xAE, 0xCF, 0x80, 0x00, 0x5A, 0x5A,
    0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x80, 0x00, 0x40, 0x40, 0x00, 0x00,
    0x02, 0x00, 0x08, 0x50, 0x28, 0x4B, 0xFA, 0x71, 0x0D, 0x62, 0x02, 0xFA,
    0x02, 0xDC, 0x13, 0x71, 0x0D, 0xC8, 0x37, 0x3C, 0xF1, 0x02, 0x03, 0xCF,
    0xEF, 0x7C, 0x05, 0x38, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x57, 0x9F, 0x02, 0x00, 0x7B, 0x6D, 0x80, 0x00, 0x40, 0x00, 0x00, 0x00};

// The encoder's own silent extension substream, before the filler was added.
const std::vector<uint8_t> SilentDtsXExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x04, 0xE0, 0x15, 0x78, 0x00, 0x80, 0x80,
    0x20, 0xC2, 0xC0, 0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x04, 0x02, 0x01, 0x07,
    0x80, 0x00, 0x00, 0x00, 0x30, 0x05, 0x40, 0x01, 0x14, 0x50, 0x03, 0x00,
    0x20, 0x00, 0x39, 0x40, 0x41, 0xA2, 0x95, 0x47, 0x00, 0xC3, 0xC1, 0x88,
    0xC1, 0x8A, 0x80, 0x34, 0x10, 0x05, 0x94, 0x0B, 0xDF, 0x02, 0xF1, 0x3C,
    0x86, 0xAC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x92, 0xE3, 0x08, 0x47, 0xBD, 0xF0, 0x1F, 0xB3, 0x00, 0x80,
    0x76, 0x60, 0x10, 0x0E, 0xCC, 0x02, 0x01, 0xD9, 0x80, 0x40, 0x3B, 0x3D,
    0x98, 0x07, 0x66, 0x01, 0xD9, 0x98, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2B, 0x2C, 0x02, 0x04, 0x00, 0x00, 0xB5, 0x68, 0x80, 0x00, 0x80, 0x00,
    0x40, 0x40, 0x00, 0x00, 0x02, 0x00, 0x08, 0x50, 0x28, 0x4B, 0xFA, 0x71,
    0x0D, 0x62, 0x02, 0xFA, 0x02, 0xDC, 0x13, 0x71, 0x0D, 0xC8, 0x37, 0x3C,
    0xF1, 0x02, 0x03, 0xCF, 0xEF, 0x7C, 0x05, 0x38, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x57, 0x9F, 0x02, 0x00, 0x7B, 0x6D, 0x80, 0x00,
    0x40, 0x00, 0x00, 0x00};

// The headers of a DTS-HD HRA 7.1 extension substream (one XXCH asset, DTS:X data
// removed) with silent side and rear channels and 8 filler bytes in the audio data.
const std::vector<uint8_t> PaddedSilentDtsHraExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0x60, 0x09, 0x78, 0x00, 0x80, 0x80, 0x0B, 0xC1, 0x40,
    0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x00, 0x82, 0x01, 0x78, 0x20, 0x00, 0x9A, 0x6E, 0x47, 0x00,
    0x4A, 0x03, 0x2A, 0xA0, 0x02, 0x3C, 0x4E, 0x32, 0xF2, 0x28, 0x4D, 0xEE, 0x80, 0x20, 0x07,
    0x7E, 0xE0, 0x00, 0x42, 0x00, 0x01, 0x6F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF8, 0x34, 0x46,
    0x00, 0x00, 0x0F, 0xFF, 0xFF, 0xFF, 0xF0, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A,
    0x00};

const std::vector<uint8_t> SilentDtsHraExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0x60, 0x08, 0x78, 0x00, 0x80, 0x80, 0x09, 0xC1, 0x40,
    0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x00, 0x82, 0x01, 0x38, 0x20, 0x00, 0xAF, 0x1E, 0x47, 0x00,
    0x4A, 0x03, 0x2A, 0xA0, 0x01, 0xBC, 0x4E, 0x70, 0x3A, 0x28, 0x4D, 0xEE, 0x80, 0x20, 0x07,
    0x7E, 0xE0, 0x00, 0x42, 0x00, 0x01, 0x6F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF8, 0x34, 0x46,
    0x00, 0x00, 0x0F, 0xFF, 0xFF, 0xFF, 0xF0, 0x00};

// The same for a DTS-HD HRA 5.1 extension substream (one XBR asset): no bits are
// allocated in any subband, and the audio data has 8 filler bytes.
const std::vector<uint8_t> PaddedSilentDtsHraXbrExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0x60, 0x0C, 0x78, 0x00, 0x80, 0x80, 0x11, 0xC1, 0x20,
    0x5F, 0x01, 0x69, 0xE0, 0x00, 0x84, 0x04, 0x70, 0x20, 0x00, 0x00, 0xE2, 0xF4, 0x65, 0x5E,
    0x31, 0x5E, 0x34, 0x00, 0xDD, 0x0F, 0xFF, 0xFF, 0xF8, 0x8C, 0xB9, 0x2D, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x24, 0xFF, 0xFF, 0xFF, 0xFF, 0x80,
    0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x5A, 0x00, 0x00};

const std::vector<uint8_t> SilentDtsHraXbrExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x03, 0x60, 0x0B, 0x78, 0x00, 0x80, 0x80, 0x0F, 0xC1, 0x20,
    0x5F, 0x01, 0x69, 0xE0, 0x00, 0x84, 0x03, 0xF0, 0x20, 0x00, 0x00, 0x44, 0xFC, 0x65, 0x5E,
    0x31, 0x5E, 0x34, 0x00, 0xBD, 0x0F, 0xFF, 0xFF, 0xF8, 0x8C, 0xE6, 0x35, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x24, 0xFF, 0xFF, 0xFF, 0xFF, 0x80,
    0x00, 0x00};

// Writes a big-endian bit field of an extension substream header and redoes the header CRC.
void SetExssField(std::vector<uint8_t>& exss,
                  unsigned int headerSize,
                  unsigned int pos,
                  unsigned int bits,
                  unsigned int value)
{
  for (unsigned int i = 0; i < bits; ++i)
  {
    const unsigned int bit = pos + i;
    const uint8_t mask = 0x80 >> (bit % 8);
    if (value >> (bits - 1 - i) & 1)
      exss[bit / 8] |= mask;
    else
      exss[bit / 8] &= ~mask;
  }
  uint16_t crc = 0xFFFF;
  for (unsigned int i = 5; i < headerSize - 2; ++i)
  {
    crc ^= exss[i] << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  exss[headerSize - 2] = crc >> 8;
  exss[headerSize - 1] = crc & 0xFF;
}

std::vector<uint8_t> Swapped(std::vector<uint8_t> data)
{
  for (size_t i = 0; i + 1 < data.size(); i += 2)
    std::swap(data[i], data[i + 1]);
  return data;
}
} // namespace

TEST(TestAEStartupPrime, DtsSilenceKeepsTheCoreHeaderAndDropsTheAudio)
{
  for (const unsigned int amode : {0u, 2u, 9u})
  {
    for (const unsigned int lfe : {0u, 1u, 2u})
    {
      const auto frame = DtsCoreFrame(amode, lfe);
      std::vector<uint8_t> out;
      ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(frame.data(), frame.size(), false, out))
          << amode << " " << lfe;
      ASSERT_EQ(frame.size(), out.size());
      EXPECT_TRUE(std::equal(frame.begin(), frame.begin() + 4, out.begin()));
      EXPECT_EQ(frame[5] & 0xFC, out[5] & 0xFC); // NBLKS, CPF cleared
      EXPECT_TRUE(std::equal(frame.begin() + 6, frame.begin() + 10, out.begin() + 6));
      EXPECT_EQ(0, std::count(out.begin(), out.end(), 0x5A));
    }
  }
}

TEST(TestAEStartupPrime, DtsSilenceMatchesForLittleEndianAndDtsHdPackets)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> expected;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, expected));

  const auto le = Swapped(core);
  std::vector<uint8_t> out;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(le.data(), le.size(), true, out));
  EXPECT_EQ(Swapped(expected), out);

  auto hd = core;
  hd.insert(hd.end(), {0x64, 0x58, 0x20, 0x25, 0x00, 0x00, 0x00, 0x00});
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(hd.data(), hd.size(), false, out));
  EXPECT_EQ(expected, out);
}

TEST(TestAEStartupPrime, DtsHdMaSilenceKeepsTheLosslessExtension)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsXExss.begin(), PaddedSilentDtsXExss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsXExss.begin(), SilentDtsXExss.end());
  EXPECT_EQ(expected, out);

  // An asset descriptor that runs past the header CRC is rejected, so the DTS:X fields
  // are never read from or written beyond the header.
  {
    auto exss = PaddedSilentDtsXExss;
    const unsigned int headerSize = 40, descriptorSizePos = 106;
    ASSERT_EQ(22u, (exss[descriptorSizePos / 8] & 0x3F) << 3 |
                       exss[descriptorSizePos / 8 + 1] >> 5);
    exss[descriptorSizePos / 8] |= 0x3F; // 9-bit size field = 511
    exss[descriptorSizePos / 8 + 1] |= 0xE0;
    uint16_t crc = 0xFFFF;
    for (unsigned int i = 5; i < headerSize - 2; ++i)
    {
      crc ^= exss[i] << 8;
      for (int bit = 0; bit < 8; ++bit)
        crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    exss[headerSize - 2] = crc >> 8;
    exss[headerSize - 1] = crc & 0xFF;
    auto oversized = core;
    oversized.insert(oversized.end(), exss.begin(), exss.end());
    ASSERT_TRUE(
        AEStartupPrime::MakeDtsSilence(oversized.data(), oversized.size(), false, out));
    EXPECT_EQ(silentCore, out);
  }

  // A lossless extension that fails its CRC falls back to the silent core alone.
  packet[core.size() + 40 + 10] ^= 0x01;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEStartupPrime, DtsHdSilenceIsTheCoreAloneForExtensionsItCantCheck)
{
  std::vector<uint8_t> out;

  // A smoothed stream's lossless frame that ends before its asset: the rest of the asset
  // is the next frame's fragment.
  {
    const auto core = DtsCoreFrame();
    std::vector<uint8_t> silentCore;
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, silentCore));
    auto exss = PaddedSilentDtsXExss;
    const unsigned int headerSize = 40, exssSizePos = 51, assetSizePos = 90, xllSizePos = 175;
    const unsigned int xllSize = static_cast<unsigned int>(exss.size()) - headerSize;
    exss.insert(exss.end(), 4, 0);
    SetExssField(exss, headerSize, exssSizePos, 16, static_cast<unsigned int>(exss.size()) - 1);
    SetExssField(exss, headerSize, assetSizePos, 16, xllSize + 4 - 1);
    SetExssField(exss, headerSize, xllSizePos, 16, xllSize + 4 - 1);
    auto packet = core;
    packet.insert(packet.end(), exss.begin(), exss.end());
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
    EXPECT_EQ(silentCore, out);
  }

  // An HRA asset followed by data (DTS:X) that nothing in the header points at.
  {
    const auto core = DtsCoreFrame(9, 1, false, 1008);
    std::vector<uint8_t> silentCore;
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, silentCore));
    auto exss = PaddedSilentDtsHraExss;
    exss.insert(exss.end(), 4, 0);
    SetExssField(exss, 28, 51, 16, static_cast<unsigned int>(exss.size()) - 1);
    auto packet = core;
    packet.insert(packet.end(), exss.begin(), exss.end());
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
    EXPECT_EQ(silentCore, out);
  }
}

TEST(TestAEStartupPrime, DtsHdHraSilenceKeepsTheXxchExtension)
{
  const auto core = DtsCoreFrame(9, 1, false, 1008);
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsHraExss.begin(), PaddedSilentDtsHraExss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsHraExss.begin(), SilentDtsHraExss.end());
  EXPECT_EQ(expected, out);

  // An XXCH header that fails its CRC falls back to the silent core alone.
  packet[core.size() + 28 + 6] ^= 0x01;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEStartupPrime, DtsHdHraSilenceKeepsTheXbrExtension)
{
  const auto core = DtsCoreFrame(9, 2, false, 1008);
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(core.data(), core.size(), false, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsHraXbrExss.begin(),
                PaddedSilentDtsHraXbrExss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsHraXbrExss.begin(), SilentDtsHraXbrExss.end());
  EXPECT_EQ(expected, out);

  // An XBR header that fails its CRC falls back to the silent core alone.
  packet[core.size() + 28 + 6] ^= 0x01;
  ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEStartupPrime, DtsExtensionHeadersTooShortForTheirFieldsAreRejected)
{
  auto setBits = [](std::vector<uint8_t>& data, size_t pos, unsigned int bits, unsigned int value)
  {
    for (; bits > 0; --bits, ++pos)
    {
      const uint8_t mask = 0x80 >> (pos & 7);
      data[pos >> 3] = ((value >> (bits - 1)) & 1) ? (data[pos >> 3] | mask)
                                                   : (data[pos >> 3] & ~mask);
    }
  };
  auto find = [](const std::vector<uint8_t>& data, uint32_t sync)
  {
    for (size_t i = 0; i + 4 <= data.size(); ++i)
      if ((uint32_t{data[i]} << 24 | data[i + 1] << 16 | data[i + 2] << 8 | data[i + 3]) == sync)
        return i;
    return data.size();
  };

  // Header sizes below the fields they hold would underflow the CRC length.
  struct Case
  {
    std::vector<uint8_t> core;
    std::vector<uint8_t> exss;
    uint32_t sync;
    unsigned int sizePos;
    unsigned int sizeBits;
  };
  const Case cases[] = {
      {DtsCoreFrame(), PaddedSilentDtsXExss, 0x41A29547, 36, 8}, // XLL
      {DtsCoreFrame(9, 1, false, 1008), PaddedSilentDtsHraExss, 0x47004A03, 32, 6}, // XXCH
  };
  for (const auto& c : cases)
  {
    std::vector<uint8_t> silentCore;
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(c.core.data(), c.core.size(), false, silentCore));
    for (const unsigned int size : {0u, 1u, 3u})
    {
      auto exss = c.exss;
      const size_t at = find(exss, c.sync);
      ASSERT_LT(at, exss.size());
      setBits(exss, at * 8 + c.sizePos, c.sizeBits, size);
      auto packet = c.core;
      packet.insert(packet.end(), exss.begin(), exss.end());
      std::vector<uint8_t> out;
      ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out));
      EXPECT_EQ(silentCore, out) << std::hex << c.sync << " " << size;
    }
  }

  // The same for the extension substream header itself.
  for (const unsigned int size : {0u, 1u, 3u})
  {
    auto exss = PaddedSilentDtsXExss;
    const bool wide = exss[5] & 0x20;
    setBits(exss, 43, 8 + 4 * wide, size);
    auto packet = DtsCoreFrame();
    std::vector<uint8_t> silentCore;
    ASSERT_TRUE(AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, silentCore));
    packet.insert(packet.end(), exss.begin(), exss.end());
    std::vector<uint8_t> out;
    EXPECT_TRUE(!AEStartupPrime::MakeDtsSilence(packet.data(), packet.size(), false, out) ||
                out == silentCore)
        << size;
  }
}

TEST(TestAEStartupPrime, UnsupportedDtsFramesAreRejected)
{
  std::vector<std::vector<uint8_t>> frames;
  frames.push_back(DtsCoreFrame(2, 0, true)); // EXT_AUDIO
  frames.push_back(DtsCoreFrame(10)); // user defined layout
  frames.push_back(DtsCoreFrame(2, 3)); // invalid LFE
  auto shortPacket = DtsCoreFrame();
  shortPacket.pop_back();
  frames.push_back(shortPacket);
  auto badExtension = DtsCoreFrame();
  badExtension.insert(badExtension.end(), {0x00, 0x00, 0x00, 0x00});
  frames.push_back(badExtension);
  auto fourteenBit = DtsCoreFrame();
  fourteenBit[0] = 0x1F;
  fourteenBit[1] = 0xFF;
  frames.push_back(fourteenBit);
  for (size_t i = 0; i < frames.size(); ++i)
  {
    std::vector<uint8_t> out{1};
    EXPECT_FALSE(AEStartupPrime::MakeDtsSilence(frames[i].data(), frames[i].size(), false, out))
        << i;
    EXPECT_TRUE(out.empty()) << i;
  }
}

TEST(TestAEStartupPrime, DtsSilenceCoversThePrimeForTheShortestFrames)
{
  for (const unsigned int rate : {32000u, 44100u, 48000u, 96000u, 192000u})
    for (const unsigned int ms : {AEStartupPrime::MIN_PRIME_MS, AEStartupPrime::DEFAULT_PRIME_MS,
                                  AEStartupPrime::MAX_PRIME_MS})
      EXPECT_GE(AEStartupPrime::DtsPrimeFrames(rate, ms) * 256 * 1000, uint64_t{ms} * rate)
          << rate << " " << ms;
}

namespace
{
struct FakeSink
{
  // Frames accepted per write call; 0 refuses. The last entry repeats.
  std::vector<unsigned int> accepts{UINT_MAX};
  size_t calls{0};
  uint64_t written{0};
  std::function<void()> afterWrite;

  unsigned int Write(unsigned int /*offset*/, unsigned int remaining)
  {
    const unsigned int limit = accepts[std::min(calls, accepts.size() - 1)];
    ++calls;
    const unsigned int w = std::min(limit, remaining);
    written += w;
    if (afterWrite)
      afterWrite();
    return w;
  }
};

AEStartupPrime::PrimeResult Prime(size_t count,
                                  unsigned int sinkRate,
                                  unsigned int burstFrames,
                                  FakeSink& sink,
                                  const bool& cancelled)
{
  return AEStartupPrime::WritePrimeBursts(
      count, AEStartupPrime::MaxPrimeFrames(sinkRate, AEStartupPrime::DEFAULT_PRIME_MS), [&cancelled] { return cancelled; },
      [burstFrames](size_t) { return burstFrames; },
      [&sink](unsigned int offset, unsigned int remaining)
      { return sink.Write(offset, remaining); });
}
} // namespace

TEST(TestAEStartupPrime, WholeBurstsNeverPassTheRequestedDuration)
{
  struct Case
  {
    unsigned int sinkRate;
    unsigned int burstFrames;
    unsigned int bursts;
  };
  // AC-3 at 32/44.1/48 kHz; E-AC-3 is packed at 4x the rate with 4x the burst length.
  // DTS 512-sample frames at 44.1/48 kHz; DTS-HD at 48 kHz is packed at 4x the rate.
  for (const Case& c : {Case{32000, 1536, 31}, Case{44100, 1536, 43}, Case{48000, 1536, 46},
                        Case{128000, 6144, 31}, Case{176400, 6144, 43}, Case{192000, 6144, 46},
                        Case{44100, 512, 129}, Case{48000, 512, 140}, Case{192000, 2048, 140}})
  {
    FakeSink sink;
    const bool cancelled = false;
    const auto result = Prime(512, c.sinkRate, c.burstFrames, sink, cancelled);
    EXPECT_EQ(AEStartupPrime::PrimeStop::Complete, result.stop) << c.sinkRate;
    EXPECT_EQ(c.bursts, result.bursts) << c.sinkRate;
    EXPECT_EQ(static_cast<uint64_t>(c.bursts) * c.burstFrames, result.sinkFrames) << c.sinkRate;
    EXPECT_LE(result.sinkFrames * 1000, uint64_t{AEStartupPrime::DEFAULT_PRIME_MS} * c.sinkRate)
        << c.sinkRate;
    EXPECT_GT((result.sinkFrames + c.burstFrames) * 1000,
              uint64_t{AEStartupPrime::DEFAULT_PRIME_MS} * c.sinkRate)
        << c.sinkRate;
  }
}

TEST(TestAEStartupPrime, StopsWhenTheSilenceRunsOut)
{
  FakeSink sink;
  const bool cancelled = false;
  const auto result = Prime(3, 48000, 1536, sink, cancelled);
  EXPECT_EQ(AEStartupPrime::PrimeStop::Complete, result.stop);
  EXPECT_EQ(3u, result.bursts);
  EXPECT_EQ(3u, result.codecFrames);
}

TEST(TestAEStartupPrime, CancelAfterPartialWriteFinishesTheBurst)
{
  FakeSink sink;
  sink.accepts = {512};
  bool cancelled = false;
  sink.afterWrite = [&] { cancelled = true; };
  const auto result = Prime(64, 48000, 1536, sink, cancelled);
  EXPECT_EQ(AEStartupPrime::PrimeStop::Cancelled, result.stop);
  EXPECT_EQ(1u, result.bursts);
  EXPECT_EQ(1536u, result.sinkFrames);
  EXPECT_EQ(3u, sink.calls);
}

TEST(TestAEStartupPrime, CancelBeforeAnyBurstWritesNothing)
{
  FakeSink sink;
  const bool cancelled = true;
  const auto result = Prime(64, 48000, 1536, sink, cancelled);
  EXPECT_EQ(AEStartupPrime::PrimeStop::Cancelled, result.stop);
  EXPECT_EQ(0u, result.sinkFrames);
  EXPECT_EQ(0u, sink.calls);
}

TEST(TestAEStartupPrime, RefusalBetweenBurstsKeepsTheOutputAligned)
{
  FakeSink sink;
  sink.accepts = {1536, 1536, 0};
  const bool cancelled = false;
  const auto result = Prime(64, 48000, 1536, sink, cancelled);
  EXPECT_EQ(AEStartupPrime::PrimeStop::WriteFailed, result.stop);
  EXPECT_EQ(2u, result.bursts);
  EXPECT_EQ(2u * 1536, result.sinkFrames);
}

TEST(TestAEStartupPrime, RefusalInsideABurstIsReportedAsTruncated)
{
  FakeSink sink;
  sink.accepts = {1536, 1000, 0};
  const bool cancelled = false;
  const auto result = Prime(64, 48000, 1536, sink, cancelled);
  EXPECT_EQ(AEStartupPrime::PrimeStop::Truncated, result.stop);
  EXPECT_EQ(1u, result.bursts);
  EXPECT_EQ(2536u, result.sinkFrames);
}

TEST(TestAEStartupPrime, OverlongWriteIsTreatedAsAFailure)
{
  const bool cancelled = false;
  const auto result = AEStartupPrime::WritePrimeBursts(
      4, AEStartupPrime::MaxPrimeFrames(48000, AEStartupPrime::DEFAULT_PRIME_MS), [&cancelled] { return cancelled; },
      [](size_t) { return 1536u; }, [](unsigned int, unsigned int remaining)
      { return remaining + 1; });
  EXPECT_EQ(AEStartupPrime::PrimeStop::WriteFailed, result.stop);
  EXPECT_EQ(0u, result.sinkFrames);
}

TEST(TestAEStartupPrime, AccumulatedFramesAreConsumedWithoutWriting)
{
  FakeSink sink;
  const bool cancelled = false;
  const auto result = AEStartupPrime::WritePrimeBursts(
      4, AEStartupPrime::MaxPrimeFrames(192000, AEStartupPrime::DEFAULT_PRIME_MS), [&cancelled] { return cancelled; },
      [](size_t i) { return i % 2 ? 6144u : 0u; }, [&sink](unsigned int offset, unsigned int n)
      { return sink.Write(offset, n); });
  EXPECT_EQ(AEStartupPrime::PrimeStop::Complete, result.stop);
  EXPECT_EQ(2u, result.bursts);
  EXPECT_EQ(4u, result.codecFrames);
  EXPECT_EQ(2u, sink.calls);
}

TEST(TestAEStartupPrime, WriteCanRaiseTheBurstCap)
{
  // A sink that recovered from running dry drops the credit: the prime's full length is written.
  FakeSink sink;
  uint64_t maxFrames = 1536;
  sink.afterWrite = [&maxFrames] { maxFrames = 3 * 1536; };
  const bool cancelled = false;
  const auto result = AEStartupPrime::WritePrimeBursts(
      6, maxFrames, [&cancelled] { return cancelled; }, [](size_t) { return 1536u; },
      [&sink](unsigned int offset, unsigned int n) { return sink.Write(offset, n); });
  EXPECT_EQ(AEStartupPrime::PrimeStop::Complete, result.stop);
  EXPECT_EQ(3u, result.bursts);
  EXPECT_EQ(3u * 1536u, result.sinkFrames);
}

namespace
{
class StartupClock : public CDVDClock
{
public:
  void ReachStartupDeadline()
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    // Exercise the real expiry path without a five-second sleep or a mock clock.
    m_startupHoldDeadline = 0;
  }

  void ReachStartupPresentationDeadline()
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    m_startupPresentationDeadline = 0;
  }

  bool Paused()
  {
    std::unique_lock<CCriticalSection> lock(m_critSection);
    return m_paused;
  }
};

class StartupSink : public CAudioSinkAE
{
public:
  using CAudioSinkAE::CAudioSinkAE;

  bool HasStartupFlags() const
  {
    std::lock_guard<std::mutex> lock(m_startupMutex);
    return m_startupSync.load() || m_startupResync.load();
  }
};

AEDelayStatus StartupDelay()
{
  AEDelayStatus status;
  status.startTime = std::chrono::steady_clock::now();
  status.delay = 0.1;
  return status;
}
} // namespace

TEST(TestAEStartupPrime, ExpiredClockCannotRequestPrimeOrSuppressResync)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  clock.ReachStartupDeadline();

  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_FALSE(sink.ConsumeStartupResync());
  EXPECT_FALSE(sink.SyncStartupClock(1000.0, StartupDelay()));
  EXPECT_FALSE(clock.IsStartupHeld());

  ASSERT_TRUE(sink.ArmStartupSync());
  EXPECT_TRUE(sink.WantsStartupSync());
  ASSERT_TRUE(sink.SyncStartupClock(1000.0, StartupDelay()));
  EXPECT_TRUE(sink.ConsumeStartupResync());
}

TEST(TestAEStartupPrime, DisplayPauseCancelsTheHoldItInterrupted)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  sink.NoteDisplayPause();
  sink.PauseForDisplay();

  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, SpeedPauseQueuedBeforeTheArmKeepsTheHold)
{
  StartupClock clock;
  StartupSink sink(&clock);
  // A network start leaves the full cache state and queues a pause, then Sync
  // arms before the audio thread reads it.
  const uint64_t queued = sink.GetPlayArmSerial();
  ASSERT_TRUE(sink.ArmStartupSync(true));

  EXPECT_FALSE(sink.PauseForSpeed(queued));
  EXPECT_TRUE(sink.WantsStartupSync());
  EXPECT_TRUE(clock.IsStartupHeld());
  ASSERT_TRUE(sink.SyncStartupClock(1000.0, StartupDelay()));
}

TEST(TestAEStartupPrime, UserPauseAfterASupersededPauseStillCancelsTheHold)
{
  StartupClock clock;
  StartupSink sink(&clock);
  const uint64_t queued = sink.GetPlayArmSerial();
  ASSERT_TRUE(sink.ArmStartupSync(true));
  ASSERT_FALSE(sink.PauseForSpeed(queued));

  EXPECT_TRUE(sink.PauseForSpeed(sink.GetPlayArmSerial()));
  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, SpeedPauseQueuedAfterTheArmCancelsTheHold)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync(true));

  EXPECT_TRUE(sink.PauseForSpeed(sink.GetPlayArmSerial()));
  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, StaleSpeedPauseStillPausesWithoutAPendingHold)
{
  StartupClock clock;
  StartupSink sink(&clock);
  const uint64_t queued = sink.GetPlayArmSerial();
  ASSERT_TRUE(sink.ArmStartupSync(true));
  clock.ReachStartupDeadline();

  EXPECT_TRUE(sink.PauseForSpeed(queued));
  EXPECT_FALSE(sink.HasStartupFlags());
}

TEST(TestAEStartupPrime, DisplayRearmDoesNotSupersedeAQueuedSpeedPause)
{
  StartupClock clock;
  StartupSink sink(&clock);
  // A user pause read its serial just before a display reset re-armed the hold;
  // no normal speed follows that re-arm, so the pause must still pause.
  const uint64_t queued = sink.GetPlayArmSerial();
  ASSERT_TRUE(sink.ArmStartupSync(false));

  EXPECT_TRUE(sink.PauseForSpeed(queued));
  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, DisplayRearmAfterAPlayArmStillSupersedesAnOlderPause)
{
  StartupClock clock;
  StartupSink sink(&clock);
  const uint64_t queued = sink.GetPlayArmSerial();
  ASSERT_TRUE(sink.ArmStartupSync(true));
  ASSERT_TRUE(sink.ArmStartupSync(false));

  EXPECT_FALSE(sink.PauseForSpeed(queued));
  EXPECT_TRUE(sink.WantsStartupSync());
  EXPECT_TRUE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, LateDisplayPauseKeepsTheHoldRearmedByDisplayReset)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  sink.NoteDisplayPause();
  // The display reset re-arms before the audio thread handles the display pause.
  ASSERT_TRUE(sink.ArmStartupSync());
  sink.PauseForDisplay();

  EXPECT_TRUE(sink.WantsStartupSync());
  EXPECT_TRUE(clock.IsStartupHeld());
  ASSERT_TRUE(sink.SyncStartupClock(1000.0, StartupDelay()));
}

TEST(TestAEStartupPrime, ExpiredClockIsClearedWhenResyncArrivesFirst)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  clock.ReachStartupDeadline();

  EXPECT_FALSE(sink.ConsumeStartupResync());
  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_FALSE(sink.WantsStartupSync());
}

TEST(TestAEStartupPrime, SupersededHandoffCannotCommitOrCancelTheNewClockOwner)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  uint64_t replacement;
  ASSERT_TRUE(clock.StartupHold(5.0, replacement));

  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_FALSE(sink.SyncStartupClock(1000.0, StartupDelay()));
  EXPECT_FALSE(sink.ConsumeStartupResync());
  sink.CancelStartupSync();
  EXPECT_TRUE(clock.IsStartupHeld(replacement));
}

TEST(TestAEStartupPrime, CancelSupersededHandoffLeavesTheNewClockOwnerHeld)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  uint64_t replacement;
  ASSERT_TRUE(clock.StartupHold(5.0, replacement));

  sink.CancelStartupSync();
  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_TRUE(clock.IsStartupHeld(replacement));
}

TEST(TestAEStartupPrime, CommittedClockKeepsOneResyncExemption)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  ASSERT_TRUE(sink.SyncStartupClock(1000.0, StartupDelay()));

  EXPECT_FALSE(clock.IsStartupHeld());
  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_TRUE(sink.ConsumeStartupResync());
  EXPECT_FALSE(sink.ConsumeStartupResync());
  EXPECT_FALSE(sink.HasStartupFlags());
}

TEST(TestAEStartupPrime, PauseTakesClockOwnershipAndInvalidatesTheHandoff)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  clock.Pause(true);

  EXPECT_FALSE(sink.WantsStartupSync());
  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_FALSE(sink.SyncStartupClock(1000.0, StartupDelay()));
  sink.CancelStartupSync();
  EXPECT_TRUE(clock.Paused());
}

TEST(TestAEStartupPrime, InvalidPresentationAnchorClearsBothStartupFlags)
{
  StartupClock clock;
  StartupSink sink(&clock);
  ASSERT_TRUE(sink.ArmStartupSync());
  EXPECT_FALSE(sink.SyncStartupClock(std::numeric_limits<double>::quiet_NaN(), StartupDelay()));

  EXPECT_FALSE(sink.HasStartupFlags());
  EXPECT_FALSE(sink.ConsumeStartupResync());
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, ClockRejectsAnExpiredCommitWithoutAnEarlierClockRead)
{
  StartupClock clock;
  uint64_t generation;
  ASSERT_TRUE(clock.StartupHold(5.0, generation));
  clock.ReachStartupDeadline();

  EXPECT_FALSE(clock.StartupDiscontinuity(DVD_TIME_BASE, clock.GetAbsoluteClock(), generation));
  EXPECT_FALSE(clock.IsStartupHeld());
}

TEST(TestAEStartupPrime, TrueHDSilenceMatchesTheEncoderWithDolbyChecksums)
{
  // ffmpeg's TrueHD encoding of 48 kHz 5.1 silence (byte-identical to ffmpeg 8.1+ output),
  // its 8th major sync unit (unit 112).
  const std::vector<uint8_t> major = {
      0x50, 0x4C, 0x11, 0x58, 0xF8, 0x72, 0x6F, 0xBA, 0x00, 0x07, 0x80, 0x0F,
      0xB7, 0x52, 0x00, 0x00, 0x00, 0x00, 0x8C, 0x7F, 0x20, 0x3C, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xE4, 0xD1, 0x20, 0x17, 0x20, 0x3A,
      0xF1, 0xEA, 0x11, 0x80, 0x01, 0x10, 0x00, 0x00, 0x00, 0x01, 0x08, 0x40,
      0x00, 0x00, 0x00, 0x02, 0x22, 0x82, 0x04, 0x80, 0x01, 0x03, 0x20, 0x00,
      0x40, 0x80, 0x00, 0x24, 0x40, 0x31, 0xD4, 0x74, 0x02, 0x00, 0x00, 0x06,
      0x3A, 0x8E, 0x80, 0x40, 0x00, 0x00, 0x80, 0x00, 0xBA, 0x15, 0xF1, 0xEA,
      0x11, 0x80, 0x25, 0x50, 0x00, 0x00, 0x00, 0x01, 0x08, 0x40, 0x00, 0x00,
      0x00, 0x02, 0x10, 0x62, 0x0B, 0x8A, 0x82, 0x04, 0x80, 0x01, 0x03, 0x20,
      0x00, 0x40, 0xC8, 0x00, 0x10, 0x32, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00,
      0x02, 0x44, 0x03, 0x1D, 0x47, 0x40, 0x20, 0x00, 0x00, 0x63, 0xA8, 0xE8,
      0x04, 0x00, 0x00, 0x0C, 0x75, 0x1D, 0x00, 0x80, 0x00, 0x01, 0x8E, 0xA3,
      0xA0, 0x10, 0x00, 0x00, 0x20, 0x00, 0x6C, 0x9A,
  };
  const std::vector<uint8_t> out = AEStartupPrime::MakeTrueHDSilence(2640, 0xFFD8);
  ASSERT_EQ(out.size(), 66330u);

  size_t pos = 0;
  for (size_t k = 0; k < 2640; ++k)
  {
    ASSERT_LE(pos + 4, out.size());
    const size_t len = static_cast<size_t>((out[pos] << 8 | out[pos + 1]) & 0xfff) * 2;
    EXPECT_EQ(static_cast<uint16_t>(out[pos + 2] << 8 | out[pos + 3]),
              static_cast<uint16_t>(0xFFD8 + 40 * k));
    EXPECT_EQ(memcmp(&out[pos + 4], "\xF8\x72\x6F\xBA", 4) == 0, k % 16 == 0);
    if (k == 112)
    {
      EXPECT_EQ(std::vector<uint8_t>(out.begin() + pos, out.begin() + pos + len), major);
    }
    pos += len;
  }
  EXPECT_EQ(pos, out.size());
}

TEST(TestAEStartupPrime, TrueHDSilenceKeepsOutputTimingOnTheInputTimeline)
{
  // Retimed silence must carry restart output_timing on the same timeline as input_timing,
  // with checksums still valid, or the decoder restarts at the content's first restart header.
  const uint16_t first = 62414 - 40 * 32;
  const std::vector<uint8_t> out = AEStartupPrime::MakeTrueHDSilence(32, first);
  std::vector<uint8_t> perUnit;
  for (size_t k = 0; k < 32; ++k)
    AEStartupPrime::AppendTrueHDSilenceUnit(perUnit, k, static_cast<uint16_t>(first + 40 * k));
  EXPECT_EQ(perUnit, out);

  size_t p = 0;
  for (size_t k = 0; k < 32; ++k)
  {
    const uint8_t* u = &out[p];
    const uint16_t timing = static_cast<uint16_t>(u[2] << 8 | u[3]);
    EXPECT_EQ(static_cast<uint16_t>(first + 40 * k), timing);
    if (k % 16 == 0)
    {
      // First substream starts after the unit header, major sync and two directory entries.
      const uint8_t* sub = u + 4 + 28 + 4;
      const uint16_t outputTiming = static_cast<uint16_t>((sub[2] << 8 | sub[3]));
      EXPECT_EQ(static_cast<uint16_t>(timing + 40), outputTiming);
    }
    p += static_cast<size_t>((u[0] << 8 | u[1]) & 0xfff) * 2;
  }
  EXPECT_EQ(out.size(), p);
}

namespace
{
// A silent TrueHD Atmos restart unit with input_timing 59823, from the major sync and restart
// headers of a 7.1 + Atmos (16-channel) title. ffmpeg's strict decoder and an independent
// TrueHD verifier accept it, and every channel decodes to zero.
const std::vector<uint8_t> atmosSilence = {
    0x80, 0x58, 0xE9, 0xAF, 0xF8, 0x72, 0x6F, 0xBA, 0x00, 0x17, 0x80, 0x4F, 0xB7, 0x52, 0x10,
    0x00, 0x00, 0x00, 0x88, 0x7D, 0x43, 0xFC, 0x00, 0x3E, 0xB4, 0xED, 0x23, 0x05, 0x23, 0x01,
    0x1A, 0x46, 0xFC, 0x00, 0xA9, 0xAA, 0x20, 0x0C, 0x20, 0x1B, 0x20, 0x2A, 0x20, 0x42, 0xF1,
    0xEA, 0xEA, 0x00, 0x01, 0x10, 0xB7, 0x4B, 0x4E, 0xAC, 0xB5, 0x80, 0x10, 0x00, 0x00, 0x03,
    0x86, 0x8A, 0x20, 0x40, 0x08, 0x01, 0x14, 0xF4, 0xF1, 0xEB, 0xEA, 0x00, 0x25, 0x50, 0x1B,
    0xFC, 0x34, 0x8C, 0xB5, 0x80, 0x10, 0x00, 0x00, 0x0A, 0x20, 0x21, 0x06, 0x8A, 0x8A, 0x20,
    0x40, 0x08, 0x01, 0x00, 0x20, 0x04, 0x16, 0x94, 0xF1, 0xEB, 0xEA, 0x00, 0x67, 0x70, 0x16,
    0x02, 0x2E, 0xCB, 0xB5, 0x80, 0x10, 0x00, 0x00, 0x0E, 0x30, 0x21, 0x06, 0x20, 0xB3, 0x68,
    0xA2, 0x04, 0x00, 0x80, 0x10, 0x00, 0x4E, 0xF5, 0xF1, 0xEC, 0xEA, 0x00, 0x8F, 0xF0, 0xF9,
    0x6B, 0x18, 0x88, 0xAD, 0x40, 0x10, 0x00, 0x01, 0x14, 0x39, 0x01, 0x80, 0x28, 0xC4, 0x96,
    0x61, 0xA7, 0x1E, 0x20, 0x39, 0x88, 0xA3, 0x80, 0x01, 0x00, 0x00, 0x00, 0x40, 0x08, 0x01,
    0x00, 0x20, 0x04, 0x00, 0x80, 0x10, 0x02, 0x00, 0x40, 0xDD, 0x40,
};
} // namespace

TEST(TestAEStartupPrime, TrueHDAtmosLayoutIsReadFromTheMajorSyncUnit)
{
  AEStartupPrime::TrueHDLayout layout;
  ASSERT_TRUE(AEStartupPrime::ParseTrueHDLayout(atmosSilence.data(), atmosSilence.size(), layout));
  EXPECT_EQ(layout.majorSync.size(), 32u);
  EXPECT_EQ(layout.latency, 81);
  ASSERT_EQ(layout.substreams.size(), 4u);
  const unsigned int sync[] = {0x31EA, 0x31EB, 0x31EB, 0x31EC};
  const unsigned int minChan[] = {0, 2, 6, 8};
  const unsigned int maxChan[] = {1, 5, 7, 15};
  for (size_t i = 0; i < 4; ++i)
  {
    EXPECT_EQ(layout.substreams[i].sync, sync[i]);
    EXPECT_EQ(layout.substreams[i].minChan, minChan[i]);
    EXPECT_EQ(layout.substreams[i].maxChan, maxChan[i]);
  }

  // A damaged restart header, a truncated unit or a unit without a major sync is refused.
  std::vector<uint8_t> bad = atmosSilence;
  bad[50] ^= 0x01;
  EXPECT_FALSE(AEStartupPrime::ParseTrueHDLayout(bad.data(), bad.size(), layout));
  EXPECT_FALSE(AEStartupPrime::ParseTrueHDLayout(atmosSilence.data(), 100, layout));
  bad = atmosSilence;
  bad[4] = 0;
  EXPECT_FALSE(AEStartupPrime::ParseTrueHDLayout(bad.data(), bad.size(), layout));
}

TEST(TestAEStartupPrime, TrueHDAtmosSilenceKeepsTheContentLayoutAndChecksums)
{
  AEStartupPrime::TrueHDLayout layout;
  ASSERT_TRUE(AEStartupPrime::ParseTrueHDLayout(atmosSilence.data(), atmosSilence.size(), layout));

  std::vector<uint8_t> out;
  const uint16_t first = 59823;
  for (size_t k = 0; k < 40; ++k)
    AEStartupPrime::AppendTrueHDSilenceUnit(out, layout, k, static_cast<uint16_t>(first + 40 * k));
  EXPECT_EQ(std::vector<uint8_t>(out.begin(), out.begin() + atmosSilence.size()), atmosSilence);

  size_t p = 0;
  for (size_t k = 0; k < 40; ++k)
  {
    ASSERT_LE(p + 4, out.size());
    const uint8_t* u = &out[p];
    const size_t len = static_cast<size_t>((u[0] << 8 | u[1]) & 0xfff) * 2;
    ASSERT_LE(p + len, out.size());
    const uint16_t timing = static_cast<uint16_t>(u[2] << 8 | u[3]);
    EXPECT_EQ(timing, static_cast<uint16_t>(first + 40 * k));
    const bool major = k % 16 == 0;
    EXPECT_EQ(memcmp(u + 4, "\xF8\x72\x6F\xBA", 4) == 0, major);

    // The check nibble makes the header and directory words XOR to 0xF.
    const size_t dir = 4 + (major ? layout.majorSync.size() : 0);
    unsigned int x = 0;
    for (size_t i = 0; i < dir + 8; i += 2)
      x ^= i < 4 || i >= dir ? static_cast<unsigned int>(u[i] << 8 | u[i + 1]) : 0;
    x ^= x >> 8;
    x ^= x >> 4;
    EXPECT_EQ(x & 0xF, 0xFu) << "unit " << k;

    // Every substream has check data whose parity holds, and a restart header only at a
    // major sync.
    size_t start = dir + 8;
    for (size_t i = 0; i < 4; ++i)
    {
      const unsigned int word = u[dir + 2 * i] << 8 | u[dir + 2 * i + 1];
      EXPECT_EQ(word & 0x2000, 0x2000u);
      EXPECT_EQ((word & 0x4000) == 0, major);
      const size_t end = dir + 8 + (word & 0xfff) * 2;
      ASSERT_LT(start + 2, end);
      ASSERT_LE(end, len);
      uint8_t parity = 0;
      for (size_t b = start; b < end - 1; ++b)
        parity ^= u[b];
      EXPECT_EQ(parity, 0xA9) << "unit " << k << " substream " << i;
      start = end;
    }
    EXPECT_EQ(start, len);

    if (major)
    {
      AEStartupPrime::TrueHDLayout again;
      ASSERT_TRUE(AEStartupPrime::ParseTrueHDLayout(u, len, again));
      EXPECT_EQ(again.latency, layout.latency);
      EXPECT_EQ(again.majorSync, layout.majorSync);
      ASSERT_EQ(again.substreams.size(), layout.substreams.size());
      for (size_t i = 0; i < again.substreams.size(); ++i)
        EXPECT_EQ(again.substreams[i].maxMatrixChan, layout.substreams[i].maxMatrixChan);
    }
    p += len;
  }
  EXPECT_EQ(p, out.size());
}

TEST(TestAEStartupPrime, PrimeLengthIsClampedToTheSettingRange)
{
  EXPECT_EQ(AEStartupPrime::MIN_PRIME_MS, AEStartupPrime::ClampPrimeMs(0));
  EXPECT_EQ(AEStartupPrime::MIN_PRIME_MS, AEStartupPrime::ClampPrimeMs(-1));
  EXPECT_EQ(1750u, AEStartupPrime::ClampPrimeMs(1750));
  EXPECT_EQ(AEStartupPrime::MAX_PRIME_MS, AEStartupPrime::ClampPrimeMs(60000));
}

TEST(TestAEStartupPrime, BurstCapFollowsThePrimeLength)
{
  for (const unsigned int ms : {500u, 1500u, 2000u, 3000u})
  {
    FakeSink sink;
    const auto result = AEStartupPrime::WritePrimeBursts(
        1024, AEStartupPrime::MaxPrimeFrames(48000, ms), [] { return false; },
        [](size_t) { return 1536u; },
        [&sink](unsigned int offset, unsigned int remaining)
        { return sink.Write(offset, remaining); });
    EXPECT_EQ(AEStartupPrime::PrimeStop::Complete, result.stop) << ms;
    EXPECT_LE(result.sinkFrames * 1000, uint64_t{ms} * 48000) << ms;
    EXPECT_GT((result.sinkFrames + 1536) * 1000, uint64_t{ms} * 48000) << ms;
  }
}

TEST(TestAEStartupPrime, TrueHDPrimeUnitsMatchTheWrittenMatBursts)
{
  // A MAT burst is 20 ms (3840 frames at 192 kHz) of 24 units; the units placed before the
  // content's timeline must be exactly those the burst cap lets through.
  for (unsigned int ms = AEStartupPrime::MIN_PRIME_MS; ms <= AEStartupPrime::MAX_PRIME_MS;
       ms += 250)
    EXPECT_EQ(AEStartupPrime::MaxPrimeFrames(192000, ms) / 3840 * 24,
              AEStartupPrime::TrueHDPrimeUnits(ms))
        << ms;
}

TEST(TestAEStartupPrime, LibraryDefaultsOnlyTakeSilenceOfTheirCodec)
{
  using T = CAEStreamInfo;
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("ac3", T::STREAM_TYPE_AC3));
  EXPECT_FALSE(AEStartupPrime::LibraryCodecMatches("ac3", T::STREAM_TYPE_EAC3));
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("eac3_ddp_atmos", T::STREAM_TYPE_EAC3));
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("truehd_atmos", T::STREAM_TYPE_TRUEHD));
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("dtshd_ma_x", T::STREAM_TYPE_DTSHD_MA));
  EXPECT_FALSE(AEStartupPrime::LibraryCodecMatches("dtshd_ma", T::STREAM_TYPE_DTSHD_CORE));
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("dtshd_hra", T::STREAM_TYPE_DTSHD));
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("dca", T::STREAM_TYPE_DTS_512));
  // A DTS-HD file whose core is passed through is still a core default.
  EXPECT_TRUE(AEStartupPrime::LibraryCodecMatches("dts_es", T::STREAM_TYPE_DTSHD_CORE));
  EXPECT_FALSE(AEStartupPrime::LibraryCodecMatches("dca", T::STREAM_TYPE_DTSHD_MA));
  EXPECT_FALSE(AEStartupPrime::LibraryCodecMatches("", T::STREAM_TYPE_AC3));
  EXPECT_FALSE(AEStartupPrime::LibraryCodecMatches("aac", T::STREAM_TYPE_AC3));
}

TEST(TestAEStartupPrime, EarlyCacheDropsOldestItemsThenDefaultsForTheByteBudget)
{
  using E = AEStartupPrime::EarlyCacheEntry;
  auto sorted = [](std::vector<size_t> v) {
    std::sort(v.begin(), v.end());
    return v;
  };
  // Within both limits nothing goes.
  EXPECT_TRUE(AEStartupPrime::EarlyCacheVictims({{1, 10, true}, {2, 10, false}}, 2, 100).empty());
  // Item count: the oldest item goes, defaults stay.
  EXPECT_EQ((std::vector<size_t>{1}),
            sorted(AEStartupPrime::EarlyCacheVictims(
                {{1, 10, true}, {5, 10, true}, {9, 10, false}, {3, 10, true}}, 2, 100)));
  // Byte budget: items go oldest first before any default.
  EXPECT_EQ((std::vector<size_t>{0, 2}),
            sorted(AEStartupPrime::EarlyCacheVictims(
                {{4, 40, true}, {9, 40, false}, {3, 40, true}, {1, 10, true}}, 10, 60)));
  // A default goes only when items alone cannot meet the budget.
  EXPECT_EQ((std::vector<size_t>{0, 1}),
            sorted(AEStartupPrime::EarlyCacheVictims({{1, 50, true}, {9, 50, false}, {2, 20, false}},
                                                     10, 30)));
}

TEST(TestAEStartupPrime, CustomLengthsMatchTheSinkBoundsAndShowOnlyForCustom)
{
  CXBMCTinyXML2 doc;
  ASSERT_TRUE(doc.LoadFile(XBMC_REF_FILE_PATH("system/settings/settings.xml")));
  using F = AEStartupPrime::PrimeFamily;
  const std::pair<const char*, F> customs[] = {
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_AC3, F::AC3},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_EAC3, F::EAC3},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTS, F::DTS},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSHD, F::DTSHD},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSX, F::DTSX},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_TRUEHD, F::TRUEHD},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_PCM, F::PCM}};
  for (const auto& [id, family] : customs)
  {
    const auto* setting = FindSetting(doc.RootElement(), id);
    ASSERT_NE(nullptr, setting) << id;
    EXPECT_STREQ("integer", setting->Attribute("type")) << id;
    EXPECT_STREQ(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE,
                 setting->Attribute("parent"))
        << id;
    EXPECT_EQ(std::to_string(AEStartupPrime::DefaultCustomMs(family)),
              setting->FirstChildElement("default")->GetText())
        << id;
    const auto* constraints = setting->FirstChildElement("constraints");
    ASSERT_NE(nullptr, constraints) << id;
    EXPECT_EQ(std::to_string(AEStartupPrime::MIN_PRIME_MS),
              constraints->FirstChildElement("minimum")->GetText())
        << id;
    EXPECT_EQ(std::to_string(AEStartupPrime::PRIME_STEP_MS),
              constraints->FirstChildElement("step")->GetText())
        << id;
    EXPECT_EQ(std::to_string(AEStartupPrime::MAX_PRIME_MS),
              constraints->FirstChildElement("maximum")->GetText())
        << id;
    bool customOnly = false;
    for (const auto* condition = setting->FirstChildElement("dependencies")
                                     ->FirstChildElement("dependency")
                                     ->FirstChildElement("and")
                                     ->FirstChildElement("condition");
         condition; condition = condition->NextSiblingElement("condition"))
      customOnly |= std::string(condition->Attribute("setting")) ==
                        CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE &&
                    std::string(condition->GetText()) ==
                        std::to_string(AEStartupPrime::PRIME_PROFILE_CUSTOM);
    EXPECT_TRUE(customOnly) << id;
  }
  // The pre-profile lengths are kept hidden so old values can be carried over to Custom.
  for (const char* id : {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS,
                         CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_TRUEHD})
  {
    const auto* setting = FindSetting(doc.RootElement(), id);
    ASSERT_NE(nullptr, setting) << id;
    EXPECT_STREQ("4", setting->FirstChildElement("level")->GetText()) << id;
  }
}

TEST(TestAEStartupPrime, ReceiverProfilesPickEachFormatsLength)
{
  using F = AEStartupPrime::PrimeFamily;
  const F families[] = {F::AC3, F::EAC3, F::DTS, F::DTSHD, F::DTSX, F::TRUEHD, F::PCM};
  for (const F family : families)
  {
    EXPECT_EQ(AEStartupPrime::DEFAULT_PRIME_MS,
              AEStartupPrime::ProfilePrimeMs(AEStartupPrime::PRIME_PROFILE_MEDIUM_LOCK, family, 3000));
    EXPECT_EQ(2500u,
              AEStartupPrime::ProfilePrimeMs(AEStartupPrime::PRIME_PROFILE_SLOW_LOCK, family, 0));
    EXPECT_EQ(500u, AEStartupPrime::ProfilePrimeMs(AEStartupPrime::PRIME_PROFILE_FAST_LOCK,
                                                   family, 3000));
    EXPECT_EQ(1750u,
              AEStartupPrime::ProfilePrimeMs(AEStartupPrime::PRIME_PROFILE_CUSTOM, family, 1750));
  }
  EXPECT_EQ(AEStartupPrime::MAX_PRIME_MS,
            AEStartupPrime::ProfilePrimeMs(AEStartupPrime::PRIME_PROFILE_CUSTOM, F::AC3, 9000));
  EXPECT_EQ(AEStartupPrime::DEFAULT_PRIME_MS, AEStartupPrime::ProfilePrimeMs(42, F::AC3, 3000));
  for (const int profile : {AEStartupPrime::PRIME_PROFILE_MEDIUM_LOCK,
                            AEStartupPrime::PRIME_PROFILE_SLOW_LOCK,
                            AEStartupPrime::PRIME_PROFILE_FAST_LOCK})
    for (const F family : families)
    {
      const unsigned int ms = AEStartupPrime::ProfilePrimeMs(profile, family, 0);
      EXPECT_EQ(ms, AEStartupPrime::ClampPrimeMs(static_cast<int>(ms))) << profile;
      EXPECT_EQ(0u, (ms - AEStartupPrime::MIN_PRIME_MS) % AEStartupPrime::PRIME_STEP_MS)
          << profile;
    }
}

TEST(TestAEStartupPrime, CustomDefaultsAreLongerForLosslessFormats)
{
  using F = AEStartupPrime::PrimeFamily;
  for (const F family : {F::DTSHD, F::DTSX, F::TRUEHD})
    EXPECT_EQ(1000u, AEStartupPrime::DefaultCustomMs(family));
  for (const F family : {F::AC3, F::EAC3, F::DTS, F::PCM})
    EXPECT_EQ(750u, AEStartupPrime::DefaultCustomMs(family));
}

TEST(TestAEStartupPrime, OldLengthsMoveOnlyToAProfileTheUserNeverChose)
{
  EXPECT_TRUE(AEStartupPrime::AdoptsOldLengths(AEStartupPrime::PRIME_PROFILE_MEDIUM_LOCK, false));
  EXPECT_TRUE(AEStartupPrime::AdoptsOldLengths(AEStartupPrime::PRIME_PROFILE_CUSTOM, true));
  EXPECT_FALSE(AEStartupPrime::AdoptsOldLengths(AEStartupPrime::PRIME_PROFILE_CUSTOM, false));
  EXPECT_FALSE(AEStartupPrime::AdoptsOldLengths(AEStartupPrime::PRIME_PROFILE_SLOW_LOCK, true));
  EXPECT_FALSE(AEStartupPrime::AdoptsOldLengths(AEStartupPrime::PRIME_PROFILE_FAST_LOCK, true));
}

TEST(TestAEStartupPrime, FormatOverridesTheReceiverPrimeLength)
{
  EXPECT_EQ(1500u, AEStartupPrime::EffectivePrimeMs(1500, 0));
  EXPECT_EQ(2000u, AEStartupPrime::EffectivePrimeMs(1500, 2000));
  EXPECT_EQ(500u, AEStartupPrime::EffectivePrimeMs(1500, 500));
  EXPECT_EQ(AEStartupPrime::MAX_PRIME_MS, AEStartupPrime::EffectivePrimeMs(1500, 9000));
  EXPECT_EQ(AEStartupPrime::MIN_PRIME_MS, AEStartupPrime::EffectivePrimeMs(0, 0));
}

TEST(TestAEStartupPrime, StreamsMapToTheirPrimeFormat)
{
  using F = AEStartupPrime::PrimeFamily;
  const auto family = [](CAEStreamInfo::DataType type, bool dtsX = false)
  {
    CAEStreamInfo info;
    info.m_type = type;
    info.m_dtsX = dtsX;
    return AEStartupPrime::FamilyOf(info);
  };
  EXPECT_EQ(F::AC3, family(CAEStreamInfo::STREAM_TYPE_AC3));
  EXPECT_EQ(F::EAC3, family(CAEStreamInfo::STREAM_TYPE_EAC3));
  for (auto type : {CAEStreamInfo::STREAM_TYPE_DTS_512, CAEStreamInfo::STREAM_TYPE_DTS_1024,
                    CAEStreamInfo::STREAM_TYPE_DTS_2048, CAEStreamInfo::STREAM_TYPE_DTSHD_CORE})
  {
    EXPECT_EQ(F::DTS, family(type)) << static_cast<int>(type);
    EXPECT_EQ(F::DTS, family(type, true)) << static_cast<int>(type);
  }
  EXPECT_EQ(F::DTSHD, family(CAEStreamInfo::STREAM_TYPE_DTSHD));
  EXPECT_EQ(F::DTSHD, family(CAEStreamInfo::STREAM_TYPE_DTSHD_MA));
  EXPECT_EQ(F::DTSX, family(CAEStreamInfo::STREAM_TYPE_DTSHD, true));
  EXPECT_EQ(F::DTSX, family(CAEStreamInfo::STREAM_TYPE_DTSHD_MA, true));
  EXPECT_EQ(F::TRUEHD, family(CAEStreamInfo::STREAM_TYPE_TRUEHD));
  EXPECT_EQ(F::NONE, family(CAEStreamInfo::STREAM_TYPE_MLP));
  EXPECT_EQ(F::NONE, family(CAEStreamInfo::STREAM_TYPE_NULL));
}

TEST(TestAEStartupPrime, CreditLeavesTheRestOfThePrime)
{
  using AEStartupPrime::RemainingPrimeMs;
  EXPECT_EQ(1500u, RemainingPrimeMs(1500, 0, false));
  EXPECT_EQ(300u, RemainingPrimeMs(1500, 1200, false));
  EXPECT_EQ(0u, RemainingPrimeMs(1500, 1500, false));
  EXPECT_EQ(0u, RemainingPrimeMs(1500, 4000, false));
  EXPECT_EQ(0u, RemainingPrimeMs(1500, UINT_MAX, false));
  EXPECT_EQ(900u, RemainingPrimeMs(1500, 600, true));
  EXPECT_EQ(AEStartupPrime::MIN_PRIME_MS, RemainingPrimeMs(1500, 1200, true));
  EXPECT_EQ(AEStartupPrime::MIN_PRIME_MS, RemainingPrimeMs(1500, UINT_MAX, true));
  EXPECT_EQ(0u, RemainingPrimeMs(0, 500, true));
}

TEST(TestAEStartupPrime, PresentationStaysHeldUntilTheArmedHoldCommits)
{
  StartupClock clock;
  StartupSink sink(&clock);
  clock.HoldStartupPresentation(10.0);
  bool paused, held = false;
  int64_t advances;
  clock.GetClock(paused, advances, true, nullptr, &held);
  EXPECT_TRUE(held);
  EXPECT_TRUE(clock.IsStartupPresentationHeld());

  ASSERT_TRUE(sink.ArmStartupSync());
  EXPECT_TRUE(clock.IsStartupPresentationHeld());
  ASSERT_TRUE(sink.SyncStartupClock(1000.0, StartupDelay()));
  EXPECT_FALSE(clock.IsStartupPresentationHeld());
  clock.GetClock(paused, advances, true, nullptr, &held);
  EXPECT_FALSE(held);
}

TEST(TestAEStartupPrime, PresentationHoldEndsOnReleasePauseCancelOrTimeout)
{
  {
    StartupClock clock;
    clock.HoldStartupPresentation(10.0);
    clock.ReleaseStartupPresentation();
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    clock.HoldStartupPresentation(10.0);
    clock.Pause(true); // a paused start shows its picture
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
    clock.Pause(false); // resuming before the startup sync hides it again
    EXPECT_TRUE(clock.IsStartupPresentationHeld());
    clock.Pause(true);
    clock.ReleaseStartupPresentation(); // the sync ran while paused
    clock.Pause(false);
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    clock.Pause(true);
    clock.HoldStartupPresentation(10.0);
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
    clock.Pause(false);
    EXPECT_TRUE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    clock.HoldStartupPresentation(10.0);
    clock.Pause(true);
    clock.ReachStartupPresentationDeadline();
    clock.Pause(false);
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    clock.HoldStartupPresentation(10.0);
    clock.CancelStartupHold(1); // a stale owner cannot release it
    EXPECT_TRUE(clock.IsStartupPresentationHeld());
    clock.CancelStartupHold();
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    StartupSink sink(&clock);
    clock.HoldStartupPresentation(10.0);
    ASSERT_TRUE(sink.ArmStartupSync());
    sink.CancelStartupSync();
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
  {
    StartupClock clock;
    clock.HoldStartupPresentation(10.0);
    clock.ReachStartupPresentationDeadline();
    EXPECT_FALSE(clock.IsStartupPresentationHeld());
  }
}

TEST(TestAEStartupPrime, SkipsOnlyAfterTheTransportRanLongEnough)
{
  using AEStartupPrime::CanSkipPrime;
  using AEStartupPrime::LOCKED_RUNNING_MS;
  // Same format after a long run: no prime, so the next track or title gains no gap.
  EXPECT_TRUE(CanSkipPrime(true, false, false, 0, LOCKED_RUNNING_MS));
  EXPECT_TRUE(CanSkipPrime(true, false, false, 0, 60000));
  // A sink reopened moments before (display reset, or AC-3 -> DTS / TrueHD -> DTS-HD MA at the
  // same rate and layout, where the PCM format comparison sees no change) still primes.
  EXPECT_FALSE(CanSkipPrime(true, false, false, 0, 0));
  EXPECT_FALSE(CanSkipPrime(true, false, false, 0, LOCKED_RUNNING_MS - 1));
  EXPECT_FALSE(CanSkipPrime(true, false, true, 0, 60000));
  EXPECT_FALSE(CanSkipPrime(true, true, false, 0, 60000));
  EXPECT_FALSE(CanSkipPrime(true, false, false, 250, 60000));
  EXPECT_FALSE(CanSkipPrime(false, false, false, 0, 60000));
}

TEST(TestAEStartupPrime, DtsXSwitchIsABitstreamChange)
{
  using AEStartupPrime::BitstreamChanged;
  using AEStartupPrime::CanSkipPrime;
  using AEStartupPrime::LOCKED_RUNNING_MS;
  // DTS-HD MA -> DTS:X (and back) after a long run: same type and output format, still primes.
  EXPECT_TRUE(BitstreamChanged(false, true, false, true));
  EXPECT_TRUE(BitstreamChanged(false, true, true, false));
  EXPECT_FALSE(CanSkipPrime(true, false, BitstreamChanged(false, true, false, true), 0,
                            LOCKED_RUNNING_MS + 1000));
  EXPECT_FALSE(BitstreamChanged(false, true, true, true));
  EXPECT_FALSE(BitstreamChanged(false, true, false, false));
  EXPECT_TRUE(BitstreamChanged(true, true, false, false));
  // PCM carries no DTS:X.
  EXPECT_FALSE(BitstreamChanged(false, false, true, false));
}

TEST(TestAEStartupPrime, PcmPrimeFollowsTheOutputDevice)
{
  using AEStartupPrime::IsPcmPrimeOutput;
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "hdmi:CARD=AMLAUGESOUND,DEV=0", true));
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "iec958:CARD=AMLAUGESOUND,DEV=0", true));
  // The Amlogic card's multichannel HDMI device and defaults enumerate as plain PCM.
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "surround71:CARD=AMLAUGESOUND,DEV=0", false));
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "sysdefault:CARD=AMLAUGESOUND", false));
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "@", false));
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "default", false));
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "hw:0,0", false));
  EXPECT_TRUE(IsPcmPrimeOutput("PULSE", "Default", false));
  // A USB S/PDIF adapter that enumerates as IEC958 has a receiver to lock.
  EXPECT_TRUE(IsPcmPrimeOutput("ALSA", "iec958:CARD=Device,DEV=0", true));
  EXPECT_FALSE(IsPcmPrimeOutput("ALSA", "front:CARD=Audio,DEV=0", false));
  EXPECT_FALSE(IsPcmPrimeOutput("ALSA", "sysdefault:CARD=DAC", false));
  EXPECT_FALSE(IsPcmPrimeOutput("ALSA", "bluealsa", false));
  EXPECT_FALSE(IsPcmPrimeOutput("PULSE", "bluez_sink.00_11_22_33_44_55.a2dp_sink", false));
}
