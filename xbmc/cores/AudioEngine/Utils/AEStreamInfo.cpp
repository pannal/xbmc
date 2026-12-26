/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEStreamInfo.h"

#include "utils/log.h"

#include <algorithm>
#include <string.h>
#include <iomanip>
#include <sstream>

// Reference for DTS and DTS-UHD (aka DTS:X)
// https://www.etsi.org/deliver/etsi_ts/102100_102199/102114/01.06.01_60/ts_102114v010601p.pdf
// https://www.etsi.org/deliver/etsi_ts/103400_103499/103491/01.02.01_60/ts_103491v010201p.pdf

#define DTS_SYNC_CORE_14BE  0x1FFFE800  
#define DTS_SYNC_CORE_14LE  0xFF1F00E8  // DTS CD - upto 5.1 on CD!
#define DTS_SYNC_CORE_16BE  0x7FFE8001  // DTS on DVD / BluRay 
#define DTS_SYNC_CORE_16LE  0xFE7F0180  

#define DTS_SYNC_EXTENTION  0x64582025  // DTS Extention Subsystem for below extentions.

#define DTS_SYNC_EXT_XCH    0x5a5a5a5a  // DTS Extension to 6.1 Channels (XCh) - in case of multiple extension streams the XCh stream is always the last.
#define DTS_SYNC_EXT_XXCH   0x47004a03  // DTS Extension to More Than 5.1 Channels (XXCh) 
#define DTS_SYNC_EXT_X96K   0x1d95f262  // DTS Extension to 96 kHz Frequency (X96k) - if a channel extension is present the X96k extension data is placed before the XCh extension data in the encoded bit stream.
#define DTS_SYNC_EXT_XBR    0x655e315e  // DTS Extension Extended Bit Rate, allow greater than 1.5 Mbps
#define DTS_SYNC_EXT_LBR    0x0a801921  // DTS Extention Low Bit Rate
#define DTS_SYNC_EXT_XLL    0x41a29547  // DTS Extention Lossless conding entention as used for DTS-HD Master Audio

#define DTS_SFREQ_COUNT 16
#define MAX_EAC3_BLOCKS 6
#define UNKNOWN_DTS_EXTENSION 255

// TrueHD dialogue_norm value that states -31 dBFS, the level decoders normalise
// to, and therefore defeats dialog normalization (same convention as AC-3)
#define THD_DIALNORM_DEFEAT 31
// Cap on the mid-stream major sync field change log, so a stream that toggles on
// every sync frame (~10/s) cannot flood the log
#define THD_MAX_FIELD_CHANGE_LOGS 32

static const uint16_t AC3Bitrates[] = {32,  40,  48,  56,  64,  80,  96,  112, 128, 160,
                                       192, 224, 256, 320, 384, 448, 512, 576, 640};
static const uint16_t AC3FSCod[] = {48000, 44100, 32000, 0};
static const uint8_t AC3BlkCod[] = {1, 2, 3, 6};
static const uint8_t AC3Channels[] = {2, 1, 2, 3, 3, 4, 4, 5};
static const uint8_t DTSChannels[] = {1, 2, 2, 2, 2, 3, 3, 4, 4, 5, 6, 6, 6, 7, 8, 8};
static const uint8_t THDChanMap[] = {2, 1, 1, 2, 2, 2, 2, 1, 1, 2, 2, 1, 1};

static bool ReadAC3DialNorm(const uint8_t* data, unsigned int size, int& attenuation);

static const uint32_t DTSSampleRates[DTS_SFREQ_COUNT] = {0,     8000,  16000, 32000, 64000,  128000,
                                                         11025, 22050, 44100, 88200, 176400, 12000,
                                                         24000, 48000, 96000, 192000};

CAEStreamParser::CAEStreamParser() : m_syncFunc(&CAEStreamParser::DetectType)
{
  av_crc_init(m_crcTrueHD, 0, 16, 0x2D, sizeof(m_crcTrueHD));
}

double CAEStreamInfo::GetDuration() const
{
  double duration = 0;
  switch (m_type)
  {
    case STREAM_TYPE_AC3:
      duration = 1536.0 / m_sampleRate;
      break;
    case STREAM_TYPE_EAC3:
      duration = 6144.0 / m_sampleRate / 4;
      break;
    case STREAM_TYPE_TRUEHD:
      int rate;
      if (m_sampleRate == 48000 || m_sampleRate == 96000 || m_sampleRate == 192000)
        rate = 192000;
      else
        rate = 176400;
      duration = 3840.0 / rate;
      break;
    case STREAM_TYPE_DTSHD_MA:
      // The XLL sample count can use a higher rate than the DTS core.
      // The IEC 61937 burst period describes the actual passthrough duration.
      if (m_dtsPeriod != 0)
        duration = static_cast<double>(m_dtsPeriod) / DTSHD_MA_CARRIER_WORD_PAIRS_PER_SECOND;
      else
        duration = (m_dtsSamplesPerFrame != 0 ? m_dtsSamplesPerFrame : 512.0) / m_sampleRate;
      break;
    case STREAM_TYPE_DTS_512:
    case STREAM_TYPE_DTSHD_CORE:
    case STREAM_TYPE_DTSHD:
      duration = 512.0 / m_sampleRate;
      break;
    case STREAM_TYPE_DTS_1024:
      duration = 1024.0 / m_sampleRate;
      break;
    case STREAM_TYPE_DTS_2048:
      duration = 2048.0 / m_sampleRate;
      break;
    default:
      CLog::Log(LOGERROR, "CAEStreamInfo::GetDuration - invalid stream type");
      break;
  }
  return duration * 1000;
}

bool CAEStreamInfo::operator==(const CAEStreamInfo& info) const
{
  if (m_type != info.m_type)
    return false;
  if (m_dataIsLE != info.m_dataIsLE)
    return false;
  if (m_repeat != info.m_repeat)
    return false;
  return true;
}

void CAEStreamParser::Reset()
{
  m_info.m_hasDialNorm = false;
  m_info.m_dialNormOriginal = 0;
  m_info.m_dialNormApplied = 0;
  m_skipBytes = 0;
  m_bufferSize = 0;
  m_needBytes = 0;

  m_hasSync = false;

  // re-log the TrueHD major sync fields after a flush/seek
  m_thdFieldsValid = false;
  m_thdFieldChanges = 0;

  // re-arm the E-AC-3 object scan: a seek can land on a stretch of the stream
  // whose dependent frames carry metadata the last stretch's did not
  m_eac3ObjectsLatched = false;
  m_eac3ScanAttempts = 0;

  // and forget what the last stretch said, so nothing is published about a
  // presentation until the stream in hand has said it again. Neither codec
  // hands on a packet before then: TrueHD cannot regain sync without the major
  // sync that carries the figures, and GetPacket() scans an E-AC-3 packet
  // before it lets it go.
  m_info.m_hasAtmos = false;
  m_info.m_atmosObjects = -1;
  m_info.m_atmosChannels = 0;
}

int CAEStreamParser::AddData(uint8_t* data,
                             unsigned int size,
                             uint8_t** buffer,
                             unsigned int* bufferSize)
{
  if (size == 0)
  {
    if (bufferSize)
      *bufferSize = 0;
    return 0;
  }

  if (m_skipBytes)
  {
    unsigned int canSkip = std::min(size, m_skipBytes);
    unsigned int room = sizeof(m_buffer) - m_bufferSize;
    unsigned int copy = std::min(room, canSkip);

    memcpy(m_buffer + m_bufferSize, data, copy);
    m_bufferSize += copy;
    m_skipBytes -= copy;

    if (m_skipBytes)
    {
      if (bufferSize)
        *bufferSize = 0;
      return copy;
    }

    GetPacket(buffer, bufferSize);
    return copy;
  }
  else
  {
    unsigned int consumed = 0;
    unsigned int offset = 0;
    unsigned int room = sizeof(m_buffer) - m_bufferSize;
    while (true)
    {
      if (!size)
      {
        if (bufferSize)
          *bufferSize = 0;
        return consumed;
      }

      unsigned int copy = std::min(room, size);
      memcpy(m_buffer + m_bufferSize, data, copy);
      m_bufferSize += copy;
      consumed += copy;
      data += copy;
      size -= copy;
      room -= copy;

      if (m_needBytes > m_bufferSize)
        continue;

      m_needBytes = 0;
      offset = (this->*m_syncFunc)(m_buffer, m_bufferSize);

      if (m_hasSync)
        break;
      else
      {
        // lost sync
        m_syncFunc = &CAEStreamParser::DetectType;
        m_info.m_type = CAEStreamInfo::STREAM_TYPE_NULL;
        m_info.m_repeat = 1;
        m_info.m_hasDialNorm = false;

        // if the buffer is full, or the offset < the buffer size
        if (m_bufferSize == sizeof(m_buffer) || offset < m_bufferSize)
        {
          m_bufferSize -= offset;
          room += offset;
          memmove(m_buffer, m_buffer + offset, m_bufferSize);
        }
      }
    }

    // if we got here, we acquired sync on the buffer

    // align the buffer
    if (offset)
    {
      m_bufferSize -= offset;
      memmove(m_buffer, m_buffer + offset, m_bufferSize);
    }

    // bytes to skip until the next packet
    m_skipBytes = std::max(0, static_cast<int>(m_fsize) - static_cast<int>(m_bufferSize));
    if (m_skipBytes)
    {
      if (bufferSize)
        *bufferSize = 0;
      return consumed;
    }

    if (!m_needBytes)
      GetPacket(buffer, bufferSize);
    else if (bufferSize)
      *bufferSize = 0;

    return consumed;
  }
}

void CAEStreamParser::GetPacket(uint8_t** buffer, unsigned int* bufferSize)
{
  // Every path to a finished packet comes through here, and only here is the
  // whole of it known to be in the buffer
  // An isolated AC3 core on an EAC3 track cannot rule out a later JOC dependent.
  bool canDefeatAC3 = m_defeatEAC3AtmosDialNorm ||
                     (!m_eac3IsJOC && !m_eac3JOCSignaled &&
                      !(m_eac3Track && m_info.m_type == CAEStreamInfo::STREAM_TYPE_AC3));
  if (m_info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3)
  {
    ScanEAC3Objects(m_buffer, m_fsize);
    canDefeatAC3 = CanDefeatEAC3DialNorm(m_buffer, m_fsize);
  }

  // if the caller wants the packet
  if (buffer)
  {
    // if it is dtsHD and we only want the core, just fetch that
    unsigned int size = m_fsize;
    if (m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_CORE)
      size = m_coreSize;

    const bool ac3 = m_info.m_type == CAEStreamInfo::STREAM_TYPE_AC3 ||
                     m_info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3;
    if (m_info.m_type != CAEStreamInfo::STREAM_TYPE_TRUEHD)
      m_info.m_hasDialNorm = false;
    if (ac3)
      m_info.m_hasDialNorm = ReadAC3DialNorm(m_buffer, size, m_info.m_dialNormOriginal);

    // Defeat AC-3/E-AC-3 dialnorm on the full frame before copying out
    if (m_defeatAC3DialNorm &&
        (m_info.m_type == CAEStreamInfo::STREAM_TYPE_AC3 ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3))
    {
      if (canDefeatAC3)
      {
        DefeatAC3DialNorm(m_buffer, size);
      }
      else if (!m_eac3DialNormSkipLogged)
      {
        CLog::Log(LOGINFO,
                  "CAEStreamParser::GetPacket - Skipping AC3/E-AC3 DialNorm defeat: "
                  "Atmos detected or BSI unclassified; original metadata retained");
        m_eac3DialNormSkipLogged = true;
      }
    }

    // Describe the bytes actually emitted, rather than the requested setting.
    if (ac3 && m_info.m_hasDialNorm)
      m_info.m_hasDialNorm = ReadAC3DialNorm(m_buffer, size, m_info.m_dialNormApplied);

    // Defeat DTS / DTS-HD dialnorm on the full frame before copying out
    if (m_defeatDTSDialNorm &&
        (m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTS_512 ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTS_1024 ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTS_2048 ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_CORE ||
         m_info.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA))
    {
      DefeatDTSDialNorm(m_buffer, size);
    }

    // make sure the buffer is allocated and big enough
    if (!*buffer || !bufferSize || *bufferSize < size)
    {
      delete[] * buffer;
      *buffer = new uint8_t[size];
    }

    // copy the data into the buffer and update the size
    memcpy(*buffer, m_buffer, size);
    if (bufferSize)
      *bufferSize = size;
  }

  // remove the parsed data from the buffer
  m_bufferSize -= m_fsize;
  memmove(m_buffer, m_buffer + m_fsize, m_bufferSize);
  m_fsize = 0;
  m_coreSize = 0;
}

// SYNC FUNCTIONS

// This function looks for sync words across the types in parallel, and only does an exhaustive
// test if it finds a syncword. Once sync has been established, the relevant sync function sets
// m_syncFunc to itself. This function will only be called again if total sync is lost, which
// allows is to switch stream types on the fly much like a real receiver does.
unsigned int CAEStreamParser::DetectType(uint8_t* data, unsigned int size)
{
  unsigned int skipped = 0;
  unsigned int possible = 0;

  while (size > 8)
  {
    // DTS Sync Header check
    unsigned int header = data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];

    // if it could be DTS
    if ((m_syncFamily == SyncFamily::Any || m_syncFamily == SyncFamily::DTS) &&
        (header == DTS_SYNC_CORE_14BE || header == DTS_SYNC_CORE_14LE ||
         header == DTS_SYNC_CORE_16BE || header == DTS_SYNC_CORE_16LE))
    {
      unsigned int skip = SyncDTS(data, size);
      if (m_hasSync || m_needBytes)
        return skipped + skip;
      else {
        possible = skipped;
      }
    }

    // if it could be AC3
    if ((m_syncFamily == SyncFamily::Any || m_syncFamily == SyncFamily::AC3) &&
        data[0] == 0x0b && data[1] == 0x77)
    {
      unsigned int skip = SyncAC3(data, size);
      if (m_hasSync || m_needBytes)
        return skipped + skip;
      else
        possible = skipped;
    }

    // if it could be TrueHD
    if ((m_syncFamily == SyncFamily::Any || m_syncFamily == SyncFamily::TrueHD) &&
        data[4] == 0xf8 && data[5] == 0x72 && data[6] == 0x6f && data[7] == 0xba)
    {
      unsigned int skip = SyncTrueHD(data, size);
      if (m_hasSync || m_needBytes)
        return skipped + skip;
      else
        possible = skipped;
    }

    // move along one byte
    --size;
    ++skipped;
    ++data;
  }

  return possible ? possible : skipped;
}

// ETSI TS 102 366, table 4.13. AC-3 frame sizes are in 16-bit words.
static unsigned int AC3_FrameSizeWords(uint8_t rateAndSizeCodes)
{
  const unsigned int sizeCode = rateAndSizeCodes & 0x3F;
  if (sizeCode > 37)
    return 0;

  const unsigned int bitRate = AC3Bitrates[sizeCode >> 1];
  switch (rateAndSizeCodes >> 6)
  {
    case 0: // 48 kHz
      return bitRate * 2;
    case 1: // 44.1 kHz, alternating frame sizes
      return 320 * bitRate / 147 + (sizeCode & 1);
    case 2: // 32 kHz
      return bitRate * 3;
    default:
      return 0;
  }
}

// ---------------------------------------------------------------------------
// AC-3 / E-AC-3 CRC-16 helpers for dialnorm defeat
// Reference: FFmpeg libavcodec/ac3enc.c (GPL-2.0-or-later)
// ---------------------------------------------------------------------------
#define AC3_CRC16_POLY ((1 << 0) | (1 << 2) | (1 << 15) | (1 << 16))

static inline uint16_t ac3_bswap16(uint16_t x) { return (x >> 8) | (x << 8); }

static unsigned int AC3_mul_poly(unsigned int a, unsigned int b, unsigned int poly)
{
  unsigned int c = 0;
  while (a)
  {
    if (a & 1) c ^= b;
    a >>= 1;
    b <<= 1;
    if (b & (1 << 16)) b ^= poly;
  }
  return c;
}

static unsigned int AC3_pow_poly(unsigned int a, unsigned int n, unsigned int poly)
{
  unsigned int r = 1;
  while (n)
  {
    if (n & 1) r = AC3_mul_poly(r, a, poly);
    a = AC3_mul_poly(a, a, poly);
    n >>= 1;
  }
  return r;
}

// Parse the 5-bit dialnorm field from an AC-3 BSI header.
// Returns the raw 5-bit value (0-31). The effective level is (raw - 31) dB,
// i.e. 0 = -31 dB, 1 = -30 dB, ..., 31 = 0 dB. Position depends on acmod.
static uint8_t AC3_ParseDialnorm(const uint8_t* data, uint8_t acmod)
{
  // Compute extra conditional bits between acmod and lfeon
  unsigned int extra = 0;
  if ((acmod & 0x1) && (acmod != 0x1)) extra += 2; // cmixlev
  if (acmod & 0x4) extra += 2;                     // surmixlev
  if (acmod == 0x2) extra += 2;                     // dsurmod

  // dialnorm starts at bit (4 + extra) from byte 6 MSB
  // Read bytes 6,7,8 as a 24-bit big-endian value
  uint32_t bits = (static_cast<uint32_t>(data[6]) << 16) |
                  (static_cast<uint32_t>(data[7]) << 8)  | data[8];
  unsigned int shift = 24 - (4 + extra) - 5; // = 15 - extra
  return (bits >> shift) & 0x1F;
}

// Read the primary program's encoded attenuation from a completed syncframe.
static bool ReadAC3DialNorm(const uint8_t* data, unsigned int size, int& attenuation)
{
  if (size < 9 || data[0] != 0x0B || data[1] != 0x77)
    return false;

  const uint8_t bsid = data[5] >> 3;
  uint8_t raw = 0;
  if (bsid <= 10)
  {
    const uint8_t acmod = data[6] >> 5;
    // Dual mono has separate normalization for each program; one value would
    // misrepresent it. Reserved zero values are also deliberately unknown.
    if (acmod == 0)
      return false;
    raw = AC3_ParseDialnorm(data, acmod);
  }
  else if (bsid <= 16)
  {
    const uint8_t strmtyp = data[2] >> 6;
    const uint8_t substream = (data[2] >> 3) & 7;
    const uint8_t acmod = (data[4] >> 1) & 7;
    if (size < 10 || strmtyp == 1 || strmtyp == 3 || substream != 0 || acmod == 0)
      return false;
    raw = ((data[5] & 7) << 2) | (data[6] >> 6);
  }
  else
    return false;

  if (raw == 0)
    return false;
  attenuation = raw - 31;
  return true;
}

// Set the 5-bit dialnorm field in an AC-3 BSI header to a given value.
static void AC3_SetDialnorm(uint8_t* data, uint8_t acmod, uint8_t value)
{
  unsigned int extra = 0;
  if ((acmod & 0x1) && (acmod != 0x1)) extra += 2;
  if (acmod & 0x4) extra += 2;
  if (acmod == 0x2) extra += 2;

  uint32_t bits = (static_cast<uint32_t>(data[6]) << 16) |
                  (static_cast<uint32_t>(data[7]) << 8)  | data[8];
  unsigned int shift = 15 - extra;
  bits = (bits & ~(0x1FU << shift)) | (static_cast<uint32_t>(value & 0x1F) << shift);
  data[6] = (bits >> 16) & 0xFF;
  data[7] = (bits >> 8) & 0xFF;
  data[8] = bits & 0xFF;
}

void CAEStreamParser::DefeatAC3DialNorm(uint8_t* data, unsigned int size)
{
  const AVCRC* crc_table = av_crc_get_table(AV_CRC_16_ANSI);
  unsigned int offset = 0;

  while (offset + 8 <= size)
  {
    // Each sub-frame must start with AC-3 sync word
    if (data[offset] != 0x0B || data[offset + 1] != 0x77) break;

    uint8_t* frame = data + offset;
    uint8_t bsid = frame[5] >> 3;
    unsigned int frame_bytes = 0;

    if (bsid <= 10)
    {
      // AC-3
      frame_bytes = AC3_FrameSizeWords(frame[4]) * 2;
      if (frame_bytes == 0 || frame_bytes > size - offset)
        break;

      uint8_t acmod = frame[6] >> 5;
      uint8_t dn = AC3_ParseDialnorm(frame, acmod);
      if (dn == 31)
      {
        // Already 0 dB (no normalization), nothing to defeat
        offset += frame_bytes;
        continue;
      }

      // Set dialnorm to 31 (= 0 dB, defeats normalization)
      AC3_SetDialnorm(frame, acmod, 31);

      // Recompute CRC-1 (covers first 5/8 of frame)
      unsigned int frame_size_58 = ((frame_bytes >> 2) + (frame_bytes >> 4)) << 1;
      uint16_t crc1 = ac3_bswap16(
        static_cast<uint16_t>(av_crc(crc_table, 0, frame + 4, frame_size_58 - 4)));
      unsigned int crc_inv = AC3_pow_poly((AC3_CRC16_POLY >> 1), (8 * frame_size_58) - 16, AC3_CRC16_POLY);
      crc1 = static_cast<uint16_t>(AC3_mul_poly(crc_inv, crc1, AC3_CRC16_POLY));
      frame[2] = (crc1 >> 8) & 0xFF;
      frame[3] = crc1 & 0xFF;

      // Recompute CRC-2 (covers second segment; first segment CRC is 0 so we start fresh)
      uint16_t crc2 = ac3_bswap16(
        static_cast<uint16_t>(av_crc(crc_table, 0, frame + frame_size_58, frame_bytes - frame_size_58 - 2)));
      if (crc2 == 0x0B77)
      {
        frame[frame_bytes - 3] ^= 0x1;
        crc2 ^= 0x8005;
      }
      frame[frame_bytes - 2] = (crc2 >> 8) & 0xFF;
      frame[frame_bytes - 1] = crc2 & 0xFF;
    }
    else if (bsid <= 16)
    {
      // E-AC-3
      uint8_t strmtyp = frame[2] >> 6;
      unsigned int framewords = (((frame[2] & 0x7) << 8) | frame[3]) + 1;
      frame_bytes = framewords * 2;
      if (offset + frame_bytes > size) break;

      // Skip dependent substreams (strmtyp=1) — they carry JOC/Atmos extension
      // data and their dialnorm is irrelevant for object audio rendering
      if (strmtyp == 1)
      {
        offset += frame_bytes;
        continue;
      }

      // Need at least 10 bytes: sync(2) + BSI through byte 6(5) + data(1) + CRC(2)
      if (frame_bytes < 10)
      {
        offset += frame_bytes;
        continue;
      }

      // dialnorm: byte 5 bits[2:0] (MSBs) + byte 6 bits[7:6] (LSBs)
      uint8_t dn = ((frame[5] & 0x07) << 2) | ((frame[6] >> 6) & 0x03);
      if (dn == 31)
      {
        // Already 0 dB (no normalization), nothing to defeat
        offset += frame_bytes;
        continue;
      }

      // Save original bytes, then set dialnorm to 31 (= 0 dB, no normalization)
      uint8_t old5 = frame[5];
      uint8_t old6 = frame[6];
      frame[5] |= 0x07;
      frame[6] |= 0xC0;

      // Update CRC using delta method — XOR the existing CRC with the CRC change
      // caused by the dialnorm modification. This preserves the original encoder's
      // CRC algorithm (init value, etc.) which a from-scratch recomputation may not.
      // CRC linearity: CRC_I(new) = CRC_I(old) XOR CRC_0(old XOR new)
      uint8_t delta[2] = {static_cast<uint8_t>(old5 ^ frame[5]),
                          static_cast<uint8_t>(old6 ^ frame[6])};
      // Delta bytes are at offsets 3,4 in the CRC data region (frame[2..frame_bytes-3]).
      // Leading zeros from init=0 produce CRC=0, so start directly with delta bytes.
      uint32_t dcrc = av_crc(crc_table, 0, delta, 2);
      // Advance CRC state through the remaining zero bytes after the delta
      for (unsigned int i = 0; i < frame_bytes - 9; i++)
        dcrc = crc_table[(uint8_t)dcrc] ^ (dcrc >> 8);

      uint16_t old_crc = (static_cast<uint16_t>(frame[frame_bytes - 2]) << 8) |
                          frame[frame_bytes - 1];
      uint16_t new_crc = old_crc ^ ac3_bswap16(static_cast<uint16_t>(dcrc));
      if (new_crc == 0x0B77)
      {
        frame[frame_bytes - 3] ^= 0x01;
        new_crc ^= 0x8005;
      }
      frame[frame_bytes - 2] = (new_crc >> 8) & 0xFF;
      frame[frame_bytes - 1] = new_crc & 0xFF;
    }
    else break;

    offset += frame_bytes;
  }
}

// ---------------------------------------------------------------------------
// DTS dialnorm defeat — core DNG (4-bit) + DTS-HD extension-substream asset
// nuDialNormCode (5-bit). Core gain is -DIALNORM dB for VERNUM 7 and
// -(16 + DIALNORM) dB for VERNUM 6; defeat requires VERNUM 7 and DIALNORM 0.
// EXSS gain is -nuDialNormCode dB, so 0 defeats it. Layout per ETSI TS 102 114; the
// extension-substream header is protected by a CRC-16-CCITT (poly 0x1021,
// init 0xFFFF) over EXSS bytes [5, headerSize). Validated against eac3to v3.62
// and real DTS-HD MA streams. Only the 16-bit big-endian core is handled; the
// 14-bit and little-endian packings are left untouched rather than risk damage.
// ---------------------------------------------------------------------------
struct AudioBitReader
{
  const uint8_t* data;
  unsigned int pos;   /* absolute bit index into data */
  unsigned int limit; /* one past the last readable bit index */
  bool ok = true;

  bool Skip(unsigned int n)
  {
    if (!ok || n > limit || pos > limit - n)
    {
      ok = false;
      return false;
    }
    pos += n;
    return true;
  }

  /* At most 32 bits; anything longer is a skip, never a value. */
  uint32_t Read(unsigned int n)
  {
    if (n > 32 || !Skip(n))
    {
      ok = false;
      return 0;
    }

    uint32_t v = 0;
    for (unsigned int bit = pos - n; bit < pos; ++bit)
      v = (v << 1) | ((data[bit >> 3] >> (7 - (bit & 7))) & 1);
    return v;
  }
};

static inline void DTS_WriteBits(uint8_t* d, unsigned int pos, unsigned int n, uint32_t value)
{
  for (unsigned int i = 0; i < n; ++i)
  {
    const uint8_t mask = 1 << (7 - ((pos + i) & 7));
    if ((value >> (n - 1 - i)) & 1)
      d[(pos + i) >> 3] |= mask;
    else
      d[(pos + i) >> 3] &= ~mask;
  }
}

static inline unsigned int DTS_PopCount(uint32_t x)
{
  unsigned int c = 0;
  for (; x; x >>= 1)
    c += x & 1;
  return c;
}

// CRC-16-CCITT (poly 0x1021, init 0xFFFF, MSB-first) — the DTS extension-substream
// header CRC. Implemented locally: Kodi's libavutil does not ship the
// AV_CRC_16_CCITT table, so av_crc()/av_crc_get_table() returned an invalid CRC on
// device, corrupting the recomputed header and muting DTS-HD MA on strict AVRs.
static inline uint16_t DTS_CRC16_CCITT(const uint8_t* d, unsigned int len)
{
  uint16_t crc = 0xFFFF;
  for (unsigned int i = 0; i < len; ++i)
  {
    crc ^= static_cast<uint16_t>(d[i]) << 8;
    for (int b = 0; b < 8; ++b)
      crc = (crc & 0x8000) ? static_cast<uint16_t>((crc << 1) ^ 0x1021)
                           : static_cast<uint16_t>(crc << 1);
  }
  return crc;
}

void CAEStreamParser::DefeatDTSDialNorm(uint8_t* data, unsigned int size)
{
  if (size < 16)
    return;

  // Only the 16-bit big-endian DTS core is handled (the DTS-HD MA / passthrough
  // case). The 14-bit and little-endian packings interleave bytes differently;
  // leave them untouched rather than risk corrupting the bitstream.
  const uint32_t sync = (static_cast<uint32_t>(data[0]) << 24) |
                        (static_cast<uint32_t>(data[1]) << 16) |
                        (static_cast<uint32_t>(data[2]) << 8) | data[3];
  if (sync != DTS_SYNC_CORE_16BE)
    return;

  // --- core header: DNG (4-bit), after FILTS/VERNUM/CHIST/PCMR/SUMF/SUMS ---
  AudioBitReader core{data, 32, size * 8};
  core.Read(1);                       // FTYPE
  core.Read(5);                       // deficit sample count
  const unsigned int cpf = core.Read(1);
  core.Read(7);                       // NBLKS
  const unsigned int fsize = core.Read(14) + 1;
  core.Read(6 + 4 + 5);               // AMODE, SFREQ, RATE
  core.Read(1 + 1 + 1 + 1 + 1);       // FIXED, DYNF, TIMEF, AUXF, HDCD
  core.Read(3 + 1 + 1 + 2 + 1);       // EXT_AUDIO_ID/AUDIO, ASPF, LFF, HFLAG
  if (cpf)
    core.Read(16);                    // header CRC (HCRC)
  core.Read(1);                       // FILTS
  const unsigned int vernumPos = core.pos;
  const unsigned int vernum = core.Read(4);
  core.Read(2 + 3 + 1 + 1);           // CHIST, PCMR, SUMF, SUMS
  const unsigned int dngPos = core.pos;
  const unsigned int dng = core.Read(4);

  if (!core.ok || fsize > size || fsize * 8 < core.pos)
    return;

  // Zero the core DNG only when there is no core header CRC (cpf == 0) — this
  // holds for every DTS-HD MA stream. With cpf == 1 an HCRC recompute would be
  // required, so leave the core untouched in that (rare) case.
  // ETSI TS 102 114, Table 5-20: VERNUM 6 has no zero-gain DIALNORM value.
  // Convert it to version 7 even when DIALNORM is already zero (-16 dB).
  // For other versions this field is unspecified and must be left untouched.
  if (cpf == 0 && (vernum == 6 || (vernum == 7 && dng != 0)))
  {
    if (vernum == 6)
      DTS_WriteBits(data, vernumPos, 4, 7);
    DTS_WriteBits(data, dngPos, 4, 0);
  }

  // --- DTS-HD extension substream: asset-descriptor nuDialNormCode (5-bit) ---
  if (fsize + 4 > size)
    return;
  const unsigned int exss = fsize;
  const uint32_t exssSync = (static_cast<uint32_t>(data[exss]) << 24) |
                            (static_cast<uint32_t>(data[exss + 1]) << 16) |
                            (static_cast<uint32_t>(data[exss + 2]) << 8) | data[exss + 3];
  if (exssSync != DTS_SYNC_EXTENTION)
    return;

  uint8_t* eb = data + exss;
  AudioBitReader extension{eb, 32, (size - exss) * 8};                             // skip the 32-bit sync
  extension.Read(8);                          // nuUserDefinedBits
  const unsigned int nExtSSIndex = extension.Read(2);
  const unsigned int bHeaderSizeType = extension.Read(1);
  const unsigned int nBitsHdr = bHeaderSizeType ? 12 : 8;
  const unsigned int nBitsFsize = bHeaderSizeType ? 20 : 16;
  const unsigned int headerSize = extension.Read(nBitsHdr) + 1;
  if (!extension.ok || headerSize > size - exss || headerSize < 7)
    return;

  // Safety gate: only proceed if the existing EXSS header CRC validates. This
  // confirms we parsed the header layout correctly for this particular stream
  // (and matches FFmpeg's ff_dca_check_crc); on any mismatch we leave the frame
  // untouched, so an unexpected variant can never be corrupted.
  if (DTS_CRC16_CCITT(eb + 5, headerSize - 5) != 0)
    return;

  extension.limit = (headerSize - 2) * 8; // exclude the stored CRC
  extension.Read(nBitsFsize);                 // nuExtSSFsize
  const unsigned int staticFields = extension.Read(1);
  unsigned int numAssets = 1;
  if (staticFields)
  {
    extension.Read(2 + 3);                    // nuRefClockCode, frame duration
    if (extension.Read(1))                    // bTimeStampFlag
    {
      extension.Read(32);
      extension.Read(4);
    }
    const unsigned int numAudioPresnt = extension.Read(3) + 1;
    numAssets = extension.Read(3) + 1;
    if (numAudioPresnt > 8)
      return;
    uint32_t masks[8] = {0};
    for (unsigned int i = 0; i < numAudioPresnt; ++i)
      masks[i] = extension.Read(nExtSSIndex + 1);
    for (unsigned int i = 0; i < numAudioPresnt; ++i)
      for (unsigned int ss = 0; ss < nExtSSIndex + 1u; ++ss)
        if ((masks[i] >> ss) & 1)
          extension.Read(8);
    if (extension.Read(1))                    // bMixMetadataEnbl — too complex; bail
      return;
  }
  for (unsigned int i = 0; i < numAssets; ++i)
    extension.Read(nBitsFsize);               // nuAssetFsize[i]

  // First (primary) audio-asset descriptor. DTS-HD MA / DTS:X carry a single
  // asset; a rare multi-asset stream would only have its first asset defeated.
  const unsigned int assetStart = extension.pos;
  const unsigned int assetBits = (extension.Read(9) + 1) * 8;
  if (!extension.ok)
    return;
  extension.limit = std::min(extension.limit, assetStart + assetBits);
  extension.Read(3);                          // nuAssetIndex
  if (staticFields)
  {
    if (extension.Read(1)) extension.Read(4);   // asset type descriptor
    if (extension.Read(1)) extension.Read(24);  // language descriptor
    if (extension.Read(1))                            // info text
      extension.Skip((extension.Read(10) + 1) * 8);
    extension.Read(5);                        // nuBitResolution
    extension.Read(4);                        // nuMaxSampleRate
    const unsigned int nch = extension.Read(8) + 1;   // nuTotalNumChs
    if (extension.Read(1))                    // bOne2OneMapChannels2Speakers
    {
      if (nch > 2) extension.Read(1);         // bEmbeddedStereoFlag
      if (nch > 6) extension.Read(1);         // bEmbeddedSixChFlag
      unsigned int w = 0;
      if (extension.Read(1))                  // bSpkrMaskEnabled
      {
        w = (extension.Read(2) + 1) * 4;
        extension.Read(w);                    // nuSpkrActivityMask
      }
      const unsigned int nremap = extension.Read(3);
      if (nremap > 8)
        return;
      uint32_t layouts[8] = {0};
      for (unsigned int i = 0; i < nremap; ++i)
        layouts[i] = extension.Read(w);
      for (unsigned int i = 0; i < nremap; ++i)
      {
        const unsigned int ndec = extension.Read(5) + 1;
        const unsigned int nspk = DTS_PopCount(layouts[i]);
        for (unsigned int c = 0; c < nspk; ++c)
        {
          const unsigned int ncoef = DTS_PopCount(extension.Read(ndec));
          for (unsigned int k = 0; k < ncoef; ++k)
            extension.Read(5);
        }
      }
    }
    else
      extension.Read(3);                      // nuRepresentationType
  }
  if (extension.Read(1))                      // bDRCCoefPresent
    extension.Read(8);                        // nuDRCCode
  if (!extension.Read(1))                     // bDialNormPresent
    return;
  const unsigned int dnPos = extension.pos;
  if (extension.Read(5) == 0)                 // nuDialNormCode already 0
    return;

  // Zero nuDialNormCode and recompute the EXSS header CRC over [5, headerSize-2).
  DTS_WriteBits(eb, dnPos, 5, 0);
  const uint16_t crc = DTS_CRC16_CCITT(eb + 5, headerSize - 2 - 5);
  eb[headerSize - 2] = (crc >> 8) & 0xFF;
  eb[headerSize - 1] = crc & 0xFF;
}

enum class EAC3AtmosStatus
{
  Unknown,
  NotSignaled,
  Signaled
};

// Walk BSI, not coded audio: addbsi's extension type A identifies JOC independently
// of the demux profile and the bounded object-count scan.
static EAC3AtmosStatus EAC3_ReadAtmosStatus(const uint8_t* data, unsigned int size)
{
  if (size < 8 || (data[5] >> 3) < 11 || (data[5] >> 3) > 16)
    return EAC3AtmosStatus::Unknown;

  const unsigned int streamType = data[2] >> 6;
  if (streamType == 3)
    return EAC3AtmosStatus::Unknown;

  AudioBitReader br{data, 32, size * 8};
  const unsigned int fscod = br.Read(2);
  const unsigned int rateCode = br.Read(2);
  if (fscod == 3 && rateCode == 3)
    return EAC3AtmosStatus::Unknown;
  const unsigned int blocks = fscod == 3 ? 6 : AC3BlkCod[rateCode];
  const unsigned int acmod = br.Read(3);
  const bool lfe = br.Read(1) != 0;
  br.Skip(5); // bsid
  const unsigned int programs = acmod == 0 ? 2 : 1;
  for (unsigned int program = 0; program < programs; ++program)
  {
    br.Skip(5); // dialnorm
    if (br.Read(1))
      br.Skip(8); // compr
  }
  if (streamType == 1 && br.Read(1))
    br.Skip(16);
  if (br.Read(1)) // mixmdate
  {
    if (acmod > 2)
    {
      br.Skip(2);
      if (acmod & 1)
        br.Skip(6);
      if (acmod & 4)
        br.Skip(6);
    }
    if (lfe && br.Read(1))
      br.Skip(5);
    if (streamType == 0)
    {
      for (unsigned int program = 0; program < programs; ++program)
      {
        if (br.Read(1))
          br.Skip(6);
      }
      if (br.Read(1))
        br.Skip(6);
      const unsigned int mixdef = br.Read(2);
      if (mixdef == 1)
        br.Skip(5);
      else if (mixdef == 2)
        br.Skip(12);
      else if (mixdef == 3)
        br.Skip((br.Read(5) + 2) * 8);
      if (acmod < 2)
      {
        for (unsigned int program = 0; program < programs; ++program)
        {
          if (br.Read(1))
            br.Skip(14);
        }
      }
      if (br.Read(1))
      {
        for (unsigned int block = 0; block < blocks; ++block)
        {
          if (blocks == 1 || br.Read(1))
            br.Skip(5);
        }
      }
    }
  }
  if (br.Read(1)) // infomdate
  {
    br.Skip(5);
    if (acmod == 2)
      br.Skip(4);
    if (acmod >= 6)
      br.Skip(2);
    for (unsigned int program = 0; program < programs; ++program)
    {
      if (br.Read(1))
        br.Skip(8);
    }
    if (fscod != 3)
      br.Skip(1);
  }
  if (streamType == 0 && blocks != 6)
    br.Skip(1);
  if (streamType == 2 && (blocks == 6 || br.Read(1)))
    br.Skip(6);
  if (!br.Read(1)) // addbsie
    return br.ok ? EAC3AtmosStatus::NotSignaled : EAC3AtmosStatus::Unknown;
  const unsigned int bytes = br.Read(6) + 1;
  const unsigned int flags = br.Read(8);
  br.Skip((bytes - 1) * 8);
  if (!br.ok || ((flags & 1) && bytes < 2))
    return EAC3AtmosStatus::Unknown;
  return flags & 1 ? EAC3AtmosStatus::Signaled : EAC3AtmosStatus::NotSignaled;
}

/* Channels each bit of bed_channel_assignment_mask stands for, and the object
   counts of the intermediate spatial formats. Both tables are transcribed from
   harletty-bridge (eac3/src/eac3dec/metadata.rs STANDARD_BED_CHANNELS and
   ISF_OBJECT_COUNT), a decoder that positions these objects for real. */
static const uint8_t ATMOS_STD_BED_WIDTH[10] = {2, 1, 1, 2, 2, 2, 2, 2, 2, 1};
static const uint8_t ATMOS_ISF_OBJECTS[6] = {4, 8, 10, 14, 15, 30};

/* program_assignment(), the block that says how a Dolby Atmos presentation is
   laid out. Field layout and, crucially, the object arithmetic follow
   harletty-bridge (eac3/src/eac3dec/metadata.rs parse_program_assignment).

   Returns the number of bed (static) and ISF objects the program carries, or -1
   if the block could not be parsed. The caller subtracts that from the total
   element count to get the dynamic objects, which is the one model this format
   uses in every branch: the presentation declares how many elements it holds,
   the bed is the static part of them, and the remainder move.

   MediaInfoLib reads the content_description bit 2 field as an explicit
   num_dynamic_objects and reports zero when the bit is clear. harletty reads the
   same five bits as room_or_screen_anchored_objects and derives the count by
   subtraction instead. They cannot both be right, and harletty is followed here:
   its model is the same in both branches where MediaInfo's switches, it accounts
   for ISF objects that MediaInfo ignores, and it is what a renderer that places
   these objects audibly depends on. */
static int Atmos_ParseProgramAssignment(AudioBitReader& br)
{
  if (br.Read(1)) /* b_dyn_object_only_program */
  {
    const bool lfePresent = br.Read(1) != 0;
    if (!br.ok)
      return -1;

    /* the LFE is the only bed channel such a program can carry */
    return lfePresent ? 1 : 0;
  }

  const uint32_t contentDescription = br.Read(4);
  int bedOrIsfObjects = 0;

  if (contentDescription & 0x1) /* bed instance(s) present */
  {
    br.Read(1); /* b_bed_object_chan_distribute */
    uint32_t bedInstances = 1;
    if (br.Read(1)) /* b_multiple_bed_instances_present */
      bedInstances = br.Read(3) + 2;

    for (uint32_t bed = 0; bed < bedInstances && br.ok; ++bed)
    {
      if (br.Read(1)) /* b_lfe_only */
      {
        ++bedOrIsfObjects;
        continue;
      }

      /* The mask arrives most significant bit first, and its most significant
         bit is the LAST entry of the channel table, not the first: harletty
         fills its bit vector back to front (metadata.rs read_bit_vec, index
         counts down) before indexing STANDARD_BED_CHANNELS. Walking the table
         backwards as the bits arrive is the same mapping without the vector. */
      if (br.Read(1)) /* b_standard_chan_assign */
      {
        for (unsigned int i = 0; i < 10; ++i)
          if (br.Read(1))
            bedOrIsfObjects += ATMOS_STD_BED_WIDTH[9 - i];
      }
      else
      {
        for (unsigned int i = 0; i < 17; ++i)
          if (br.Read(1))
            ++bedOrIsfObjects;
      }
    }
  }

  if (contentDescription & 0x2) /* intermediate spatial format */
  {
    const uint32_t isfIndex = br.Read(3);
    if (!br.ok || isfIndex >= 6)
      return -1;
    bedOrIsfObjects += ATMOS_ISF_OBJECTS[isfIndex];
  }

  if (contentDescription & 0x4)
  {
    /* room_or_screen_anchored_objects: already inside the element total, so it
       is stepped over rather than counted. */
    if (br.Read(5) == 0x1F)
      br.Read(7);
  }

  if (contentDescription & 0x8)
  {
    const uint32_t reservedBytes = br.Read(4) + 1;
    br.Skip(reservedBytes * 8);
  }

  return br.ok ? bedOrIsfObjects : -1;
}

/* Dynamic objects in a presentation holding elementCount elements in total. */
static int Atmos_DynamicObjects(AudioBitReader& br, int elementCount)
{
  const int bedOrIsfObjects = Atmos_ParseProgramAssignment(br);
  if (bedOrIsfObjects < 0 || elementCount < 0)
    return -1;

  return std::max(0, elementCount - bedOrIsfObjects);
}

/* The escape-coded integer emdf uses for every variable-width field. Reading
   past the end latches failure in the reader, which ends the loop. */
static uint32_t Atmos_VariableBits(AudioBitReader& br, unsigned int n)
{
  uint32_t value = 0;
  for (unsigned int guard = 0; guard < 8 && br.ok; ++guard)
  {
    value += br.Read(n);
    if (!br.Read(1))
      return value;
    value <<= n;
    value += (1u << n);
  }
  br.ok = false;
  return 0;
}

/* emdf_payload_config(). Returns false on the one field whose value is fixed -
   a set codecdatae means this is not a container we understand, which is also
   what makes it useful for rejecting a chance syncword match. */
static bool Atmos_SkipEmdfPayloadConfig(AudioBitReader& br)
{
  const bool smpOffsetPresent = br.Read(1) != 0;
  if (smpOffsetPresent)
    br.Skip(12);

  if (br.Read(1)) /* duration present */
    Atmos_VariableBits(br, 11);
  if (br.Read(1)) /* group id present */
    Atmos_VariableBits(br, 2);
  if (br.Read(1)) /* codec data present - must not be */
    return false;

  if (!br.Read(1)) /* discard_unknown_payload */
  {
    bool frameAligned = false;
    if (!smpOffsetPresent)
    {
      frameAligned = br.Read(1) != 0;
      if (frameAligned)
        br.Skip(2);
    }
    if (smpOffsetPresent || frameAligned)
      br.Skip(7);
  }

  return br.ok;
}

/* object_audio_metadata_payload(), as far as the object count. Everything past
   program_assignment() describes where the objects are, which we do not need.

   object_count is the presentation's element total, the same figure TrueHD
   states as 16ch_channel_count: how many elements the program holds, of which
   the bed is the static part. It is reported alongside the objects because the
   difference between the two is the only description of that bed either format
   gives. */
static int Atmos_ParseOamdObjects(AudioBitReader& br, int& elements)
{
  uint32_t version = br.Read(2);
  if (version == 3)
    version += br.Read(3);
  if (!br.ok || version != 0)
    return -1;

  int objectCount = static_cast<int>(br.Read(5)) + 1;
  if (objectCount == 32)
    objectCount += static_cast<int>(br.Read(7));
  if (!br.ok)
    return -1;

  const int objects = Atmos_DynamicObjects(br, objectCount);
  if (objects >= 0)
    elements = objectCount;
  return objects;
}

/* Try to read a whole emdf container starting at syncBit, and return the object
   count of its OAMD payload.
 
   The container is walked to its end even after the OAMD payload is found,
   because reaching the terminator coherently is what distinguishes a real
   container from a chance match on a sixteen bit syncword - which, over a frame
   of a few thousand bit positions, is otherwise close to certain to occur. */
static int Atmos_TryEmdfContainerAt(const uint8_t* data,
                                    unsigned int syncBit,
                                    unsigned int limitBit,
                                    int& elements)
{
  AudioBitReader br{data, syncBit, limitBit};

  br.Skip(16); /* syncword, already matched */
  const uint32_t containerLength = br.Read(16);
  if (!br.ok)
    return -1;

  /* emdf_container_length counts the bytes that follow the 32 bits of syncword
     and length, so the container ends that far past where the reader now sits
     (harletty-bridge syncframe.rs parse_emdf_block: position() + length * 8).
     Everything downstream trusts this bound, so it is computed without wrapping
     and clamped to the window we were given - a length field is attacker
     controlled in the sense that it is whatever the bit pattern happened to
     hold, and a container end past the frame would let a payload reader run off
     the end of the buffer.

     From here that end is the reader's own limit rather than the frame's. The
     terminator is what this function accepts a container on, and one found past
     emdf_container_length is not this container's terminator - harletty walks
     its payloads under the same bound (while position() < block_end_bit), and
     without it a chance syncword match could close on unrelated bits after the
     length it declared. */
  const uint64_t containerEnd64 = static_cast<uint64_t>(br.pos) + containerLength * 8ull;
  if (containerEnd64 > limitBit)
    return -1;
  const unsigned int containerEnd = static_cast<unsigned int>(containerEnd64);
  br.limit = containerEnd;

  if (br.Read(2) != 0) /* emdf_version */
    return -1;
  if (br.Read(3) == 0x7) /* key_id */
    Atmos_VariableBits(br, 3);

  int objects = -1;
  int objectElements = -1;

  for (unsigned int payload = 0; payload < 32; ++payload)
  {
    uint32_t payloadId = br.Read(5);
    if (payloadId == 0x1F)
      payloadId += Atmos_VariableBits(br, 5);
    if (!br.ok)
      return -1;
    if (payloadId == 0) /* terminator: the container closed cleanly */
    {
      if (objects >= 0)
        elements = objectElements;
      return objects;
    }

    if (!Atmos_SkipEmdfPayloadConfig(br))
      return -1;

    const uint64_t payloadBits = static_cast<uint64_t>(Atmos_VariableBits(br, 8)) * 8ull;
    /* The reader stops at containerEnd, so br.pos cannot have passed it - what
       is left to check is that the payload it just declared fits as well. */
    const unsigned int payloadStart = br.pos;
    if (!br.ok || payloadBits > static_cast<uint64_t>(containerEnd - payloadStart))
      return -1;

    const unsigned int payloadEnd = payloadStart + static_cast<unsigned int>(payloadBits);
    if (payloadId == 11 && objects < 0) /* object_audio_metadata_payload */
    {
      AudioBitReader payloadReader{data, payloadStart, payloadEnd};
      objects = Atmos_ParseOamdObjects(payloadReader, objectElements);
    }

    br.pos = payloadStart;
    if (!br.Skip(static_cast<unsigned int>(payloadBits)))
      return -1;
  }

  return -1; /* never terminated - not a container we can trust */
}

/* Search a window for an emdf container carrying object metadata. */
static int Atmos_ScanWindowForOamd(const uint8_t* data,
                                   unsigned int startBit,
                                   unsigned int endBit,
                                   int& elements)
{
  if (endBit < 16 || startBit > endBit - 16)
    return -1;

  for (unsigned int bit = startBit; bit <= endBit - 16; ++bit)
  {
    const unsigned int hi = (data[bit >> 3] >> (7 - (bit & 7))) & 1;
    if (hi != 0) /* 0x5838 starts with a zero bit - cheapest possible reject */
      continue;

    AudioBitReader peek{data, bit, endBit};
    if (peek.Read(16) != 0x5838)
      continue;

    const int objects = Atmos_TryEmdfContainerAt(data, bit, endBit, elements);
    if (objects >= 0)
      return objects;
  }

  return -1;
}

/* Dynamic objects declared by an E-AC-3 dependent substream carrying JOC.
 
   Where the metadata sits is looked for the way harletty-bridge looks for it
   (eac3/src/eac3dec/syncframe.rs): the frame's trailing auxdata first, because
   that is where the container belongs and the window is small, then the whole
   frame as a fallback. harletty carries a note that decoders disagree on the
   auxdata length unit, which is exactly why it keeps the fallback, and so do we.
 
   Returns the object count, or -1 if this frame carries none we can read, and
   reports the presentation's element total alongside it. */
static int Atmos_ParseEAC3Objects(const uint8_t* data, unsigned int frameBytes, int& elements)
{
  const unsigned int frameBits = frameBytes * 8;
  if (frameBits < 32)
    return -1;

  const unsigned int trailerStart = frameBits - 32;
  AudioBitReader footer{data, trailerStart, frameBits};
  const unsigned int auxLength = footer.Read(14);
  const bool auxPresent = footer.Read(1) != 0;

  if (auxPresent && footer.ok)
  {
    const unsigned int auxBits = auxLength * 8;
    if (auxBits <= trailerStart)
    {
      const int objects =
          Atmos_ScanWindowForOamd(data, trailerStart - auxBits, trailerStart, elements);
      if (objects >= 0)
        return objects;
    }
  }

  return Atmos_ScanWindowForOamd(data, 0, frameBits, elements);
}

/* The length of the AC-3 or E-AC-3 syncframe at data, read off its header, or
   0 when data does not begin one. The same arithmetic TrySyncAC3() syncs on. */
static unsigned int AC3_SyncframeBytes(const uint8_t* data)
{
  if (data[0] != 0x0b || data[1] != 0x77)
    return 0;

  const uint8_t bsid = data[5] >> 3;
  if (bsid > 0x11)
    return 0;
  if (bsid > 10)
    return ((((data[2] & 0x7) << 8) | data[3]) + 1) << 1;

  return AC3_FrameSizeWords(data[4]) * 2;
}

// ETSI TS 102 366 E.2.8.5: only the final dependent sets the first compre bit.
static bool EAC3_IsFinalDependent(const uint8_t* frame)
{
  return (frame[6] & 0x20) != 0;
}

static bool EAC3_MatchesPrimaryTiming(const uint8_t* primary, const uint8_t* dependent)
{
  const unsigned int bsid = primary[5] >> 3;
  if (bsid > 10)
    return (primary[4] >> 4) == (dependent[4] >> 4);

  // An AC-3 core always covers six blocks. BSID 9/10 halve/quarter its rate.
  const unsigned int rate = AC3FSCod[primary[4] >> 6] >> (bsid > 8 ? bsid - 8 : 0);
  const unsigned int fscod = dependent[4] >> 6;
  const unsigned int code = (dependent[4] >> 4) & 3;
  if (fscod == 3)
    return code != 3 && rate == (AC3FSCod[code] >> 1);
  return code == 3 && rate == AC3FSCod[fscod];
}

bool CAEStreamParser::CanDefeatEAC3DialNorm(const uint8_t* data, unsigned int size)
{
  m_eac3JOCSignaled = m_eac3JOCSignaled || m_info.m_hasAtmos;
  if (m_eac3IsJOC || m_eac3JOCSignaled)
    return m_defeatEAC3AtmosDialNorm;

  unsigned int offset = 0;
  bool classified = true;
  unsigned int expectedDependent = 0;
  while (size - offset >= 8)
  {
    const unsigned int frameBytes = AC3_SyncframeBytes(data + offset);
    if (frameBytes < 8 || frameBytes > size - offset)
      return m_defeatEAC3AtmosDialNorm;
    if ((data[offset + 5] >> 3) > 10)
    {
      const EAC3AtmosStatus status = EAC3_ReadAtmosStatus(data + offset, frameBytes);
      if (status == EAC3AtmosStatus::Unknown)
        classified = false;
      if ((data[offset + 2] >> 6) == 1)
      {
        const uint8_t* dependent = data + offset;
        const unsigned int id = (dependent[2] >> 3) & 7;
        // A missing or mismatched dependent can hide the JOC signal.
        if (id != expectedDependent || !EAC3_MatchesPrimaryTiming(data, dependent) ||
            (offset + frameBytes == size && !EAC3_IsFinalDependent(dependent)))
          classified = false;
        ++expectedDependent;
      }
      if (status == EAC3AtmosStatus::Signaled)
      {
        m_eac3JOCSignaled = true;
        return m_defeatEAC3AtmosDialNorm;
      }
    }
    offset += frameBytes;
  }
  return m_defeatEAC3AtmosDialNorm || (classified && offset == size);
}

/* DD+ Atmos object metadata is not confined to the dependent substream:
   harletty's own Dolby Atmos regression frame carries its OAMD in an
   independent one (eac3/tests/data/short_packet_independent_joc.bin, whose
   header comment records stream type 0). Gating on the dependent frame would
   leave exactly that stream reporting nothing, so every E-AC-3 syncframe of the
   packet is read.

   It is read once the packet is whole, from GetPacket(), rather than while
   TrySyncAC3() is still syncing on it. A dependent frame can arrive split, its
   header in one AddData() and the rest in the next, and the rest is then
   collected by the m_skipBytes branch, which hands the packet on without
   syncing again - so a scan at sync time never saw that frame at all.

   Bounded twice over: the result latches once found, and the packets looked at
   are capped, so a stream carrying none costs a fixed amount of work rather than
   a cost per packet. The demuxer's Atmos typing only widens that budget - it is
   not relied on, because it comes from a decoder pass that passthrough playback
   may never have run. */
void CAEStreamParser::ScanEAC3Objects(const uint8_t* data, unsigned int size)
{
  if (m_eac3ObjectsLatched || size < 8)
    return;

  ++m_eac3ScanAttempts;

  for (unsigned int offset = 0; offset + 8 <= size;)
  {
    const unsigned int frameBytes = AC3_SyncframeBytes(data + offset);
    if (frameBytes == 0 || frameBytes > size - offset)
      break;

    int elements = -1;
    const int objects = (data[offset + 5] >> 3) > 10
                            ? Atmos_ParseEAC3Objects(data + offset, frameBytes, elements)
                            : -1;
    if (objects >= 0)
    {
      m_info.m_hasAtmos = true;
      m_info.m_atmosObjects = objects;
      m_info.m_atmosChannels = elements > 0 ? static_cast<unsigned int>(elements) : 0;
      m_eac3ObjectsLatched = true;
      CLog::Log(LOGINFO,
                "CAEStreamParser::ScanEAC3Objects - E-AC3 JOC object metadata found, "
                "atmosChannels: {}, atmosObjects: {} (after {} packet{})",
                elements, objects, m_eac3ScanAttempts, m_eac3ScanAttempts == 1 ? "" : "s");
      return;
    }

    offset += frameBytes;
  }

  if (m_eac3ScanAttempts >= EAC3ObjectScanBudget())
  {
    m_eac3ObjectsLatched = true;
    CLog::Log(LOGINFO,
              "CAEStreamParser::ScanEAC3Objects - E-AC3 no object metadata in {} packets, "
              "giving up for this stream{}",
              m_eac3ScanAttempts, m_eac3IsJOC ? " (demuxer typed it Atmos)" : "");
  }
}

// TrySyncAC3 has identified the main frame. Collect its dependent substreams
// into one output packet so its dialnorm decision and IEC burst cover the same
// audio blocks. TS 103 420 section 8 places JOC in the last dependent.
bool CAEStreamParser::TrySyncAC3Dependents(uint8_t* data, unsigned int size, bool resyncing)
{
  const unsigned int mainBytes = m_fsize;
  if (size < mainBytes + 8)
  {
    m_needBytes = mainBytes + 8;
    m_fsize = 0;
    return true;
  }

  m_info.m_ac3FrameSize = mainBytes;
  const uint8_t* dependent = data + mainBytes;
  if (!TrySyncAC3(data + mainBytes, size - mainBytes, resyncing, true))
    return false;

  unsigned int packetBytes = mainBytes + m_fsize;
  // Each programme can have D0 through D7. Only collect consecutive IDs with
  // the same sample rate and block count, leaving the next syncword buffered.
  for (unsigned int id = 1; id <= 7 && !EAC3_IsFinalDependent(dependent); ++id)
  {
    if (((dependent[2] >> 3) & 7u) != id - 1)
      break;
    if (size < packetBytes + 8)
    {
      // AddData must revisit this header before its split-payload fast path
      // can release the packet.
      m_needBytes = packetBytes + 8;
      m_fsize = 0;
      return true;
    }
    const uint8_t* next = data + packetBytes;
    const unsigned int bytes = AC3_SyncframeBytes(next);
    if (bytes < 8 || next[5] >> 3 < 11 || next[5] >> 3 > 16 ||
        next[2] >> 3 != (8u | id) || (next[4] >> 4) != (dependent[4] >> 4))
      break;
    dependent = next;
    packetBytes += bytes;
  }
  m_fsize = packetBytes;
  m_info.m_ac3FrameSize = packetBytes;
  return true;
}

bool CAEStreamParser::TrySyncAC3(uint8_t* data,
                                 unsigned int size,
                                 bool resyncing,
                                 bool wantEAC3dependent)
{

  // https://www.etsi.org/deliver/etsi_ts/103400_103499/103420/01.02.01_60/ts_103420v010201p.pdf

  if (size < 8)
    return false;

  // look for an ac3 sync word
  if (data[0] != 0x0b || data[1] != 0x77)
    return false;

  uint8_t bsid = data[5] >> 3;
  uint8_t acmod = data[6] >> 5;
  uint8_t lfeon;

  int8_t pos = 4;
  if ((acmod & 0x1) && (acmod != 0x1))
    pos -= 2;
  if (acmod & 0x4)
    pos -= 2;
  if (acmod == 0x2)
    pos -= 2;
  if (pos < 0)
    lfeon = (data[7] & 0x64) ? 1 : 0;
  else
    lfeon = ((data[6] >> pos) & 0x1) ? 1 : 0;

  if (bsid > 0x11 || acmod > 7)
    return false;

  if (bsid <= 10)
  {
    // Normal AC-3

    if (wantEAC3dependent)
      return false;

    const uint8_t fscod = data[4] >> 6;
    const unsigned int frameBytes = AC3_FrameSizeWords(data[4]) * 2;
    if (frameBytes == 0)
      return false;

    m_fsize = frameBytes;
    m_info.m_sampleRate = AC3FSCod[fscod];

    // Parse dialnorm for logging (available in first 8 bytes)
    // 5-bit raw value 0-31 maps to -31 to 0 dB (dB = raw - 31)
    {
      uint8_t ac3_acmod = data[6] >> 5;
      uint8_t dialNormRaw = AC3_ParseDialnorm(data, ac3_acmod);
      m_info.m_dialNorm = static_cast<int>(dialNormRaw) - 31;
    }

    // dont do extensive testing if we have not lost sync
    const bool syncedAC3 =
        m_hasSync && !resyncing && m_info.m_type == CAEStreamInfo::STREAM_TYPE_AC3;
    if (syncedAC3 && !m_eac3Track)
      return true;

    if (TrySyncAC3Dependents(data, size, resyncing))
      return true;
    if (syncedAC3)
      return true;

    // Dependent lookahead has buffered the whole core. Its CRC excludes the syncword.
    if (frameBytes > size || av_crc(av_crc_get_table(AV_CRC_16_ANSI), 0, data + 2, frameBytes - 2))
      return false;

    // if we get here, we can sync
    m_hasSync = true;
    m_info.m_channels = AC3Channels[acmod] + lfeon;
    m_syncFunc = &CAEStreamParser::SyncAC3;
    m_info.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
    m_info.m_ac3FrameSize += m_fsize;
    m_info.m_repeat = 1;

    {
      uint8_t ac3_acmod = data[6] >> 5;
      uint8_t dialNormRaw = AC3_ParseDialnorm(data, ac3_acmod);
      m_info.m_dialNorm = static_cast<int>(dialNormRaw) - 31;
    }
    CLog::Log(LOGINFO,
              "CAEStreamParser::TrySyncAC3 - AC3 stream detected ({} channels, {}Hz, "
              "dialnorm: {} dB{})",
              m_info.m_channels, m_info.m_sampleRate, m_info.m_dialNorm,
              m_defeatAC3DialNorm ? ", defeat enabled" : "");
    return true;
  }
  else
  {
    // Enhanced AC-3
    uint8_t strmtyp = data[2] >> 6;
    if (strmtyp == 3)
      return false;

    if (strmtyp != 1 && wantEAC3dependent)
      return false;

    unsigned int framesize = (((data[2] & 0x7) << 8) | data[3]) + 1;

    uint8_t fscod = (data[4] >> 6) & 0x3;
    uint8_t cod = (data[4] >> 4) & 0x3;  // numblkscod ?
    uint8_t acmod = (data[4] >> 1) & 0x7;
    uint8_t lfeon = data[4] & 0x1;
    uint8_t blocks;

    if (fscod == 0x3)
    {
      if (cod == 0x3)
        return false;

      blocks = 6;
      m_info.m_sampleRate = AC3FSCod[cod] >> 1;
    }
    else
    {
      blocks = AC3BlkCod[cod];
      m_info.m_sampleRate = AC3FSCod[fscod];
    }

    m_fsize = framesize << 1; // Convert Frame size to bytes (<<1 is multiply by 2)
    m_info.m_repeat = MAX_EAC3_BLOCKS / blocks;

    // Parse dialnorm for logging
    // 5-bit raw value 0-31 maps to -31 to 0 dB (dB = raw - 31)
    {
      uint8_t dialNormRaw = ((data[5] & 0x07) << 2) | ((data[6] >> 6) & 0x03);
      m_info.m_dialNorm = static_cast<int>(dialNormRaw) - 31;
    }

    if (!wantEAC3dependent && TrySyncAC3Dependents(data, size, resyncing))
      return true;

    if (m_info.m_type == CAEStreamInfo::STREAM_TYPE_EAC3 && m_hasSync && !resyncing)
      return true;

    // if we get here, we can sync
    m_hasSync = true;
    m_info.m_channels = AC3Channels[acmod] + lfeon;
    m_syncFunc = &CAEStreamParser::SyncAC3;
    m_info.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
    m_info.m_ac3FrameSize += m_fsize;
    m_info.m_bitDepth = 16;

    {
      uint8_t dialNormRaw = ((data[5] & 0x07) << 2) | ((data[6] >> 6) & 0x03);
      m_info.m_dialNorm = static_cast<int>(dialNormRaw) - 31;
    }
    CLog::Log(LOGINFO,
              "CAEStreamParser::TrySyncAC3 - E-AC3 stream detected ({} channels, {}Hz, {}-bit, "
              "dialnorm: {} dB{})",
              m_info.m_channels, m_info.m_sampleRate, m_info.m_bitDepth,
              m_info.m_dialNorm, m_defeatAC3DialNorm ? ", defeat requested" : "");

    return true;
  }
}

unsigned int CAEStreamParser::SyncAC3(uint8_t* data, unsigned int size)
{
  unsigned int skip = 0;

  for (; size - skip > 7; ++skip, ++data)
  {
    bool resyncing = (skip != 0);
    if (TrySyncAC3(data, size - skip, resyncing, false))
      return skip;
  }

  // if we get here, the entire packet is invalid and we have lost sync
  CLog::Log(LOGINFO, "CAEStreamParser::SyncAC3 - AC3 sync lost");
  m_hasSync = false;
  m_syncLostCount++;
  return skip;
}

unsigned int CAEStreamParser::SyncDTS(uint8_t* data, unsigned int size)
{
  if (size < 14)
  {
    m_needBytes = 14;
    return 0;
  }

  unsigned int skip = 0;
  for (; size - skip > 13; ++skip, ++data)
  {
    unsigned int header = data[0] << 24 | data[1] << 16 | data[2] << 8 | data[3];
    unsigned int dtsBlocks;
    unsigned int amode;
    unsigned int sfreq;
    unsigned int target_rate;
    unsigned int extension = 0;
    unsigned int ext_type = UNKNOWN_DTS_EXTENSION;
    unsigned int lfe;
    uint32_t bits = 0;

    switch (header)
    {
      // 14bit BE
      case DTS_SYNC_CORE_14BE:
        if (data[4] != 0x07 || (data[5] & 0xf0) != 0xf0)
          continue;
        dtsBlocks = (((data[5] & 0x7) << 4) | ((data[6] & 0x3C) >> 2)) + 1;
        m_fsize = (((((data[6] & 0x3) << 8) | data[7]) << 4) | ((data[8] & 0x3C) >> 2)) + 1;
        amode = ((data[8] & 0x3) << 4) | ((data[9] & 0xF0) >> 4);
        target_rate = ((data[10] & 0x3e) >> 1);
        extension = ((data[11] & 0x1));
        ext_type = ((data[11] & 0xe) >> 1);
        sfreq = data[9] & 0xF;
        lfe = (data[12] & 0x18) >> 3;
        m_info.m_dataIsLE = false;
        bits = 14;
        break;

      // 14bit LE
      case DTS_SYNC_CORE_14LE:
        if (data[5] != 0x07 || (data[4] & 0xf0) != 0xf0)
          continue;
        dtsBlocks = (((data[4] & 0x7) << 4) | ((data[7] & 0x3C) >> 2)) + 1;
        m_fsize = (((((data[7] & 0x3) << 8) | data[6]) << 4) | ((data[9] & 0x3C) >> 2)) + 1;
        amode = ((data[9] & 0x3) << 4) | ((data[8] & 0xF0) >> 4);
        target_rate = ((data[11] & 0x3e) >> 1);
        extension = ((data[10] & 0x1));
        ext_type = ((data[10] & 0xe) >> 1);
        sfreq = data[8] & 0xF;
        lfe = (data[13] & 0x18) >> 3;
        m_info.m_dataIsLE = true;
        bits = 14;
        break;

      // 16bit BE
      case DTS_SYNC_CORE_16BE:
        dtsBlocks = (((data[4] & 0x1) << 7) | ((data[5] & 0xFC) >> 2)) + 1;
        m_fsize = (((((data[5] & 0x3) << 8) | data[6]) << 4) | ((data[7] & 0xF0) >> 4)) + 1;
        amode = ((data[7] & 0x0F) << 2) | ((data[8] & 0xC0) >> 6);
        sfreq = (data[8] & 0x3C) >> 2;
        target_rate = ((data[8] & 0x03) << 3) | ((data[9] & 0xe0) >> 5);
        extension = (data[10] & 0x10) >> 4;
        ext_type = (data[10] & 0xe0) >> 5;
        lfe = (data[10] >> 1) & 0x3;
        m_info.m_dataIsLE = false;
        bits = 16;
        break;

      // 16bit LE
      case DTS_SYNC_CORE_16LE:
        dtsBlocks = (((data[5] & 0x1) << 7) | ((data[4] & 0xFC) >> 2)) + 1;
        m_fsize = (((((data[4] & 0x3) << 8) | data[7]) << 4) | ((data[6] & 0xF0) >> 4)) + 1;
        amode = ((data[6] & 0x0F) << 2) | ((data[9] & 0xC0) >> 6);
        sfreq = (data[9] & 0x3C) >> 2;
        target_rate = ((data[9] & 0x03) << 3) | ((data[8] & 0xe0) >> 5);
        extension = (data[11] & 0x10) >> 4;
        ext_type = (data[11] & 0xe0) >> 5;
        lfe = (data[11] >> 1) & 0x3;
        m_info.m_dataIsLE = true;
        bits = 16;
        break;

      default:
        continue;
    }

    if (sfreq == 0 || sfreq >= DTS_SFREQ_COUNT || amode >= std::size(DTSChannels))
      continue;

    // make sure the framesize is sane
    if (m_fsize < 96 || m_fsize > 16384)
      continue;

    CAEStreamInfo::DataType dataType{CAEStreamInfo::STREAM_TYPE_NULL};
    switch (dtsBlocks << 5)
    {
      case 512:
        dataType = CAEStreamInfo::STREAM_TYPE_DTS_512;
        break;
      case 1024:
        dataType = CAEStreamInfo::STREAM_TYPE_DTS_1024;
        break;
      case 2048:
        dataType = CAEStreamInfo::STREAM_TYPE_DTS_2048;
        break;
    }

    if (dataType == CAEStreamInfo::STREAM_TYPE_NULL)
      continue;

    // adjust the fsize for 14 bit streams
    if (bits == 14)
      m_fsize = m_fsize / 14 * 16;

    // we need enough data to check for DTS-HD
    if (size - skip < m_fsize + 10)
    {
      // we can assume DTS sync at this point
      m_syncFunc = &CAEStreamParser::SyncDTS;
      m_needBytes = m_fsize + 10;
      m_fsize = 0;

      return skip;
    }

    // Check for a Stream Extention after the core frame.
    uint32_t ext_sync = (data[m_fsize] << 24) | (data[m_fsize + 1] << 16) | (data[m_fsize + 2] << 8) | data[m_fsize + 3];
    uint32_t ext_sub_sync = 0;
    uint32_t ext_header_size = 0;

    // Have a Stream Extention.
    if (ext_sync == DTS_SYNC_EXTENTION)
    {
      uint32_t ext_size;
      bool blownup = (data[m_fsize + 5] & 0x20) != 0;
      if (blownup)
        ext_size = (((data[m_fsize + 6] & 0x01) << 19) | (data[m_fsize + 7] << 11) |
                   (data[m_fsize + 8] << 3) | ((data[m_fsize + 9] & 0xe0) >> 5)) +
                  1;
      else
        ext_size = (((data[m_fsize + 6] & 0x1f) << 11) | (data[m_fsize + 7] << 3) |
                   ((data[m_fsize + 8] & 0xe0) >> 5)) +
                  1;

      if (blownup)
        ext_header_size = (((data[m_fsize + 5] & 0x1f) << 7) | ((data[m_fsize + 6] & 0xfe) >> 1)) + 1;
      else
        ext_header_size = (((data[m_fsize + 5] & 0x1f) << 3) | ((data[m_fsize + 6] & 0xe0) >> 5)) + 1;

      if (ext_size > sizeof(m_buffer) - m_fsize || ext_header_size < (blownup ? 10u : 9u) ||
          ext_header_size > ext_size || ext_size - ext_header_size < 4)
        continue;
      if (size - skip < m_fsize + ext_size)
      {
        m_needBytes = m_fsize + ext_size;
        m_fsize = 0;
        return skip;
      }

      ext_sub_sync = data[m_fsize + ext_header_size] << 24 | data[m_fsize + ext_header_size + 1] << 16 |
                     data[m_fsize + ext_header_size + 2] << 8 | data[m_fsize + ext_header_size + 3];

      // set the type according to core or not
      if (m_coreOnly)
        dataType = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
      // At its peak bit rate an MA stream lets XLL frames straddle substream frames, so the word
      // after the header is then XLL payload, not a sync word. That payload is low-entropy and
      // regularly contains 0x5a5a5a5a, the XCH sync. Taking it as an HRA stream switches the
      // packer to a 2048 period whose burst the frame does not fit. One parser serves one stream
      // (Reset() only flushes), so once the stream is known to be MA - from the codec, which has
      // it from the demuxer's profile, or from an XLL sync seen here - it stays MA.
      else if (ext_sub_sync == DTS_SYNC_EXT_XLL || m_dtsHDMA)
      {
        dataType = CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
        m_dtsHDMA = true;
      }
      else if (ext_sub_sync == DTS_SYNC_EXT_XCH ||  ext_sub_sync == DTS_SYNC_EXT_XXCH ||
               ext_sub_sync == DTS_SYNC_EXT_X96K || ext_sub_sync == DTS_SYNC_EXT_XBR ||
               ext_sub_sync == DTS_SYNC_EXT_LBR)
        dataType = CAEStreamInfo::STREAM_TYPE_DTSHD;
      else
      {
        // Unknown extension sub sync. Without a type from before use the core, which always fits a
        // burst: as plain DTS the whole frame can be too large, and would be dropped. The type must
        // not be STREAM_TYPE_NULL, as the ALSA sink fails with 0 channels on audio track switches.
        if (m_info.m_type != CAEStreamInfo::STREAM_TYPE_NULL)
          dataType = m_info.m_type;
        else
          dataType = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
      }

      m_coreSize = m_fsize;
      m_fsize += ext_size;
    }
    // While acquiring, a core frame counts only if the next frame starts where it ends. A flush
    // can leave a core cut from its extension, and taking that for a plain DTS stream switches
    // the output format and back again.
    else if (!m_hasSync && ext_sync != header)
      continue;
    
    unsigned int sampleRate = DTSSampleRates[sfreq];

    if (!m_hasSync || skip || dataType != m_info.m_type || sampleRate != m_info.m_sampleRate ||
        dtsBlocks != m_dtsBlocks)
    {
      m_hasSync = true;
      m_info.m_type = dataType;
      m_info.m_sampleRate = sampleRate;
      m_dtsBlocks = dtsBlocks;
      m_info.m_channels = DTSChannels[amode] + (lfe ? 1 : 0);
      m_syncFunc = &CAEStreamParser::SyncDTS;
      m_info.m_repeat = 1;      
      
      m_info.m_dtsSamplesPerFrame = 0;
      uint32_t hd_bits = 0;

      // If XLL aka DTS-HD Master Audio - Work out the bit depth
      if (ext_sub_sync == DTS_SYNC_EXT_XLL)
      {
        AudioBitReader xll{data + m_coreSize + ext_header_size, 32,
                           (m_fsize - m_coreSize - ext_header_size) * 8};
        xll.Skip(4);
        const unsigned int headerBits = (xll.Read(8) + 1) * 8;
        xll.Skip(xll.Read(5) + 1);
        xll.Skip(4);
        const unsigned int segments = 1u << xll.Read(4);
        const unsigned int samples = 1u << xll.Read(4);
        if (xll.ok && headerBits >= xll.pos && xll.Skip(headerBits - xll.pos))
        {
          m_info.m_dtsSamplesPerFrame = segments * samples;
          const unsigned int subHeaderBits = (xll.Read(10) + 1) * 8;
          xll.limit = std::min(xll.limit, headerBits + subHeaderBits);
          xll.Skip(xll.Read(4) + 1);
          const unsigned int depth = xll.Read(5) + 1;
          if (xll.ok)
            hd_bits = depth;
        }
      }

      m_info.m_bitDepth = (hd_bits > 0) ? hd_bits : bits;

      if (dataType == CAEStreamInfo::STREAM_TYPE_DTSHD_MA)
      {
        m_info.m_channels += 2; // FIXME: this needs to be read out, not sure how to do that yet
        m_info.m_dtsPeriod =
            CAEStreamInfo::DTSHD_MA_CARRIER_WORD_PAIRS_PER_SECOND * (m_dtsBlocks << 5) /
            m_info.m_sampleRate;
      }
      else if (dataType == CAEStreamInfo::STREAM_TYPE_DTSHD)
      {
        m_info.m_dtsPeriod = (192000 * (2 >> 1)) * (m_dtsBlocks << 5) / m_info.m_sampleRate;
      }
      else
      {
        m_info.m_dtsPeriod =
            (m_info.m_sampleRate * (2 >> 1)) * (m_dtsBlocks << 5) / m_info.m_sampleRate;
      }

      std::string type;
      switch (dataType)
      {
        case CAEStreamInfo::STREAM_TYPE_DTSHD:
          type = "dtsHD";
          break;
        case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
          type = "dtsHD MA";
          break;
        case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
          type = "dtsHD (core)";
          break;
        default:
          type = "dts";
          break;
      }

      if (extension)
      {
        switch (ext_type)
        {
          case 0:
            type += " XCH";
            break;
          case 2:
            type += " X96";
            break;
          case 6:
            type += " XXCH";
            break;
          default:
            type += " ext unknown";
            break;
        }
      }

      CLog::Log(LOGINFO,
                "CAEStreamParser::SyncDTS - {} stream detected ({} channels, {}Hz, {}bit {}, "
                "period: {}, core syncword: 0x{:x}, ext syncword: 0x{:x}, ext sub syncword: 0x{:x}, target rate: 0x{:x}, framesize {}))",
                type, m_info.m_channels, m_info.m_sampleRate, m_info.m_bitDepth, m_info.m_dataIsLE ? "LE" : "BE",
                m_info.m_dtsPeriod, header, ext_sync, ext_sub_sync, target_rate, m_fsize);
    }

    return skip;
  }

  // lost sync
  CLog::Log(LOGINFO, "CAEStreamParser::SyncDTS - DTS sync lost");
  m_hasSync = false;
  m_syncLostCount++;
  return skip;
}

inline unsigned int CAEStreamParser::GetTrueHDChannels(const uint16_t chanmap)
{
  int channels = 0;
  for (int i = 0; i < 13; ++i)
    channels += THDChanMap[i] * ((chanmap >> i) & 1);
  return channels;
}

unsigned int CAEStreamParser::SyncTrueHD(uint8_t* data, unsigned int size)
{
  unsigned int left = size;
  unsigned int skip = 0;

  // https://developer.dolby.com/globalassets/technology/dolby-truehd/dolbytruehdhighlevelbitstreamdescription.pdf

  // if TrueHD
  for (; left; ++skip, ++data, --left)
  {
    // Even while synced, wait for the header instead of examining stale bytes
    // beyond the available fragment in the backing buffer.
    if (left < 8)
    {
      m_needBytes = 8;
      return skip;
    }

    // if its a major audio unit
    uint16_t length = ((data[0] & 0x0F) << 8 | data[1]) << 1;
    uint32_t syncword = ((((data[4] << 8 | data[5]) << 8) | data[6]) << 8) | data[7];
    if (syncword == 0xf8726fba)
    {
      // we need 32 bytes to sync on a master audio unit
      if (left < 32)
      {
        m_needBytes = 32;
        return skip;
      }

      // get the rate and ensure its valid
      int rate = (data[8] & 0xf0) >> 4;
      if (rate == 0xF)
        continue;

      unsigned int major_sync_size = 28;
      const bool extChannelMeaningPresent = (data[29] & 1) != 0;
      const int extension_count = extChannelMeaningPresent ? (data[30] >> 4) : 0;
      if (extChannelMeaningPresent)
      {
        // extension(s) present, look up count
        major_sync_size += 2 + extension_count * 2;
      }

      if (left < 4 + major_sync_size)
      {
        m_needBytes = 4 + major_sync_size;
        return skip;
      }

      // verify the crc of the audio unit
      uint16_t crc = av_crc(m_crcTrueHD, 0, data + 4, major_sync_size - 4);
      crc ^= (data[4 + major_sync_size - 3] << 8) | data[4 + major_sync_size - 4];
      if (((data[4 + major_sync_size - 1] << 8) | data[4 + major_sync_size - 2]) != crc)
        continue;

      // Detect Atmos and parse the dialnorm-carrying fields (before any patching).
      //
      // channel_meaning() occupies data[22]..data[29] (64 bits). Layout taken from
      // FFmpeg's MLP encoder, libavcodec/mlpenc.c write_major_sync_info():
      //   (6) reserved              | (1) 2ch_control_enabled | (1) 6ch_control_enabled
      //   (1) 8ch_control_enabled   | (1) reserved            | (7) drc_start_up_gain
      //   (6) 2ch_dialogue_norm     | (6) 2ch_mix_level
      //   (5) 6ch_dialogue_norm     | (6) 6ch_mix_level       | (5) 6ch_source_format
      //   (5) 8ch_dialogue_norm     | (6) 8ch_mix_level       | (6) 8ch_source_format
      //   (1) reserved              | (1) extra_channel_meaning_present
      // The trailing flag lands on data[29] bit 0, which is what upstream (and
      // FFmpeg's mlp_get_major_sync_size) already keys the extension size off.
      //
      // extra_channel_meaning() then starts byte-aligned at data[30]:
      //   extra_channel_meaning_length: 4 bits = data[30] bits[7:4]
      //   16ch_dialogue_norm:           5 bits = data[30] bits[3:0] + data[31] bit 7
      //   16ch_mix_level:               6 bits = data[31] bits[6:1]
      //   16ch_channel_count:           5 bits = data[31] bit 0   + data[32] bits[7:4]
      bool hasAtmos = (data[21] & 0x80) != 0;
      // The 16ch block needs 20 bits, so it cannot fit in the 12 bits an
      // extra_channel_meaning of length 0 leaves - that is a different extension.
      bool hasExtChannelMeaning = hasAtmos && extChannelMeaningPresent && extension_count >= 1;
      int origDialNorm = 0;
      int atmosChannels = 0;
      int atmosObjects = -1;

      TrueHDMajorSyncFields fields{};
      fields.ratebits = static_cast<uint8_t>(rate);
      fields.numSubstreams = static_cast<uint8_t>((data[20] & 0xF0) >> 4);
      fields.substreamInfo = data[21];
      fields.control2ch = (data[22] & 0x02) ? 1 : 0;
      fields.control6ch = (data[22] & 0x01) ? 1 : 0;
      fields.control8ch = (data[23] & 0x80) ? 1 : 0;
      fields.dialNorm2ch = (data[24] >> 1) & 0x3F;
      fields.dialNorm6ch = static_cast<uint8_t>(((data[25] & 0x07) << 2) | (data[26] >> 6));
      fields.dialNorm8ch = static_cast<uint8_t>(((data[27] & 0x07) << 2) | (data[28] >> 6));
      fields.extPresent = extChannelMeaningPresent ? 1 : 0;
      fields.extLength = static_cast<uint8_t>(extension_count);

      if (hasExtChannelMeaning)
      {
        fields.dialNorm16ch = static_cast<uint8_t>(((data[30] & 0x0F) << 1) | (data[31] >> 7));
        fields.mixLevel16ch = (data[31] >> 1) & 0x3F;
        fields.channelCount16ch =
            static_cast<uint8_t>(((data[31] & 0x01) << 4) | (data[32] >> 4));

        origDialNorm = fields.dialNorm16ch - 31;
        atmosChannels = fields.channelCount16ch + 1;

        // program_assignment() runs on from the bit after 16ch_channel_count to
        // the end of extra_channel_meaning. The block starts at data[30] (bit
        // 240) and extra_channel_meaning_length declares its size in 16-bit
        // units, the same figure major_sync_size was computed from above - so
        // these bytes are inside the range already length-checked and CRC
        // verified, and the reader's own limit covers the rest.
        const unsigned int extChannelMeaningEndBit = 240 + (extension_count + 1) * 16;
        AudioBitReader br{data, 260, extChannelMeaningEndBit};
        atmosObjects = Atmos_DynamicObjects(br, atmosChannels);
      }

      // Log the field set once per stream and again whenever anything changes
      // mid-stream. Both are invisible otherwise: everything below only runs on
      // the first major sync after a (re)sync.
      if (!m_thdFieldsValid || memcmp(&fields, &m_thdFields, sizeof(fields)) != 0)
      {
        if (m_thdFieldChanges < THD_MAX_FIELD_CHANGE_LOGS)
        {
          CLog::Log(LOGINFO,
                    "CAEStreamParser::SyncTrueHD - major sync fields [{}]: rate {}, substreams {}, "
                    "substream_info 0x{:02x}, control 2/6/8ch {}/{}/{}, dialnorm raw 2/6/8/16ch "
                    "{}/{}/{}/{}, ext present {} len {}, 16ch mix level {}, 16ch channel count {}",
                    m_thdFieldsValid ? "changed" : "initial", fields.ratebits, fields.numSubstreams,
                    fields.substreamInfo, fields.control2ch, fields.control6ch, fields.control8ch,
                    fields.dialNorm2ch, fields.dialNorm6ch, fields.dialNorm8ch, fields.dialNorm16ch,
                    fields.extPresent, fields.extLength, fields.mixLevel16ch,
                    fields.channelCount16ch);

          if (++m_thdFieldChanges == THD_MAX_FIELD_CHANGE_LOGS)
            CLog::Log(LOGINFO, "CAEStreamParser::SyncTrueHD - further major sync field changes "
                               "will not be logged");
        }
        m_thdFields = fields;
        m_thdFieldsValid = true;
      }

      // Evolution data can authenticate the AU prefix, including this major header.
      // Recomputing its CRC does not update that protection. Preserve the original
      // normalization from the stream declaration, even when this particular AU
      // has no Evolution trailer; changing gain only at protected AUs would step it.
      // FBA flags bit 12 declares Evolution data in EXTRA_DATA (AU bytes 14..15).
      const bool hasEvolutionData = (data[14] & 0x10) != 0;

      // Defeat 16ch dialog normalization only for streams without that declaration.
      //
      // THD_DIALNORM_DEFEAT (31) states -31 dBFS, which is the reference level the
      // decoder normalises to, so the resulting gain is 0 dB. A frame that already
      // says 31 is left alone instead of being rewritten to identical bytes.
      //
      // The 2ch/6ch/8ch dialogue_norm values in channel_meaning are deliberately
      // left untouched. Every stream seen so far clears their *_control_enabled
      // flags, so the decoder ignores those fields; the log above reports them, so
      // a stream that does set them will be visible.
      bool dialNormDefeated = false;
      if (m_defeatTrueHDDialNorm && !hasEvolutionData && hasExtChannelMeaning &&
          fields.dialNorm16ch != THD_DIALNORM_DEFEAT)
      {
        data[30] |= 0x0F; // set dialnorm bits [4:1] = 1111
        data[31] |= 0x80; // set dialnorm bit  [0]   = 1
        dialNormDefeated = (origDialNorm != 0);

        // Recompute CRC-16 (polynomial 0x002D) after modification
        uint16_t new_crc = av_crc(m_crcTrueHD, 0, data + 4, major_sync_size - 4);
        new_crc ^= (data[4 + major_sync_size - 3] << 8) | data[4 + major_sync_size - 4];
        data[4 + major_sync_size - 2] = new_crc & 0xFF;
        data[4 + major_sync_size - 1] = (new_crc >> 8) & 0xFF;
      }

      m_substreams = (data[20] & 0xF0) >> 4;
      m_fsize = length;

      // What this major sync says about the presentation, refreshed on every one
      // of them rather than only the first. A seamless branch can hand us a
      // different presentation without ever losing sync, and the block below
      // runs once per stream - leaving these there meant the first branch's
      // figures described the whole disc.
      m_info.m_hasAtmos = hasAtmos;
      m_info.m_dialNorm = dialNormDefeated ? 0 : origDialNorm;
      m_info.m_hasDialNorm = hasExtChannelMeaning && fields.dialNorm16ch != 0;
      m_info.m_dialNormOriginal = origDialNorm;
      m_info.m_dialNormApplied =
          hasExtChannelMeaning ? (((data[30] & 0x0F) << 1) | (data[31] >> 7)) - 31 : 0;
      m_info.m_atmosChannels = atmosChannels;
      m_info.m_atmosObjects = atmosObjects;

      if (!m_hasSync)
      {
        // Looks like cannot understand the original bit depth - can only asuume it is (up-to) 24 bit!
        // DTS-MA has the original bit depth from the PCM for example.
        // Seen some attempts at calculation e.g. from BDInfo but not sure that can be correct as 
        // with lossless compressed audio the bit rate will varry, but the original bit depth should be constant.
        // Would need to extract the samples and see if they were all padded to tell, but then seen
        // comments that some titles will use 16 padded to 24 in some scences and then use full 24 in others!
        // so overall just go with 24!
        m_info.m_bitDepth = 24;

        // get the sample rate and substreams, we have a valid master audio unit
        m_info.m_sampleRate = (rate & 0x8 ? 44100 : 48000) << (rate & 0x7);
     
        // get the number of encoded channels
        uint16_t channel_map = ((data[10] & 0x1F) << 8) | data[11];
        if (!channel_map)
          channel_map = (data[9] << 1) | (data[10] >> 7);
        m_info.m_channels = CAEStreamParser::GetTrueHDChannels(channel_map);

        std::string atmosStr;
        if (hasAtmos)
        {
          atmosStr = ", dialNorm: " + std::to_string(m_info.m_dialNorm) + " dB";
          if (dialNormDefeated)
            atmosStr += " (defeated from " + std::to_string(origDialNorm) + " dB)";
          else if (m_defeatTrueHDDialNorm && hasEvolutionData && hasExtChannelMeaning)
            atmosStr += " (normalization retained for Evolution data)";
          if (atmosChannels)
            atmosStr += ", atmosChannels: " + std::to_string(atmosChannels);
          // the pair is the whole point: elements are bed + objects together,
          // objects are what program_assignment() separated back out of them
          if (atmosObjects >= 0)
            atmosStr += ", atmosObjects: " + std::to_string(atmosObjects);
        }
        // Five arguments need five placeholders: the format string carried three,
        // and fmt drops the surplus silently, so the Atmos marker and the whole
        // of atmosStr - dialNorm included - have never reached the log. Shape
        // matches the AC3/E-AC3 lines above.
        CLog::Log(LOGINFO,
                  "CAEStreamParser::SyncTrueHD - TrueHD stream detected ({} channels, {}Hz, "
                  "{}-bit{}{})",
                  m_info.m_channels, m_info.m_sampleRate, m_info.m_bitDepth,
                  hasAtmos ? ", Atmos" : "", atmosStr);

        m_hasSync = true;
        m_info.m_type = CAEStreamInfo::STREAM_TYPE_TRUEHD;
        m_syncFunc = &CAEStreamParser::SyncTrueHD;
        m_info.m_repeat = 1;
      }

      return skip;
    }
    else
    {
      // we cant sink to a subframe until we have the information from a master audio unit
      if (!m_hasSync)
        continue;

      // verify the parity
      int p = 0;
      uint8_t check = 0;
      for (int i = -1; i < m_substreams; ++i)
      {
        if (left < static_cast<unsigned int>(p + 2))
        {
          m_needBytes = p + 2;
          return skip;
        }
        check ^= data[p++];
        check ^= data[p++];
        if (i == -1 || data[p - 2] & 0x80)
        {
          if (left < static_cast<unsigned int>(p + 2))
          {
            m_needBytes = p + 2;
            return skip;
          }
          check ^= data[p++];
          check ^= data[p++];
        }
      }

      // if the parity nibble does not match
      if ((((check >> 4) ^ check) & 0xF) != 0xF)
      {
        // lost sync
        m_hasSync = false;
        CLog::Log(LOGINFO, "CAEStreamParser::SyncTrueHD - Sync Lost");
        continue;
      }
      else
      {
        m_fsize = length;
        return skip;
      }
    }
  }

  // lost sync
  m_hasSync = false;
  return skip;
}
