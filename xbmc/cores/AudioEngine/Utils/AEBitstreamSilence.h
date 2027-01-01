/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <vector>

class CAEStreamInfo;

/*!
 * \brief Builds decodable silent AC-3, E-AC-3 and DTS core packets.
 *
 * Some receivers flush their decoder when a passthrough bitstream stops, so the
 * audio they still held at that moment is never heard. Sending silent frames of
 * the same format while paused keeps the decoder running. The silent packet
 * keeps the size and header of the source packet so the receiver sees no format
 * change, and AC-3 and E-AC-3 frames are filled with skip data because some
 * receivers also mute frames that are mostly empty. A DTS-HD packet becomes a
 * silent copy of its core frame followed by a silent copy of its DTS-HD MA or HRA
 * extension substream, or the silent core alone if the extension isn't supported.
 * An XCH core with an unsupported HD extension is rejected instead.
 */
class CAEBitstreamSilence
{
public:
  /*!
   * \brief Generate a silent packet that matches a passthrough packet.
   * \param info stream info of the packet
   * \param data the packet
   * \param size packet size in bytes
   * \param out receives the silent packet, which has the same size as the packet, except
   *            for DTS-HD, where the silent extension substream is shorter or absent
   * \param keepDtsX if false, use the silent core alone for recognized DTS:X extensions
   * \return false with an empty out if the packet is not supported
   */
  static bool Generate(const CAEStreamInfo& info,
                       const uint8_t* data,
                       unsigned int size,
                       std::vector<uint8_t>& out,
                       bool keepDtsX = false);

  /*!
   * \brief Generate a silent packet from a DTS or DTS-HD packet alone, as the startup prime
   * and the pre-roll bridge need: the packet's core frame size picks core-only or DTS-HD.
   *
   * DTS:X data is kept. The core frame keeps the source's rate, layout, bitrate and size and
   * codes no subband samples. A DTS-HD packet's lossless (MA), XXCH or XBR (HRA) extension is
   * rewritten with silent data, so the receiver locks to the stream's own format; lossless
   * DTS:X data is kept when its position can be confirmed. Other extensions, and ones that
   * can't be checked or rewritten, yield the silent core alone: a smoothed stream's split
   * lossless frame, an HRA asset followed by data (DTS:X over HRA), or DTS:X, XLL delay or
   * sync fields that can't be confirmed.
   * \return false with an empty out for 14-bit, little-endian DTS-HD or otherwise unsupported
   * frames
   */
  static bool GenerateDts(const uint8_t* data,
                          unsigned int size,
                          bool dataIsLE,
                          std::vector<uint8_t>& out);
};

/*!
 * \brief Builds 48 kHz TrueHD silence access units, for the startup prime and for pauses.
 *
 * Units are 40 samples long and follow a 16-unit restart cycle. The built-in units are
 * ffmpeg's TrueHD encoding of 5.1 digital silence; content with another layout (7.1,
 * Atmos) gets units in its own layout, copied from one of its major sync units. Packing
 * the units into MAT frames is left to the caller.
 */
class CAETrueHDSilence
{
public:
  /*!
   * \brief The content's TrueHD layout that layout-matched silence copies: the major sync
   * and each substream's restart header, taken from an access unit that starts with both.
   */
  struct Layout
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
  static bool ParseLayout(const uint8_t* unit, size_t size, Layout& layout);

  /*!
   * \brief Appends built-in 5.1 silence unit index (of the 16-unit restart cycle) with the
   * given input_timing. Only the timing fields, restart header checksums, substream parity
   * and check bytes and header check nibbles are computed; restart headers carry
   * output_timing = input_timing + 40, as the encoder writes them.
   */
  static void AppendUnit(std::vector<uint8_t>& out, size_t index, uint16_t timing);

  /*!
   * \brief Appends silence unit index (of the 16-unit restart cycle) in the content's own
   * layout: the content's major sync and restart headers with output_timing, the lossless
   * check and checksums recomputed, and every substream coding zero samples (no filters,
   * no residual bits, no noise and, in the Atmos substream, one all-zero matrix). The units
   * carry no extra data, so Atmos object metadata starts with the content.
   */
  static void AppendUnit(std::vector<uint8_t>& out,
                         const Layout& layout,
                         size_t index,
                         uint16_t timing);
};
