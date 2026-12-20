/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "pictures/ImageBlur.h"

#include <algorithm>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

using namespace KODI::PICTURES;

TEST(TestImageBlur, ParseBlurRadiusAcceptsValidAndClamps)
{
  EXPECT_EQ(ParseBlurRadius("1"), 1U);
  EXPECT_EQ(ParseBlurRadius("16"), 16U);
  EXPECT_EQ(ParseBlurRadius("256"), 256U);
  EXPECT_EQ(ParseBlurRadius("500"), MAX_BLUR_RADIUS);
  EXPECT_EQ(ParseBlurRadius("99999999999999999999"), MAX_BLUR_RADIUS);
}

TEST(TestImageBlur, ParseBlurRadiusRejectsInvalid)
{
  EXPECT_EQ(ParseBlurRadius(""), 0U);
  EXPECT_EQ(ParseBlurRadius("0"), 0U);
  EXPECT_EQ(ParseBlurRadius("-1"), 0U);
  EXPECT_EQ(ParseBlurRadius("-16"), 0U);
  EXPECT_EQ(ParseBlurRadius("abc"), 0U);
  EXPECT_EQ(ParseBlurRadius("16px"), 0U);
  EXPECT_EQ(ParseBlurRadius(" 16"), 0U);
  EXPECT_EQ(ParseBlurRadius("16 "), 0U);
  EXPECT_EQ(ParseBlurRadius("+16"), 0U);
}

TEST(TestImageBlur, EffectiveBlurRadiusScalesWhenSourceExceedsTarget)
{
  EXPECT_EQ(EffectiveBlurRadius(0, 1280, 720, 512, 288), 0U);
  EXPECT_EQ(EffectiveBlurRadius(16, 300, 169, 512, 288), 16U);
  EXPECT_EQ(EffectiveBlurRadius(16, 300, 169, 0, 0), 16U);
  EXPECT_EQ(EffectiveBlurRadius(16, 1280, 720, 512, 288), 40U);
  EXPECT_EQ(EffectiveBlurRadius(100, 3840, 2160, 320, 180), MAX_BLUR_RADIUS);
}

TEST(TestImageBlur, BlurBGRAPreservesUniformSurface)
{
  constexpr unsigned int width = 32;
  constexpr unsigned int height = 18;
  constexpr unsigned int pitch = width * 4;
  std::vector<uint8_t> pixels(height * pitch);
  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width; ++x)
    {
      uint8_t* p = pixels.data() + y * pitch + x * 4;
      p[0] = 37;
      p[1] = 128;
      p[2] = 219;
      p[3] = 200;
    }
  }

  ASSERT_TRUE(BlurBGRA(pixels.data(), width, height, pitch, 16));

  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width; ++x)
    {
      const uint8_t* p = pixels.data() + y * pitch + x * 4;
      EXPECT_EQ(p[0], 37);
      EXPECT_EQ(p[1], 128);
      EXPECT_EQ(p[2], 219);
      EXPECT_EQ(p[3], 200);
    }
  }
}

TEST(TestImageBlur, BlurBGRASmoothsHighContrastStepEdge)
{
  constexpr unsigned int width = 80;
  constexpr unsigned int height = 40;
  constexpr unsigned int pitch = width * 4;
  std::vector<uint8_t> pixels(height * pitch, 0);

  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width; ++x)
    {
      uint8_t* p = pixels.data() + y * pitch + x * 4;
      const uint8_t v = (x < width / 2) ? 0 : 255;
      p[0] = v;
      p[1] = v;
      p[2] = v;
      p[3] = 255;
    }
  }

  ASSERT_TRUE(BlurBGRA(pixels.data(), width, height, pitch, 8));

  const unsigned int midY = height / 2;
  const uint8_t leftEdge = pixels[midY * pitch + 0 * 4];
  const uint8_t midLeft = pixels[midY * pitch + (width / 2 - 1) * 4];
  const uint8_t midRight = pixels[midY * pitch + (width / 2) * 4];
  const uint8_t rightEdge = pixels[midY * pitch + (width - 1) * 4];

  // Center step (originally 0 -> 255) must become a smooth transition near ~127.
  EXPECT_LT(leftEdge, 30);
  EXPECT_GT(midLeft, 95);
  EXPECT_LT(midLeft, 155);
  EXPECT_GT(midRight, 100);
  EXPECT_LT(midRight, 160);
  EXPECT_LT(static_cast<int>(midRight) - static_cast<int>(midLeft), 25);
  EXPECT_GT(rightEdge, 225);

  // Monotonically non-decreasing across the horizontal gradient.
  for (unsigned int x = 1; x < width; ++x)
  {
    EXPECT_LE(pixels[midY * pitch + (x - 1) * 4], pixels[midY * pitch + x * 4]);
  }
}

TEST(TestImageBlur, BlurBGRASmoothsVerticalStep)
{
  constexpr unsigned int width = 32;
  constexpr unsigned int height = 64;
  constexpr unsigned int pitch = width * 4;
  std::vector<uint8_t> pixels(height * pitch, 0);

  for (unsigned int y = 0; y < height; ++y)
  {
    const uint8_t v = (y < height / 2) ? 0 : 255;
    for (unsigned int x = 0; x < width; ++x)
    {
      uint8_t* p = pixels.data() + y * pitch + x * 4;
      p[0] = v;
      p[1] = v;
      p[2] = v;
      p[3] = 255;
    }
  }

  ASSERT_TRUE(BlurBGRA(pixels.data(), width, height, pitch, 6));

  const unsigned int midX = width / 2;
  for (int c = 0; c < 3; ++c)
  {
    const uint8_t top = pixels[0 * pitch + midX * 4 + c];
    const uint8_t midAbove = pixels[(height / 2 - 1) * pitch + midX * 4 + c];
    const uint8_t midBelow = pixels[(height / 2) * pitch + midX * 4 + c];
    const uint8_t bottom = pixels[(height - 1) * pitch + midX * 4 + c];
    EXPECT_LT(top, 20);
    EXPECT_GT(midAbove, 95);
    EXPECT_LT(midAbove, 155);
    EXPECT_LT(static_cast<int>(midBelow) - static_cast<int>(midAbove), 30);
    EXPECT_GT(bottom, 235);
  }
}

TEST(TestImageBlur, BlurBGRAAvoidsDarkFringingOnStraightAlpha)
{
  constexpr unsigned int width = 32;
  constexpr unsigned int height = 8;
  constexpr unsigned int pitch = width * 4;
  std::vector<uint8_t> pixels(height * pitch, 0);

  // Left half: opaque red (BGRA = 0, 0, 255, 255). Right half: transparent black (0, 0, 0, 0).
  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width / 2; ++x)
    {
      uint8_t* p = pixels.data() + y * pitch + x * 4;
      p[0] = 0;
      p[1] = 0;
      p[2] = 255;
      p[3] = 255;
    }
  }

  ASSERT_TRUE(BlurBGRA(pixels.data(), width, height, pitch, 2));

  const unsigned int midY = height / 2;
  bool sawSemiTransparent = false;
  for (unsigned int x = 0; x < width; ++x)
  {
    const uint8_t* p = pixels.data() + midY * pitch + x * 4;
    if (p[3] == 0)
    {
      EXPECT_EQ(p[0], 0);
      EXPECT_EQ(p[1], 0);
      EXPECT_EQ(p[2], 0);
    }
    else
    {
      if (p[3] < 255)
        sawSemiTransparent = true;
      EXPECT_EQ(p[0], 0);
      EXPECT_EQ(p[1], 0);
      EXPECT_GE(p[2], 250);
    }
  }
  EXPECT_TRUE(sawSemiTransparent);
}

TEST(TestImageBlur, BlurBGRARespectsPaddedPitchAndRadiusExceedingDimensions)
{
  constexpr unsigned int width = 12;
  constexpr unsigned int height = 8;
  constexpr unsigned int padBytes = 16;
  constexpr unsigned int pitch = width * 4 + padBytes;
  constexpr uint8_t sentinel = 0xA5;

  std::vector<uint8_t> padded(height * pitch, sentinel);
  std::vector<uint8_t> tight(height * width * 4, 0);

  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width; ++x)
    {
      const uint8_t r = static_cast<uint8_t>((x * 20 + y * 15) & 0xFF);
      const uint8_t g = static_cast<uint8_t>((255 - x * 18) & 0xFF);
      const uint8_t b = static_cast<uint8_t>((y * 30) & 0xFF);
      uint8_t* pp = padded.data() + y * pitch + x * 4;
      uint8_t* tp = tight.data() + (y * width + x) * 4;
      pp[0] = tp[0] = b;
      pp[1] = tp[1] = g;
      pp[2] = tp[2] = r;
      pp[3] = tp[3] = 255;
    }
  }

  ASSERT_TRUE(BlurBGRA(padded.data(), width, height, pitch, 64));
  ASSERT_TRUE(BlurBGRA(tight.data(), width, height, width * 4, 64));

  for (unsigned int y = 0; y < height; ++y)
  {
    for (unsigned int x = 0; x < width; ++x)
    {
      const uint8_t* pp = padded.data() + y * pitch + x * 4;
      const uint8_t* tp = tight.data() + (y * width + x) * 4;
      for (int c = 0; c < 4; ++c)
      {
        EXPECT_EQ(pp[c], tp[c]);
      }
    }
    for (unsigned int i = width * 4; i < pitch; ++i)
    {
      EXPECT_EQ(padded[y * pitch + i], sentinel);
    }
  }
}

TEST(TestImageBlur, BlurBGRAHandlesInvalidAndDegenerateInputs)
{
  std::vector<uint8_t> onePixel = {10, 20, 30, 255};
  EXPECT_FALSE(BlurBGRA(nullptr, 4, 4, 16, 8));
  EXPECT_FALSE(BlurBGRA(onePixel.data(), 0, 1, 4, 8));
  EXPECT_FALSE(BlurBGRA(onePixel.data(), 1, 0, 4, 8));
  EXPECT_FALSE(BlurBGRA(onePixel.data(), 2, 1, 4, 8));
  EXPECT_FALSE(BlurBGRA(onePixel.data(), 1, 1, 4, 0));
  EXPECT_TRUE(BlurBGRA(onePixel.data(), 1, 1, 4, 16));
  EXPECT_EQ(onePixel[0], 10);
  EXPECT_EQ(onePixel[1], 20);
  EXPECT_EQ(onePixel[2], 30);
  EXPECT_EQ(onePixel[3], 255);
}

TEST(TestImageBlur, BlurBGRADrainsShortRowsAndWrapsWindows)
{
  // Radius 2 has box widths 3, 3 and 5. Blurring a column must match
  // blurring the same pixels as a row, even across several ring wraps.
  for (const unsigned int length : {2U, 3U, 4U, 5U, 31U})
  {
    for (const bool transparent : {false, true})
    {
      std::vector<uint8_t> row(length * 4);
      for (unsigned int i = 0; i < length; ++i)
      {
        row[i * 4] = static_cast<uint8_t>(i * 43);
        row[i * 4 + 1] = static_cast<uint8_t>(i * 127);
        row[i * 4 + 2] = 255;
        row[i * 4 + 3] = transparent ? static_cast<uint8_t>(i * 93) : 255;
      }
      auto column = row;
      ASSERT_TRUE(BlurBGRA(row.data(), length, 1, length * 4, 2));
      ASSERT_TRUE(BlurBGRA(column.data(), 1, length, 4, 2));
      EXPECT_EQ(column, row);
    }
  }
}

TEST(TestImageBlur, BlurBGRACancellation)
{
  std::vector<uint8_t> pixels(32 * 32 * 4, 255);
  int checks = 0;
  EXPECT_FALSE(BlurBGRA(pixels.data(), 32, 32, 128, 2, [&checks] { return ++checks == 20; }));
  EXPECT_EQ(checks, 20);
}
