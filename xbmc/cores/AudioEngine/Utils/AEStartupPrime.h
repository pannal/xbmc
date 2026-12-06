/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/Utils/AEStreamInfo.h"

#include <cstddef>
#include <cstdint>

extern "C"
{
#include <libavcodec/codec_id.h>
}

/*!
 * \brief Policy for the opt-in passthrough startup prime.
 *
 * When enabled, the sink sends encoded silence in the content's format before the
 * first content burst and the player holds its clock until the content reaches the
 * sink. Only AC-3 and E-AC-3 are primed, because the silence is made by the
 * on-device encoder; every other format keeps the stock start.
 */
namespace AEStartupPrime
{
//! Silence sent ahead of the content. Stays below the 2 s synchronous sink timeouts.
constexpr unsigned int PRIME_MS = 1500;
static_assert(PRIME_MS < 2000, "the prime must finish within the sink message timeouts");

constexpr bool IsPrimeCodec(AVCodecID codec)
{
  return codec == AV_CODEC_ID_AC3 || codec == AV_CODEC_ID_EAC3;
}

constexpr bool IsPrimeType(CAEStreamInfo::DataType type)
{
  return type == CAEStreamInfo::STREAM_TYPE_AC3 || type == CAEStreamInfo::STREAM_TYPE_EAC3;
}

//! Sink frames the prime may write: whole bursts never run past PRIME_MS.
constexpr uint64_t MaxPrimeFrames(unsigned int sinkRate)
{
  return static_cast<uint64_t>(PRIME_MS) * sinkRate / 1000;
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
    size_t count, uint64_t maxFrames, Cancelled&& cancelled, Prepare&& prepare, Write&& write)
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
} // namespace AEStartupPrime
