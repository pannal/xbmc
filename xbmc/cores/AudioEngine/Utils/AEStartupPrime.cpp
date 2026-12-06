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

// CRC16-CCITT as used by the DTS-HD headers; a block followed by its CRC sums to zero
uint16_t Crc16(const uint8_t* data, size_t size)
{
  uint16_t crc = 0xFFFF;
  for (size_t i = 0; i < size; ++i)
  {
    crc ^= data[i] << 8;
    for (int bit = 0; bit < 8; ++bit)
      crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
  }
  return crc;
}

void PutCrc16(uint8_t* data, size_t size)
{
  const uint16_t crc = Crc16(data, size);
  data[size] = crc >> 8;
  data[size + 1] = crc & 0xFF;
}

class CBitReader
{
public:
  CBitReader(const uint8_t* data, unsigned int size) : m_data(data), m_bits(size * 8) {}

  uint32_t Read(unsigned int bits)
  {
    if (bits > 32 || bits > m_bits - m_pos)
    {
      m_failed = true;
      m_pos = m_bits;
      return 0;
    }
    uint32_t value = 0;
    for (; bits > 0; --bits, ++m_pos)
      value = (value << 1) | ((m_data[m_pos >> 3] >> (7 - (m_pos & 7))) & 1);
    return value;
  }

  void Skip(unsigned int bits)
  {
    while (bits > 32)
    {
      Read(32);
      bits -= 32;
    }
    Read(bits);
  }

  unsigned int Pos() const { return m_pos; }
  bool Failed() const { return m_failed; }

private:
  const uint8_t* m_data;
  unsigned int m_bits;
  unsigned int m_pos = 0;
  bool m_failed = false;
};

class CBitWriter
{
public:
  explicit CBitWriter(std::vector<uint8_t>& out) : m_out(out) {}

  void Write(unsigned int bits, uint32_t value)
  {
    for (; bits > 0; --bits, ++m_pos)
    {
      if ((m_pos & 7) == 0)
        m_out.push_back(0);
      // fields wider than 32 bits are zero runs
      if (bits <= 32 && ((value >> (bits - 1)) & 1))
        m_out.back() |= 0x80 >> (m_pos & 7);
    }
  }

  void Align() { m_pos = (m_pos + 7) & ~7u; }

private:
  std::vector<uint8_t>& m_out;
  unsigned int m_pos = 0;
};

// Overwrites a big-endian bit field at a bit position
void PutBits(uint8_t* data, unsigned int pos, unsigned int bits, uint32_t value)
{
  for (; bits > 0; --bits, ++pos)
  {
    const uint8_t mask = 0x80 >> (pos & 7);
    if ((value >> (bits - 1)) & 1)
      data[pos >> 3] |= mask;
    else
      data[pos >> 3] &= ~mask;
  }
}

unsigned int PopCount(uint32_t value)
{
  unsigned int count = 0;
  for (; value; value &= value - 1)
    ++count;
  return count;
}

constexpr unsigned int DTS_SAMPLE_RATES[16] = {8000,  16000, 32000,  64000,  128000, 22050,
                                               44100, 88200, 176400, 352800, 12000,  24000,
                                               48000, 96000, 192000, 384000};
constexpr unsigned int XLL_DMIX_PRIMARY_CHANNELS[8] = {1, 2, 2, 3, 3, 4, 4, 0};
constexpr unsigned int XLL_DECI_HISTORY = 8;
constexpr unsigned int XLL_MAX_CHANNEL_SETS = 16;
constexpr unsigned int XLL_MAX_CHANNELS = 16;
constexpr unsigned int EXSS_COMPONENTS_BEFORE_XLL = 0x1F0; // core, XBR, XXCH, X96, LBR
constexpr unsigned int CORE_SUBSTREAM_COMPONENTS = 0x00F; // in the core frame, not the asset
constexpr unsigned int EXSS_XBR = 0x020;
constexpr unsigned int EXSS_XXCH = 0x040;
constexpr unsigned int EXSS_XLL = 0x200;

struct XllChannelSet
{
  unsigned int channels = 0;
  unsigned int bands = 1;
  unsigned int abits = 0;
  unsigned int lsbBytes[2] = {};
};

// Reads a channel set sub-header for the band layout that silent band data must follow.
// Mirrors chs_parse_header() of FFmpeg's dca_xll.c.
bool ParseXllChannelSet(const uint8_t* data,
                        unsigned int size,
                        bool oneToOne,
                        unsigned int chMaskBits,
                        unsigned int segSizeBits,
                        bool scalableLsbs,
                        unsigned int setIndex,
                        unsigned int channelSets,
                        unsigned int hierChannels,
                        XllChannelSet& set,
                        unsigned int& headerSize)
{
  CBitReader bits(data, size);
  headerSize = bits.Read(10) + 1;
  if (headerSize > size || Crc16(data, headerSize) != 0)
    return false;
  const unsigned int channels = set.channels = bits.Read(4) + 1;
  bits.Read(channels); // residual type
  const unsigned int pcmBits = bits.Read(5) + 1;
  const unsigned int storageBits = bits.Read(5) + 1;
  const unsigned int rate = DTS_SAMPLE_RATES[bits.Read(4)];
  if (channels > XLL_MAX_CHANNELS || pcmBits > storageBits ||
      (storageBits != 16 && storageBits != 20 && storageBits != 24) || rate > 192000 ||
      bits.Read(2) || bits.Read(2)) // frequency modifier, replacement set
    return false;

  bool dmixEmbedded = false;
  if (oneToOne)
  {
    const bool primary = bits.Read(1);
    const bool dmixCoeffs = bits.Read(1);
    dmixEmbedded = dmixCoeffs && bits.Read(1);
    unsigned int dmixType = 0;
    if (dmixCoeffs && primary)
      dmixType = bits.Read(3);
    const bool hier = bits.Read(1);
    if (primary != (setIndex == 0) || dmixType == 7 || (!hier && channelSets != 1))
      return false;
    if (dmixCoeffs)
    {
      const unsigned int rows = primary ? XLL_DMIX_PRIMARY_CHANNELS[dmixType] : hierChannels;
      bits.Skip(rows * ((primary ? 0 : 9) + 9 * channels));
    }
    if (!bits.Read(1) || PopCount(bits.Read(chMaskBits)) != channels)
      return false;
  }
  else if (channels != 2 || channelSets != 1 || bits.Read(1))
    return false;

  if (rate > 96000)
  {
    if (bits.Read(1)) // extra frequency bands
      return false;
    set.bands = 2;
  }
  set.abits = storageBits > 16 ? 5 : 4;
  if ((channelSets > 1 || set.bands > 1) && set.abits < 5)
    ++set.abits;

  unsigned int orderBits = 0;
  while ((1u << orderBits) < channels)
    ++orderBits;
  for (unsigned int band = 0; band < set.bands; ++band)
  {
    if (bits.Read(1) && channels > 1) // pairwise decorrelation
    {
      bits.Skip(orderBits * channels);
      for (unsigned int i = 0; i < channels / 2; ++i)
      {
        if (bits.Read(1))
          bits.Read(7);
      }
    }
    unsigned int adaptiveOrders = 0;
    unsigned int fixedOrders = 0;
    for (unsigned int ch = 0; ch < channels; ++ch)
    {
      const unsigned int order = bits.Read(4);
      adaptiveOrders += order;
      if (!order)
        fixedOrders++;
    }
    bits.Skip(2 * fixedOrders); // fixed predictor orders
    bits.Skip(8 * adaptiveOrders); // reflection coefficients
    if (band && dmixEmbedded)
      bits.Read(1);
    if ((band == 0 && scalableLsbs) || (band && bits.Read(1)))
    {
      set.lsbBytes[band] = bits.Read(segSizeBits);
      if (set.lsbBytes[band] > size)
        return false;
      bits.Skip(4 * channels); // LSB widths, zero bits of LSB data are silence too
    }
    if ((band == 0 && scalableLsbs) || (band && bits.Read(1)))
      bits.Skip(4 * channels); // bit width adjustment
  }
  return !bits.Failed() && bits.Pos() + 16 <= headerSize * 8;
}

struct DtsXData
{
  unsigned int sourceOffset = 0; // bytes from the XLL sync word
  unsigned int offset = 0;
  unsigned int size = 0;
};

// Rewrites an XLL frame with the source's headers and zero residuals in every segment.
// The data after the band data (DTS:X metadata) is kept, so the stream type is unchanged.
bool SilentXllFrame(const uint8_t* data,
                    unsigned int size,
                    bool oneToOne,
                    std::vector<uint8_t>& out,
                    DtsXData& dtsX)
{
  CBitReader bits(data, size);
  if (bits.Read(32) != 0x41A29547 || bits.Read(4) != 0)
    return false;
  const unsigned int headerSize = bits.Read(8) + 1;
  const unsigned int frameSizeBits = bits.Read(5) + 1;
  const unsigned int frameSizePos = bits.Pos();
  const unsigned int frameSize = bits.Read(frameSizeBits) + 1;
  const unsigned int channelSets = bits.Read(4) + 1;
  const unsigned int segments = 1u << bits.Read(4);
  const unsigned int segSamplesLog2 = bits.Read(4);
  const unsigned int segSizeBits = bits.Read(5) + 1;
  const unsigned int bandCrc = bits.Read(2);
  const bool scalableLsbs = bits.Read(1);
  const unsigned int chMaskBits = bits.Read(5) + 1;
  // Band CRCs would have to be computed over the new data, which is not done here
  if (bits.Failed() || headerSize > size || headerSize * 8 < bits.Pos() + 16 ||
      Crc16(data + 4, headerSize - 4) != 0 || bandCrc != 0 || channelSets > XLL_MAX_CHANNEL_SETS || segments > 1024 || !segSamplesLog2 ||
      frameSize > size)
    return false;

  XllChannelSet sets[XLL_MAX_CHANNEL_SETS];
  unsigned int pos = headerSize;
  unsigned int hierChannels = 0;
  unsigned int bands = 1;
  for (unsigned int i = 0; i < channelSets; ++i)
  {
    unsigned int setSize = 0;
    if (!ParseXllChannelSet(data + pos, size - pos, oneToOne, chMaskBits, segSizeBits,
                            scalableLsbs, i, channelSets, hierChannels, sets[i], setSize))
      return false;
    hierChannels += sets[i].channels;
    bands = std::max(bands, sets[i].bands);
    pos += setSize;
  }
  const unsigned int subHeadersEnd = pos;

  // The source's navigation table gives where its band data ends and DTS:X data starts
  CBitReader navi(data + pos, size - pos);
  uint64_t bandData = 0;
  for (unsigned int band = 0; band < bands; ++band)
  {
    for (unsigned int seg = 0; seg < segments; ++seg)
    {
      for (unsigned int i = 0; i < channelSets; ++i)
      {
        if (sets[i].bands > band)
          bandData += navi.Read(segSizeBits) + 1;
      }
    }
  }
  const unsigned int naviSize = (navi.Pos() + 7) / 8 + 2;
  if (navi.Failed() || naviSize > size - pos || Crc16(data + pos, naviSize) != 0 ||
      pos + naviSize + bandData > frameSize)
    return false;
  const unsigned int tailStart =
      std::min((pos + naviSize + static_cast<unsigned int>(bandData) + 3) & ~3u, frameSize);
  const unsigned int tailSize = frameSize > tailStart ? frameSize - tailStart : 0;

  out.assign(data, data + subHeadersEnd);
  std::vector<uint8_t> segmentData;
  std::vector<uint8_t> naviBits;
  CBitWriter naviWriter(naviBits);
  for (unsigned int band = 0; band < bands; ++band)
  {
    for (unsigned int seg = 0; seg < segments; ++seg)
    {
      for (unsigned int i = 0; i < channelSets; ++i)
      {
        const XllChannelSet& set = sets[i];
        if (set.bands <= band)
          continue;
        std::vector<uint8_t> msb;
        CBitWriter writer(msb);
        if (seg == 0)
        {
          writer.Write(1, 1); // common coding parameters for all channels
          writer.Write(1, 0); // linear code
          writer.Write(2 * set.abits, 0); // no bits for parts A and B
          if (band == 1)
          {
            writer.Write(5, 0); // 1-bit decimator history
            writer.Write(set.channels * (XLL_DECI_HISTORY - 1), 0);
          }
        }
        else
        {
          // New all-zero parameters as the reference encoder writes them
          writer.Write(1, 0);
          writer.Write(1, 1);
          writer.Write(1 + set.abits, 0);
        }
        const unsigned int segSize = msb.size() + set.lsbBytes[band];
        if (segSize - 1 >= (1ull << segSizeBits))
          return false;
        naviWriter.Write(segSizeBits, segSize - 1);
        segmentData.insert(segmentData.end(), msb.begin(), msb.end());
        segmentData.resize(segmentData.size() + set.lsbBytes[band], 0);
      }
    }
  }
  naviBits.resize(naviBits.size() + 2);
  PutCrc16(naviBits.data(), naviBits.size() - 2);
  out.insert(out.end(), naviBits.begin(), naviBits.end());
  out.insert(out.end(), segmentData.begin(), segmentData.end());
  out.resize((out.size() + 3) & ~3u, 0);
  dtsX = {tailStart, static_cast<unsigned int>(out.size()), tailSize};
  out.insert(out.end(), data + tailStart, data + tailStart + tailSize);
  out.resize((out.size() + 3) & ~3u, 0);

  if (out.size() - 1 >= (1ull << frameSizeBits))
    return false;
  PutBits(out.data(), frameSizePos, frameSizeBits, out.size() - 1);
  PutCrc16(out.data() + 4, headerSize - 6);
  return true;
}

// Writes a coding header that codes every channel as silence, like SilentCoreFrame()
void WriteSilentCodingHeader(CBitWriter& writer, unsigned int channels)
{
  for (unsigned int ch = 0; ch < channels; ++ch)
    writer.Write(5, 0); // SUBS, two subbands
  for (unsigned int ch = 0; ch < channels; ++ch)
    writer.Write(5, 1); // VQSUB, no VQ subbands
  for (unsigned int ch = 0; ch < channels; ++ch)
    writer.Write(3 + 2 + 3, 0); // JOINX, THUFF, SHUFF
  for (unsigned int ch = 0; ch < channels; ++ch)
    writer.Write(3, 5); // BHUFF, 4-bit allocation indexes
  for (const unsigned int selBits : DTS_QUANT_INDEX_BITS)
  {
    for (unsigned int ch = 0; ch < channels; ++ch)
      writer.Write(selBits, (1u << selBits) - 1);
  }
  writer.Align();
}

// Writes subframes without allocated bits, laid out like the silent core's
void WriteSilentSubframes(CBitWriter& writer,
                          unsigned int channels,
                          unsigned int blocks,
                          bool syncEverySubsubframe)
{
  unsigned int subsubframes = blocks / 8;
  while (subsubframes)
  {
    const unsigned int count = std::min(subsubframes, 4u);
    subsubframes -= count;
    for (unsigned int ch = 0; ch < channels; ++ch)
      writer.Write(2 + 8, 0); // PMODE, ABITS
    for (unsigned int ssf = 0; ssf < count; ++ssf)
    {
      if (syncEverySubsubframe || ssf == count - 1)
        writer.Write(16, 0xFFFF); // DSYNC
    }
  }
  writer.Align();
}

// Rewrites an XXCH (DTS-HD HRA 6.1/7.1 channels) frame with silent channels. The
// subframe headers have no CRCs because the silent core has none (CPF is 0).
// Mirrors parse_xxch_frame() and parse_coding_header() of FFmpeg's dca_core.c.
bool SilentXxchFrame(const uint8_t* data,
                     unsigned int size,
                     unsigned int coreBlocks,
                     bool coreSyncEverySubsubframe,
                     std::vector<uint8_t>& out)
{
  CBitReader bits(data, size);
  if (bits.Read(32) != 0x47004A03)
    return false;
  const unsigned int headerSize = bits.Read(6) + 1;
  const bool setCrc = bits.Read(1);
  const unsigned int maskBits = bits.Read(5) + 1;
  const unsigned int channelSets = bits.Read(2) + 1;
  const unsigned int setSizePos = bits.Pos();
  const unsigned int setSize = bits.Read(14) + 1;
  bits.Read(maskBits); // core speaker mask
  if (bits.Failed() || headerSize > size || headerSize * 8 < bits.Pos() + 16 ||
      Crc16(data + 4, headerSize - 4) != 0 || maskBits <= 6 || channelSets != 1 || setSize > size - headerSize)
    return false;

  const uint8_t* set = data + headerSize;
  CBitReader setBits(set, setSize);
  const unsigned int setHeaderSize = setBits.Read(7) + 1;
  const unsigned int channels = setBits.Read(3) + 1;
  setBits.Read(maskBits - 6); // speaker mask above the core's
  if (setBits.Read(1)) // downmix coefficients
  {
    setBits.Read(1 + 6); // embedded downmix, scale
    unsigned int coeffs = 0;
    for (unsigned int ch = 0; ch < channels; ++ch)
      coeffs += PopCount(setBits.Read(maskBits));
    setBits.Skip(7 * coeffs);
  }
  const unsigned int prefixBits = setBits.Pos();
  if (setBits.Failed() || setHeaderSize > setSize || prefixBits > setHeaderSize * 8 ||
      (setCrc && Crc16(set, setHeaderSize) != 0))
    return false;

  std::vector<uint8_t> setOut;
  CBitWriter writer(setOut);
  CBitReader prefix(set, setSize);
  for (unsigned int left = prefixBits; left;)
  {
    const unsigned int count = std::min(left, 16u);
    writer.Write(count, prefix.Read(count));
    left -= count;
  }
  WriteSilentCodingHeader(writer, channels);
  if (setCrc)
    setOut.resize(setOut.size() + 2);
  if (setOut.size() > 128)
    return false;
  PutBits(setOut.data(), 0, 7, setOut.size() - 1);
  if (setCrc)
    PutCrc16(setOut.data(), setOut.size() - 2);

  std::vector<uint8_t> audio;
  CBitWriter audioWriter(audio);
  WriteSilentSubframes(audioWriter, channels, coreBlocks, coreSyncEverySubsubframe);
  setOut.insert(setOut.end(), audio.begin(), audio.end());

  out.assign(data, data + headerSize);
  PutBits(out.data(), setSizePos, 14, setOut.size() - 1);
  PutCrc16(out.data() + 4, headerSize - 6);
  out.insert(out.end(), setOut.begin(), setOut.end());
  return true;
}

// Rewrites an XBR (DTS-HD HRA 5.1 extra resolution) frame without allocated bits.
// Mirrors parse_xbr_frame() and parse_xbr_subframe() of FFmpeg's dca_core.c.
bool SilentXbrFrame(const uint8_t* data,
                    unsigned int size,
                    unsigned int coreChannels,
                    unsigned int coreBlocks,
                    bool coreSyncEverySubsubframe,
                    std::vector<uint8_t>& out)
{
  CBitReader bits(data, size);
  if (bits.Read(32) != 0x655E315E)
    return false;
  const unsigned int headerSize = bits.Read(6) + 1;
  const unsigned int channelSets = bits.Read(2) + 1;
  const unsigned int setSizePos = bits.Pos();
  bits.Skip(14 * channelSets);
  bits.Read(1); // transition mode
  unsigned int setChannels[4] = {};
  unsigned int setSubbands[4] = {};
  for (unsigned int set = 0; set < channelSets; ++set)
  {
    setChannels[set] = bits.Read(3) + 1;
    const unsigned int bandBits = bits.Read(2) + 5;
    for (unsigned int ch = 0; ch < setChannels[set]; ++ch)
      setSubbands[set] += bits.Read(bandBits) + 1;
  }
  if (bits.Failed() || headerSize > size || bits.Pos() > headerSize * 8 ||
      Crc16(data + 4, headerSize - 4) != 0)
    return false;

  out.assign(data, data + headerSize);
  for (unsigned int set = 0, baseChannel = 0; set < channelSets; ++set)
  {
    std::vector<uint8_t> setOut;
    CBitWriter writer(setOut);
    const unsigned int channels = setChannels[set];
    if (baseChannel + channels <= coreChannels)
    {
      for (unsigned int subsubframes = coreBlocks / 8; subsubframes;)
      {
        const unsigned int count = std::min(subsubframes, 4u);
        subsubframes -= count;
        writer.Write(2 * channels, 0); // 2-bit allocation indexes
        writer.Write(2 * setSubbands[set], 0); // no bits allocated
        for (unsigned int ch = 0; ch < channels; ++ch)
          writer.Write(3, 1); // scale index bits, never 0
        for (unsigned int ssf = 0; ssf < count; ++ssf)
        {
          if (coreSyncEverySubsubframe || ssf == count - 1)
            writer.Write(16, 0xFFFF); // DSYNC
        }
      }
    }
    if (setOut.empty())
      setOut.push_back(0);
    baseChannel += channels;
    PutBits(out.data(), setSizePos + 14 * set, 14, setOut.size() - 1);
    out.insert(out.end(), setOut.begin(), setOut.end());
  }
  PutCrc16(out.data() + 4, headerSize - 6);
  return true;
}

// Rewrites a DTS-HD extension substream that carries one lossless (XLL) asset or one
// XXCH or XBR asset. Mirrors ff_dca_exss_parse() and parse_descriptor() of FFmpeg's dca_exss.c.
bool SilentExtensionSubstream(const uint8_t* data,
                              unsigned int size,
                              unsigned int coreChannels,
                              unsigned int coreBlocks,
                              bool coreSyncEverySubsubframe,
                              std::vector<uint8_t>& out)
{
  CBitReader bits(data, size);
  if (bits.Read(32) != 0x64582025)
    return false;
  bits.Read(8); // user defined bits
  const unsigned int index = bits.Read(2);
  const unsigned int wide = bits.Read(1);
  const unsigned int headerSize = bits.Read(8 + 4 * wide) + 1;
  const unsigned int sizeBits = 16 + 4 * wide;
  const unsigned int exssSizePos = bits.Pos();
  const unsigned int exssSize = bits.Read(sizeBits) + 1;
  if (bits.Failed() || exssSize > size || headerSize > exssSize ||
      headerSize * 8 < bits.Pos() + 16 || Crc16(data + 5, headerSize - 5) != 0)
    return false;

  // Without static fields the channel mapping is only known from an earlier frame
  if (!bits.Read(1))
    return false;
  {
    bits.Read(2); // reference clock
    bits.Read(3); // frame duration
    if (bits.Read(1))
      bits.Skip(36); // timecode
    if (bits.Read(3) != 0 || bits.Read(3) != 0) // one presentation with one asset
      return false;
    const unsigned int activeMask = bits.Read(index + 1);
    bits.Skip(8 * PopCount(activeMask));
    if (bits.Read(1)) // mixing metadata
      return false;
  }
  const unsigned int assetSizePos = bits.Pos();
  const unsigned int assetSize = bits.Read(sizeBits) + 1;

  // Audio asset descriptor
  const unsigned int descriptorEnd = bits.Pos() + 8 * (bits.Read(9) + 1);
  if (descriptorEnd > (headerSize - 2) * 8) // must end before the header CRC
    return false;
  bits.Read(3); // asset index
  bool oneToOne = false;
  bool embeddedStereo = false;
  {
    if (bits.Read(1))
      bits.Read(4); // asset type
    if (bits.Read(1))
      bits.Read(24); // language
    if (bits.Read(1))
      bits.Skip(8 * (bits.Read(10) + 1)); // text
    bits.Read(5); // PCM bit resolution
    bits.Read(4); // maximum sample rate
    const unsigned int channels = bits.Read(8) + 1;
    oneToOne = bits.Read(1);
    if (oneToOne)
    {
      embeddedStereo = channels > 2 && bits.Read(1);
      if (channels > 6)
        bits.Read(1); // embedded 6 channels
      unsigned int maskBits = 0;
      if (bits.Read(1))
      {
        maskBits = (bits.Read(2) + 1) << 2;
        bits.Read(maskBits);
      }
      const unsigned int remapSets = bits.Read(3);
      if (remapSets && !maskBits)
        return false;
      unsigned int speakers[8] = {};
      for (unsigned int i = 0; i < remapSets; ++i)
        speakers[i] = PopCount(bits.Read(maskBits));
      for (unsigned int i = 0; i < remapSets; ++i)
      {
        const unsigned int remapChannels = bits.Read(5) + 1;
        for (unsigned int j = 0; j < speakers[i]; ++j)
          bits.Skip(5 * PopCount(bits.Read(remapChannels)));
      }
    }
    else
      bits.Read(3); // representation type
  }
  const bool drc = bits.Read(1);
  if (drc)
    bits.Read(8);
  if (bits.Read(1))
    bits.Read(5); // dialog normalisation
  if (drc && embeddedStereo)
    bits.Read(8);

  const unsigned int codingMode = bits.Read(2);
  unsigned int extensions = EXSS_XLL;
  if (codingMode == 0)
    extensions = bits.Read(12);
  else if (codingMode != 1)
    return false;

  const unsigned int hdExtensions = extensions & ~CORE_SUBSTREAM_COMPONENTS;
  if (hdExtensions == EXSS_XXCH || hdExtensions == EXSS_XBR)
  {
    // DTS-HD HRA. DTS:X data follows the asset and is kept, as with XLL.
    const unsigned int componentSizePos = bits.Pos();
    const unsigned int componentSize = bits.Read(14) + 1;
    if (bits.Failed() || bits.Pos() > headerSize * 8 || componentSize > assetSize ||
        assetSize > exssSize - headerSize)
      return false;
    std::vector<uint8_t> component;
    if (hdExtensions == EXSS_XXCH
            ? !SilentXxchFrame(data + headerSize, componentSize, coreBlocks,
                               coreSyncEverySubsubframe, component)
            : !SilentXbrFrame(data + headerSize, componentSize, coreChannels, coreBlocks,
                              coreSyncEverySubsubframe, component))
      return false;
    component.resize((component.size() + 3) & ~3u, 0);
    const uint8_t* tail = data + headerSize + assetSize;
    const unsigned int tailSize = exssSize - headerSize - assetSize;

    out.assign(data, data + headerSize);
    PutBits(out.data(), exssSizePos, sizeBits, headerSize + component.size() + tailSize - 1);
    PutBits(out.data(), assetSizePos, sizeBits, component.size() - 1);
    PutBits(out.data(), componentSizePos, 14, component.size() - 1);
    PutCrc16(out.data() + 5, headerSize - 7);
    out.insert(out.end(), component.begin(), component.end());
    out.insert(out.end(), tail, tail + tailSize);
    return true;
  }

  if ((extensions & EXSS_COMPONENTS_BEFORE_XLL) || !(extensions & EXSS_XLL))
    return false;
  const unsigned int xllSizePos = bits.Pos();
  const unsigned int xllSize = bits.Read(sizeBits) + 1;
  unsigned int xllDelayPos = 0, xllDelayBits = 0, xllSyncOffsetPos = 0;
  const bool xllSync = bits.Read(1);
  if (xllSync)
  {
    bits.Read(4); // peak bit rate smoothing buffer size
    xllDelayBits = bits.Read(5) + 1;
    xllDelayPos = bits.Pos();
    bits.Read(xllDelayBits);
    xllSyncOffsetPos = bits.Pos();
    bits.Read(sizeBits);
  }
  if (bits.Failed() || bits.Pos() > headerSize * 8 || xllSize > assetSize ||
      assetSize > exssSize - headerSize)
    return false;

  // DTS:X encoders follow the DTS-HD stream ID with where the DTS:X data starts in the
  // XLL frame (14 bits, in 4-byte units) and, 26 bits later, its size (13 bits, in
  // 4-byte units, less 6). The silent band data is shorter, so the start moves, and a
  // stale start leaves the receiver's DTS:X decoder misreading every prime frame. That
  // costs ~0.5 s of the real stream while it recovers. Both fields are checked
  // against the source before the start is rewritten.
  const unsigned int reservedBits = 16 * PopCount(extensions & 0xC00); // RSV1, RSV2
  const unsigned int dtsXOffsetPos = bits.Pos() + reservedBits + 3 + 7;
  const unsigned int dtsXSizePos = dtsXOffsetPos + 14 + 26;
  const bool hasDtsXFields = dtsXSizePos + 13 <= descriptorEnd;
  unsigned int dtsXOffset = 0, dtsXSize = 0;
  if (hasDtsXFields)
  {
    bits.Skip(dtsXOffsetPos - bits.Pos());
    dtsXOffset = bits.Read(14);
    bits.Read(26);
    dtsXSize = bits.Read(13);
  }

  std::vector<uint8_t> xll;
  DtsXData dtsX;
  if (!SilentXllFrame(data + headerSize, xllSize, oneToOne, xll, dtsX))
    return false;

  out.assign(data, data + headerSize);
  if (out.size() + xll.size() - 1 >= (1ull << sizeBits))
    return false;
  PutBits(out.data(), exssSizePos, sizeBits, headerSize + xll.size() - 1);
  PutBits(out.data(), assetSizePos, sizeBits, xll.size() - 1);
  PutBits(out.data(), xllSizePos, sizeBits, xll.size() - 1);
  if (xllSync)
  {
    PutBits(out.data(), xllDelayPos, xllDelayBits, 0);
    PutBits(out.data(), xllSyncOffsetPos, sizeBits, 0);
  }
  if (hasDtsXFields && !bits.Failed() && dtsX.size >= 24 && dtsX.size % 4 == 0 &&
      dtsX.sourceOffset % 4 == 0 && dtsXOffset == dtsX.sourceOffset / 4 &&
      dtsXSize == dtsX.size / 4 - 6)
    PutBits(out.data(), dtsXOffsetPos, 14, dtsX.offset / 4);
  PutCrc16(out.data() + 5, headerSize - 7);
  out.insert(out.end(), xll.begin(), xll.end());
  return true;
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

  // A DTS-HD packet is the core frame followed by an extension substream. A lossless
  // (DTS-HD MA), XXCH (DTS-HD HRA 6.1/7.1) or XBR (DTS-HD HRA 5.1) substream is rewritten
  // with silent data, keeping any DTS:X data, so the receiver sees the stream's own
  // format; other extensions are dropped and only the core is sent.
  const unsigned int coreSize =
      (((frame[5] & 0x03) << 12) | (frame[6] << 4) | (frame[7] >> 4)) + 1; // FSIZE
  const unsigned int coreBlocks = (((frame[4] & 0x01) << 6) | (frame[5] >> 2)) + 1; // NBLKS
  const bool coreSyncEverySubsubframe = (frame[10] >> 3) & 1; // ASPF
  const unsigned int amode = ((frame[7] & 0x0F) << 2) | (frame[8] >> 6);
  const unsigned int coreChannels = amode < 10 ? DTS_CHANNELS[amode] : 0;
  if (coreSize > size)
    return false;
  std::vector<uint8_t> exss;
  if (coreSize < size)
  {
    const uint8_t* ext = frame.data() + coreSize;
    if (dataIsLE || size - coreSize < 4 || ext[0] != 0x64 || ext[1] != 0x58 ||
        ext[2] != 0x20 || ext[3] != 0x25)
      return false;
    if (!SilentExtensionSubstream(ext, size - coreSize, coreChannels, coreBlocks,
                                  coreSyncEverySubsubframe, exss))
      exss.clear();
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
  out.insert(out.end(), exss.begin(), exss.end());
  return true;
}

namespace
{
// One 16-unit cycle of ffmpeg's TrueHD (mlpenc) encoding of 48 kHz 5.1 digital silence:
// a major sync unit, one unit that ends the restart block and 14 identical units.
// The restart header checksums and substream check bytes are recomputed below.
constexpr uint8_t THD_MAJOR_UNIT[] = {
    0xD0, 0x4C, 0xFF, 0xD8, 0xF8, 0x72, 0x6F, 0xBA, 0x00, 0x07, 0x80, 0x0F,
    0xB7, 0x52, 0x00, 0x00, 0x00, 0x00, 0x8C, 0x7F, 0x20, 0x3C, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xE4, 0xD1, 0x20, 0x17, 0x20, 0x3A,
    0xF1, 0xEA, 0x00, 0x00, 0x01, 0x10, 0x00, 0x00, 0x00, 0x01, 0x08, 0x40,
    0x00, 0x00, 0x00, 0x02, 0xE8, 0x82, 0x04, 0x80, 0x01, 0x03, 0x20, 0x00,
    0x40, 0x80, 0x00, 0x24, 0x40, 0x31, 0xD4, 0x74, 0x02, 0x00, 0x00, 0x06,
    0x3A, 0x8E, 0x80, 0x40, 0x00, 0x00, 0x80, 0x00, 0xE1, 0x8A, 0xF1, 0xEA,
    0x00, 0x00, 0x25, 0x50, 0x00, 0x00, 0x00, 0x01, 0x08, 0x40, 0x00, 0x00,
    0x00, 0x02, 0x10, 0x62, 0x0A, 0x38, 0x82, 0x04, 0x80, 0x01, 0x03, 0x20,
    0x00, 0x40, 0xC8, 0x00, 0x10, 0x32, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00,
    0x02, 0x44, 0x03, 0x1D, 0x47, 0x40, 0x20, 0x00, 0x00, 0x63, 0xA8, 0xE8,
    0x04, 0x00, 0x00, 0x0C, 0x75, 0x1D, 0x00, 0x80, 0x00, 0x01, 0x8E, 0xA3,
    0xA0, 0x10, 0x00, 0x00, 0x20, 0x00, 0x4E, 0x63,
};
constexpr uint8_t THD_SECOND_UNIT[] = {
    0xF0, 0x0D, 0x00, 0x00, 0x60, 0x04, 0x60, 0x09, 0x91, 0x40, 0x80, 0x10,
    0x02, 0x00, 0xEA, 0xDA, 0x91, 0x40, 0x80, 0x10, 0x02, 0x00, 0x40, 0x08,
    0xA2, 0x54,
};
constexpr uint8_t THD_UNIT[] = {
    0xB0, 0x08, 0x00, 0x28, 0x60, 0x02, 0x60, 0x04, 0x40, 0x00, 0xE9, 0x1D,
    0x40, 0x00, 0xE9, 0x1D,
};

uint8_t ThdCrc8(uint8_t poly, uint8_t crc, const uint8_t* data, size_t size)
{
  for (size_t i = 0; i < size; ++i)
  {
    crc ^= data[i];
    for (int b = 0; b < 8; ++b)
      crc = static_cast<uint8_t>(crc & 0x80 ? (crc << 1) ^ poly : crc << 1);
  }
  return crc;
}

unsigned int ThdGetBits(const uint8_t* buf, size_t pos, unsigned int bits)
{
  unsigned int v = 0;
  for (; bits > 0; --bits, ++pos)
    v = (v << 1) | ((buf[pos >> 3] >> (7 - (pos & 7))) & 1);
  return v;
}

void ThdPutBits(uint8_t* buf, size_t pos, unsigned int bits, unsigned int value)
{
  for (; bits > 0; --bits, ++pos)
  {
    const uint8_t mask = static_cast<uint8_t>(0x80 >> (pos & 7));
    buf[pos >> 3] = static_cast<uint8_t>(((value >> (bits - 1)) & 1) ? buf[pos >> 3] | mask
                                                                     : buf[pos >> 3] & ~mask);
  }
}

// Restart header checksum, as ffmpeg's ff_mlp_restart_checksum and Dolby encoders compute
// it: CRC-8 0x1D over the header bits after the substream's two leading flag bits,
// including the top of the sync word in the first byte. Dolby decoders that find a wrong
// checksum lock to the stream but keep the output muted.
uint8_t TrueHDRestartChecksum(const uint8_t* sub, unsigned int headerBits)
{
  const unsigned int bytes = (headerBits + 2) / 8;
  unsigned int crc = ThdCrc8(0x1D, sub[0] & 0xC0, sub, bytes - 1) ^ sub[bytes - 1];
  for (unsigned int i = 0; i < ((headerBits + 2) & 7); ++i)
  {
    crc <<= 1;
    if (crc & 0x100)
      crc ^= 0x11D;
    crc ^= (sub[bytes] >> (7 - i)) & 1;
  }
  return static_cast<uint8_t>(crc);
}
} // unnamed namespace

void AEStartupPrime::AppendTrueHDSilenceUnit(std::vector<uint8_t>& out,
                                             size_t index,
                                             uint16_t timing)
{
  const size_t k = index % 16;
  const uint8_t* tmpl = k == 0 ? THD_MAJOR_UNIT : k == 1 ? THD_SECOND_UNIT : THD_UNIT;
  const size_t len = k == 0   ? sizeof(THD_MAJOR_UNIT)
                     : k == 1 ? sizeof(THD_SECOND_UNIT)
                              : sizeof(THD_UNIT);
  const size_t at = out.size();
  out.insert(out.end(), tmpl, tmpl + len);
  uint8_t* u = &out[at];
  u[2] = static_cast<uint8_t>(timing >> 8);
  u[3] = static_cast<uint8_t>(timing & 0xff);
  // Access unit header, a major sync on restart units, then two substream headers.
  const size_t headers = 4 + (k == 0 ? 28 : 0);
  uint16_t nibble = static_cast<uint16_t>(timing ^ (len / 2));
  size_t start = headers + 4;
  for (int s = 0; s < 2; ++s)
  {
    const uint16_t header = static_cast<uint16_t>(u[headers + 2 * s] << 8 | u[headers + 2 * s + 1]);
    nibble ^= header;
    const size_t end = headers + 4 + (header & 0xfff) * 2;
    uint8_t* sub = u + start;
    if (k == 0)
    {
      // output_timing must follow input_timing: a decoder that sees the two timelines
      // disagree restarts when the content's own restart header arrives.
      ThdPutBits(sub, 16, 16, static_cast<uint16_t>(timing + 40));
      const unsigned int headerBits = 113 + 6 * (ThdGetBits(sub, 40, 4) + 1);
      ThdPutBits(sub, 2 + headerBits, 8, TrueHDRestartChecksum(sub, headerBits));
    }
    const size_t body = end - start - 2;
    uint8_t parity = 0;
    for (size_t i = 0; i < body; ++i)
      parity ^= sub[i];
    sub[body] = parity ^ 0xA9;
    sub[body + 1] = ThdCrc8(0x63, 0x3C, sub, body - 1) ^ sub[body - 1];
    start = end;
  }
  nibble ^= nibble >> 8;
  nibble ^= nibble >> 4;
  u[0] = static_cast<uint8_t>((((nibble & 0xf) ^ 0xf) << 4) | (u[0] & 0x0f));
}

std::vector<uint8_t> AEStartupPrime::MakeTrueHDSilence(size_t units, uint16_t firstTiming)
{
  std::vector<uint8_t> out;
  out.reserve(units * sizeof(THD_UNIT) + (units / 16 + 1) * sizeof(THD_MAJOR_UNIT));
  for (size_t k = 0; k < units; ++k)
    AppendTrueHDSilenceUnit(out, k, static_cast<uint16_t>(firstTiming + 40 * k));
  return out;
}

namespace
{
// Restart header fields, in bits from the restart sync word.
constexpr unsigned int THD_RH_OUTPUT_TIMING = 14;
constexpr unsigned int THD_RH_MIN_CHAN = 30;
constexpr unsigned int THD_RH_MAX_CHAN = 34;
constexpr unsigned int THD_RH_MAX_MATRIX_CHAN = 38;
constexpr unsigned int THD_RH_LOSSLESS_CHECK = 89;
//! hires_output_timing, 2 reserved bits, heavy_drc_present (or reserved) and 12 bits
constexpr unsigned int THD_RH_TIMING_DRC = 97;

class CThdBitWriter
{
public:
  explicit CThdBitWriter(std::vector<uint8_t>& buf) : m_buf(buf) {}
  void Put(unsigned int bits, unsigned int value)
  {
    m_buf.resize((m_pos + bits + 7) / 8, 0);
    ThdPutBits(m_buf.data(), m_pos, bits, value);
    m_pos += bits;
  }
  void Align16()
  {
    m_pos = (m_pos + 15) / 16 * 16;
    m_buf.resize(m_pos / 8, 0);
  }
  size_t Pos() const { return m_pos; }

private:
  std::vector<uint8_t>& m_buf;
  size_t m_pos{0};
};

// One substream's segment of a silent unit. A restart sets every parameter the following
// units keep: 40-sample blocks, no filters, no output shift or quantiser step, zero
// Huffman LSBs (no residual bits) and no noise, so the blocks carry no sample data.
std::vector<uint8_t> TrueHDSilenceSegment(const AEStartupPrime::TrueHDLayout::Substream& ss,
                                          bool restart,
                                          uint16_t outputTiming)
{
  std::vector<uint8_t> seg;
  CThdBitWriter w(seg);
  w.Put(1, restart ? 1 : 0); // block_header_exists
  if (restart)
  {
    w.Put(1, 1); // restart_header_exists
    for (unsigned int i = 0; i < ss.restartBits; ++i)
      w.Put(1, ThdGetBits(ss.restart.data(), i, 1));
    w.Put(8, 0); // restart header CRC, set below
    w.Put(1, 0); // new_guards: keep the default, every parameter may change
    w.Put(1, 1); // new_block_size
    w.Put(9, 40);
    w.Put(1, 1); // new_matrixing
    if (ss.sync == 0x31EC)
    {
      // The Atmos substream signals at least one primitive matrix: give it no coefficients.
      w.Put(1, 1); // new_matrix
      w.Put(1, 1); // new_matrix_config
      w.Put(4, 0); // one primitive matrix
      w.Put(4, 0); // matrix_ch
      w.Put(4, 0); // frac_bits
      w.Put(3, 1); // cf_shift_code 0
      w.Put(2, 0); // lsb_bypass_bit_count
      w.Put(4, 0); // dither_scale: no noise
      w.Put(ss.maxMatrixChan + 1, 0); // cf_mask: all coefficients zero
      w.Put(1, 0); // interpolation_used
    }
    else
      w.Put(4, 0); // no primitive matrices
    w.Put(1, 0); // new_output_shift
    w.Put(1, 0); // new_quantiser_step_size
    for (unsigned int ch = ss.minChan; ch <= ss.maxChan; ++ch)
    {
      w.Put(1, 1); // params_for_this_chan
      w.Put(3, 0); // no new FIR, IIR or Huffman offset
      w.Put(2, 0); // huff_type
      w.Put(5, 0); // huff_lsbs
    }
  }
  w.Put(1, 1); // last_block_in_segment
  w.Align16();
  if (restart)
  {
    uint8_t* rh = seg.data();
    ThdPutBits(rh, 2 + THD_RH_OUTPUT_TIMING, 16, outputTiming);
    // The check covers the decoded samples since the previous restart: zero for silence.
    ThdPutBits(rh, 2 + THD_RH_LOSSLESS_CHECK, 8, 0);
    // hires_output_timing set on every restart serialises no timing field; no heavy DRC.
    ThdPutBits(rh, 2 + THD_RH_TIMING_DRC, 16, 0x8000);
    ThdPutBits(rh, 2 + ss.restartBits, 8, TrueHDRestartChecksum(rh, ss.restartBits));
  }
  uint8_t parity = 0;
  for (uint8_t b : seg)
    parity ^= b;
  const size_t body = seg.size();
  seg.push_back(parity ^ 0xA9);
  seg.push_back(ThdCrc8(0x63, 0x3C, seg.data(), body - 1) ^ seg[body - 1]);
  return seg;
}
} // unnamed namespace

bool AEStartupPrime::ParseTrueHDLayout(const uint8_t* unit, size_t size, TrueHDLayout& layout)
{
  if (!unit || size < 4 + 28)
    return false;
  const size_t len = static_cast<size_t>((unit[0] << 8 | unit[1]) & 0xfff) * 2;
  const uint8_t* major = unit + 4;
  if (len > size || len < 4 + 28 || major[0] != 0xF8 || major[1] != 0x72 || major[2] != 0x6F ||
      major[3] != 0xBA)
    return false;
  size_t majorSize = 28;
  if (major[25] & 1)
    majorSize += 2 + (major[26] >> 4) * 2;
  const size_t substreams = major[16] >> 4;
  const size_t dir = 4 + majorSize;
  if (substreams == 0 || substreams > 4 || dir + 2 * substreams > len)
    return false;
  TrueHDLayout l;
  l.majorSync.assign(major, major + majorSize);
  const uint16_t inputTiming = static_cast<uint16_t>(unit[2] << 8 | unit[3]);
  const size_t data = dir + 2 * substreams;
  size_t start = data;
  for (size_t s = 0; s < substreams; ++s)
  {
    const unsigned int word = unit[dir + 2 * s] << 8 | unit[dir + 2 * s + 1];
    // No extra substream word, a restart in this unit, check data present.
    if ((word & 0xE000) != 0x2000)
      return false;
    const size_t end = data + (word & 0xfff) * 2;
    // A restart header is longer than the fields read before its full size check.
    if (end > len || end < start + 8)
      return false;
    const uint8_t* sub = unit + start;
    TrueHDLayout::Substream ss;
    ss.sync = ThdGetBits(sub, 2, 14);
    ss.minChan = ThdGetBits(sub, 2 + THD_RH_MIN_CHAN, 4);
    ss.maxChan = ThdGetBits(sub, 2 + THD_RH_MAX_CHAN, 4);
    ss.maxMatrixChan = ThdGetBits(sub, 2 + THD_RH_MAX_MATRIX_CHAN, 4);
    ss.restartBits = 113 + 6 * (ss.maxMatrixChan + 1);
    if (ThdGetBits(sub, 0, 2) != 3 || ss.sync < 0x31EA || ss.sync > 0x31EC ||
        ss.minChan > ss.maxChan || ss.maxChan > ss.maxMatrixChan ||
        (2 + ss.restartBits + 8) > (end - start - 2) * 8 ||
        TrueHDRestartChecksum(sub, ss.restartBits) != ThdGetBits(sub, 2 + ss.restartBits, 8))
      return false;
    ss.restart.assign((ss.restartBits + 7) / 8, 0);
    for (unsigned int i = 0; i < ss.restartBits; ++i)
      ThdPutBits(ss.restart.data(), i, 1, ThdGetBits(sub, 2 + i, 1));
    if (s == 0)
      l.latency =
          static_cast<uint16_t>(ThdGetBits(sub, 2 + THD_RH_OUTPUT_TIMING, 16) - inputTiming);
    l.substreams.push_back(std::move(ss));
    start = end;
  }
  layout = std::move(l);
  return true;
}

void AEStartupPrime::AppendTrueHDSilenceUnit(std::vector<uint8_t>& out,
                                             const TrueHDLayout& layout,
                                             size_t index,
                                             uint16_t timing)
{
  const bool restart = index % 16 == 0;
  const uint16_t outputTiming = static_cast<uint16_t>(timing + layout.latency);
  std::vector<std::vector<uint8_t>> segs;
  size_t bytes = 4 + (restart ? layout.majorSync.size() : 0) + 2 * layout.substreams.size();
  for (const auto& ss : layout.substreams)
  {
    segs.push_back(TrueHDSilenceSegment(ss, restart, outputTiming));
    bytes += segs.back().size();
  }
  const uint16_t words = static_cast<uint16_t>(bytes / 2);
  uint16_t nibble = static_cast<uint16_t>(timing ^ words);
  out.push_back(static_cast<uint8_t>(words >> 8));
  out.push_back(static_cast<uint8_t>(words & 0xff));
  const size_t at = out.size() - 2;
  out.push_back(static_cast<uint8_t>(timing >> 8));
  out.push_back(static_cast<uint8_t>(timing & 0xff));
  if (restart)
    out.insert(out.end(), layout.majorSync.begin(), layout.majorSync.end());
  size_t end = 0;
  for (const auto& seg : segs)
  {
    end += seg.size() / 2;
    // Units after a restart say so; every segment carries parity and a check byte.
    const uint16_t word = static_cast<uint16_t>((restart ? 0 : 0x4000) | 0x2000 | end);
    nibble ^= word;
    out.push_back(static_cast<uint8_t>(word >> 8));
    out.push_back(static_cast<uint8_t>(word & 0xff));
  }
  for (const auto& seg : segs)
    out.insert(out.end(), seg.begin(), seg.end());
  nibble ^= nibble >> 8;
  nibble ^= nibble >> 4;
  out[at] = static_cast<uint8_t>((((nibble & 0xf) ^ 0xf) << 4) | (out[at] & 0x0f));
}
