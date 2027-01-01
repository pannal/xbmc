/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 *  For DTS:X IMAX development sources and notices, see
 *  AEBitstreamSilence-dca-NOTICE.txt.
 */

#include "AEBitstreamSilence.h"

#include "AEStreamInfo.h"
#include "utils/log.h"

#include <algorithm>

namespace
{
// AC-3 CRC polynomial x^16 + x^15 + x^2 + 1 and the inverse of x modulo it
constexpr uint32_t CRC16_POLY = 0x18005;
constexpr uint32_t CRC16_INVERSE_X = 0xC002;

constexpr unsigned int AC3_BLOCKS = 6;
// The last 18 bits of a frame are auxdatae, crcrsv and crc2
constexpr unsigned int AC3_TRAILER_BITS = 18;
constexpr unsigned int AC3_SKIPL_BITS = 9;
constexpr unsigned int AC3_MAX_SKIP_BYTES = 511;
constexpr unsigned int AC3_EXP_REUSE = 0;
constexpr unsigned int AC3_EXP_D45 = 3;
constexpr unsigned int AC3_FBW_CHANNELS[8] = {2, 1, 2, 3, 3, 4, 4, 5};
constexpr unsigned int AC3_BITRATES[19] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                           192, 224, 256, 320, 384, 448, 512, 576, 640};
// Exponent deltas that ramp from the largest absolute exponent of 15 to 24
constexpr unsigned int AC3_FBW_EXPONENT_GROUPS[6] = {124, 117, 62, 62, 62, 62};
constexpr unsigned int AC3_LFE_EXPONENT_GROUPS[2] = {124, 117};

constexpr unsigned int DTS_CHANNELS[10] = {1, 2, 2, 2, 2, 3, 3, 4, 4, 5};
constexpr unsigned int DTS_QUANT_INDEX_BITS[10] = {1, 2, 2, 2, 2, 3, 3, 3, 3, 3};

uint16_t Crc16(const uint8_t* data, unsigned int size)
{
  uint32_t crc = 0;
  for (unsigned int i = 0; i < size; ++i)
  {
    crc ^= static_cast<uint32_t>(data[i]) << 8;
    for (int bit = 0; bit < 8; ++bit)
    {
      crc <<= 1;
      if (crc & 0x10000)
        crc ^= CRC16_POLY;
    }
  }
  return static_cast<uint16_t>(crc);
}

uint32_t MulPoly(uint32_t a, uint32_t b)
{
  uint32_t c = 0;
  while (a)
  {
    if (a & 1)
      c ^= b;
    a >>= 1;
    b <<= 1;
    if (b & 0x10000)
      b ^= CRC16_POLY;
  }
  return c;
}

uint32_t PowPoly(uint32_t a, unsigned int n)
{
  uint32_t result = 1;
  while (n)
  {
    if (n & 1)
      result = MulPoly(result, a);
    a = MulPoly(a, a);
    n >>= 1;
  }
  return result;
}

// Copies header fields from the source frame and writes new fields into a
// zeroed frame of the same size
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

  void CopyLong(unsigned int bits)
  {
    for (; bits > 16; bits -= 16)
      Copy(16);
    Copy(bits);
  }

  bool CopyFlag() { return Copy(1) != 0; }

  void CopyOptional(unsigned int bits)
  {
    if (CopyFlag())
      CopyLong(bits);
  }

  unsigned int WritePos() const { return m_writePos; }
  bool Failed() const { return m_failed; }

private:
  const uint8_t* m_src;
  uint8_t* m_dst;
  unsigned int m_bits;
  unsigned int m_readPos = 0;
  unsigned int m_writePos = 0;
  bool m_failed = false;
};

void WriteAC3Exponents(CBitCopier& bits, unsigned int fbw, bool lfe)
{
  bits.Zeros(6 * fbw); // chbwcod
  for (unsigned int ch = 0; ch < fbw; ++ch)
  {
    bits.Write(4, 15);
    for (const unsigned int group : AC3_FBW_EXPONENT_GROUPS)
      bits.Write(7, group);
    bits.Zeros(2); // gainrng
  }
  if (lfe)
  {
    bits.Write(4, 15);
    for (const unsigned int group : AC3_LFE_EXPONENT_GROUPS)
      bits.Write(7, group);
  }
}

void WriteAC3BitAllocation(CBitCopier& bits)
{
  bits.Write(1, 1); // baie
  bits.Write(2, 2); // sdcycod
  bits.Write(2, 1); // fdcycod
  bits.Write(2, 1); // sgaincod
  bits.Write(2, 3); // dbpbcod
  bits.Write(3, 4); // floorcod
}

void WriteSkip(CBitCopier& bits, unsigned int bytes)
{
  bits.Write(1, bytes > 0 ? 1 : 0); // skiple
  if (bytes > 0)
  {
    bits.Write(AC3_SKIPL_BITS, bytes); // skipl
    bits.Zeros(8 * bytes); // skipfld
  }
}

// Some receivers mute AC-3 frames whose audio blocks leave most of the frame
// unused. Encoders fill frames with mantissas, so silent frames fill the space
// with skip fields instead, spread evenly over the blocks. A skip field costs
// skipl plus at least one byte, so the later blocks get them when there is not
// room for six.
void SpreadSkipBytes(unsigned int unusedBits, unsigned int (&skip)[AC3_BLOCKS])
{
  const unsigned int fields = std::min(AC3_BLOCKS, unusedBits / (AC3_SKIPL_BITS + 8));
  if (fields == 0)
    return;

  const unsigned int bytes =
      std::min((unusedBits - fields * AC3_SKIPL_BITS) / 8, fields * AC3_MAX_SKIP_BYTES);
  for (unsigned int i = 0; i < fields; ++i)
    skip[AC3_BLOCKS - 1 - i] = bytes / fields + (i < bytes % fields ? 1 : 0);
}

void WriteCrc2(uint8_t* frame, unsigned int start, unsigned int size)
{
  uint16_t crc = Crc16(frame + start, size - start - 2);
  if (crc == 0x0B77)
  {
    // keep crc2 from looking like a sync word
    frame[size - 3] ^= 1;
    crc = Crc16(frame + start, size - start - 2);
  }
  frame[size - 2] = static_cast<uint8_t>(crc >> 8);
  frame[size - 1] = static_cast<uint8_t>(crc & 0xFF);
}

unsigned int AC3FrameSize(unsigned int fscod, unsigned int frmsizecod)
{
  if (fscod == 3 || frmsizecod > 37)
    return 0;

  const unsigned int bitrate = AC3_BITRATES[frmsizecod >> 1];
  switch (fscod)
  {
    case 0:
      return bitrate * 4;
    case 1:
      return (bitrate * 320 / 147 + (frmsizecod & 1)) * 2;
    default:
      return bitrate * 6;
  }
}

// Silence is coded with minimum exponents and SNR offsets of zero, which leave
// every mantissa without bits, and with dithering turned off. block1End and end
// receive the bit positions after blocks 1 and 5.
bool WriteAC3Frame(const uint8_t* src,
                   uint8_t* dst,
                   unsigned int size,
                   const unsigned int (&skip)[AC3_BLOCKS],
                   unsigned int& block1End,
                   unsigned int& end)
{
  CBitCopier bits(src, dst, size);

  bits.Copy(16); // syncword
  bits.Read(16); // crc1
  bits.Zeros(16);
  bits.Copy(2); // fscod
  bits.Copy(6); // frmsizecod
  bits.Copy(5); // bsid
  bits.Copy(3); // bsmod
  const unsigned int acmod = bits.Copy(3);
  if ((acmod & 1) && acmod != 1)
    bits.Copy(2); // cmixlev
  if (acmod & 4)
    bits.Copy(2); // surmixlev
  if (acmod == 2)
    bits.Copy(2); // dsurmod
  const bool lfe = bits.CopyFlag();
  const unsigned int programs = acmod == 0 ? 2 : 1;
  for (unsigned int i = 0; i < programs; ++i)
  {
    bits.Copy(5); // dialnorm
    bits.CopyOptional(8); // compr
    bits.CopyOptional(8); // langcod
    bits.CopyOptional(7); // mixlevel, roomtyp
  }
  bits.Copy(2); // copyrightb, origbs
  bits.CopyOptional(14); // timecod1 or xbsi1
  bits.CopyOptional(14); // timecod2 or xbsi2
  if (bits.CopyFlag()) // addbsie
    bits.CopyLong((bits.Copy(6) + 1) * 8);

  const unsigned int fbw = AC3_FBW_CHANNELS[acmod];
  for (unsigned int blk = 0; blk < AC3_BLOCKS; ++blk)
  {
    const bool first = blk == 0;
    bits.Zeros(fbw); // blksw
    bits.Zeros(fbw); // dithflag
    bits.Zeros(programs); // dynrnge
    if (first)
      bits.Write(2, 2); // cplstre, no coupling
    else
      bits.Zeros(1); // cplstre
    if (acmod == 2)
    {
      if (first)
      {
        bits.Write(1, 1); // rematstr
        bits.Zeros(4); // rematflg
      }
      else
        bits.Zeros(1); // rematstr
    }
    for (unsigned int ch = 0; ch < fbw; ++ch)
      bits.Write(2, first ? AC3_EXP_D45 : AC3_EXP_REUSE); // chexpstr
    if (lfe)
      bits.Write(1, first ? 1 : 0); // lfeexpstr
    if (first)
    {
      WriteAC3Exponents(bits, fbw, lfe);
      WriteAC3BitAllocation(bits);
      bits.Write(1, 1); // snroffste
      bits.Zeros(6); // csnroffst
      for (unsigned int ch = 0; ch < fbw + (lfe ? 1 : 0); ++ch)
      {
        bits.Zeros(4); // fsnroffst
        bits.Write(3, 4); // fgaincod
      }
    }
    else
    {
      bits.Zeros(1); // baie
      bits.Zeros(1); // snroffste
    }
    bits.Zeros(1); // deltbaie
    WriteSkip(bits, skip[blk]);
    if (blk == 1)
      block1End = bits.WritePos();
  }

  end = bits.WritePos();
  return !bits.Failed();
}

bool GenerateAC3Frame(const uint8_t* src, uint8_t* dst, unsigned int size)
{
  const unsigned int size58 = ((size >> 2) + (size >> 4)) << 1;
  const unsigned int limit = size * 8 - AC3_TRAILER_BITS;
  unsigned int skip[AC3_BLOCKS] = {};
  unsigned int block1End = 0;
  unsigned int end = 0;

  // blocks 0 and 1 must fit in the part of the frame that crc1 protects
  if (!WriteAC3Frame(src, dst, size, skip, block1End, end) || block1End > size58 * 8 ||
      end > limit)
    return false;

  // Skip bytes that would take block 0 or 1 out of that part move to blocks 2
  // to 5, which already have skip fields whenever block 0 or 1 has one, so the
  // moved bytes still fit in the frame
  SpreadSkipBytes(limit - end, skip);
  const unsigned int early = (size58 * 8 - block1End) / 2;
  const unsigned int earlyBytes = early > AC3_SKIPL_BITS ? (early - AC3_SKIPL_BITS) / 8 : 0;
  unsigned int spare = 0;
  for (unsigned int blk = 0; blk < 2; ++blk)
  {
    if (skip[blk] > earlyBytes)
    {
      spare += skip[blk] - earlyBytes;
      skip[blk] = earlyBytes;
    }
  }
  for (unsigned int blk = 2; blk < AC3_BLOCKS; ++blk)
  {
    const unsigned int moved = std::min(spare, AC3_MAX_SKIP_BYTES - skip[blk]);
    skip[blk] += moved;
    spare -= moved;
  }

  std::fill(dst, dst + size, 0);
  if (!WriteAC3Frame(src, dst, size, skip, block1End, end) || block1End > size58 * 8 ||
      end > limit)
    return false;

  const uint32_t crc1 =
      MulPoly(Crc16(dst + 4, size58 - 4), PowPoly(CRC16_INVERSE_X, 8 * size58 - 16));
  dst[2] = static_cast<uint8_t>(crc1 >> 8);
  dst[3] = static_cast<uint8_t>(crc1 & 0xFF);
  WriteCrc2(dst, size58, size);

  return Crc16(dst + 2, size58 - 2) == 0 && Crc16(dst + size58, size - size58) == 0;
}

// end receives the bit position after the last block
bool WriteEAC3Frame(const uint8_t* src,
                    uint8_t* dst,
                    unsigned int size,
                    const unsigned int (&skip)[AC3_BLOCKS],
                    unsigned int& end)
{
  CBitCopier bits(src, dst, size);

  bits.Copy(16); // syncword
  const unsigned int strmtyp = bits.Copy(2);
  bits.Copy(3); // substreamid
  const unsigned int frmsiz = bits.Copy(11);
  const unsigned int fscod = bits.Copy(2);
  const unsigned int numblkscod = bits.Copy(2);
  const unsigned int acmod = bits.Copy(3);
  const bool lfe = bits.CopyFlag();
  const unsigned int bsid = bits.Copy(5);
  if (strmtyp > 1 || (frmsiz + 1) * 2 != size || fscod == 3 || numblkscod != 3 || bsid != 16)
    return false;

  const bool independent = strmtyp == 0;
  const unsigned int programs = acmod == 0 ? 2 : 1;
  for (unsigned int i = 0; i < programs; ++i)
  {
    bits.Copy(5); // dialnorm
    bits.CopyOptional(8); // compr
  }
  if (!independent)
    bits.CopyOptional(16); // chanmap
  if (bits.CopyFlag()) // mixmdate
  {
    if (acmod > 2)
    {
      bits.Copy(2); // dmixmod
      if (acmod & 1)
        bits.Copy(6); // ltrtcmixlev, lorocmixlev
      if (acmod & 4)
        bits.Copy(6); // ltrtsurmixlev, lorosurmixlev
    }
    if (lfe)
      bits.CopyOptional(5); // lfemixlevcod
    if (independent)
    {
      for (unsigned int i = 0; i < programs; ++i)
        bits.CopyOptional(6); // pgmscl
      bits.CopyOptional(6); // extpgmscl
      switch (bits.Copy(2)) // mixdef
      {
        case 1:
          bits.Copy(5);
          break;
        case 2:
          bits.Copy(12);
          break;
        case 3:
          bits.CopyLong((bits.Copy(5) + 2) * 8);
          break;
        default:
          break;
      }
      if (acmod < 2)
      {
        for (unsigned int i = 0; i < programs; ++i)
          bits.CopyOptional(14); // paninfo
      }
      if (bits.CopyFlag()) // frmmixcfginfoe
      {
        for (unsigned int blk = 0; blk < AC3_BLOCKS; ++blk)
          bits.CopyOptional(5); // blkmixcfginfo
      }
    }
  }
  if (bits.CopyFlag()) // infomdate
  {
    bits.Copy(5); // bsmod, copyrightb, origbs
    if (acmod == 2)
      bits.Copy(4); // dsurmod, dheadphonmod
    if (acmod >= 6)
      bits.Copy(2); // dsurexmod
    for (unsigned int i = 0; i < programs; ++i)
      bits.CopyOptional(8); // mixlevel, roomtyp, adconvtyp
    bits.Copy(1); // sourcefscod
  }
  if (bits.CopyFlag()) // addbsie
    bits.CopyLong((bits.Copy(6) + 1) * 8);

  const unsigned int fbw = AC3_FBW_CHANNELS[acmod];
  bits.Write(1, 1); // expstre
  bits.Zeros(1); // ahte
  bits.Zeros(2); // snroffststr
  bits.Zeros(1); // transproce
  bits.Zeros(1); // blkswe
  bits.Write(1, 1); // dithflage
  bits.Write(1, 1); // bamode
  bits.Zeros(2); // frmfgaincode, dbaflde
  bits.Write(1, 1); // skipflde
  bits.Zeros(1); // spxattene
  if (acmod > 1)
    bits.Zeros(AC3_BLOCKS); // cplinu, then cplstre for each later block
  for (unsigned int blk = 0; blk < AC3_BLOCKS; ++blk)
  {
    for (unsigned int ch = 0; ch < fbw; ++ch)
      bits.Write(2, blk == 0 ? AC3_EXP_D45 : AC3_EXP_REUSE); // chexpstr
  }
  if (lfe)
    bits.Write(AC3_BLOCKS, 1 << (AC3_BLOCKS - 1)); // lfeexpstr
  if (independent)
    bits.Zeros(5 * fbw); // convexpstr
  bits.Zeros(6); // frmcsnroffst
  bits.Zeros(4); // frmfsnroffst
  bits.Zeros(1); // blkstrtinfoe

  for (unsigned int blk = 0; blk < AC3_BLOCKS; ++blk)
  {
    const bool first = blk == 0;
    bits.Zeros(fbw); // dithflag
    bits.Zeros(programs); // dynrnge
    bits.Zeros(1); // spxinu, then spxstre
    if (acmod == 2)
      bits.Zeros(first ? 4 : 1); // rematflg, then rematstr
    if (first)
    {
      WriteAC3Exponents(bits, fbw, lfe);
      WriteAC3BitAllocation(bits);
    }
    else
      bits.Zeros(1); // baie
    if (independent)
      bits.Zeros(1); // convsnroffste
    WriteSkip(bits, skip[blk]);
  }

  end = bits.WritePos();
  return !bits.Failed();
}

bool GenerateEAC3Frame(const uint8_t* src, uint8_t* dst, unsigned int size)
{
  const unsigned int limit = size * 8 - AC3_TRAILER_BITS;
  unsigned int skip[AC3_BLOCKS] = {};
  unsigned int end = 0;
  if (!WriteEAC3Frame(src, dst, size, skip, end) || end > limit)
    return false;

  SpreadSkipBytes(limit - end, skip);
  std::fill(dst, dst + size, 0);
  if (!WriteEAC3Frame(src, dst, size, skip, end) || end > limit)
    return false;

  WriteCrc2(dst, 2, size);
  return Crc16(dst + 2, size - 2) == 0;
}

bool GenerateDolby(const CAEStreamInfo& info,
                   const uint8_t* data,
                   unsigned int size,
                   std::vector<uint8_t>& out)
{
  // E-AC-3 packets shorter than six blocks are collected into one burst, which
  // a silent packet must not join
  if (info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 && info.m_repeat != 1)
    return false;

  unsigned int offset = 0;
  while (offset < size)
  {
    const uint8_t* frame = data + offset;
    const unsigned int left = size - offset;
    if (left < 6 || frame[0] != 0x0B || frame[1] != 0x77)
      return false;

    const unsigned int bsid = frame[5] >> 3;
    unsigned int frameSize = 0;
    bool generated = false;
    if (bsid <= 8)
    {
      frameSize = AC3FrameSize(frame[4] >> 6, frame[4] & 0x3F);
      generated = frameSize > 0 && frameSize <= left &&
                  GenerateAC3Frame(frame, out.data() + offset, frameSize);
    }
    else if (bsid == 16)
    {
      frameSize = ((((frame[2] & 0x07) << 8) | frame[3]) + 1) * 2;
      generated = frameSize <= left && GenerateEAC3Frame(frame, out.data() + offset, frameSize);
    }

    if (!generated)
      return false;
    offset += frameSize;
  }
  return true;
}

// Silence is coded as two subbands per channel with no bits allocated, so no
// subband samples follow
bool GenerateDTSFrame(const uint8_t* src, uint8_t* dst, unsigned int size)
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
  const unsigned int extensionId = bits.Copy(3); // EXT_AUDIO_ID
  const bool xch = bits.CopyFlag(); // EXT_AUDIO
  if (xch && (extensionId != 0 || amode != 9))
    return false;
  const bool syncEverySubsubframe = bits.CopyFlag(); // ASPF
  const unsigned int lfe = bits.Copy(2); // LFF
  if (lfe == 3 || (xch && lfe != 2))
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

  if (bits.Failed())
    return false;
  if (xch)
  {
    // XCH starts on a four-byte boundary, and its declared size reaches the core's end.
    unsigned int offset = 0;
    unsigned int xchSize = 0;
    for (unsigned int p = (size - 8) & ~3u; p >= 4; p -= 4)
    {
      if (src[p] != 0x5A || src[p + 1] != 0x5A || src[p + 2] != 0x5A || src[p + 3] != 0x5A)
        continue;
      const uint32_t word = (uint32_t(src[p + 4]) << 24) | (uint32_t(src[p + 5]) << 16) |
                            (uint32_t(src[p + 6]) << 8) | src[p + 7];
      const unsigned int declared = (word >> 22) + 1;
      const unsigned int distance = size - p;
      if (declared >= 96 && (declared == distance || declared == distance + 1) &&
          ((word >> 15) & 0x7F) == 0x08)
      {
        offset = p;
        xchSize = declared;
        break;
      }
    }
    if (!offset || bits.WritePos() > offset * 8)
      return false;
    bits.Zeros(offset * 8 - bits.WritePos());
    bits.Write(32, 0x5A5A5A5A);
    bits.Write(10, xchSize - 1);
    bits.Write(7, 0x08);
    bits.Write(5, 0); // SUBS
    bits.Write(5, 1); // VQSUB
    bits.Zeros(3 + 2 + 3); // JOINX, THUFF, SHUFF
    bits.Write(3, 5); // BHUFF
    for (const unsigned int width : DTS_QUANT_INDEX_BITS)
      bits.Write(width, (1u << width) - 1);
    unsigned int remaining = blocks / 8;
    while (remaining)
    {
      const unsigned int count = std::min(remaining, 4u);
      remaining -= count;
      bits.Zeros(2 + 8); // PMODE, ABITS
      for (unsigned int ssf = 0; ssf < count; ++ssf)
        if (syncEverySubsubframe || ssf == count - 1)
          bits.Write(16, 0xFFFF);
    }
  }
  return !bits.Failed();
}

bool GenerateDTS(const CAEStreamInfo& info,
                 const uint8_t* data,
                 unsigned int size,
                 std::vector<uint8_t>& out)
{
  if (size < 4)
    return false;
  if (!info.m_dataIsLE)
    return GenerateDTSFrame(data, out.data(), size);
  if (size & 1)
    return false;

  std::vector<uint8_t> frame(size);
  std::vector<uint8_t> silence(size, 0);
  for (unsigned int i = 0; i < size; i += 2)
  {
    frame[i] = data[i + 1];
    frame[i + 1] = data[i];
  }
  if (!GenerateDTSFrame(frame.data(), silence.data(), size))
    return false;
  for (unsigned int i = 0; i < size; i += 2)
  {
    out[i] = silence[i + 1];
    out[i + 1] = silence[i];
  }
  return true;
}

// DTS-HD extension substream silence

// CRC16-CCITT as used by the DTS-HD headers; a block followed by its CRC sums to zero
uint16_t DtsHDCrc16(const uint8_t* data, size_t size)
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

void PutDtsHDCrc16(uint8_t* data, size_t size)
{
  const uint16_t crc = DtsHDCrc16(data, size);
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

// Speakers in a DTS-HD speaker mask, where some bits are pairs (ff_dca_count_chs_for_mask)
unsigned int DtsHDSpeakerCount(uint32_t mask)
{
  return PopCount(mask) + PopCount(mask & 0xAE66);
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
  unsigned int pcmBits = 0;
  unsigned int storageBits = 0;
  unsigned int sampleRate = 0;
  unsigned int abits = 0;
  unsigned int lsbBytes[2] = {};
};

// Reads a channel set sub-header for the band layout that silent band data must follow.
// Mirrors chs_parse_header() of FFmpeg's dca_xll.c, including its DTS:X height set.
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
                        unsigned int& headerSize,
                        bool dtsXHeights = false)
{
  CBitReader bits(data, size);
  headerSize = bits.Read(10) + 1;
  if (headerSize > size || DtsHDCrc16(data, headerSize) != 0)
    return false;
  const unsigned int channels = set.channels = bits.Read(4) + 1;
  const unsigned int residualCoded = bits.Read(channels);
  const unsigned int pcmBits = set.pcmBits = bits.Read(5) + 1;
  const unsigned int storageBits = set.storageBits = bits.Read(5) + 1;
  const unsigned int rate = set.sampleRate = DTS_SAMPLE_RATES[bits.Read(4)];
  if (channels > XLL_MAX_CHANNELS || pcmBits > storageBits ||
      (storageBits != 16 && storageBits != 20 && storageBits != 24) || rate > 192000 ||
      bits.Read(2) || bits.Read(2)) // frequency modifier, replacement set
    return false;

  bool dmixEmbedded = false;
  if (dtsXHeights)
  {
    // Four height channels, each coded on its own, with no speaker mask or downmix
    if (channels != 4 || residualCoded != 0xF || bits.Read(1))
      return false;
  }
  else if (oneToOne)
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


// Writes coding parameters that give every sample of a segment a zero residual
void WriteSilentSegmentParameters(CBitWriter& writer,
                                  const XllChannelSet& set,
                                  unsigned int band,
                                  unsigned int seg)
{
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
}

constexpr uint32_t DTSX_SYNC = 0x02000850;
constexpr unsigned int DTSX_HEADER_SIZE = 22;

// The DTS:X data after the band data of a standard presentation is a header and a
// channel set with the front and rear height pairs, coded like the bed's channel sets
// and also folded into the bed. It is audio, so a copy would repeat it through a pause.
// Each of its segments is silenced in place, so its size, NAVI table and CRCs are kept.
bool SilentDtsXHeights(uint8_t* data,
                       unsigned int size,
                       bool oneToOne,
                       unsigned int chMaskBits,
                       unsigned int segSizeBits,
                       bool scalableLsbs,
                       const XllChannelSet& primary,
                       unsigned int channelSets,
                       unsigned int segments)
{
  if (size < DTSX_HEADER_SIZE ||
      ((data[0] << 24) | (data[1] << 16) | (data[2] << 8) | data[3]) != DTSX_SYNC ||
      DtsHDCrc16(data, DTSX_HEADER_SIZE - 1) != 0) // CRC in bytes 19-20, over 0-20
    return false;
  unsigned int pos = DTSX_HEADER_SIZE;
  XllChannelSet set;
  unsigned int setSize = 0;
  if (!ParseXllChannelSet(data + pos, size - pos, oneToOne, chMaskBits, segSizeBits,
                          scalableLsbs, channelSets, channelSets, 0, set, setSize, true) ||
      set.bands != 1 || set.sampleRate != primary.sampleRate ||
      set.storageBits != primary.storageBits || set.pcmBits > primary.pcmBits)
    return false;
  pos += setSize;

  CBitReader navi(data + pos, size - pos);
  std::vector<unsigned int> segSizes(segments);
  uint64_t bandData = 0;
  for (unsigned int& segSize : segSizes)
  {
    segSize = navi.Read(segSizeBits) + 1;
    if (navi.Failed() || set.lsbBytes[0] > segSize)
      return false;
    bandData += segSize;
  }
  const unsigned int naviSize = (navi.Pos() + 7) / 8 + 2;
  if (naviSize > size - pos || DtsHDCrc16(data + pos, naviSize) != 0)
    return false;
  pos += naviSize;
  // Only the observed zero trailer and alignment padding can be kept unchanged.
  if (bandData > size - pos || size - pos - bandData > 5)
    return false;
  if (std::any_of(data + pos + bandData, data + size, [](uint8_t byte) { return byte != 0; }))
    return false;

  for (unsigned int seg = 0; seg < segments; ++seg)
  {
    std::vector<uint8_t> msb;
    CBitWriter writer(msb);
    WriteSilentSegmentParameters(writer, set, 0, seg);
    if (msb.size() + set.lsbBytes[0] > segSizes[seg])
      return false;
    std::copy(msb.begin(), msb.end(), data + pos);
    std::fill(data + pos + msb.size(), data + pos + segSizes[seg], 0);
    pos += segSizes[seg];
  }
  return true;
}

// DTS:X IMAX Enhanced streams carry an alternate payload after the band data instead of
// the standard DTS:X header. Its two channel sets (the IMAX object waveforms) are audio
// coded like XLL band data, so a copy would repeat it through a pause. Only the layouts
// seen in real streams are accepted: a CRC-protected prefix ending in a set mask and a
// marker, a CRC-protected control with the first set's segment geometry, the first set,
// an inner marker and control for the second set, then the second set. Every segment is
// rewritten in place with zero residuals, coded to use the same number of bits as the
// source (within its last byte), so every size, offset, header and CRC is unchanged.
// Anything else gives the silent core.

constexpr unsigned int IMAX_FRAME_SAMPLES = 512;
constexpr unsigned int IMAX_PROFILE_D0 = 0xF14000D0;
constexpr unsigned int IMAX_PROFILE_D1 = 0xF14000D1;
constexpr uint8_t IMAX_MARKER[5] = {0x34, 0x38, 0x8C, 0x4F, 0x00};
constexpr unsigned int IMAX_MAX_PREFIX = 256;
constexpr unsigned int IMAX_MAX_INTERSTITIAL = 20;
constexpr unsigned int IMAX_MAX_TRAILER = 7;
constexpr unsigned int IMAX_MAX_SEGMENT_BYTES = 8192;
constexpr unsigned int IMAX_MAX_SOURCE_SLACK_BITS = 32;
constexpr unsigned int IMAX_MAX_FILL_TRIALS = 20000; // for a whole payload
constexpr unsigned int IMAX_SET2_CHANNELS = 4;
constexpr unsigned int IMAX_STORAGE_BITS = 24;
constexpr unsigned int IMAX_ABITS = 5;
constexpr unsigned int IMAX_DESCRIPTOR_FIXED = 2184;
constexpr unsigned int IMAX_DESCRIPTOR_BITS = 84;

uint32_t Be32(const uint8_t* data)
{
  return (static_cast<uint32_t>(data[0]) << 24) | (data[1] << 16) | (data[2] << 8) | data[3];
}

bool IsImaxSync(uint32_t sync)
{
  return sync == IMAX_PROFILE_D0 || sync == IMAX_PROFILE_D1;
}

// The descriptor value seen with each profile, in the 26 bits after the payload offset
unsigned int ImaxDescriptorProfileField(uint32_t sync)
{
  return sync == IMAX_PROFILE_D1 ? 0x0111615 : 0x0111515;
}

struct ImaxSet
{
  unsigned int offset = 0;
  unsigned int headerSize = 0;
  unsigned int channels = 0;
  unsigned int pcmBits = 0;
  unsigned int adaptOrder[8] = {};
  unsigned int highestOrder = 0;
  unsigned int segments = 0;
  unsigned int naviBits = 0;
  unsigned int segSize[8] = {};
  unsigned int audioStart = 0;
  unsigned int audioEnd = 0;
};

// Like an XLL channel set header, with two reserved bits in place of the mapping fields
bool ParseImaxSetHeader(const uint8_t* data, unsigned int size, unsigned int offset, ImaxSet& set)
{
  if (offset + 4 > size)
    return false;
  CBitReader bits(data + offset, size - offset);
  set.offset = offset;
  set.headerSize = bits.Read(10) + 1;
  if (set.headerSize > size - offset || DtsHDCrc16(data + offset, set.headerSize) != 0)
    return false;
  set.channels = bits.Read(4) + 1;
  if (set.channels > 8 || bits.Read(set.channels) != (1u << set.channels) - 1)
    return false;
  set.pcmBits = bits.Read(5) + 1;
  if (set.pcmBits > IMAX_STORAGE_BITS || bits.Read(5) + 1 != IMAX_STORAGE_BITS ||
      bits.Read(4) != 12 || bits.Read(2) != 0 || bits.Read(2) != 0 || bits.Read(2) != 0)
    return false;
  if (bits.Read(1) && set.channels > 1) // pairwise decorrelation
  {
    unsigned int orderBits = 0;
    while ((1u << orderBits) < set.channels)
      ++orderBits;
    unsigned int seen = 0;
    for (unsigned int ch = 0; ch < set.channels; ++ch)
    {
      const unsigned int order = bits.Read(orderBits);
      if (order >= set.channels || (seen & (1u << order)))
        return false;
      seen |= 1u << order;
    }
    for (unsigned int i = 0; i < set.channels / 2; ++i)
      if (bits.Read(1))
        bits.Read(7);
  }
  set.highestOrder = 0;
  unsigned int coefficients = 0;
  for (unsigned int ch = 0; ch < set.channels; ++ch)
  {
    set.adaptOrder[ch] = bits.Read(4);
    set.highestOrder = std::max(set.highestOrder, set.adaptOrder[ch]);
    coefficients += set.adaptOrder[ch];
  }
  for (unsigned int ch = 0; ch < set.channels; ++ch)
    if (!set.adaptOrder[ch])
      bits.Read(2); // fixed prediction order
  for (unsigned int i = 0; i < coefficients; ++i)
    if (bits.Read(8) == 0xFF) // -128 is not a valid reflection coefficient index
      return false;
  return !bits.Failed() && bits.Pos() + 16 <= set.headerSize * 8;
}

// Finds the one plausible segment geometry field of a control block between two bit
// positions: segment count (log2), segment samples (log2), NAVI entry width
bool FindImaxGeometry(const uint8_t* control,
                      unsigned int controlSize,
                      unsigned int first,
                      unsigned int last,
                      unsigned int& bitPos,
                      ImaxSet& set)
{
  unsigned int found = 0;
  for (unsigned int pos = first; pos <= last && pos + 13 <= controlSize * 8; ++pos)
  {
    CBitReader bits(control, controlSize);
    bits.Skip(pos);
    const unsigned int segmentsLog2 = bits.Read(4);
    const unsigned int samplesLog2 = bits.Read(4);
    const unsigned int naviBits = bits.Read(5) + 1;
    if (segmentsLog2 > 3 || segmentsLog2 + samplesLog2 != 9 || naviBits < 4 || naviBits > 20)
      continue;
    if (found++)
      return false;
    bitPos = pos;
    set.segments = 1u << segmentsLog2;
    set.naviBits = naviBits;
  }
  return found == 1 && set.highestOrder <= IMAX_FRAME_SAMPLES / set.segments;
}

// Reads a set's CRC-protected NAVI table; its segments must end within limit
bool ParseImaxNavi(const uint8_t* data, unsigned int limit, ImaxSet& set)
{
  const unsigned int start = set.offset + set.headerSize;
  const unsigned int naviSize = (set.segments * set.naviBits + 7) / 8 + 2;
  if (start + naviSize > limit || DtsHDCrc16(data + start, naviSize) != 0)
    return false;
  CBitReader bits(data + start, naviSize);
  set.audioStart = start + naviSize;
  set.audioEnd = set.audioStart;
  for (unsigned int seg = 0; seg < set.segments; ++seg)
  {
    set.segSize[seg] = bits.Read(set.naviBits) + 1;
    if (set.segSize[seg] > IMAX_MAX_SEGMENT_BYTES)
      return false;
    set.audioEnd += set.segSize[seg];
  }
  return set.audioEnd <= limit;
}

// Coding parameters as carried from one segment to the next
struct ImaxCoding
{
  bool common = false;
  bool rice[8] = {};
  unsigned int isolatedBits[8] = {};
  unsigned int partA[8] = {};
  unsigned int partB[8] = {};
  unsigned int partASamples[8] = {};
};

bool ReadImaxRice(CBitReader& bits, unsigned int k, unsigned int maxBits, uint32_t& value)
{
  unsigned int quotient = 0;
  while (!bits.Read(1))
  {
    if (bits.Failed() || ++quotient > maxBits)
      return false;
  }
  if ((static_cast<uint64_t>(quotient) << k) > 0xFFFFFFFFull)
    return false;
  value = (quotient << k) | bits.Read(k);
  return !bits.Failed();
}

uint32_t ImaxMagnitude(uint32_t code)
{
  // zigzag-coded residual
  return (code >> 1) + (code & 1);
}

unsigned int ImaxSampleIndexBits(const ImaxSet& set)
{
  unsigned int bits = 0;
  while ((1u << bits) < IMAX_FRAME_SAMPLES / set.segments)
    ++bits;
  return bits;
}

// Parses one segment's band data, as a decoder would with the carried coding
// parameters. Gives the bits used and whether any residual is non-zero.
bool ParseImaxSegment(const uint8_t* segment,
                      unsigned int bytes,
                      const ImaxSet& set,
                      unsigned int segIndex,
                      ImaxCoding& c,
                      unsigned int& usedBits,
                      bool& nonZero)
{
  CBitReader bits(segment, bytes);
  const unsigned int samples = IMAX_FRAME_SAMPLES / set.segments;
  const unsigned int indexBits = ImaxSampleIndexBits(set);
  if (!(segIndex && bits.Read(1))) // not reusing the previous segment's parameters
  {
    c.common = bits.Read(1);
    const unsigned int params = c.common ? 1 : set.channels;
    for (unsigned int i = 0; i < params; ++i)
    {
      c.rice[i] = bits.Read(1);
      c.isolatedBits[i] = (!c.common && c.rice[i] && bits.Read(1)) ? bits.Read(IMAX_ABITS) + 1 : 0;
    }
    for (unsigned int i = 0; i < params; ++i)
    {
      c.partA[i] = segIndex ? 0 : bits.Read(IMAX_ABITS);
      if (!c.rice[i] && c.partA[i])
        ++c.partA[i];
      c.partASamples[i] = segIndex ? 0 : c.common ? set.highestOrder : set.adaptOrder[i];
      c.partB[i] = bits.Read(IMAX_ABITS);
      if (!c.rice[i] && c.partB[i])
        ++c.partB[i];
    }
  }
  nonZero = false;
  const unsigned int maxBits = bytes * 8;
  for (unsigned int ch = 0; ch < set.channels && !bits.Failed(); ++ch)
  {
    const unsigned int p = c.common ? 0 : ch;
    const unsigned int partASamples = c.partASamples[p];
    if (partASamples > samples)
      return false;
    const unsigned int partBSamples = samples - partASamples;
    uint32_t code = 0;
    if (!c.rice[p])
    {
      for (unsigned int i = 0; i < partASamples; ++i)
        nonZero |= bits.Read(c.partA[p]) != 0;
      for (unsigned int i = 0; i < partBSamples; ++i)
        nonZero |= bits.Read(c.partB[p]) != 0;
      continue;
    }
    for (unsigned int i = 0; i < partASamples; ++i)
    {
      if (!ReadImaxRice(bits, c.partA[p], maxBits, code))
        return false;
      nonZero |= ImaxMagnitude(code) != 0;
    }
    std::vector<bool> isolated(partBSamples, false);
    if (c.isolatedBits[p])
    {
      const unsigned int count = bits.Read(indexBits);
      for (unsigned int i = 0; i < count; ++i)
      {
        const unsigned int index = bits.Read(indexBits);
        if (index >= partBSamples)
          return false;
        isolated[index] = true;
      }
    }
    for (unsigned int i = 0; i < partBSamples; ++i)
    {
      if (isolated[i])
        code = bits.Read(c.isolatedBits[p]);
      else if (!ReadImaxRice(bits, c.partB[p], maxBits, code))
        return false;
      nonZero |= ImaxMagnitude(code) != 0;
    }
  }
  usedBits = bits.Pos();
  return !bits.Failed();
}

// One channel's zero-residual coding: linear with no bits, Rice, or Rice with some
// samples coded as isolated linear zeros
struct ImaxFill
{
  enum Mode
  {
    LINEAR0,
    RICE,
    HYBRID
  };
  Mode mode = LINEAR0;
  unsigned int kA = 0;
  unsigned int kB = 0;
  unsigned int isolatedBits = 1;
  unsigned int isolated = 0;
};

unsigned int ImaxFillBits(const ImaxFill& f,
                          bool firstSegment,
                          unsigned int partASamples,
                          unsigned int samples,
                          unsigned int indexBits)
{
  const unsigned int partBSamples = samples - partASamples;
  unsigned int bits = 1 + (f.mode != ImaxFill::LINEAR0 ? 1 : 0) +
                      (f.mode == ImaxFill::HYBRID ? IMAX_ABITS : 0) +
                      (firstSegment ? IMAX_ABITS : 0) + IMAX_ABITS;
  if (f.mode == ImaxFill::LINEAR0)
    return bits;
  bits += partASamples * (f.kA + 1);
  if (f.mode == ImaxFill::RICE)
    return bits + partBSamples * (f.kB + 1);
  return bits + indexBits + f.isolated * (indexBits + f.isolatedBits) +
         (partBSamples - f.isolated) * (f.kB + 1);
}

void WriteImaxFillSamples(CBitWriter& writer,
                          const ImaxFill& f,
                          unsigned int partASamples,
                          unsigned int samples,
                          unsigned int indexBits)
{
  if (f.mode == ImaxFill::LINEAR0)
    return;
  for (unsigned int i = 0; i < partASamples; ++i)
  {
    writer.Write(1, 1); // Rice code of zero: no quotient, then kA zero bits
    writer.Write(f.kA, 0);
  }
  if (f.mode == ImaxFill::HYBRID)
  {
    writer.Write(indexBits, f.isolated);
    for (unsigned int i = 0; i < f.isolated; ++i)
      writer.Write(indexBits, i);
  }
  for (unsigned int i = 0; i < samples - partASamples; ++i)
  {
    if (f.mode == ImaxFill::HYBRID && i < f.isolated)
      writer.Write(f.isolatedBits, 0);
    else
    {
      writer.Write(1, 1);
      writer.Write(f.kB, 0);
    }
  }
}

// Writes a zero-residual segment of exactly the source's size, checked by parsing it
bool WriteImaxSegment(uint8_t* segment,
                      unsigned int bytes,
                      const ImaxSet& set,
                      unsigned int segIndex,
                      bool common,
                      const std::vector<ImaxFill>& fills)
{
  const bool first = segIndex == 0;
  const unsigned int samples = IMAX_FRAME_SAMPLES / set.segments;
  const unsigned int indexBits = ImaxSampleIndexBits(set);
  std::vector<uint8_t> out;
  CBitWriter writer(out);
  if (!first)
    writer.Write(1, 0); // new parameters
  writer.Write(1, common ? 1 : 0);
  for (const ImaxFill& f : fills)
  {
    writer.Write(1, f.mode != ImaxFill::LINEAR0 ? 1 : 0);
    if (!common && f.mode != ImaxFill::LINEAR0)
    {
      writer.Write(1, f.mode == ImaxFill::HYBRID ? 1 : 0);
      if (f.mode == ImaxFill::HYBRID)
        writer.Write(IMAX_ABITS, f.isolatedBits - 1);
    }
  }
  for (const ImaxFill& f : fills)
  {
    if (first)
      writer.Write(IMAX_ABITS, f.kA);
    writer.Write(IMAX_ABITS, f.kB);
  }
  for (unsigned int ch = 0; ch < fills.size(); ++ch)
    WriteImaxFillSamples(writer, fills[ch], first ? set.adaptOrder[ch] : 0, samples, indexBits);
  if (out.size() > bytes)
    return false;
  out.resize(bytes, 0);

  ImaxCoding c;
  unsigned int used = 0;
  bool nonZero = true;
  if (!ParseImaxSegment(out.data(), bytes, set, segIndex, c, used, nonZero) || nonZero ||
      used > bytes * 8 || bytes * 8 - used > 7)
    return false;
  std::copy(out.begin(), out.end(), segment);
  return true;
}

// Chooses a zero-residual coding per channel that fills the segment to within its last
// byte. Channels after the first take a linear or Rice option each; the reachable bit
// totals are enumerated, preferring a balanced split, and the first channel takes the
// remainder at bit resolution, with isolated samples if needed.
bool SilentImaxSegment(uint8_t* segment,
                       unsigned int bytes,
                       const ImaxSet& set,
                       unsigned int segIndex,
                       unsigned int& trials)
{
  const bool first = segIndex == 0;
  const unsigned int samples = IMAX_FRAME_SAMPLES / set.segments;
  const unsigned int indexBits = ImaxSampleIndexBits(set);
  const unsigned int kMax = (1u << IMAX_ABITS) - 1;
  const unsigned int total = bytes * 8;
  const unsigned int flagBits = (first ? 0 : 1) + 1; // new parameters, common
  if (total < flagBits)
    return false;
  const unsigned int budget = total - flagBits;

  // A segment with room only for shared parameters gets the encoder's own silence:
  // one linear code with no bits
  const unsigned int commonBits = 1 + (first ? IMAX_ABITS : 0) + IMAX_ABITS;
  if (commonBits <= budget && budget - commonBits <= 7)
    return WriteImaxSegment(segment, bytes, set, segIndex, true, {ImaxFill{}});

  const unsigned int chs = set.channels;
  std::vector<ImaxFill> options{ImaxFill{}};
  for (unsigned int k = 0; k <= kMax; ++k)
    options.push_back(ImaxFill{ImaxFill::RICE, k, k, 1, 0});

  // Per channel layer and reachable total: the option and the previous total
  constexpr unsigned int NONE = ~0u;
  std::vector<std::vector<unsigned int>> option(chs), previous(chs);
  std::vector<unsigned int> totals{0};
  for (unsigned int ch = 1; ch < chs; ++ch)
  {
    option[ch].assign(budget + 1, NONE);
    previous[ch].assign(budget + 1, NONE);
    std::vector<unsigned int> next;
    const unsigned int partASamples = first ? set.adaptOrder[ch] : 0;
    for (unsigned int sum : totals)
    {
      for (unsigned int o = 0; o < options.size(); ++o)
      {
        const unsigned int bits =
            sum + ImaxFillBits(options[o], first, partASamples, samples, indexBits);
        if (bits > budget || option[ch][bits] != NONE)
          continue;
        option[ch][bits] = o;
        previous[ch][bits] = sum;
        next.push_back(bits);
      }
    }
    totals.swap(next);
  }
  const unsigned int ideal = chs > 1 ? budget / chs * (chs - 1) : 0;
  const auto distance = [ideal](unsigned int sum) { return sum > ideal ? sum - ideal : ideal - sum; };
  std::sort(totals.begin(), totals.end(), [&distance](unsigned int a, unsigned int b) {
    return distance(a) != distance(b) ? distance(a) < distance(b) : a < b;
  });

  const unsigned int partA0 = first ? set.adaptOrder[0] : 0;
  const unsigned int maxIsolated = std::min(samples - partA0, (1u << indexBits) - 1);
  for (unsigned int sum : totals)
  {
    const unsigned int remain = budget - sum;
    const auto fits = [remain](unsigned int bits) { return bits <= remain && remain - bits <= 7; };
    ImaxFill best;
    bool found = fits(ImaxFillBits(best, first, partA0, samples, indexBits));
    // Smallest Rice parameters first, then fewest isolated samples
    for (unsigned int kB = 0; kB <= kMax && !found; ++kB)
    {
      const unsigned int kAFirst = partA0 ? 0 : kB, kALast = partA0 ? kMax : kB;
      for (unsigned int kA = kAFirst; kA <= kALast && !found; ++kA)
      {
        if (++trials > IMAX_MAX_FILL_TRIALS)
          return false;
        ImaxFill f{ImaxFill::RICE, kA, kB, 1, 0};
        const unsigned int base = ImaxFillBits(f, first, partA0, samples, indexBits);
        if (fits(base))
        {
          best = f;
          found = true;
          break;
        }
        f.mode = ImaxFill::HYBRID;
        const unsigned int hybridBase = ImaxFillBits(f, first, partA0, samples, indexBits);
        for (unsigned int h = 1; h <= kMax + 1 && !found && hybridBase <= remain; ++h)
        {
          // each isolated sample costs this many more bits than a Rice zero
          if (indexBits + h <= kB + 1)
            continue;
          const unsigned int step = indexBits + h - kB - 1;
          const unsigned int count = (remain - hybridBase) / step;
          if (count <= maxIsolated && remain - hybridBase - count * step <= 7)
          {
            best = ImaxFill{ImaxFill::HYBRID, kA, kB, h, count};
            found = true;
          }
        }
      }
    }
    if (!found)
      continue;
    std::vector<ImaxFill> fills(chs);
    fills[0] = best;
    for (unsigned int ch = chs - 1, at = sum; ch >= 1; --ch)
    {
      fills[ch] = options[option[ch][at]];
      at = previous[ch][at];
    }
    return WriteImaxSegment(segment, bytes, set, segIndex, false, fills);
  }
  return false;
}

struct ImaxPayload
{
  uint32_t sync = 0;
  unsigned int firstSpan = 0; // from after the set mask to the inner marker, 4-byte units
};

bool IsImaxMarker(const uint8_t* data, uint8_t first)
{
  return data[0] == first && std::equal(IMAX_MARKER, IMAX_MARKER + 5, data + 1);
}

// Silences both channel sets of an IMAX payload in place, or leaves it untouched
bool SilentImaxPayload(uint8_t* data, unsigned int size, ImaxPayload& payload)
{
  if (size < 32 || !IsImaxSync(Be32(data)))
    return false;
  payload.sync = Be32(data);
  const bool d1 = payload.sync == IMAX_PROFILE_D1;

  // The CRC-protected prefix ends in a set mask and a marker, at one place only
  unsigned int prefixEnd = 0, prefixes = 0;
  for (unsigned int pos = 16; pos + 6 <= size && pos < IMAX_MAX_PREFIX; ++pos)
  {
    if ((data[pos] == 1 || data[pos] == 3) && IsImaxMarker(data + pos, data[pos]) &&
        DtsHDCrc16(data, pos) == 0)
    {
      prefixEnd = pos;
      ++prefixes;
    }
  }
  // Both sets must be present: one alone hasn't been seen
  if (prefixes != 1 || data[prefixEnd] != 3 || prefixEnd != (d1 ? 49u : 48u))
    return false;

  // The control after the marker ends in a CRC over the marker's last byte and itself
  const unsigned int control = prefixEnd + 6;
  if (control + 9 > size)
    return false;
  const uint8_t tag = data[control];
  const unsigned int controlSize = tag == 0xB2 ? 7 : (tag == 0xC4 || tag == 0xC5) ? 8 : 0;
  if (!controlSize || DtsHDCrc16(data + prefixEnd + 5, controlSize + 1) != 0)
    return false;

  ImaxSet set1, set2;
  unsigned int geometryBit = 0;
  if (!ParseImaxSetHeader(data, size, control + controlSize, set1) ||
      set1.channels != (d1 ? 2u : 1u) ||
      !FindImaxGeometry(data + control, controlSize, 18, 25, geometryBit, set1) ||
      !ParseImaxNavi(data, size, set1))
    return false;

  // Zero padding, then the inner marker, control and the second set's header
  unsigned int inner = 0, markers = 0;
  for (unsigned int pos = set1.audioEnd;
       pos + 6 <= size && pos <= set1.audioEnd + IMAX_MAX_INTERSTITIAL; ++pos)
  {
    if (IsImaxMarker(data + pos, 0x02))
    {
      inner = pos;
      ++markers;
    }
  }
  if (markers != 1 || std::any_of(data + set1.audioEnd, data + inner, [](uint8_t b) { return b; }))
    return false;
  unsigned int headers = 0, innerSize = 0;
  for (unsigned int candidate = 8; candidate <= 9; ++candidate)
  {
    ImaxSet t;
    if (ParseImaxSetHeader(data, size, inner + 6 + candidate, t) &&
        t.channels == IMAX_SET2_CHANNELS)
    {
      set2 = t;
      innerSize = candidate;
      ++headers;
    }
  }
  if (headers != 1 || DtsHDCrc16(data + inner + 5, innerSize + 1) != 0)
    return false;
  // The outer control gives the second set's start, in 2-byte units
  {
    CBitReader bits(data + control, controlSize);
    bits.Skip(9);
    const unsigned int nominal = bits.Read(geometryBit - 14) * 2 + control + 12;
    if (bits.Failed() || (set2.offset != nominal && set2.offset + 1 != nominal))
      return false;
  }
  unsigned int geometryBit2 = 0;
  if (!FindImaxGeometry(data + inner + 6, innerSize, d1 ? 19 : 18, 26, geometryBit2, set2) ||
      set2.offset - set1.audioEnd > IMAX_MAX_INTERSTITIAL || !ParseImaxNavi(data, size, set2) ||
      size - set2.audioEnd > IMAX_MAX_TRAILER ||
      std::any_of(data + set2.audioEnd, data + size, [](uint8_t b) { return b; }))
    return false;
  // Only matching sample depths have been seen and decoded
  if ((inner - prefixEnd - 1) % 4 || set1.pcmBits != set2.pcmBits)
    return false;
  payload.firstSpan = (inner - prefixEnd - 1) / 4;

  // Every source segment must parse, so nothing is rewritten that isn't understood
  const ImaxSet* sets[2] = {&set1, &set2};
  for (const ImaxSet* set : sets)
  {
    ImaxCoding c;
    unsigned int pos = set->audioStart;
    for (unsigned int seg = 0; seg < set->segments; ++seg)
    {
      unsigned int used = 0;
      bool nonZero = false;
      if (!ParseImaxSegment(data + pos, set->segSize[seg], *set, seg, c, used, nonZero) ||
          used > set->segSize[seg] * 8 ||
          set->segSize[seg] * 8 - used > IMAX_MAX_SOURCE_SLACK_BITS)
        return false;
      pos += set->segSize[seg];
    }
  }

  std::vector<uint8_t> silent(data, data + size);
  unsigned int trials = 0;
  for (const ImaxSet* set : sets)
  {
    unsigned int pos = set->audioStart;
    for (unsigned int seg = 0; seg < set->segments; ++seg)
    {
      if (!SilentImaxSegment(silent.data() + pos, set->segSize[seg], *set, seg, trials))
        return false;
      pos += set->segSize[seg];
    }
  }
  // Decoded in order, with parameters carried between segments, every sample is zero
  for (const ImaxSet* set : sets)
  {
    ImaxCoding c;
    unsigned int pos = set->audioStart;
    for (unsigned int seg = 0; seg < set->segments; ++seg)
    {
      unsigned int used = 0;
      bool nonZero = true;
      if (!ParseImaxSegment(silent.data() + pos, set->segSize[seg], *set, seg, c, used,
                            nonZero) ||
          nonZero || used > set->segSize[seg] * 8 || set->segSize[seg] * 8 - used > 7)
        return false;
      pos += set->segSize[seg];
    }
  }
  std::copy(silent.begin(), silent.end(), data);
  return true;
}

// Checks the asset descriptor's IMAX fields against the payload; they stay valid because
// the payload keeps its size and layout: payload start (14 bits, 4-byte units), a
// profile value (26), a constant (13), 2 bits, the first span (14), 1 bit and the rest
// of the payload after the first span and 13 units (14)
bool ImaxDescriptorMatches(const uint8_t* exss,
                           unsigned int exssSize,
                           unsigned int offsetPos,
                           unsigned int descriptorEnd,
                           const ImaxPayload& payload,
                           unsigned int payloadOffset,
                           unsigned int payloadSize)
{
  if (offsetPos + IMAX_DESCRIPTOR_BITS > descriptorEnd || payloadOffset % 4 || payloadSize % 4)
    return false;
  CBitReader bits(exss, exssSize);
  bits.Skip(offsetPos);
  const unsigned int offset = bits.Read(14);
  const unsigned int profile = bits.Read(26);
  const unsigned int fixed = bits.Read(13);
  bits.Read(2);
  const unsigned int span1 = bits.Read(14);
  bits.Read(1);
  const unsigned int span2 = bits.Read(14);
  return !bits.Failed() && offset == payloadOffset / 4 &&
         profile == ImaxDescriptorProfileField(payload.sync) && fixed == IMAX_DESCRIPTOR_FIXED &&
         span1 == payload.firstSpan && span1 + span2 + 13 == payloadSize / 4;
}

struct DtsXData
{
  unsigned int sourceOffset = 0; // bytes from the XLL sync word
  unsigned int offset = 0;
  unsigned int size = 0;
  uint32_t sync = 0;
  ImaxPayload imaxPayload;
};

// Rewrites an XLL frame with the source's headers and zero residuals in every segment.
// Supported DTS:X tails are silenced with retention enabled. Unknown tails are
// carried forward unchanged, subject to the extension descriptor checks.
bool SilentXllFrame(const uint8_t* data,
                    unsigned int size,
                    bool oneToOne,
                    bool keepDtsX,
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
      DtsHDCrc16(data + 4, headerSize - 4) != 0 || bandCrc != 0 ||
      channelSets > XLL_MAX_CHANNEL_SETS || segments > 1024 || !segSamplesLog2 ||
      frameSize != size) // a smoothed stream's next-frame fragment can't be kept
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
        {
          const unsigned int segSize = navi.Read(segSizeBits) + 1;
          // Each segment holds its LSB section, so the silent copy is never larger
          if (navi.Failed() || sets[i].lsbBytes[band] > segSize)
            return false;
          bandData += segSize;
        }
      }
    }
  }
  const unsigned int naviSize = (navi.Pos() + 7) / 8 + 2;
  if (navi.Failed() || naviSize > size - pos || DtsHDCrc16(data + pos, naviSize) != 0 ||
      pos + naviSize + bandData > frameSize)
    return false;
  const unsigned int tailStart =
      std::min((pos + naviSize + static_cast<unsigned int>(bandData) + 3) & ~3u, frameSize);
  const unsigned int tailSize = frameSize > tailStart ? frameSize - tailStart : 0;
  dtsX.sync = tailSize >= 4 ? Be32(data + tailStart) : 0;
  const bool standardDtsX = dtsX.sync == DTSX_SYNC;
  const bool imax = IsImaxSync(dtsX.sync);
  const bool unsupportedImax = dtsX.sync >= 0xF14000D2 && dtsX.sync <= 0xF14000D4;
  if (!keepDtsX && (standardDtsX || imax || unsupportedImax))
  {
    CLog::Log(LOGDEBUG, "DTS:X pause silence using DTS core only");
    return false;
  }
  if (unsupportedImax)
    return false;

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
        WriteSilentSegmentParameters(writer, set, band, seg);
        const unsigned int segSize = msb.size() + set.lsbBytes[band];
        if (segSize - 1 >= (1ull << segSizeBits) || segmentData.size() + segSize > frameSize)
          return false;
        naviWriter.Write(segSizeBits, segSize - 1);
        segmentData.insert(segmentData.end(), msb.begin(), msb.end());
        segmentData.resize(segmentData.size() + set.lsbBytes[band], 0);
      }
    }
  }
  naviBits.resize(naviBits.size() + 2);
  PutDtsHDCrc16(naviBits.data(), naviBits.size() - 2);
  out.insert(out.end(), naviBits.begin(), naviBits.end());
  out.insert(out.end(), segmentData.begin(), segmentData.end());
  out.resize((out.size() + 3) & ~3u, 0);
  dtsX.sourceOffset = tailStart;
  dtsX.offset = static_cast<unsigned int>(out.size());
  dtsX.size = tailSize;
  out.insert(out.end(), data + tailStart, data + tailStart + tailSize);
  if (standardDtsX || imax)
  {
    uint8_t* tail = out.data() + dtsX.offset;
    if (bands != 1 ||
        !(imax ? SilentImaxPayload(tail, tailSize, dtsX.imaxPayload)
               : SilentDtsXHeights(tail, tailSize, oneToOne, chMaskBits, segSizeBits, scalableLsbs,
                                   sets[0], channelSets, segments)))
      return false;
  }
  out.resize((out.size() + 3) & ~3u, 0);

  if (out.size() - 1 >= (1ull << frameSizeBits))
    return false;
  PutBits(out.data(), frameSizePos, frameSizeBits, out.size() - 1);
  PutDtsHDCrc16(out.data() + 4, headerSize - 6);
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
      DtsHDCrc16(data + 4, headerSize - 4) != 0 || maskBits <= 6 || channelSets != 1 ||
      setSize > size - headerSize)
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
      (setCrc && DtsHDCrc16(set, setHeaderSize) != 0))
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
    PutDtsHDCrc16(setOut.data(), setOut.size() - 2);

  std::vector<uint8_t> audio;
  CBitWriter audioWriter(audio);
  WriteSilentSubframes(audioWriter, channels, coreBlocks, coreSyncEverySubsubframe);
  setOut.insert(setOut.end(), audio.begin(), audio.end());

  out.assign(data, data + headerSize);
  if (setOut.size() > (1u << 14))
    return false;
  PutBits(out.data(), setSizePos, 14, setOut.size() - 1);
  PutDtsHDCrc16(out.data() + 4, headerSize - 6);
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
      DtsHDCrc16(data + 4, headerSize - 4) != 0)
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
    if (setOut.size() > (1u << 14))
      return false;
    PutBits(out.data(), setSizePos + 14 * set, 14, setOut.size() - 1);
    out.insert(out.end(), setOut.begin(), setOut.end());
  }
  PutDtsHDCrc16(out.data() + 4, headerSize - 6);
  return true;
}

// Rewrites a DTS-HD extension substream that carries one lossless (XLL) asset or one
// XXCH or XBR asset. Mirrors ff_dca_exss_parse() and parse_descriptor() of FFmpeg's dca_exss.c.
bool SilentExtensionSubstream(const uint8_t* data,
                              unsigned int size,
                              unsigned int coreChannels,
                              unsigned int coreBlocks,
                              bool coreSyncEverySubsubframe,
                              bool keepDtsX,
                              bool coreHasXch,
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
      headerSize * 8 < bits.Pos() + 16 || DtsHDCrc16(data + 5, headerSize - 5) != 0)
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
  const unsigned int descriptorStart = bits.Pos();
  const unsigned int descriptorEnd = descriptorStart + 8 * (bits.Read(9) + 1);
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
        speakers[i] = DtsHDSpeakerCount(bits.Read(maskBits));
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
  // XCH with other HD extensions has not been validated.
  if (coreHasXch && hdExtensions != EXSS_XBR)
    return false;
  if (hdExtensions == EXSS_XXCH || hdExtensions == EXSS_XBR)
  {
    // DTS-HD HRA. Data after the asset, such as DTS:X, can't be checked and falls back below.
    const unsigned int componentSizePos = bits.Pos();
    const unsigned int componentSize = bits.Read(14) + 1;
    if (bits.Failed() || bits.Pos() > descriptorEnd || componentSize > assetSize ||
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
    // Nothing points at data after the asset here, so it can't be checked; see XLL below
    if (tailSize || component.size() > (1u << 14) ||
        headerSize + component.size() - 1 >= (1ull << sizeBits))
      return false;

    out.assign(data, data + headerSize);
    PutBits(out.data(), exssSizePos, sizeBits, headerSize + component.size() + tailSize - 1);
    PutBits(out.data(), assetSizePos, sizeBits, component.size() - 1);
    PutBits(out.data(), componentSizePos, 14, component.size() - 1);
    PutDtsHDCrc16(out.data() + 5, headerSize - 7);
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
    // A delayed frame or one starting past the asset start belongs to a smoothed run
    if (bits.Read(xllDelayBits))
      return false;
    xllSyncOffsetPos = bits.Pos();
    if (bits.Read(sizeBits))
      return false;
  }
  if (bits.Failed() || bits.Pos() > descriptorEnd || xllSize > assetSize ||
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
  if (!SilentXllFrame(data + headerSize, xllSize, oneToOne, keepDtsX, xll, dtsX))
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
  // An IMAX payload's descriptor fields describe its layout instead of the size
  const bool dtsXMatches =
      hasDtsXFields && !bits.Failed() && dtsX.size >= 24 && dtsX.size % 4 == 0 &&
      dtsX.sourceOffset % 4 == 0 && dtsXOffset == dtsX.sourceOffset / 4 &&
      (IsImaxSync(dtsX.sync) ? ImaxDescriptorMatches(data, headerSize, dtsXOffsetPos, descriptorEnd,
                                                    dtsX.imaxPayload, dtsX.sourceOffset, dtsX.size)
                            : dtsXSize == dtsX.size / 4 - 6);
  // Moved DTS:X data whose start can't be confirmed and rewritten would be misread
  if (dtsX.size && !dtsXMatches)
    return false;
  if (dtsXMatches)
  {
    if (dtsX.sync == DTSX_SYNC || IsImaxSync(dtsX.sync))
      CLog::Log(LOGDEBUG, "DTS:X pause silence using DTS-HD with DTS:X metadata");
    PutBits(out.data(), dtsXOffsetPos, 14, dtsX.offset / 4);
  }
  PutDtsHDCrc16(out.data() + 5, headerSize - 7);
  out.insert(out.end(), xll.begin(), xll.end());
  return true;
}

// A DTS-HD packet is a core frame followed by an extension substream. Its silent
// packet is a silent copy of the core followed by a silent copy of a lossless
// (DTS-HD MA, with any DTS:X height channels) or XXCH or XBR (DTS-HD HRA) extension,
// so the receiver keeps decoding the stream's own format across a pause. With the core
// alone, some receivers drop an Auro-3D DTS-HD MA stream to plain DTS during the
// pause and don't return to Auro-3D after it. Other extensions, or ones that can't
// be parsed, give the silent core alone, which the packer still sends as DTS-HD.
// XCH cores instead reject unsupported extensions, as they did before XCH support.
bool GenerateDTSHD(const CAEStreamInfo& info,
                   const uint8_t* data,
                   unsigned int size,
                   std::vector<uint8_t>& out,
                   bool keepDtsX)
{
  if (info.m_dataIsLE || size < 8)
    return false;
  if (data[0] != 0x7F || data[1] != 0xFE || data[2] != 0x80 || data[3] != 0x01)
    return false;
  const unsigned int coreSize =
      (((data[5] & 0x03) << 12) | (data[6] << 4) | (data[7] >> 4)) + 1; // FSIZE
  if (coreSize + 4 > size)
    return false;
  const uint8_t* exss = data + coreSize;
  if (exss[0] != 0x64 || exss[1] != 0x58 || exss[2] != 0x20 || exss[3] != 0x25)
    return false;

  out.assign(coreSize, 0);
  if (!GenerateDTSFrame(data, out.data(), coreSize))
    return false;

  const unsigned int coreBlocks = (((data[4] & 0x01) << 6) | (data[5] >> 2)) + 1; // NBLKS
  const bool coreSyncEverySubsubframe = (data[10] >> 3) & 1; // ASPF
  const unsigned int amode = ((data[7] & 0x0F) << 2) | (data[8] >> 6);
  std::vector<uint8_t> silentExss;
  const bool coreHasXch = (data[10] & 0x10) != 0;
  const unsigned int coreChannels = amode < 10 ? DTS_CHANNELS[amode] + coreHasXch : 0;
  if (amode < 10 && SilentExtensionSubstream(exss, size - coreSize, coreChannels,
                                             coreBlocks, coreSyncEverySubsubframe, keepDtsX,
                                             coreHasXch, silentExss))
    out.insert(out.end(), silentExss.begin(), silentExss.end());
  else if (coreHasXch)
    return false;
  return true;
}
} // namespace

bool CAEBitstreamSilence::Generate(const CAEStreamInfo& info,
                                   const uint8_t* data,
                                   unsigned int size,
                                   std::vector<uint8_t>& out,
                                   bool keepDtsX)
{
  out.assign(size, 0);

  bool generated = false;
  if (data && size > 0)
  {
    switch (info.m_type)
    {
      case CAEStreamInfo::STREAM_TYPE_AC3:
      case CAEStreamInfo::STREAM_TYPE_EAC3:
        generated = GenerateDolby(info, data, size, out);
        break;

      case CAEStreamInfo::STREAM_TYPE_DTS_512:
      case CAEStreamInfo::STREAM_TYPE_DTS_1024:
      case CAEStreamInfo::STREAM_TYPE_DTS_2048:
      case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
        generated = GenerateDTS(info, data, size, out);
        break;

      case CAEStreamInfo::STREAM_TYPE_DTSHD:
      case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
        generated = GenerateDTSHD(info, data, size, out, keepDtsX);
        break;

      default:
        break;
    }
  }

  if (!generated)
    out.clear();
  return generated;
}

bool CAEBitstreamSilence::GenerateDts(const uint8_t* data,
                                      unsigned int size,
                                      bool dataIsLE,
                                      std::vector<uint8_t>& out)
{
  out.clear();
  if (!data || size < 8 || (dataIsLE && (size & 1)))
    return false;

  // Sync word and core frame size (FSIZE), read in big-endian order
  uint8_t header[8];
  for (unsigned int i = 0; i < 8; ++i)
    header[i] = data[dataIsLE ? i ^ 1 : i];
  if (header[0] != 0x7F || header[1] != 0xFE || header[2] != 0x80 || header[3] != 0x01)
    return false; // 14-bit streams are not supported
  const unsigned int coreSize =
      (((header[5] & 0x03) << 12) | (header[6] << 4) | (header[7] >> 4)) + 1;
  if (coreSize > size)
    return false;

  // The pause silence's rewriter: a core-only packet gives a silent core, a DTS-HD
  // packet a silent core followed by a silent copy of its lossless, XXCH or XBR
  // extension (keeping any DTS:X data), or the silent core alone when the extension
  // can't be rewritten. Little-endian DTS-HD packets and packets with data after the
  // core that isn't an extension substream are rejected.
  CAEStreamInfo info;
  info.m_type = coreSize == size ? CAEStreamInfo::STREAM_TYPE_DTSHD_CORE
                                 : CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
  info.m_dataIsLE = dataIsLE;
  return Generate(info, data, size, out, true);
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

void CAETrueHDSilence::AppendUnit(std::vector<uint8_t>& out, size_t index, uint16_t timing)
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
std::vector<uint8_t> TrueHDSilenceSegment(const CAETrueHDSilence::Layout::Substream& ss,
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

bool CAETrueHDSilence::ParseLayout(const uint8_t* unit, size_t size, Layout& layout)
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
  Layout l;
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
    Layout::Substream ss;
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

void CAETrueHDSilence::AppendUnit(std::vector<uint8_t>& out,
                                  const Layout& layout,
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
