/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEStartupPrime.h"

#include <algorithm>

namespace
{
constexpr unsigned int DTS_CHANNELS[10] = {1, 2, 2, 2, 2, 3, 3, 4, 4, 5};
constexpr unsigned int DTS_QUANT_INDEX_BITS[10] = {1, 2, 2, 2, 2, 3, 3, 3, 3, 3};

// Copies header fields from the source frame and writes new fields into a zeroed frame
class CBitCopier
{
public:
  CBitCopier(const uint8_t* src, uint8_t* dst, unsigned int size)
    : m_src(src), m_dst(dst), m_bits(size * 8)
  {
  }

  uint32_t Read(unsigned int bits)
  {
    if (bits > 32 || bits > m_bits - m_readPos)
    {
      m_failed = true;
      m_readPos = m_bits;
      return 0;
    }
    uint32_t value = 0;
    for (; bits > 0; --bits, ++m_readPos)
      value = (value << 1) | ((m_src[m_readPos >> 3] >> (7 - (m_readPos & 7))) & 1);
    return value;
  }

  void Write(unsigned int bits, uint32_t value)
  {
    if (bits > 32 || bits > m_bits - m_writePos)
    {
      m_failed = true;
      m_writePos = m_bits;
      return;
    }
    for (; bits > 0; --bits, ++m_writePos)
    {
      if ((value >> (bits - 1)) & 1)
        m_dst[m_writePos >> 3] |= 0x80 >> (m_writePos & 7);
    }
  }

  void Zeros(unsigned int bits)
  {
    if (bits > m_bits - m_writePos)
    {
      m_failed = true;
      m_writePos = m_bits;
      return;
    }
    m_writePos += bits;
  }

  uint32_t Copy(unsigned int bits)
  {
    const uint32_t value = Read(bits);
    Write(bits, value);
    return value;
  }

  bool CopyFlag() { return Copy(1) != 0; }
  bool Failed() const { return m_failed; }

private:
  const uint8_t* m_src;
  uint8_t* m_dst;
  unsigned int m_bits;
  unsigned int m_readPos = 0;
  unsigned int m_writePos = 0;
  bool m_failed = false;
};

// Silence is coded as two subbands per channel with no bits allocated, so no subband
// samples follow. The header (rate, layout, bitrate, frame size) is the source's.
bool SilentCoreFrame(const uint8_t* src, uint8_t* dst, unsigned int size)
{
  CBitCopier bits(src, dst, size);

  if (bits.Copy(16) != 0x7FFE || bits.Copy(16) != 0x8001)
    return false;
  bits.Copy(1); // FTYPE
  if (bits.Copy(5) != 31) // SHORT
    return false;
  const bool crcPresent = bits.Read(1) != 0;
  bits.Zeros(1); // CPF, the silent frame has no CRCs
  const unsigned int blocks = bits.Copy(7) + 1; // NBLKS
  const unsigned int frameSize = bits.Copy(14) + 1; // FSIZE
  const unsigned int amode = bits.Copy(6);
  bits.Copy(4); // SFREQ
  bits.Copy(5); // RATE
  if (blocks % 8 || frameSize != size || amode >= 10 || bits.Read(1))
    return false;
  bits.Zeros(1); // FixedBit
  const bool drc = bits.CopyFlag(); // DYNF
  bits.Read(2);
  bits.Zeros(2); // TIMEF, AUXF
  bits.Copy(1); // HDCD
  bits.Copy(3); // EXT_AUDIO_ID
  if (bits.Copy(1)) // EXT_AUDIO
    return false;
  const bool syncEverySubsubframe = bits.CopyFlag(); // ASPF
  const unsigned int lfe = bits.Copy(2); // LFF
  if (lfe == 3)
    return false;
  bits.Copy(1); // HFLAG
  if (crcPresent)
    bits.Read(16); // HCRC
  bits.Copy(1); // FILTS
  bits.Copy(4); // VERNUM
  bits.Copy(2); // CHIST
  bits.Copy(3); // PCMR
  bits.Copy(2); // SUMF, SUMS
  bits.Copy(4); // DIALNORM

  const unsigned int channels = DTS_CHANNELS[amode];
  unsigned int subsubframes = blocks / 8;
  const unsigned int subframes = (subsubframes + 3) / 4;
  bits.Write(4, subframes - 1); // SUBFS
  bits.Write(3, channels - 1); // PCHS
  bits.Zeros(5 * channels); // SUBS, two subbands
  for (unsigned int ch = 0; ch < channels; ++ch)
    bits.Write(5, 1); // VQSUB, no VQ subbands
  bits.Zeros(3 * channels); // JOINX
  bits.Zeros(2 * channels); // THUFF
  bits.Zeros(3 * channels); // SHUFF
  for (unsigned int ch = 0; ch < channels; ++ch)
    bits.Write(3, 5); // BHUFF, 4-bit allocation indexes
  // SEL without Huffman codes, so no scale factor adjustments follow
  for (const unsigned int selBits : DTS_QUANT_INDEX_BITS)
  {
    for (unsigned int ch = 0; ch < channels; ++ch)
      bits.Write(selBits, (1u << selBits) - 1);
  }

  for (unsigned int sf = 0; sf < subframes; ++sf)
  {
    const unsigned int count = std::min(subsubframes, 4u);
    subsubframes -= count;
    bits.Write(2, count - 1); // SSC
    bits.Zeros(3); // PSC
    bits.Zeros(2 * channels); // PMODE
    bits.Zeros(8 * channels); // ABITS
    if (drc)
      bits.Zeros(8); // RANGE
    if (lfe)
      bits.Zeros(8 * (2 * lfe * count + 1)); // LFE samples and scale factor
    for (unsigned int ssf = 0; ssf < count; ++ssf)
    {
      if (syncEverySubsubframe || ssf == count - 1)
        bits.Write(16, 0xFFFF); // DSYNC
    }
  }

  return !bits.Failed();
}
} // namespace

bool AEStartupPrime::MakeDtsSilence(const uint8_t* data,
                                    unsigned int size,
                                    bool dataIsLE,
                                    std::vector<uint8_t>& out)
{
  out.clear();
  if (!data || size < 8 || (dataIsLE && (size & 1)))
    return false;

  std::vector<uint8_t> frame(data, data + size);
  if (dataIsLE)
  {
    for (unsigned int i = 0; i < size; i += 2)
      std::swap(frame[i], frame[i + 1]);
  }
  if (frame[0] != 0x7F || frame[1] != 0xFE || frame[2] != 0x80 || frame[3] != 0x01)
    return false; // 14-bit streams are not supported

  // A DTS-HD packet is the core frame followed by an extension substream; only the core
  // is made silent. The packer still sends it as the stream's own IEC type.
  const unsigned int coreSize =
      (((frame[5] & 0x03) << 12) | (frame[6] << 4) | (frame[7] >> 4)) + 1; // FSIZE
  if (coreSize > size)
    return false;
  if (coreSize < size)
  {
    const uint8_t* exss = frame.data() + coreSize;
    if (dataIsLE || size - coreSize < 4 || exss[0] != 0x64 || exss[1] != 0x58 ||
        exss[2] != 0x20 || exss[3] != 0x25)
      return false;
  }

  out.assign(coreSize, 0);
  if (!SilentCoreFrame(frame.data(), out.data(), coreSize))
  {
    out.clear();
    return false;
  }
  if (dataIsLE)
  {
    for (unsigned int i = 0; i < coreSize; i += 2)
      std::swap(out[i], out[i + 1]);
  }
  return true;
}
