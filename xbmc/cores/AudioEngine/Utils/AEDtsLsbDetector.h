/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <limits>
#include <vector>

struct AVCodecContext;
struct AVFrame;
struct AVPacket;

/*!
 * \brief Spots a periodic data layer in the least significant bits of 24-bit DTS-HD MA audio.
 *
 * Some lossless soundtracks carry a second data stream in the low bits of their PCM, which a
 * receiver detects after the audio starts (Auro-3D is one). The silent packets sent while
 * paused carry no such layer, so a receiver that has detected it drops it during the pause and
 * needs seconds to detect it again on resume. The layer shows as a correlation of the lowest
 * bit with itself one period later (1000 or 1024 samples, both occur), which plain audio and
 * dither do not have. This decodes the first half second of a stream to measure that
 * correlation; it does not decode the layer.
 */
class CAEDtsLsbDetector
{
public:
  enum class Result
  {
    UNKNOWN,
    ABSENT,
    PRESENT
  };

  static constexpr unsigned int LAG = 1024;
  static constexpr unsigned int LAGS[] = {1000, LAG}; // layer periods seen in the wild
  static constexpr unsigned int BASELINE_LAGS[] = {700, 1300, 1500}; // away from both periods
  static constexpr unsigned int WINDOW = 24000; // samples per channel, 0.5 s at 48 kHz
  static constexpr double THRESHOLD = 0.05;
  static constexpr unsigned int MAX_PACKETS = 1000; // give up after ~10 s without a verdict
  // decoded frames that cannot be judged (lossy, 16-bit, high rate) before giving up; a
  // lossless stream can start with core-only output while the decoder syncs
  static constexpr unsigned int MAX_UNJUDGED = 16;
  // digital silence is checked per block; longer than a period, so a layer's sparse marks in
  // otherwise silent audio leave no block empty
  static constexpr unsigned int BLOCK = 2048;

  CAEDtsLsbDetector();
  ~CAEDtsLsbDetector();
  CAEDtsLsbDetector(const CAEDtsLsbDetector&) = delete;
  CAEDtsLsbDetector& operator=(const CAEDtsLsbDetector&) = delete;

  void Reset();
  Result GetResult() const { return m_result; }

  /*!
   * \brief Decode one big-endian DTS-HD packet (core frame plus extension substream).
   * \return the verdict so far; only 24-bit lossless output can be PRESENT
   */
  Result Feed(const uint8_t* data, unsigned int size);

  /*!
   * \brief Add decoded 24-bit samples, one array per channel.
   */
  Result AddSamples(const int32_t* const* channels, unsigned int count, unsigned int samples);

  /*!
   * \brief Median over channels of the lag correlation of the lowest bit, less the channel's
   *        median correlation at BASELINE_LAGS; channels whose lowest bit hardly changes are
   *        left out.
   * \return the median, or NaN if too few channels can be scored
   */
  static double Score(const std::vector<std::vector<uint8_t>>& lsb, unsigned int lag);

  double GetScore() const { return m_score; }

private:
  bool OpenDecoder();
  void CloseDecoder();
  void Evaluate();
  void EndBlock();
  void ClearWindow();

  Result m_result = Result::UNKNOWN;
  double m_score = std::numeric_limits<double>::quiet_NaN();
  unsigned int m_packets = 0;
  unsigned int m_unjudged = 0;
  std::vector<std::vector<uint8_t>> m_lsb;
  bool m_audible = false;
  bool m_lsbUsed = false;
  std::vector<bool> m_blockActive; // per channel: a non-zero sample in the current block
  std::vector<bool> m_hasSilence; // per channel: a digitally silent block in this window
  std::vector<uint8_t> m_packet;
  AVCodecContext* m_codec = nullptr;
  AVPacket* m_avPacket = nullptr;
  AVFrame* m_frame = nullptr;
  bool m_decoderFailed = false;
};