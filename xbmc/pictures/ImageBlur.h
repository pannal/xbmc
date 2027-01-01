/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace KODI::PICTURES
{

inline constexpr unsigned int MAX_BLUR_RADIUS = 256;

/*! \brief Parse a query-option blur radius string.
 \param raw option string from an image:// URL (e.g. "16")
 \return radius clamped to [1, MAX_BLUR_RADIUS], or 0 if invalid or non-positive
 */
unsigned int ParseBlurRadius(const std::string& raw);

/*! \brief Scale a requested blur radius when blurring a source image larger than the target box.
 \param radius requested blur radius at target dimensions
 \param srcWidth decoded source image width in pixels
 \param srcHeight decoded source image height in pixels
 \param targetWidth requested target width in pixels (0 if unspecified)
 \param targetHeight requested target height in pixels (0 if unspecified)
 \return effective blur radius clamped to [1, MAX_BLUR_RADIUS], or 0 when radius is 0
 */
unsigned int EffectiveBlurRadius(unsigned int radius,
                                 unsigned int srcWidth,
                                 unsigned int srcHeight,
                                 unsigned int targetWidth,
                                 unsigned int targetHeight);

/*! \brief Apply a 3-pass separable box blur approximating a Gaussian blur (sigma = radius)
 in-place on an 8-bit 4-channel (BGRA/RGBA) pixel buffer.
 \param pixels pointer to pixel buffer
 \param width active image width in pixels
 \param height active image height in pixels
 \param pitch row stride in bytes (must be >= width * 4)
 \param radius blur radius (sigma) in pixels; clamped to MAX_BLUR_RADIUS
 \param interrupt optional cancellation check
 \return false on invalid input, allocation failure or cancellation. Discard partial output.
 */
bool BlurBGRA(uint8_t* pixels,
              unsigned int width,
              unsigned int height,
              unsigned int pitch,
              unsigned int radius,
              const std::function<bool()>& interrupt = {});

} // namespace KODI::PICTURES
