/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDOverlay.h"

#include <stdlib.h>
#include <string.h>

#include "PlatformDefs.h"

class CDVDOverlayImage : public CDVDOverlay
{
public:
  CDVDOverlayImage() : CDVDOverlay(DVDOVERLAY_TYPE_IMAGE)
  {
  }

  CDVDOverlayImage(const CDVDOverlayImage& src, int sub_x, int sub_y, int sub_w, int sub_h)
  : CDVDOverlay(src)
  {
    int bpp;
    if (!src.palette.empty())
    {
      bpp = 1;
      palette = src.palette;
    }
    else
    {
      bpp = 4;
      palette.clear();
    }

    linesize = sub_w * bpp;
    x = sub_x;
    y = sub_y;
    width = sub_w;
    height = sub_h;
    source_width = src.source_width;
    source_height = src.source_height;
    m_isHdrPq = src.m_isHdrPq;
    m_isHdrPqSource = src.m_isHdrPqSource;
    m_canPosition = src.m_canPosition;
    m_isPqMenuGraphics = src.m_isPqMenuGraphics;
    pqMenuPalette = src.pqMenuPalette;

    pixels.resize(sub_h * linesize);

    const uint8_t* s = src.data_at(sub_x, sub_y);
    uint8_t* t = pixels.data();

    for (int row = 0; row < sub_h; ++row)
    {
      memcpy(t, s, linesize);
      s += src.linesize;
      t += linesize;
    }

    // A cut-out may have lost every visible pixel of its source.
    m_menuVisible = m_isPqMenuGraphics && HasVisiblePixels();
  }

  ~CDVDOverlayImage() override = default;

  std::shared_ptr<CDVDOverlay> Clone() override
  {
    return std::make_shared<CDVDOverlayImage>(*this);
  }

  // Any pixel a viewer can see (alpha > 0): palette entries of the indices
  // used, or the alpha byte of ARGB pixels.
  bool HasVisiblePixels() const
  {
    if (!palette.empty())
    {
      bool visible[256] = {};
      bool any = false;
      for (size_t i = 0; i < palette.size() && i < 256; ++i)
        any |= visible[i] = ((palette[i] >> PIXEL_ASHIFT) & 0xff) != 0;
      if (!any)
        return false;
      for (uint8_t index : pixels)
        if (visible[index])
          return true;
      return false;
    }
    const uint32_t* argb = reinterpret_cast<const uint32_t*>(pixels.data());
    for (size_t i = 0; i < pixels.size() / 4; ++i)
      if (argb[i] >> 24)
        return true;
    return false;
  }

  const uint8_t* data_at(int sub_x, int sub_y) const
  {
    const int bpp = palette.empty() ? 4 : 1;
    return pixels.data() + ((sub_y - y) * linesize + (sub_x - x) * bpp);
  }

  std::vector<uint8_t> pixels;
  std::vector<uint32_t> palette;

  int linesize{0};
  int x{0};
  int y{0};
  int width{0};
  int height{0};
  int source_width{0};
  int source_height{0};
  // Only subtitle decoders opt in; disc navigation shares this image type.
  bool m_canPosition{false};
  bool m_isHdrPq{false};
  // Source classification is independent of the PQ conversion preference.
  bool m_isHdrPqSource{false};
  // Blu-ray menu graphics (HDMV IG, BD-J) of a PQ playlist. While the disc
  // menu composite is active they are drawn raw into its PQ layer; otherwise
  // they render as before. pqMenuPalette is the IG palette converted with the
  // BT.2020 matrix those pixels need on that route.
  bool m_isPqMenuGraphics{false};
  std::vector<uint32_t> pqMenuPalette;
  // Menu graphics with something visible: only these engage the composite, so
  // a transparent BD-J canvas left up during the film does not.
  bool m_menuVisible{false};

protected:
  std::shared_ptr<CDVDOverlay> CreateRenderContent() const override
  {
    return std::make_shared<CDVDOverlayImage>(*this);
  }

  std::shared_ptr<CDVDOverlay> TakeRenderContent() override
  {
    // Copy all but the pixels, then move them: never two copies at once. A
    // failed copy leaves the builder as it was.
    std::vector<uint8_t> payload;
    payload.swap(pixels);
    std::shared_ptr<CDVDOverlayImage> content;
    try
    {
      content = std::make_shared<CDVDOverlayImage>(*this);
    }
    catch (...)
    {
      pixels.swap(payload);
      throw;
    }
    content->pixels = std::move(payload);
    return content;
  }
};
