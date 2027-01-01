/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEStartupPrime.h"

#include "AEBitstreamSilence.h"
#include "AEStreamInfo.h"

#include <algorithm>

bool AEStartupPrime::MakeDtsSilence(const uint8_t* data,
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
  return CAEBitstreamSilence::Generate(info, data, size, out, true);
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
