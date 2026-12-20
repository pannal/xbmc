/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ImageBlur.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

namespace KODI::PICTURES
{

namespace
{

// Compute 3 odd box filter widths whose cascaded variance approximates a Gaussian of std-dev sigma
// (Kovesi, "Fast Almost-Gaussian Filtering", 2010).
std::array<int, 3> BoxesForGauss(double sigma)
{
  constexpr int n = 3;
  const double wIdeal = std::sqrt((12.0 * sigma * sigma / n) + 1.0);
  int wl = static_cast<int>(std::floor(wIdeal));
  if (wl % 2 == 0)
    --wl;
  if (wl < 1)
    wl = 1;
  const int wu = wl + 2;

  const double mIdeal =
      (12.0 * sigma * sigma - n * wl * wl - 4.0 * n * wl - 3.0 * n) / (-4.0 * wl - 4.0);
  const int m = std::clamp(static_cast<int>(std::lround(mIdeal)), 0, n);

  std::array<int, 3> boxes{};
  for (int i = 0; i < n; ++i)
    boxes[i] = (i < m) ? wl : wu;
  return boxes;
}

template<typename T>
void BoxBlurHorizontal(const T* src, T* dst, int width, int height, int radius)
{
  const int window = radius * 2 + 1;
  const int half = window / 2;

  for (int y = 0; y < height; ++y)
  {
    const T* rowSrc = src + static_cast<size_t>(y) * width * 4;
    T* rowDst = dst + static_cast<size_t>(y) * width * 4;

    int acc[4] = {0, 0, 0, 0};
    for (int c = 0; c < 4; ++c)
      acc[c] = (radius + 1) * static_cast<int>(rowSrc[c]);

    for (int x = 1; x <= radius; ++x)
    {
      const int clamped = std::min(x, width - 1);
      const T* p = rowSrc + static_cast<size_t>(clamped) * 4;
      for (int c = 0; c < 4; ++c)
        acc[c] += static_cast<int>(p[c]);
    }

    for (int x = 0; x < width; ++x)
    {
      T* out = rowDst + static_cast<size_t>(x) * 4;
      for (int c = 0; c < 4; ++c)
        out[c] = static_cast<T>((acc[c] + half) / window);

      const int leaveIdx = std::clamp(x - radius, 0, width - 1);
      const int enterIdx = std::clamp(x + radius + 1, 0, width - 1);
      const T* pLeave = rowSrc + static_cast<size_t>(leaveIdx) * 4;
      const T* pEnter = rowSrc + static_cast<size_t>(enterIdx) * 4;
      for (int c = 0; c < 4; ++c)
        acc[c] += static_cast<int>(pEnter[c]) - static_cast<int>(pLeave[c]);
    }
  }
}

template<typename T>
void BoxBlurVertical(const T* src, T* dst, int width, int height, int radius)
{
  const int window = radius * 2 + 1;
  const int half = window / 2;
  const size_t rowElems = static_cast<size_t>(width) * 4;

  for (int x = 0; x < width; ++x)
  {
    const size_t colOffset = static_cast<size_t>(x) * 4;

    int acc[4] = {0, 0, 0, 0};
    const T* top = src + colOffset;
    for (int c = 0; c < 4; ++c)
      acc[c] = (radius + 1) * static_cast<int>(top[c]);

    for (int y = 1; y <= radius; ++y)
    {
      const int clamped = std::min(y, height - 1);
      const T* p = src + static_cast<size_t>(clamped) * rowElems + colOffset;
      for (int c = 0; c < 4; ++c)
        acc[c] += static_cast<int>(p[c]);
    }

    for (int y = 0; y < height; ++y)
    {
      T* out = dst + static_cast<size_t>(y) * rowElems + colOffset;
      for (int c = 0; c < 4; ++c)
        out[c] = static_cast<T>((acc[c] + half) / window);

      const int leaveIdx = std::clamp(y - radius, 0, height - 1);
      const int enterIdx = std::clamp(y + radius + 1, 0, height - 1);
      const T* pLeave = src + static_cast<size_t>(leaveIdx) * rowElems + colOffset;
      const T* pEnter = src + static_cast<size_t>(enterIdx) * rowElems + colOffset;
      for (int c = 0; c < 4; ++c)
        acc[c] += static_cast<int>(pEnter[c]) - static_cast<int>(pLeave[c]);
    }
  }
}

bool HasTransparency(const uint8_t* pixels, unsigned int width, unsigned int height, unsigned int pitch)
{
  for (unsigned int y = 0; y < height; ++y)
  {
    const uint8_t* row = pixels + static_cast<size_t>(y) * pitch;
    for (unsigned int x = 0; x < width; ++x)
    {
      if (row[static_cast<size_t>(x) * 4 + 3] != 255)
        return true;
    }
  }
  return false;
}

} // namespace

unsigned int ParseBlurRadius(const std::string& raw)
{
  if (raw.empty())
    return 0;

  unsigned int value = 0;
  for (unsigned char ch : raw)
  {
    if (ch < '0' || ch > '9')
      return 0;
    if (value < MAX_BLUR_RADIUS)
    {
      value = value * 10U + static_cast<unsigned int>(ch - '0');
      if (value > MAX_BLUR_RADIUS)
        value = MAX_BLUR_RADIUS;
    }
  }
  return value;
}

unsigned int EffectiveBlurRadius(unsigned int radius,
                                 unsigned int srcWidth,
                                 unsigned int srcHeight,
                                 unsigned int targetWidth,
                                 unsigned int targetHeight)
{
  if (radius == 0)
    return 0;

  double scale = 1.0;
  if (targetWidth > 0 && srcWidth > targetWidth)
    scale = std::max(scale, static_cast<double>(srcWidth) / static_cast<double>(targetWidth));
  if (targetHeight > 0 && srcHeight > targetHeight)
    scale = std::max(scale, static_cast<double>(srcHeight) / static_cast<double>(targetHeight));

  const double scaled = std::round(static_cast<double>(radius) * scale);
  if (scaled >= static_cast<double>(MAX_BLUR_RADIUS))
    return MAX_BLUR_RADIUS;
  return std::max(1U, static_cast<unsigned int>(scaled));
}

bool BlurBGRA(uint8_t* pixels,
              unsigned int width,
              unsigned int height,
              unsigned int pitch,
              unsigned int radius)
{
  if (!pixels || width == 0 || height == 0 || radius == 0)
    return false;
  const size_t rowBytes = static_cast<size_t>(width) * 4;
  if (static_cast<size_t>(pitch) < rowBytes)
    return false;
  if (width == 1 && height == 1)
    return true;

  const unsigned int clampedRadius = std::min(radius, MAX_BLUR_RADIUS);
  const auto boxes = BoxesForGauss(static_cast<double>(clampedRadius));
  const int w = static_cast<int>(width);
  const int h = static_cast<int>(height);

  if (!HasTransparency(pixels, width, height, pitch))
  {
    const size_t tightBytes = rowBytes * static_cast<size_t>(height);
    std::vector<uint8_t> bufA(tightBytes);
    std::vector<uint8_t> bufB(tightBytes);

    for (unsigned int y = 0; y < height; ++y)
      std::memcpy(bufA.data() + static_cast<size_t>(y) * rowBytes,
                  pixels + static_cast<size_t>(y) * pitch, rowBytes);

    for (int boxWidth : boxes)
    {
      const int r = (boxWidth - 1) / 2;
      if (r <= 0)
        continue;
      BoxBlurHorizontal(bufA.data(), bufB.data(), w, h, r);
      BoxBlurVertical(bufB.data(), bufA.data(), w, h, r);
    }

    for (unsigned int y = 0; y < height; ++y)
      std::memcpy(pixels + static_cast<size_t>(y) * pitch,
                  bufA.data() + static_cast<size_t>(y) * rowBytes, rowBytes);

    return true;
  }

  // Straight-alpha pixels: premultiply RGB by alpha in exact uint16_t range (0..65025) so
  // transparent pixels do not bleed dark fringes into adjacent colored regions.
  const size_t elemCount = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
  std::vector<uint16_t> bufA(elemCount);
  std::vector<uint16_t> bufB(elemCount);

  for (unsigned int y = 0; y < height; ++y)
  {
    const uint8_t* srcRow = pixels + static_cast<size_t>(y) * pitch;
    uint16_t* dstRow = bufA.data() + static_cast<size_t>(y) * width * 4;
    for (unsigned int x = 0; x < width; ++x)
    {
      const size_t idx = static_cast<size_t>(x) * 4;
      const uint16_t a = srcRow[idx + 3];
      dstRow[idx + 0] = static_cast<uint16_t>(srcRow[idx + 0] * a);
      dstRow[idx + 1] = static_cast<uint16_t>(srcRow[idx + 1] * a);
      dstRow[idx + 2] = static_cast<uint16_t>(srcRow[idx + 2] * a);
      dstRow[idx + 3] = static_cast<uint16_t>(a * 255U);
    }
  }

  for (int boxWidth : boxes)
  {
    const int r = (boxWidth - 1) / 2;
    if (r <= 0)
      continue;
    BoxBlurHorizontal(bufA.data(), bufB.data(), w, h, r);
    BoxBlurVertical(bufB.data(), bufA.data(), w, h, r);
  }

  for (unsigned int y = 0; y < height; ++y)
  {
    const uint16_t* srcRow = bufA.data() + static_cast<size_t>(y) * width * 4;
    uint8_t* dstRow = pixels + static_cast<size_t>(y) * pitch;
    for (unsigned int x = 0; x < width; ++x)
    {
      const size_t idx = static_cast<size_t>(x) * 4;
      const unsigned int aScaled = srcRow[idx + 3];
      const unsigned int aOut = (aScaled + 127U) / 255U;
      if (aOut == 0 || aScaled == 0)
      {
        dstRow[idx + 0] = 0;
        dstRow[idx + 1] = 0;
        dstRow[idx + 2] = 0;
        dstRow[idx + 3] = 0;
      }
      else
      {
        const unsigned int half = aScaled / 2U;
        for (int c = 0; c < 3; ++c)
        {
          const unsigned int straight = (static_cast<unsigned int>(srcRow[idx + c]) * 255U + half) / aScaled;
          dstRow[idx + c] = static_cast<uint8_t>(std::min(255U, straight));
        }
        dstRow[idx + 3] = static_cast<uint8_t>(std::min(255U, aOut));
      }
    }
  }

  return true;
}

} // namespace KODI::PICTURES
