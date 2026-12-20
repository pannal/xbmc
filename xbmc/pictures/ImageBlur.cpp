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
#include <limits>
#include <new>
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

// A pass consumes one row at a time. Keep only the horizontal results still
// needed by the vertical window, including repeated edge rows in the sum.
template<typename T>
class BoxPass
{
public:
  BoxPass(size_t width, size_t height, size_t window)
    : m_width(width),
      m_height(height),
      m_window(window),
      m_rows(std::min(height, window) * width * 4),
      m_sum(width * 4)
  {
  }

  // At input y we can emit output y - radius. After the last input, reuse
  // the bottom row to drain the remaining outputs without reading the image.
  void Process(T* row, size_t y)
  {
    if (m_window == 1 || y >= m_height + m_window / 2)
      return;

    const size_t radius = m_window / 2;
    if (y > radius)
    {
      const T* leaving = Slot(y > m_window ? y - m_window : 0);
      for (size_t i = 0; i < m_sum.size(); ++i)
        m_sum[i] -= leaving[i];
    }

    T* entering = Slot(std::min(y, m_height - 1));
    if (y < m_height)
      Horizontal(row, entering);

    const unsigned int copies = y == 0 ? radius + 1 : 1;
    for (size_t i = 0; i < m_sum.size(); ++i)
      m_sum[i] += entering[i] * copies;
    if (y >= radius)
    {
      for (size_t i = 0; i < m_sum.size(); ++i)
        row[i] = static_cast<T>((m_sum[i] + radius) / m_window);
    }
  }

private:
  T* Slot(size_t y) { return m_rows.data() + (y % m_window) * m_width * 4; }

  void Horizontal(const T* src, T* dst) const
  {
    const size_t radius = m_window / 2;
    unsigned int sum[4]{};
    for (size_t c = 0; c < 4; ++c)
      sum[c] = (radius + 1) * src[c];
    for (size_t x = 1; x <= radius; ++x)
    {
      const T* p = src + std::min(x, m_width - 1) * 4;
      for (size_t c = 0; c < 4; ++c)
        sum[c] += p[c];
    }

    for (size_t x = 0; x < m_width; ++x)
    {
      const T* leave = src + (x > radius ? x - radius : 0) * 4;
      const T* enter = src + std::min(x + radius + 1, m_width - 1) * 4;
      for (size_t c = 0; c < 4; ++c)
      {
        dst[x * 4 + c] = static_cast<T>((sum[c] + radius) / m_window);
        sum[c] = sum[c] - leave[c] + enter[c];
      }
    }
  }

  const size_t m_width;
  const size_t m_height;
  const size_t m_window;
  std::vector<T> m_rows;
  std::vector<unsigned int> m_sum;
};

template<typename T>
bool BlurRows(uint8_t* pixels,
              size_t width,
              size_t height,
              size_t pitch,
              const std::array<int, 3>& boxes,
              const std::function<bool()>& interrupt)
{
  BoxPass<T> passes[] = {{width, height, static_cast<size_t>(boxes[0])},
                         {width, height, static_cast<size_t>(boxes[1])},
                         {width, height, static_cast<size_t>(boxes[2])}};
  std::vector<T> row(width * 4);
  const size_t delay = boxes[0] / 2 + boxes[1] / 2 + boxes[2] / 2;
  for (size_t y = 0; y < height + delay; ++y)
  {
    if (interrupt && interrupt())
      return false;
    if (y < height)
    {
      const uint8_t* src = pixels + y * pitch;
      if constexpr (sizeof(T) == 1)
        std::memcpy(row.data(), src, row.size());
      else
      {
        // Keep premultiplied components and alpha in [0,65025] across all passes.
        for (size_t i = 0; i < row.size(); i += 4)
        {
          const unsigned int alpha = src[i + 3];
          for (size_t c = 0; c < 3; ++c)
            row[i + c] = src[i + c] * alpha;
          row[i + 3] = 255 * alpha;
        }
      }
    }

    size_t input = y;
    for (size_t pass = 0; pass < 3; ++pass)
    {
      passes[pass].Process(row.data(), input);
      const size_t radius = boxes[pass] / 2;
      if (input < radius)
        break;
      input -= radius;
    }
    if (y < delay)
      continue;

    // The original row is already in the first window and can be overwritten.
    uint8_t* dst = pixels + (y - delay) * pitch;
    if constexpr (sizeof(T) == 1)
      std::memcpy(dst, row.data(), row.size());
    else
    {
      for (size_t i = 0; i < row.size(); i += 4)
      {
        const unsigned int alpha = row[i + 3];
        dst[i + 3] = (alpha + 127) / 255;
        for (size_t c = 0; c < 3; ++c)
          dst[i + c] = dst[i + 3] ? std::min(255U, (row[i + c] * 255U + alpha / 2) / alpha) : 0;
      }
    }
  }
  return true;
}

bool HasTransparency(const uint8_t* pixels,
                     unsigned int width,
                     unsigned int height,
                     unsigned int pitch)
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
              unsigned int radius,
              const std::function<bool()>& interrupt)
{
  if (!pixels || width == 0 || height == 0 || radius == 0)
    return false;
  if (interrupt && interrupt())
    return false;
  if (width > pitch / 4 || height > std::numeric_limits<size_t>::max() / pitch)
    return false;
  if (width == 1 && height == 1)
    return true;

  const auto boxes = BoxesForGauss(std::min(radius, MAX_BLUR_RADIUS));
  try
  {
    if (HasTransparency(pixels, width, height, pitch))
      return BlurRows<uint16_t>(pixels, width, height, pitch, boxes, interrupt);
    return BlurRows<uint8_t>(pixels, width, height, pitch, boxes, interrupt);
  }
  catch (const std::bad_alloc&)
  {
    return false;
  }
}

} // namespace KODI::PICTURES
