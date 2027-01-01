/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Utils/AEStreamInfo.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

extern "C"
{
#include <libavcodec/codec_id.h>
}

/*!
 * \brief Policy for the startup prime (on by default, coreelec.audio.startupprime).
 *
 * When enabled, the sink sends encoded silence in the content's format before the
 * first content burst and the player holds its clock until the content reaches the
 * sink. AC-3 and E-AC-3 silence is made by the on-device encoder, DTS and DTS-HD
 * silence from the first packet's headers, and 48 kHz TrueHD silence from built-in silent
 * 5.1 access units or, for 7.1 and Atmos, in the content's own layout, retimed to the
 * content; every other format keeps the stock start.
 */
namespace AEStartupPrime
{
//! Medium Lock's length, also used for an unknown stored profile and as the default of the old
//! coreelec.audio.startupprimems setting.
//! Every synchronous sink command cancels the prime between bursts, so its length is not
//! bound by their 2 s timeouts; the cap keeps the content well inside the player's 5 s
//! startup hold, and each step delays the start of playback by the same amount.
constexpr unsigned int DEFAULT_PRIME_MS = 1500;
constexpr unsigned int MIN_PRIME_MS = 500;
constexpr unsigned int MAX_PRIME_MS = 3000;
constexpr unsigned int PRIME_STEP_MS = 250;
static_assert(MAX_PRIME_MS <= 3000, "the content must reach the sink within the 5 s startup hold");

constexpr unsigned int ClampPrimeMs(int ms)
{
  return ms < static_cast<int>(MIN_PRIME_MS)   ? MIN_PRIME_MS
         : ms > static_cast<int>(MAX_PRIME_MS) ? MAX_PRIME_MS
                                               : static_cast<unsigned int>(ms);
}

//! The prime left after a credit for silence already sent ahead of it, never below zero. With
//! keepMinimum the prime still writes up to MIN_PRIME_MS of the content's own silence.
constexpr unsigned int RemainingPrimeMs(unsigned int primeMs, unsigned int creditMs, bool keepMinimum)
{
  const unsigned int rest = primeMs > creditMs ? primeMs - creditMs : 0u;
  return keepMinimum ? std::max(rest, std::min(primeMs, MIN_PRIME_MS)) : rest;
}

//! How long the transport must have played without a break before the receiver counts as locked
//! to it, so a start in the same format skips the prime: the longest prime any profile writes.
constexpr unsigned int LOCKED_RUNNING_MS = MAX_PRIME_MS;

//! Whether a start may skip the prime: the transport is running, the engine saw no output change,
//! no early or bridge silence is waiting to be credited, and the transport has played for at least
//! LOCKED_RUNNING_MS. A sink opened or restarted moments before (a display reset, a codec change at
//! the same output rate and layout) has not given the receiver time to lock, even when the engine's
//! format comparison found no change.
constexpr bool CanSkipPrime(bool running,
                            bool reopened,
                            bool formatChanged,
                            unsigned int creditMs,
                            unsigned int runningMs)
{
  return running && !reopened && !formatChanged && creditMs == 0 &&
         runningMs >= LOCKED_RUNNING_MS;
}

//! Whether a bitstream start changes what the receiver decodes. DTS-HD MA with and without DTS:X
//! share a stream type and output format, so the engine's format comparison cannot see that
//! switch; the sink keeps the DTS:X flag of the last stream it carried.
constexpr bool BitstreamChanged(bool engineFormatChanged, bool raw, bool sinkDtsX, bool streamDtsX)
{
  return engineFormatChanged || (raw && sinkDtsX != streamDtsX);
}

namespace detail
{
constexpr char Lower(char c)
{
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
}

constexpr bool ContainsNoCase(std::string_view text, std::string_view word)
{
  if (word.size() > text.size())
    return false;
  for (size_t i = 0; i + word.size() <= text.size(); ++i)
  {
    size_t j = 0;
    while (j < word.size() && Lower(text[i + j]) == Lower(word[j]))
      ++j;
    if (j == word.size())
      return true;
  }
  return false;
}
} // namespace detail

/*!
 * \brief Whether a PCM output may feed a receiver that must lock to a new format.
 *
 * HDMI, DisplayPort and S/PDIF outputs (digitalType) always qualify, as does every output on the
 * Amlogic card: its multichannel HDMI PCM device (surround71) enumerates as plain PCM. Bluetooth
 * and ALSA devices on another card (e.g. a USB DAC) do not. A name that doesn't say which card it
 * uses (the ALSA default device, a numbered card, another audio server) is primed.
 */
constexpr bool IsPcmPrimeOutput(std::string_view driver, std::string_view device, bool digitalType)
{
  if (digitalType)
    return true;
  if (detail::ContainsNoCase(device, "bluez") || detail::ContainsNoCase(device, "bluealsa") ||
      detail::ContainsNoCase(device, "bluetooth"))
    return false;
  if (driver == "ALSA" && detail::ContainsNoCase(device, "CARD="))
    return detail::ContainsNoCase(device, "CARD=AMLAUGESOUND");
  return true;
}

constexpr bool IsPrimeCodec(AVCodecID codec)
{
  return codec == AV_CODEC_ID_AC3 || codec == AV_CODEC_ID_EAC3 || codec == AV_CODEC_ID_DTS ||
         codec == AV_CODEC_ID_TRUEHD;
}

//! DTS and DTS-HD are primed with silent copies of the first packet, packed as the stream's own type.
constexpr bool IsDtsType(CAEStreamInfo::DataType type)
{
  switch (type)
  {
    case CAEStreamInfo::STREAM_TYPE_DTS_512:
    case CAEStreamInfo::STREAM_TYPE_DTS_1024:
    case CAEStreamInfo::STREAM_TYPE_DTS_2048:
    case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
    case CAEStreamInfo::STREAM_TYPE_DTSHD:
    case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
      return true;
    default:
      return false;
  }
}

constexpr bool IsPrimeType(CAEStreamInfo::DataType type)
{
  return type == CAEStreamInfo::STREAM_TYPE_AC3 || type == CAEStreamInfo::STREAM_TYPE_EAC3 ||
         type == CAEStreamInfo::STREAM_TYPE_TRUEHD || IsDtsType(type);
}

//! Receivers lock onto some formats more slowly than others, so each family can override the
//! prime length. A DTS-HD or DTS:X stream sent as its core is primed as DTS.
enum class PrimeFamily
{
  NONE,
  AC3,
  EAC3,
  DTS,
  DTSHD,
  DTSX,
  TRUEHD,
  PCM, //!< Decoded (PCM) audio of any channel count, primed with PCM silence
};

inline PrimeFamily FamilyOf(const CAEStreamInfo& info)
{
  switch (info.m_type)
  {
    case CAEStreamInfo::STREAM_TYPE_AC3:
      return PrimeFamily::AC3;
    case CAEStreamInfo::STREAM_TYPE_EAC3:
      return PrimeFamily::EAC3;
    case CAEStreamInfo::STREAM_TYPE_DTS_512:
    case CAEStreamInfo::STREAM_TYPE_DTS_1024:
    case CAEStreamInfo::STREAM_TYPE_DTS_2048:
    case CAEStreamInfo::STREAM_TYPE_DTSHD_CORE:
      return PrimeFamily::DTS;
    case CAEStreamInfo::STREAM_TYPE_DTSHD:
    case CAEStreamInfo::STREAM_TYPE_DTSHD_MA:
      return info.m_dtsX ? PrimeFamily::DTSX : PrimeFamily::DTSHD;
    case CAEStreamInfo::STREAM_TYPE_TRUEHD:
      return PrimeFamily::TRUEHD;
    default:
      return PrimeFamily::NONE;
  }
}

constexpr std::string_view FamilyName(PrimeFamily family)
{
  switch (family)
  {
    case PrimeFamily::AC3:
      return "ac3";
    case PrimeFamily::EAC3:
      return "eac3";
    case PrimeFamily::DTS:
      return "dts";
    case PrimeFamily::DTSHD:
      return "dtshd";
    case PrimeFamily::DTSX:
      return "dtsx";
    case PrimeFamily::TRUEHD:
      return "truehd";
    case PrimeFamily::PCM:
      return "pcm";
    default:
      return "none";
  }
}

//! The length the old per-format settings gave: a family's length (0 means "use the receiver
//! prime length") or else the receiver prime length. Only the settings upgrade still uses it.
constexpr unsigned int EffectivePrimeMs(int defaultMs, int familyMs)
{
  return ClampPrimeMs(familyMs > 0 ? familyMs : defaultMs);
}

//! Values of coreelec.audio.startupprime.profile. They are stored in guisettings.xml, so
//! existing values must never change; append new profiles rather than renumbering.
enum PrimeProfile : int
{
  PRIME_PROFILE_MEDIUM_LOCK = 0, // stored by builds that called it Generic
  PRIME_PROFILE_SLOW_LOCK = 1, // stored by builds that called it Denon / Marantz
  PRIME_PROFILE_FAST_LOCK = 2, // stored by builds that called it Pioneer / Onkyo
  PRIME_PROFILE_CUSTOM = 99,
};

//! The profile a fresh install uses; settings.xml must default to the same value.
constexpr int DEFAULT_PRIME_PROFILE = PRIME_PROFILE_CUSTOM;

//! Default Custom length of a family; settings.xml must default to the same values. The
//! lossless formats get longer, since receivers tend to take longer to lock on to them.
constexpr unsigned int DefaultCustomMs(PrimeFamily family)
{
  switch (family)
  {
    case PrimeFamily::DTSHD:
    case PrimeFamily::DTSX:
    case PrimeFamily::TRUEHD:
      return 1000u;
    default:
      return 750u;
  }
}

//! Whether the settings upgrade moves the pre-profile lengths to Custom: only for a profile
//! the user never chose, i.e. Medium (the old default) or Custom still at its default lengths.
constexpr bool AdoptsOldLengths(int profile, bool customAtDefaults)
{
  return profile == PRIME_PROFILE_MEDIUM_LOCK ||
         (profile == PRIME_PROFILE_CUSTOM && customAtDefaults);
}

static_assert(ClampPrimeMs(DefaultCustomMs(PrimeFamily::AC3)) == DefaultCustomMs(PrimeFamily::AC3) &&
              (DefaultCustomMs(PrimeFamily::AC3) - MIN_PRIME_MS) % PRIME_STEP_MS == 0);
static_assert(ClampPrimeMs(DefaultCustomMs(PrimeFamily::TRUEHD)) ==
                  DefaultCustomMs(PrimeFamily::TRUEHD) &&
              (DefaultCustomMs(PrimeFamily::TRUEHD) - MIN_PRIME_MS) % PRIME_STEP_MS == 0);

//! Prime length for a family under a receiver profile. customMs is the family's Custom
//! setting and is used only by the Custom profile. Receivers that lock on quickly (about
//! 0.5-1 s measured on a Pioneer SC-71) need Fast; slow ones (1.6-2.8 s on a Marantz AV8805A)
//! need Slow.
constexpr unsigned int ProfilePrimeMs(int profile, PrimeFamily family, int customMs)
{
  switch (profile)
  {
    case PRIME_PROFILE_CUSTOM:
      return ClampPrimeMs(customMs);
    case PRIME_PROFILE_SLOW_LOCK:
      return 2500u;
    case PRIME_PROFILE_FAST_LOCK:
      return 500u;
    default:
      return DEFAULT_PRIME_MS;
  }
}

static_assert(ProfilePrimeMs(PRIME_PROFILE_MEDIUM_LOCK, PrimeFamily::TRUEHD, 3000) == DEFAULT_PRIME_MS);
static_assert(ProfilePrimeMs(PRIME_PROFILE_SLOW_LOCK, PrimeFamily::TRUEHD, 0) == 2500);
static_assert(ProfilePrimeMs(PRIME_PROFILE_SLOW_LOCK, PrimeFamily::EAC3, 0) == 2500);
static_assert(ProfilePrimeMs(PRIME_PROFILE_FAST_LOCK, PrimeFamily::DTSX, 0) == MIN_PRIME_MS);
static_assert(ProfilePrimeMs(PRIME_PROFILE_CUSTOM, PrimeFamily::AC3, 2250) == 2250);
static_assert(ProfilePrimeMs(PRIME_PROFILE_CUSTOM, PrimeFamily::AC3, 0) == MIN_PRIME_MS);
static_assert(ProfilePrimeMs(7, PrimeFamily::AC3, 0) == DEFAULT_PRIME_MS,
              "an unknown stored profile falls back to Medium Lock");

//! Silent DTS frames that cover primeMs, assuming the shortest core frame of 256 samples.
//! The burst cap trims the surplus.
constexpr size_t DtsPrimeFrames(unsigned int contentRate, unsigned int primeMs)
{
  return static_cast<size_t>(primeMs) * contentRate / 1000 / 256 + 1;
}

/*!
 * \brief Makes a silent packet with the headers of a DTS or DTS-HD packet.
 *
 * Uses the pause silence's rewriter (CAEBitstreamSilence::Generate), so the prime and
 * pauses send the same silence. The core frame keeps the source's rate, layout, bitrate
 * and size and codes no subband samples. A DTS-HD packet's lossless (MA), XXCH or XBR
 * (HRA) extension is rewritten with silent data, so the receiver locks to the stream's own
 * format; lossless DTS:X data is kept when its position can be confirmed. Other
 * extensions, and ones that can't be checked or rewritten, yield the silent core alone:
 * a smoothed stream's split lossless frame, an HRA asset followed by data (DTS:X over
 * HRA), or DTS:X, XLL delay or sync fields that can't be confirmed.
 * \return false with an empty out for 14-bit, little-endian DTS-HD or otherwise unsupported
 * frames
 */
bool MakeDtsSilence(const uint8_t* data,
                    unsigned int size,
                    bool dataIsLE,
                    std::vector<uint8_t>& out);

/*!
 * \brief Builds 48 kHz 5.1 TrueHD silence without a file or an encoder.
 *
 * Writes units 40-sample access units whose input_timing starts at firstTiming and steps
 * by 40. The units are ffmpeg's TrueHD encoding of digital silence (a major sync unit
 * with restart headers every 16 units), so only the timing fields, restart header
 * checksums, substream parity and checksum bytes and header check nibbles are computed.
 * Restart headers carry output_timing = input_timing + 40, as the encoder writes them.
 */
std::vector<uint8_t> MakeTrueHDSilence(size_t units, uint16_t firstTiming);

/*!
 * \brief Appends silence unit index (of the 16-unit restart cycle) with the given
 * input_timing, its restart output_timing and all checksums made consistent with it.
 */
void AppendTrueHDSilenceUnit(std::vector<uint8_t>& out, size_t index, uint16_t timing);

/*!
 * \brief The content's TrueHD layout that layout-matched silence copies: the major sync
 * and each substream's restart header, taken from an access unit that starts with both.
 */
struct TrueHDLayout
{
  struct Substream
  {
    std::vector<uint8_t> restart; //!< restart header from the sync word, before its CRC
    unsigned int restartBits{0};
    unsigned int sync{0};
    unsigned int minChan{0};
    unsigned int maxChan{0};
    unsigned int maxMatrixChan{0};
  };
  std::vector<uint8_t> majorSync;
  std::vector<Substream> substreams;
  uint16_t latency{0}; //!< output_timing - input_timing of the content
};

/*!
 * \brief Reads the layout from a TrueHD access unit that starts with a major sync,
 * 8-channel and 16-channel (Atmos) substreams included.
 * \return false if the unit is truncated, is not a TrueHD major sync unit, or a substream
 * lacks a restart header or check data
 */
bool ParseTrueHDLayout(const uint8_t* unit, size_t size, TrueHDLayout& layout);

/*!
 * \brief Appends silence unit index (of the 16-unit restart cycle) in the content's own
 * layout: the content's major sync and restart headers with output_timing, the lossless
 * check and checksums recomputed, and every substream coding zero samples (no filters,
 * no residual bits, no noise and, in the Atmos substream, one all-zero matrix). The units
 * carry no extra data, so Atmos object metadata starts with the content.
 */
void AppendTrueHDSilenceUnit(std::vector<uint8_t>& out,
                             const TrueHDLayout& layout,
                             size_t index,
                             uint16_t timing);

//! Sink frames the prime may write: whole bursts never run past primeMs.
constexpr uint64_t MaxPrimeFrames(unsigned int sinkRate, unsigned int primeMs)
{
  return static_cast<uint64_t>(primeMs) * sinkRate / 1000;
}

//! TrueHD access units the prime writes: 24 per whole 20 ms MAT burst within primeMs.
constexpr size_t TrueHDPrimeUnits(unsigned int primeMs)
{
  return static_cast<size_t>(primeMs / 20) * 24;
}

enum class PrimeStop
{
  Complete, //!< all frames written, or the next burst would pass the cap
  Cancelled, //!< cancelled between bursts; the output is aligned
  WriteFailed, //!< a burst was refused before any of it was written; the output is aligned
  Truncated, //!< a burst was cut after a partial write; the output is misframed
};

struct PrimeResult
{
  PrimeStop stop{PrimeStop::Complete};
  size_t codecFrames{0}; //!< encoded frames consumed
  unsigned int bursts{0}; //!< complete IEC bursts written
  uint64_t sinkFrames{0}; //!< sink frames written
};

/*!
 * \brief Writes whole IEC bursts of encoded silence, at most maxFrames sink frames.
 *
 * maxFrames is read before every burst, so the write callback may raise it.
 *
 * Cancellation is only checked between bursts: a started burst is finished, because
 * content after a partial burst is misframed.
 *
 * \param cancelled () -> bool
 * \param prepare (index) -> sink frames of the burst for encoded frame index, 0 while
 *        the packer accumulates frames
 * \param write (offset, frames) -> sink frames accepted, 0 when the sink refused
 */
template<typename Cancelled, typename Prepare, typename Write>
PrimeResult WritePrimeBursts(
    size_t count, const uint64_t& maxFrames, Cancelled&& cancelled, Prepare&& prepare, Write&& write)
{
  PrimeResult result;
  for (size_t i = 0; i < count; ++i)
  {
    if (cancelled())
    {
      result.stop = PrimeStop::Cancelled;
      return result;
    }
    const unsigned int burst = prepare(i);
    if (burst == 0)
    {
      result.codecFrames = i + 1;
      continue;
    }
    if (result.sinkFrames + burst > maxFrames)
      return result;
    unsigned int done = 0;
    while (done < burst)
    {
      const unsigned int accepted = write(done, burst - done);
      if (accepted == 0 || accepted > burst - done)
      {
        result.stop = done > 0 ? PrimeStop::Truncated : PrimeStop::WriteFailed;
        return result;
      }
      done += accepted;
      result.sinkFrames += accepted;
    }
    ++result.bursts;
    result.codecFrames = i + 1;
  }
  return result;
}

//! Whether silence of the played type may serve as the default for a library codec name
//! (StreamUtils::GetCodecName), so a different track never fills that codec's default.
inline bool LibraryCodecMatches(std::string_view codec, CAEStreamInfo::DataType type)
{
  const auto starts = [codec](std::string_view p) { return codec.substr(0, p.size()) == p; };
  if (codec == "ac3")
    return type == CAEStreamInfo::STREAM_TYPE_AC3;
  if (starts("eac3"))
    return type == CAEStreamInfo::STREAM_TYPE_EAC3;
  if (starts("truehd"))
    return type == CAEStreamInfo::STREAM_TYPE_TRUEHD;
  if (starts("dtshd_ma"))
    return type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
  if (starts("dtshd_hra"))
    return type == CAEStreamInfo::STREAM_TYPE_DTSHD;
  if (codec == "dca" || starts("dts_"))
    return type == CAEStreamInfo::STREAM_TYPE_DTS_512 ||
           type == CAEStreamInfo::STREAM_TYPE_DTS_1024 ||
           type == CAEStreamInfo::STREAM_TYPE_DTS_2048 ||
           type == CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
  return false;
}

struct EarlyCacheEntry
{
  int64_t age; //!< larger is older
  uint64_t bytes;
  bool item; //!< per-item entry; defaults are kept unless the byte budget needs them
};

//! Entries to delete so at most maxItems item entries remain and all entries fit maxBytes.
//! Oldest items go first; defaults only when items alone cannot meet the budget.
inline std::vector<size_t> EarlyCacheVictims(const std::vector<EarlyCacheEntry>& entries,
                                             size_t maxItems,
                                             uint64_t maxBytes)
{
  std::vector<size_t> order(entries.size());
  for (size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  // Items before defaults, oldest first.
  std::sort(order.begin(), order.end(), [&entries](size_t a, size_t b) {
    if (entries[a].item != entries[b].item)
      return entries[a].item;
    return entries[a].age > entries[b].age;
  });
  size_t items = 0;
  uint64_t total = 0;
  for (const auto& e : entries)
  {
    items += e.item ? 1 : 0;
    total += e.bytes;
  }
  std::vector<size_t> victims;
  for (size_t i : order)
  {
    if (items <= maxItems && total <= maxBytes)
      break;
    if (!entries[i].item && total <= maxBytes)
      break;
    victims.push_back(i);
    items -= entries[i].item ? 1 : 0;
    total -= entries[i].bytes;
  }
  return victims;
}
} // namespace AEStartupPrime
