/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

/*!
\file GUIGraphControl.h
\brief
*/

#include "GUIControl.h"
#include "GUILabel.h"
#include "guiinfo/GUIInfoColor.h"
#include "utils/ColorUtils.h"
#include "utils/Geometry.h"

#include <memory>
#include <string>
#include <vector>

class CTexture;

/*!
 \ingroup controls
 \brief Shows what an equalizer does: gains in dB over the frequencies from 20 Hz to 20 kHz.

 The window has to set the gains. They are drawn once, into a texture, and again when they change.
 */
class CGUIGraphControl : public CGUIControl
{
public:
  struct Colors
  {
    KODI::GUILIB::GUIINFO::CGUIInfoColor background{UTILS::COLOR::BLACK}; //!< always opaque
    KODI::GUILIB::GUIINFO::CGUIInfoColor grid{0x40FFFFFF};
    KODI::GUILIB::GUIINFO::CGUIInfoColor line{UTILS::COLOR::WHITE};
    KODI::GUILIB::GUIINFO::CGUIInfoColor area{0x80FFFFFF};
  };

  using Gains = std::vector<double>; //!< in dB, one for each of the frequencies

  struct Line
  {
    Gains gains;
    std::string label; //!< shown next to the line if there is room for it

    bool operator==(const Line& other) const
    {
      return gains == other.gains && label == other.label;
    }
  };

  CGUIGraphControl(int parentID,
                   int controlID,
                   float posX,
                   float posY,
                   float width,
                   float height,
                   const CLabelInfo& labelInfo,
                   const Colors& colors);
  CGUIGraphControl(const CGUIGraphControl& control);
  ~CGUIGraphControl() override;
  CGUIGraphControl* Clone() const override { return new CGUIGraphControl(*this); }

  void Render() override;
  void FreeResources(bool immediately = false) override;
  bool CanFocus() const override { return false; }

  /*!
   \brief The frequencies in Hz to set gains for, by their position from left to right.
   */
  std::vector<double> GetFrequencies() const;

  /*!
   \brief Show other gains.
   \param lines the lines, each one with a label or without
   \param area the gains of an area, which reaches from them to 0 dB, or nothing
   */
  void SetGains(const std::vector<Line>& lines, const Gains& area);

protected:
  bool UpdateColors(const CGUIListItem* item) override;

private:
  struct Label
  {
    CPoint middle; //!< from the left upper corner of the picture, in units of the skin
    vecText text;
  };

  void Draw(unsigned int width, unsigned int height, float unit);

  CLabelInfo m_labelInfo;
  Colors m_colors;
  std::vector<Line> m_lines;
  Gains m_area;
  double m_range; //!< the highest gain on the scale, in dB; the lowest is as far from 0

  std::unique_ptr<CTexture> m_texture;
  unsigned int m_textureWidth{0}; //!< what was asked for, in pixels
  unsigned int m_textureHeight{0};
  std::vector<Label> m_labels; //!< those that belong to the picture
};
