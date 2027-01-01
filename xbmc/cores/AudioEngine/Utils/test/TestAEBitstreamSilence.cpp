/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "cores/AudioEngine/Utils/AEBitstreamSilence.h"
#include "cores/AudioEngine/Utils/AEStreamInfo.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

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

std::vector<uint8_t> DtsXchFrame()
{
  auto frame = DtsCoreFrame(9, 2, true, 1008);
  const size_t offset = frame.size() - 128;
  const uint32_t header = (127u << 22) | (8u << 15);
  for (unsigned int i = 0; i < 4; ++i)
    frame[offset + 4 + i] = header >> (24 - 8 * i);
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

// A synthetic DTS:X IMAX Enhanced (D0) extension substream: the 7.1 bed above with its
// DTS:X data replaced by an IMAX payload whose two channel sets (1 and 4 channels, 8
// segments each) carry non-zero residuals, and the asset descriptor grown to hold the
// IMAX fields. It is built from the layout of real streams, but none of their data.
const std::vector<uint8_t> ImaxDtsXExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x05, 0x60, 0x23, 0xF8, 0x00, 0x80, 0x80, 0x3C, 0xC3, 0x40,
    0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x04, 0x02, 0x01, 0xE7, 0x80, 0x00, 0x00, 0x00, 0x30, 0x05,
    0x41, 0x11, 0x51, 0x54, 0x44, 0x00, 0x05, 0x00, 0x11, 0x00, 0x20, 0x00, 0x19, 0xFD, 0x41,
    0xA2, 0x95, 0x47, 0x00, 0xC3, 0xF9, 0x88, 0xC1, 0x8A, 0x80, 0x3A, 0xD3, 0x05, 0x94, 0x0B,
    0xDF, 0x02, 0xF1, 0x3C, 0x86, 0xAC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x92, 0xE3, 0x08, 0x47, 0xBD, 0xF0, 0x1F, 0xB3, 0x00, 0x80, 0x76, 0x60,
    0x10, 0x0E, 0xCC, 0x02, 0x01, 0xD9, 0x80, 0x40, 0x3B, 0x3D, 0x98, 0x07, 0x66, 0x01, 0xD9,
    0x98, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2B, 0x2C, 0x02, 0x04, 0x00, 0x00, 0xB5, 0x68,
    0x80, 0x00, 0x80, 0x00, 0x40, 0x40, 0x00, 0x00, 0xF1, 0x40, 0x00, 0xD0, 0xBB, 0xBF, 0x2C,
    0xE0, 0x37, 0x53, 0xC9, 0xBD, 0xFA, 0x0F, 0xF0, 0x16, 0x9D, 0xC9, 0x57, 0x56, 0x74, 0x06,
    0x66, 0x76, 0xCF, 0xB0, 0xB4, 0xEB, 0x89, 0x02, 0xC4, 0x42, 0x69, 0xDA, 0x1C, 0xF6, 0xBA,
    0x66, 0xD3, 0xF8, 0xB6, 0xD4, 0xB1, 0x00, 0xA9, 0xEA, 0x36, 0xEB, 0x03, 0x34, 0x38, 0x8C,
    0x4F, 0x00, 0xC4, 0x04, 0xC0, 0x6C, 0x50, 0x00, 0x93, 0x48, 0x02, 0x03, 0x7B, 0xE0, 0x02,
    0x10, 0xF0, 0xA8, 0x52, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0xB1, 0x02, 0x05, 0x40,
    0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x00, 0x02, 0x34, 0x38, 0x8C, 0x4F, 0x00, 0x00, 0x00,
    0x00, 0x36, 0x28, 0x00, 0x00, 0x15, 0x29, 0x02, 0x8F, 0xEF, 0x7C, 0x00, 0x20, 0x00, 0xA9,
    0x00, 0xB6, 0x8B, 0x14, 0x05, 0x40, 0x00, 0x00, 0x00, 0x5F, 0xFE, 0x00, 0x40, 0x00, 0x00,
    0x00, 0x04, 0x40, 0x32, 0x80, 0x00, 0x00, 0x08, 0x5A, 0x24, 0x93, 0x3C, 0xC9, 0x67, 0x7E,
    0xCC, 0xD9, 0x2F, 0x9E, 0x27, 0xE9, 0x7A, 0x52, 0xCC, 0x98, 0x40, 0x40, 0x40, 0x40, 0x40,
    0x00, 0x00, 0x00};

// Its silence: both sets' segments rewritten in place with zero residuals; nothing else
// changes.
const std::vector<uint8_t> SilentImaxDtsXExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x05, 0x60, 0x23, 0xF8, 0x00, 0x80, 0x80, 0x3C, 0xC3, 0x40,
    0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x04, 0x02, 0x01, 0xE7, 0x80, 0x00, 0x00, 0x00, 0x30, 0x05,
    0x41, 0x11, 0x51, 0x54, 0x44, 0x00, 0x05, 0x00, 0x11, 0x00, 0x20, 0x00, 0x19, 0xFD, 0x41,
    0xA2, 0x95, 0x47, 0x00, 0xC3, 0xF9, 0x88, 0xC1, 0x8A, 0x80, 0x3A, 0xD3, 0x05, 0x94, 0x0B,
    0xDF, 0x02, 0xF1, 0x3C, 0x86, 0xAC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x92, 0xE3, 0x08, 0x47, 0xBD, 0xF0, 0x1F, 0xB3, 0x00, 0x80, 0x76, 0x60,
    0x10, 0x0E, 0xCC, 0x02, 0x01, 0xD9, 0x80, 0x40, 0x3B, 0x3D, 0x98, 0x07, 0x66, 0x01, 0xD9,
    0x98, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2B, 0x2C, 0x02, 0x04, 0x00, 0x00, 0xB5, 0x68,
    0x80, 0x00, 0x80, 0x00, 0x40, 0x40, 0x00, 0x00, 0xF1, 0x40, 0x00, 0xD0, 0xBB, 0xBF, 0x2C,
    0xE0, 0x37, 0x53, 0xC9, 0xBD, 0xFA, 0x0F, 0xF0, 0x16, 0x9D, 0xC9, 0x57, 0x56, 0x74, 0x06,
    0x66, 0x76, 0xCF, 0xB0, 0xB4, 0xEB, 0x89, 0x02, 0xC4, 0x42, 0x69, 0xDA, 0x1C, 0xF6, 0xBA,
    0x66, 0xD3, 0xF8, 0xB6, 0xD4, 0xB1, 0x00, 0xA9, 0xEA, 0x36, 0xEB, 0x03, 0x34, 0x38, 0x8C,
    0x4F, 0x00, 0xC4, 0x04, 0xC0, 0x6C, 0x50, 0x00, 0x93, 0x48, 0x02, 0x03, 0x7B, 0xE0, 0x02,
    0x10, 0xF0, 0xA8, 0x52, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0xB1, 0x80, 0x00, 0x40,
    0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x00, 0x02, 0x34, 0x38, 0x8C, 0x4F, 0x00, 0x00, 0x00,
    0x00, 0x36, 0x28, 0x00, 0x00, 0x15, 0x29, 0x02, 0x8F, 0xEF, 0x7C, 0x00, 0x20, 0x00, 0xA9,
    0x00, 0xB6, 0x8B, 0x14, 0x05, 0x40, 0x00, 0x00, 0x00, 0x5F, 0xFE, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x40, 0x30, 0x10, 0x00, 0x00, 0x02, 0x03, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xF8, 0x40, 0x40, 0x40, 0x40, 0x40,
    0x00, 0x00, 0x00};

// Synthetic D1 variant: a one-byte longer prefix, a silent two-channel first set,
// and a four-channel second set with the same non-zero residuals as the D0 fixture.
const std::vector<uint8_t> ImaxD1DtsXExss{
    0x64, 0x58, 0x20, 0x25, 0x00, 0x05, 0x60, 0x24, 0x78, 0x00, 0x80, 0x80, 0x3D, 0xC3, 0x40,
    0x5F, 0x01, 0xEE, 0x84, 0xB0, 0x04, 0x02, 0x01, 0xEF, 0x80, 0x00, 0x00, 0x00, 0x30, 0x05,
    0x41, 0x11, 0x61, 0x54, 0x44, 0x00, 0x05, 0x00, 0x12, 0x00, 0x20, 0x00, 0x28, 0xBB, 0x41,
    0xA2, 0x95, 0x47, 0x00, 0xC3, 0xFB, 0x88, 0xC1, 0x8A, 0x80, 0x7E, 0x50, 0x05, 0x94, 0x0B,
    0xDF, 0x02, 0xF1, 0x3C, 0x86, 0xAC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x92, 0xE3, 0x08, 0x47, 0xBD, 0xF0, 0x1F, 0xB3, 0x00, 0x80, 0x76, 0x60,
    0x10, 0x0E, 0xCC, 0x02, 0x01, 0xD9, 0x80, 0x40, 0x3B, 0x3D, 0x98, 0x07, 0x66, 0x01, 0xD9,
    0x98, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2B, 0x2C, 0x02, 0x04, 0x00, 0x00, 0xB5, 0x68,
    0x80, 0x00, 0x80, 0x00, 0x40, 0x40, 0x00, 0x00, 0xF1, 0x40, 0x00, 0xD1, 0xBB, 0xBF, 0x2C,
    0xE0, 0x37, 0x53, 0xC9, 0xBD, 0xFA, 0x0F, 0xF0, 0x16, 0x9D, 0xC9, 0x57, 0x56, 0x74, 0x06,
    0x66, 0x76, 0xCF, 0xB0, 0xB4, 0xEB, 0x89, 0x02, 0xC4, 0x42, 0x69, 0xDA, 0x1C, 0xF6, 0xBA,
    0x66, 0xD3, 0xF8, 0xB6, 0xD4, 0xB1, 0x00, 0xA9, 0xEA, 0x00, 0xFA, 0x79, 0x03, 0x34, 0x38,
    0x8C, 0x4F, 0x00, 0xC4, 0x04, 0xC0, 0x6C, 0x50, 0x00, 0x93, 0x48, 0x02, 0x07, 0xBD, 0xF0,
    0x00, 0x00, 0x00, 0xC9, 0x65, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0xB1, 0x80, 0x00,
    0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x40, 0x00, 0x02, 0x34, 0x38, 0x8C, 0x4F, 0x00, 0x00,
    0x00, 0x00, 0x36, 0x28, 0x00, 0x00, 0x15, 0x29, 0x02, 0x8F, 0xEF, 0x7C, 0x00, 0x20, 0x00,
    0xA9, 0x00, 0xB6, 0x8B, 0x14, 0x05, 0x40, 0x00, 0x00, 0x00, 0x5F, 0xFE, 0x00, 0x40, 0x00,
    0x00, 0x00, 0x04, 0x40, 0x32, 0x80, 0x00, 0x00, 0x08, 0x5A, 0x24, 0x93, 0x3C, 0xC9, 0x67,
    0x7E, 0xCC, 0xD9, 0x2F, 0x9E, 0x27, 0xE9, 0x7A, 0x52, 0xCC, 0x98, 0x40, 0x40, 0x40, 0x40,
    0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

std::vector<uint8_t> SilentImaxD1Exss()
{
  auto exss = ImaxD1DtsXExss;
  // Set 2's first three segments have the same layout as D0, one byte later.
  std::copy_n(SilentImaxDtsXExss.begin() + 251, 29, exss.begin() + 252);
  return exss;
}

// Rewrites the CRC-16 after data[start, end) so the block checks again
void PutCrc(std::vector<uint8_t>& data, unsigned int start, unsigned int end)
{
  uint16_t crc = 0xFFFF;
  for (unsigned int i = start; i < end; ++i)
  {
    crc ^= data[i] << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  data[end] = crc >> 8;
  data[end + 1] = crc & 0xFF;
}

constexpr CAEStreamInfo::DataType CORE = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
constexpr CAEStreamInfo::DataType HD = CAEStreamInfo::STREAM_TYPE_DTSHD_MA;

bool Silence(CAEStreamInfo::DataType type,
             const std::vector<uint8_t>& packet,
             std::vector<uint8_t>& out)
{
  CAEStreamInfo info;
  info.m_type = type;
  info.m_dataIsLE = false;
  // Exercise extension validation even when the default policy would omit DTS:X.
  return CAEBitstreamSilence::Generate(info, packet.data(),
                                       static_cast<unsigned int>(packet.size()), out, true);
}
} // namespace

TEST(TestAEBitstreamSilence, DtsHdPacketWithAnUnsupportedExtensionGivesTheSilentCore)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));
  EXPECT_EQ(core.size(), silentCore.size());
  EXPECT_EQ(0, std::count(silentCore.begin(), silentCore.end(), 0x5A));

  auto hd = core;
  hd.insert(hd.end(), {0x64, 0x58, 0x20, 0x25, 0x00, 0x00, 0x00, 0x00});
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, hd, out));
  EXPECT_EQ(silentCore, out);

  // Without an extension substream sync word the packet is not DTS-HD
  hd[core.size()] = 0;
  EXPECT_FALSE(Silence(HD, hd, out));
  EXPECT_TRUE(out.empty());
}

TEST(TestAEBitstreamSilence, DtsXSilenceDefaultsToCoreAndCanKeepMetadata)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsXExss.begin(), PaddedSilentDtsXExss.end());
  std::vector<uint8_t> out;
  CAEStreamInfo info;
  info.m_type = HD;
  info.m_dataIsLE = false;
  ASSERT_TRUE(CAEBitstreamSilence::Generate(info, packet.data(),
                                           static_cast<unsigned int>(packet.size()), out));
  EXPECT_EQ(silentCore, out);

  ASSERT_TRUE(Silence(HD, packet, out));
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
    ASSERT_TRUE(Silence(HD, oversized, out));
    EXPECT_EQ(silentCore, out);
  }

  // A lossless extension that fails its CRC falls back to the silent core alone.
  packet[core.size() + 40 + 10] ^= 0x01;
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEBitstreamSilence, DtsXHeightChannelsAreSilenced)
{
  // The DTS:X tail after the 7.1 bed carries four height channels. Copying it would
  // repeat their audio on every pause packet, so their segment data must be rewritten.
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsXExss.begin(), SilentDtsXExss.end());

  const unsigned int tailStart = 132, heightData = tailStart + 42;
  ASSERT_EQ(0x02000850u, static_cast<unsigned int>(PaddedSilentDtsXExss[tailStart] << 24 |
                                                   PaddedSilentDtsXExss[tailStart + 1] << 16 |
                                                   PaddedSilentDtsXExss[tailStart + 2] << 8 |
                                                   PaddedSilentDtsXExss[tailStart + 3]));
  auto exss = PaddedSilentDtsXExss;
  for (unsigned int i = heightData; i < heightData + 3; ++i)
    exss[i] = 0xA5;
  auto packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(expected, out);

  // A recognized DTS:X tail with a damaged header, channel set or navigation table
  // fails its CRC and gives the silent core.
  for (const unsigned int pos : {tailStart + 10, tailStart + 22 + 2, tailStart + 40})
  {
    exss = PaddedSilentDtsXExss;
    exss[pos] ^= 0x01;
    packet = core;
    packet.insert(packet.end(), exss.begin(), exss.end());
    ASSERT_TRUE(Silence(HD, packet, out));
    EXPECT_EQ(silentCore, out) << "byte " << pos;
  }

  // An unknown sync is not a damaged recognized layout. Keep the tail as on dev.
  exss = PaddedSilentDtsXExss;
  exss[tailStart + 3] ^= 0x01;
  packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  auto unknown = expected;
  unknown[unknown.size() - (exss.size() - tailStart) + 3] ^= 0x01;
  CAEStreamInfo info;
  info.m_type = HD;
  info.m_dataIsLE = false;
  for (const bool keepDtsX : {false, true})
  {
    ASSERT_TRUE(CAEBitstreamSilence::Generate(info, packet.data(),
                                             static_cast<unsigned int>(packet.size()), out,
                                             keepDtsX));
    EXPECT_EQ(unknown, out);
  }

  // The trailer is not part of the CRC-checked height header or NAVI.
  // Do not carry unvalidated nonzero trailer bytes into rewritten audio.
  exss = PaddedSilentDtsXExss;
  exss.back() = 0x01;
  packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);

  // More than a few bytes after the height channels' band data is not a known layout,
  // even with every size field and header CRC updated to match.
  exss = PaddedSilentDtsXExss;
  exss.insert(exss.end(), 4, 0);
  const auto addAt = [&exss](unsigned int pos, unsigned int bits, unsigned int add) {
    unsigned int value = 0;
    for (unsigned int i = 0; i < bits; ++i)
      value = value << 1 | ((exss[(pos + i) >> 3] >> (7 - ((pos + i) & 7))) & 1);
    value += add;
    for (unsigned int i = 0; i < bits; ++i)
    {
      const uint8_t mask = 0x80 >> ((pos + i) & 7);
      if ((value >> (bits - 1 - i)) & 1)
        exss[(pos + i) >> 3] |= mask;
      else
        exss[(pos + i) >> 3] &= ~mask;
    }
  };
  const auto putCrc = [&exss](unsigned int start, unsigned int end) {
    uint16_t crc = 0xFFFF;
    for (unsigned int i = start; i < end; ++i)
    {
      crc ^= exss[i] << 8;
      for (int bit = 0; bit < 8; ++bit)
        crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    exss[end] = crc >> 8;
    exss[end + 1] = crc & 0xFF;
  };
  addAt(51, 16, 4); // EXSS size
  addAt(90, 16, 4); // asset size
  addAt(175, 16, 4); // XLL size
  addAt(268, 13, 1); // DTS:X size, in 4-byte units
  addAt(40 * 8 + 32 + 4 + 8 + 5, 8, 4); // XLL frame size
  putCrc(5, 38); // EXSS header
  putCrc(40 + 4, 40 + 11); // XLL header
  packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEBitstreamSilence, DtsHdMaLsbSectionLargerThanItsSegmentIsRejected)
{
  // A crafted LSB section size bigger than its segment would make the silent frame
  // pad zero bytes for every segment, so it must fall back to the silent core.
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));

  auto exss = PaddedSilentDtsXExss;
  const unsigned int setStart = 53, setHeaderSize = 23, lsbPos = setStart * 8 + 111;
  for (unsigned int i = 0; i < 7; ++i) // 7-bit LSB section size = 20, segments are 10 and 1
  {
    const uint8_t mask = 0x80 >> ((lsbPos + i) & 7);
    uint8_t& byte = exss[(lsbPos + i) >> 3];
    byte = ((20 >> (6 - i)) & 1) ? (byte | mask) : (byte & ~mask);
  }
  uint16_t crc = 0xFFFF;
  for (unsigned int i = setStart; i < setStart + setHeaderSize - 2; ++i)
  {
    crc ^= exss[i] << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  exss[setStart + setHeaderSize - 2] = crc >> 8;
  exss[setStart + setHeaderSize - 1] = crc & 0xFF;

  auto packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEBitstreamSilence, DtsHdHraSilenceKeepsTheXxchExtension)
{
  const auto core = DtsCoreFrame(9, 1, false, 1008);
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsHraExss.begin(), PaddedSilentDtsHraExss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, packet, out));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsHraExss.begin(), SilentDtsHraExss.end());
  EXPECT_EQ(expected, out);

  // An XXCH header that fails its CRC falls back to the silent core alone.
  packet[core.size() + 28 + 6] ^= 0x01;
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEBitstreamSilence, DtsHdHraSilenceKeepsTheXbrExtension)
{
  const auto core = DtsCoreFrame(9, 2, false, 1008);
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));

  auto packet = core;
  packet.insert(packet.end(), PaddedSilentDtsHraXbrExss.begin(),
                PaddedSilentDtsHraXbrExss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, packet, out));
  auto expected = silentCore;
  expected.insert(expected.end(), SilentDtsHraXbrExss.begin(), SilentDtsHraXbrExss.end());
  EXPECT_EQ(expected, out);

  // An XBR header that fails its CRC falls back to the silent core alone.
  packet[core.size() + 28 + 6] ^= 0x01;
  ASSERT_TRUE(Silence(HD, packet, out));
  EXPECT_EQ(silentCore, out);
}

TEST(TestAEBitstreamSilence, DtsXchCoreAndHraAreSilentOrRejected)
{
  const auto core = DtsXchFrame();
  const size_t offset = core.size() - 128;
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));
  ASSERT_EQ(core.size(), silentCore.size());
  EXPECT_TRUE(std::equal(core.begin() + offset, core.begin() + offset + 6,
                         silentCore.begin() + offset));

  for (unsigned int mutation = 0; mutation < 7; ++mutation)
  {
    auto invalid = core;
    switch (mutation)
    {
      case 0: invalid[offset] ^= 1; break;
      case 1: invalid[offset + 4] ^= 0x80; break;
      case 2: invalid[offset + 5] ^= 0x20; break;
      case 3: invalid[10] ^= 0x40; break;
      case 4: invalid[8] ^= 0x40; break;
      case 5: invalid[10] ^= 0x06; break;
      case 6: invalid[10] ^= 0x04; break;
    }
    std::vector<uint8_t> out(5, 0x55);
    EXPECT_FALSE(Silence(CORE, invalid, out)) << mutation;
    EXPECT_TRUE(out.empty()) << mutation;
  }

  // Change the existing synthetic five-channel XBR header to six channels.
  // The added band's field fits in its padding; only the XBR header CRC changes.
  auto exss = PaddedSilentDtsHraXbrExss;
  const size_t xbr = 28;
  ASSERT_EQ(0x65, exss[xbr]);
  auto putBits = [&exss](size_t pos, unsigned int count, unsigned int value)
  {
    for (; count > 0; --count, ++pos)
    {
      const uint8_t mask = 0x80 >> (pos & 7);
      exss[pos >> 3] = ((value >> (count - 1)) & 1) ? (exss[pos >> 3] | mask)
                                                    : (exss[pos >> 3] & ~mask);
    }
  };
  putBits(xbr * 8 + 55, 3, 5); // six channels
  putBits(xbr * 8 + 85, 5, 0); // one subband in the sixth channel
  const unsigned int xbrHeaderSize = (exss[xbr + 4] >> 2) + 1;
  uint16_t crc = 0xFFFF;
  for (size_t i = xbr + 4; i < xbr + xbrHeaderSize - 2; ++i)
  {
    crc ^= exss[i] << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  exss[xbr + xbrHeaderSize - 2] = crc >> 8;
  exss[xbr + xbrHeaderSize - 1] = crc & 0xFF;
  auto packet = core;
  packet.insert(packet.end(), exss.begin(), exss.end());
  std::vector<uint8_t> out;
  ASSERT_TRUE(Silence(HD, packet, out));
  ASSERT_GT(out.size(), core.size() + xbr + 6);
  const size_t outputXbr = core.size() + xbr;
  EXPECT_GT((static_cast<unsigned int>(out[outputXbr + 5]) << 6 |
             out[outputXbr + 6] >> 2) + 1,
            1u);

  // A valid but unsupported extension, not just malformed EXSS data, is rejected.
  for (const auto* unsupported : {&PaddedSilentDtsXExss, &PaddedSilentDtsHraExss})
  {
    packet = core;
    packet.insert(packet.end(), unsupported->begin(), unsupported->end());
    EXPECT_FALSE(Silence(HD, packet, out));
    EXPECT_TRUE(out.empty());
  }
}

TEST(TestAEBitstreamSilence, DtsXchMarkerBounds)
{
  struct MarkerCase
  {
    unsigned int frameSize;
    unsigned int offset;
    unsigned int markerSize;
    bool accepted;
  };
  const MarkerCase cases[] = {{1007, 912, 95, false}, {1008, 912, 95, false},
                              {1008, 912, 96, true},
                              {1008, 912, 97, true},  {1008, 912, 98, false},
                              {1280, 256, 1024, true}, {1281, 256, 1024, false},
                              {1280, 257, 1023, false}, {128, 16, 112, false}};
  for (const auto& test : cases)
  {
    auto frame = DtsCoreFrame(9, 2, true, test.frameSize);
    std::fill(frame.begin() + 14, frame.end(), 0xA5);
    std::fill_n(frame.begin() + test.offset, 4, 0x5A);
    const uint32_t header = ((test.markerSize - 1) << 22) | (8u << 15);
    for (unsigned int i = 0; i < 4; ++i)
      frame[test.offset + 4 + i] = header >> (24 - 8 * i);
    std::vector<uint8_t> out;
    EXPECT_EQ(test.accepted, Silence(CORE, frame, out))
        << test.frameSize << " " << test.offset << " " << test.markerSize;
    if (!test.accepted)
    {
      EXPECT_TRUE(out.empty());
    }
  }
}

TEST(TestAEBitstreamSilence, DtsXchSourcePayloadIsNotCopied)
{
  const auto original = DtsXchFrame();
  auto changed = original;
  const size_t marker = original.size() - 128;
  std::fill(changed.begin() + 14, changed.begin() + marker, 0xA5);
  std::fill(changed.begin() + marker + 8, changed.end(), 0xA5);

  std::vector<uint8_t> first;
  std::vector<uint8_t> second;
  ASSERT_TRUE(Silence(CORE, original, first));
  ASSERT_TRUE(Silence(CORE, changed, second));
  EXPECT_EQ(first, second);
}

TEST(TestAEBitstreamSilence, DtsExtensionHeadersTooShortForTheirFieldsAreRejected)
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
    ASSERT_TRUE(Silence(CORE, c.core, silentCore));
    for (const unsigned int size : {0u, 1u, 3u})
    {
      auto exss = c.exss;
      const size_t at = find(exss, c.sync);
      ASSERT_LT(at, exss.size());
      setBits(exss, at * 8 + c.sizePos, c.sizeBits, size);
      auto packet = c.core;
      packet.insert(packet.end(), exss.begin(), exss.end());
      std::vector<uint8_t> out;
      ASSERT_TRUE(Silence(HD, packet, out));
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
    ASSERT_TRUE(Silence(CORE, packet, silentCore));
    packet.insert(packet.end(), exss.begin(), exss.end());
    std::vector<uint8_t> out;
    EXPECT_TRUE(!Silence(HD, packet, out) ||
                out == silentCore)
        << size;
  }
}

TEST(TestAEBitstreamSilence, DtsXHeightAudioCharacteristicsMustMatchTheBed)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));

  const unsigned int heightHeader = 132 + 22, bedHeader = 40 + 13, secondBedHeader = bedHeader + 23;
  const auto setFormat = [](auto& exss, unsigned int start, unsigned int pcm,
                            unsigned int storage, unsigned int rate) {
    const unsigned int channels = ((exss[start + 1] >> 2) & 0xF) + 1;
    unsigned int pos = 14 + channels;
    for (const auto field : {std::pair{5u, pcm - 1}, std::pair{5u, storage - 1},
                             std::pair{4u, rate}})
    {
      for (unsigned int i = field.first; i > 0; --i, ++pos)
      {
        const uint8_t mask = 0x80 >> (pos % 8);
        uint8_t& byte = exss[start + pos / 8];
        byte = (byte & ~mask) | (((field.second >> (i - 1)) & 1) ? mask : 0);
      }
    }
    const unsigned int size = (exss[start] << 2 | exss[start + 1] >> 6) + 1;
    PutCrc(exss, start, start + size - 2);
  };
  const auto check = [&](const auto& exss, const auto& expected, const char* name) {
    auto packet = core;
    packet.insert(packet.end(), exss.begin(), exss.end());
    std::vector<uint8_t> out;
    ASSERT_TRUE(Silence(HD, packet, out)) << name;
    EXPECT_EQ(expected, out) << name;
  };

  constexpr unsigned int RATE_48_KHZ = 12, RATE_96_KHZ = 13;
  auto exss = PaddedSilentDtsXExss;
  setFormat(exss, heightHeader, 24, 24, RATE_96_KHZ);
  check(exss, silentCore, "heights at a different rate");
  exss = PaddedSilentDtsXExss;
  setFormat(exss, heightHeader, 20, 20, RATE_48_KHZ);
  check(exss, silentCore, "heights at a different storage width");
  exss = PaddedSilentDtsXExss;
  setFormat(exss, bedHeader, 20, 24, RATE_48_KHZ);
  setFormat(exss, secondBedHeader, 20, 24, RATE_48_KHZ);
  check(exss, silentCore, "heights at a higher PCM resolution");

  exss = PaddedSilentDtsXExss;
  setFormat(exss, heightHeader, 20, 24, RATE_48_KHZ);
  auto silentExss = SilentDtsXExss;
  setFormat(silentExss, heightHeader - (exss.size() - silentExss.size()), 20, 24, RATE_48_KHZ);
  auto expected = silentCore;
  expected.insert(expected.end(), silentExss.begin(), silentExss.end());
  check(exss, expected, "heights at a lower PCM resolution");
}

TEST(TestAEBitstreamSilence, DtsXImaxObjectAudioIsSilenced)
{
  // The IMAX payload's channel sets are object audio; a copy would repeat it through a
  // pause, so their segments must be rewritten while the stream stays DTS:X IMAX.
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));
  const auto silentD1 = SilentImaxD1Exss();
  for (const auto* exss : {&ImaxDtsXExss, &ImaxD1DtsXExss})
  {
    const auto& silentExss = exss == &ImaxDtsXExss ? SilentImaxDtsXExss : silentD1;
    auto packet = core;
    packet.insert(packet.end(), exss->begin(), exss->end());
    auto expected = silentCore;
    expected.insert(expected.end(), silentExss.begin(), silentExss.end());
    ASSERT_NE(*exss, silentExss);

    std::vector<uint8_t> out;
    ASSERT_TRUE(Silence(HD, packet, out));
    EXPECT_EQ(expected, out);

    CAEStreamInfo info;
    info.m_type = HD;
    info.m_dataIsLE = false;
    ASSERT_TRUE(CAEBitstreamSilence::Generate(info, packet.data(),
                                             static_cast<unsigned int>(packet.size()), out));
    EXPECT_EQ(silentCore, out);
  }
}

TEST(TestAEBitstreamSilence, DtsXImaxPayloadsOutsideTheSeenLayoutGiveTheSilentCore)
{
  const auto core = DtsCoreFrame();
  std::vector<uint8_t> silentCore;
  ASSERT_TRUE(Silence(CORE, core, silentCore));
  const unsigned int header = 44, tail = 128, prefixEnd = tail + 48, control = prefixEnd + 6,
                     inner = tail + 89;
  ASSERT_EQ(0xD0, ImaxDtsXExss[tail + 3]);
  ASSERT_EQ(3, ImaxDtsXExss[prefixEnd]);
  ASSERT_EQ(0xC4, ImaxDtsXExss[control]);
  ASSERT_EQ(2, ImaxDtsXExss[inner]);

  const auto check = [&](const char* what, const auto& change) {
    auto exss = ImaxDtsXExss;
    change(exss);
    auto packet = core;
    packet.insert(packet.end(), exss.begin(), exss.end());
    std::vector<uint8_t> out;
    ASSERT_TRUE(Silence(HD, packet, out)) << what;
    EXPECT_EQ(silentCore, out) << what;
  };
  // Damage caught by the payload's CRCs
  check("prefix", [&](auto& e) { e[tail + 12] ^= 0x10; });
  check("outer control", [&](auto& e) { e[control + 5] ^= 0x01; });
  check("inner control", [&](auto& e) { e[inner + 7] ^= 0x20; });
  check("first set NAVI", [&](auto& e) { e[tail + 71] ^= 0x01; });
  // Valid CRCs, but a layout that hasn't been seen
  check("D3 profile", [&](auto& e) {
    e[tail + 3] = 0xD3;
    PutCrc(e, tail, tail + 46);
  });
  check("one channel set", [&](auto& e) { e[prefixEnd] = 1; });
  check("control tag", [&](auto& e) {
    e[control] = 0xC6;
    PutCrc(e, prefixEnd + 5, control + 6);
  });
  const unsigned int set2 = tail + 104;
  ASSERT_EQ(10, ImaxDtsXExss[set2 + 1] >> 6 | ImaxDtsXExss[set2] << 2); // header size 11
  ASSERT_EQ(23, ImaxDtsXExss[set2 + 2] >> 1 & 0x1F); // 24-bit samples
  check("mixed sample depths", [&](auto& e) {
    e[set2 + 2] ^= 0x08; // 20-bit samples
    PutCrc(e, set2, set2 + 9);
  });
  check("non-zero trailer", [&](auto& e) { e.back() = 1; });
  // A descriptor that doesn't describe the payload: first span 10 -> 11 four-byte units
  check("descriptor span", [&](auto& e) {
    const unsigned int span1Lsb = 283 + 13;
    e[span1Lsb / 8] ^= 0x80 >> (span1Lsb % 8);
    PutCrc(e, 5, header - 2);
  });
}

namespace
{
// Built-in 5.1 silence units 0..units-1 of the restart cycle, input_timing from first.
std::vector<uint8_t> TrueHDSilenceUnits(size_t units, uint16_t first)
{
  std::vector<uint8_t> out;
  for (size_t k = 0; k < units; ++k)
    CAETrueHDSilence::AppendUnit(out, k, static_cast<uint16_t>(first + 40 * k));
  return out;
}
} // namespace

TEST(TestAETrueHDSilence, TrueHDSilenceMatchesTheEncoderWithDolbyChecksums)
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
  const std::vector<uint8_t> out = TrueHDSilenceUnits(2640, 0xFFD8);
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

TEST(TestAETrueHDSilence, TrueHDSilenceKeepsOutputTimingOnTheInputTimeline)
{
  // Retimed silence must carry restart output_timing on the same timeline as input_timing,
  // with checksums still valid, or the decoder restarts at the content's first restart header.
  const uint16_t first = 62414 - 40 * 32;
  const std::vector<uint8_t> out = TrueHDSilenceUnits(32, first);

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

TEST(TestAETrueHDSilence, TrueHDAtmosLayoutIsReadFromTheMajorSyncUnit)
{
  CAETrueHDSilence::Layout layout;
  ASSERT_TRUE(CAETrueHDSilence::ParseLayout(atmosSilence.data(), atmosSilence.size(), layout));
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
  EXPECT_FALSE(CAETrueHDSilence::ParseLayout(bad.data(), bad.size(), layout));
  EXPECT_FALSE(CAETrueHDSilence::ParseLayout(atmosSilence.data(), 100, layout));
  bad = atmosSilence;
  bad[4] = 0;
  EXPECT_FALSE(CAETrueHDSilence::ParseLayout(bad.data(), bad.size(), layout));
}

TEST(TestAETrueHDSilence, TrueHDAtmosSilenceKeepsTheContentLayoutAndChecksums)
{
  CAETrueHDSilence::Layout layout;
  ASSERT_TRUE(CAETrueHDSilence::ParseLayout(atmosSilence.data(), atmosSilence.size(), layout));

  std::vector<uint8_t> out;
  const uint16_t first = 59823;
  for (size_t k = 0; k < 40; ++k)
    CAETrueHDSilence::AppendUnit(out, layout, k, static_cast<uint16_t>(first + 40 * k));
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
      CAETrueHDSilence::Layout again;
      ASSERT_TRUE(CAETrueHDSilence::ParseLayout(u, len, again));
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
