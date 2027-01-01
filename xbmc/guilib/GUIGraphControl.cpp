/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUIGraphControl.h"

#include "GUIFont.h"
#include "GUITextLayout.h"
#include "GUITexture.h"
#include "ServiceBroker.h"
#include "Texture.h"
#include "utils/CharsetConverter.h"
#include "utils/StringUtils.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

namespace
{
constexpr double LOWEST_FREQUENCY = 20.0;
constexpr double HIGHEST_FREQUENCY = 20000.0;

struct Mark
{
  double frequency;
  const char* label;
};
constexpr std::array<Mark, 10> MARKS{{{20.0, "20"},
                                      {50.0, "50"},
                                      {100.0, "100"},
                                      {200.0, "200"},
                                      {500.0, "500"},
                                      {1000.0, "1k"},
                                      {2000.0, "2k"},
                                      {5000.0, "5k"},
                                      {10000.0, "10k"},
                                      {20000.0, "20k"}}};

constexpr double RANGE = 12.0; // dB
constexpr double WIDE_RANGE = 24.0;
constexpr int GAIN_STEPS = 4; // lines on the scale from 0 dB to the highest gain

constexpr float LINE_WIDTH = 2.0f; // in units of the skin

/*! \brief The position of a frequency on the scale, 0 is the left end and 1 the right one. */
double GetFrequencyPosition(double frequency)
{
  return std::log(frequency / LOWEST_FREQUENCY) / std::log(HIGHEST_FREQUENCY / LOWEST_FREQUENCY);
}

/*! \brief Whether a gain needs the wide scale. */
bool IsOutside(double gain)
{
  return std::fabs(gain) > RANGE + 0.05;
}

/*!
 \brief Whether a line needs the wide scale. It may drop out of the other one in the first and the
 last octave, as those of many presets do above 10 kHz.
 */
bool IsLineOutside(const std::vector<double>& gains)
{
  const auto isDrop = [](double gain) { return gain < 0.0 && IsOutside(gain); };
  const size_t octave = gains.size() / 10;
  const auto begin = std::find_if_not(gains.begin(), gains.begin() + octave, isDrop);
  const auto end = std::find_if_not(gains.rbegin(), gains.rbegin() + octave, isDrop).base();
  return std::any_of(begin, end, IsOutside);
}

/*!
 \brief An opaque picture, and what a graph consists of. Lengths and positions are in pixels.
 */
class CCanvas
{
public:
  using Color = UTILS::COLOR::Color;

  CCanvas(Color* pixels, unsigned int width, unsigned int height, unsigned int stride)
    : m_pixels(pixels), m_width(width), m_height(height), m_stride(stride)
  {
  }

  /*! \brief Fill the picture and draw the lines of the scale. */
  void DrawGrid(Color background, Color color, unsigned int thickness)
  {
    // There are only three different rows. 0 dB stands out.
    std::vector<Color> row(m_width, background | 0xFF000000);
    for (const Mark& mark : MARKS)
      Blend(row, GetStart(GetFrequencyPosition(mark.frequency), m_width, thickness), thickness,
            color);
    std::vector<Color> line = row;
    Blend(line, 0, m_width, color);
    std::vector<Color> middle = line;
    Blend(middle, 0, m_width, color);

    for (unsigned int y = 0; y < m_height; ++y)
      CopyRow(row, y);
    for (int step = 0; step <= 2 * GAIN_STEPS; ++step)
    {
      const unsigned int start =
          GetStart(static_cast<double>(step) / (2 * GAIN_STEPS), m_height, thickness);
      for (unsigned int y = start; y < std::min(start + thickness, m_height); ++y)
        CopyRow(step == GAIN_STEPS ? middle : line, y);
    }
  }

  /*! \brief Fill what is between the values and the middle. */
  void DrawArea(const std::vector<float>& values, Color color)
  {
    const std::vector<float> edges = GetEdges(values);
    const float middle = m_height / 2.0f;
    for (unsigned int x = 0; x < m_width; ++x)
    {
      const float top = std::min(edges[x], edges[x + 1]);
      const float bottom = std::max(edges[x], edges[x + 1]);
      DrawColumn(x, std::min(top, middle), std::max(bottom, middle), color,
                 [&](float center) { return GetAreaCoverage(center, top, bottom, middle); });
    }
  }

  void DrawLine(const std::vector<float>& values, Color color, float thickness)
  {
    const std::vector<float> edges = GetEdges(values);
    const float radius = thickness / 2.0f;
    const unsigned int reach = static_cast<unsigned int>(std::ceil(radius));
    for (unsigned int x = 0; x < m_width; ++x)
    {
      // The line is straight from edge to edge. These are the parts that can touch this column.
      const unsigned int first = x > reach ? x - reach : 0;
      const unsigned int last = std::min(x + reach, m_width - 1);
      const auto [highest, lowest] =
          std::minmax_element(edges.begin() + first, edges.begin() + last + 2);

      // Mostly they are a single straight line to a tenth of a pixel, which is quicker to draw.
      const float y = (edges[x] + edges[x + 1]) / 2.0f;
      const float slope = edges[x + 1] - edges[x];
      const float length = std::hypot(1.0f, slope);
      float bend = 0.0f;
      for (unsigned int i = first; i <= last + 1; ++i)
        bend = std::max(bend, std::fabs(edges[i] - y - (i - (x + 0.5f)) * slope));
      const bool isStraight = bend < 0.1f * length;

      const auto getDistance = [&](float center)
      {
        if (isStraight)
          return std::fabs(center - y) / length;
        float squared = std::numeric_limits<float>::max();
        for (unsigned int i = first; i <= last; ++i)
          squared = std::min(squared, GetSquaredDistance(x + 0.5f - i, center - edges[i],
                                                         edges[i + 1] - edges[i]));
        return std::sqrt(squared);
      };
      DrawColumn(x, *highest - radius - 0.5f, *lowest + radius + 0.5f, color, [&](float center)
                 { return std::min(radius + 0.5f - getDistance(center), thickness); });
    }
  }

  /*! \brief Make the rest of the rows transparent. A texture can be wider than its picture. */
  void HideRest()
  {
    for (unsigned int y = 0; y < m_height; ++y)
    {
      Color* row = m_pixels + static_cast<size_t>(y) * m_stride;
      std::for_each(row + m_width, row + m_stride, [](Color& pixel) { pixel &= 0x00FFFFFF; });
    }
  }

private:
  /*!
   \brief How much of a pixel is between the middle and a line.
   \param center the row of the center of the pixel
   \param top the upper end of the line, which is straight, in the column of the pixel
   \param bottom the lower end of it
   */
  static float GetAreaCoverage(double center, double top, double bottom, double middle)
  {
    const double start = center - 0.5;
    const double end = center + 0.5;
    if ((bottom <= start && end <= middle) || (middle <= start && end <= top))
      return 1.0f; // most of them

    // A flat line would fill the pixel from its row to the middle. The mean of that over all rows
    // from top to bottom is exact for a line with a slope.
    const double origin = std::clamp(middle, start, end);
    const auto getIntegral = [&](double row)
    {
      const double inside = std::clamp(row, start, end);
      return (inside - origin) * (std::fabs(inside - origin) / 2.0 + std::fabs(row - inside));
    };
    const double height = std::max(bottom - top, 0.0001);
    return static_cast<float>((getIntegral(top + height) - getIntegral(top)) / height);
  }

  /*! \brief The squared distance of a point to the straight line from 0, 0 to 1, \p slope. */
  static float GetSquaredDistance(float x, float y, float slope)
  {
    const float nearest = std::clamp((x + y * slope) / (1.0f + slope * slope), 0.0f, 1.0f);
    const float width = x - nearest;
    const float height = y - nearest * slope;
    return width * width + height * height;
  }

  /*! \brief Where a line of the scale starts, so that those at the ends are inside the picture. */
  static unsigned int GetStart(double position, unsigned int size, unsigned int thickness)
  {
    return static_cast<unsigned int>(
        std::lround(position * std::max(0.0, static_cast<double>(size) - thickness)));
  }

  /*!
   \brief The row the line crosses each edge between two columns at, with a fraction.
   \param values evenly spaced over the picture, 1 is its upper end and -1 the lower one
   */
  std::vector<float> GetEdges(const std::vector<float>& values) const
  {
    std::vector<float> edges(m_width + 1, m_height / 2.0f);
    if (values.empty())
      return edges;

    const float scale = static_cast<float>(values.size() - 1) / m_width;
    for (unsigned int x = 0; x <= m_width; ++x)
    {
      const float position = x * scale;
      const size_t left = std::min(static_cast<size_t>(position), values.size() - 1);
      const size_t right = std::min(left + 1, values.size() - 1);
      const float value = values[left] + (values[right] - values[left]) * (position - left);
      edges[x] = GetRow(value);
    }
    // A peak between two edges keeps its height.
    for (size_t i = 1; i + 1 < values.size(); ++i)
    {
      if ((values[i] > values[i - 1]) == (values[i] > values[i + 1]))
        edges[std::lround(i / scale)] = GetRow(values[i]);
    }
    return edges;
  }

  float GetRow(float value) const { return m_height * (1.0f - value) / 2.0f; }

  void CopyRow(const std::vector<Color>& row, unsigned int y)
  {
    std::copy(row.begin(), row.end(), m_pixels + static_cast<size_t>(y) * m_stride);
  }

  /*! \brief Lay a color over a pixel, or over the part \p coverage of it. */
  static void Blend(Color& pixel, Color color, float coverage)
  {
    // Two of the parts at a time, which leaves each of them room for the product.
    const uint32_t alpha =
        static_cast<uint32_t>((color >> 24) * (256.0f / 255.0f) * coverage + 0.5f);
    const uint32_t redBlue = (pixel & 0xFF00FF) * (256 - alpha) + (color & 0xFF00FF) * alpha;
    const uint32_t green = (pixel & 0x00FF00) * (256 - alpha) + (color & 0x00FF00) * alpha;
    pixel = 0xFF000000 | ((redBlue >> 8) & 0xFF00FF) | ((green >> 8) & 0x00FF00);
  }

  static void Blend(std::vector<Color>& row, unsigned int start, unsigned int count, Color color)
  {
    for (size_t x = start; x < std::min<size_t>(start + count, row.size()); ++x)
      Blend(row[x], color, 1.0f);
  }

  /*!
   \brief Draw the part of a column between two rows.
   \param getCoverage how much of a pixel is taken, by the row of its center; more than 1 is 1
   */
  template<typename Coverage>
  void DrawColumn(unsigned int x, float top, float bottom, Color color, const Coverage& getCoverage)
  {
    const float height = static_cast<float>(m_height);
    const unsigned int end = static_cast<unsigned int>(std::ceil(std::clamp(bottom, 0.0f, height)));
    for (unsigned int y = static_cast<unsigned int>(std::clamp(top, 0.0f, height)); y < end; ++y)
    {
      Color& pixel = m_pixels[static_cast<size_t>(y) * m_stride + x];
      const float coverage = getCoverage(y + 0.5f);
      if (coverage >= 1.0f)
        Blend(pixel, color, 1.0f); // most of them, and the quick way
      else if (coverage > 0.0f)
        Blend(pixel, color, coverage);
    }
  }

  Color* m_pixels;
  unsigned int m_width;
  unsigned int m_height;
  unsigned int m_stride; // pixels from one row to the next
};

constexpr float LABEL_GAP = 4.0f; // the least from a label to its line, in units of the skin

/*! \brief The rows that a line or a label takes. */
struct Rows
{
  float top;
  float bottom;

  /*! \brief How far away others are, 0 if they overlap. */
  float GetDistance(const Rows& other) const
  {
    return std::max({0.0f, top - other.bottom, other.top - bottom});
  }
};

/*!
 \brief Find a place for the label of a line: next to it, and far away from the others.
 \param lines the values of every line, evenly spaced over the picture, 1 is its upper end and -1
 the lower one
 \param index the line the label is for
 \param taken the places of other labels
 \param size the size of the label
 \param picture the size of the picture
 \return the place with a gap around the label, or an empty one if there is no room
 */
CRect PlaceLabel(const std::vector<std::vector<float>>& lines,
                 size_t index,
                 const std::vector<CRect>& taken,
                 const CSize& size,
                 const CSize& picture)
{
  const auto getRows = [&picture](const std::vector<float>& values, float left, float right)
  {
    const float scale = (values.size() - 1) / picture.Width();
    const auto [lowest, highest] = std::minmax_element(
        values.begin() + static_cast<size_t>(std::max(0.0f, left * scale)),
        values.begin() + std::min(static_cast<size_t>(right * scale) + 2, values.size()));
    return Rows{picture.Height() * (1.0f - *highest) / 2.0f,
                picture.Height() * (1.0f - *lowest) / 2.0f};
  };
  const auto getCloseness = [&size](float distance)
  {
    const float closeness = size.Height() / (size.Height() + distance);
    return closeness * closeness;
  };

  const Rows middle{picture.Height() / 2.0f, picture.Height() / 2.0f};
  CRect best;
  float lowestCost = std::numeric_limits<float>::max();
  std::vector<Rows> rows(lines.size());
  const float width = size.Width() + 2.0f * LABEL_GAP;
  const float height = size.Height() + 2.0f * LABEL_GAP;
  for (float left = 0.0f; left + width <= picture.Width(); left += LABEL_GAP)
  {
    std::transform(lines.begin(), lines.end(), rows.begin(), [&](const std::vector<float>& line)
                   { return getRows(line, left, left + width); });
    // A label can also be beside a line that is steep.
    const Rows nearby = getRows(lines[index], left - LABEL_GAP, left + width + LABEL_GAP);
    for (float top = 0.0f; top + height <= picture.Height(); top += LABEL_GAP / 2.0f)
    {
      const CRect place(left, top, left + width, top + height);
      const Rows label{top + LABEL_GAP, top + LABEL_GAP + size.Height()};
      const float distance = label.GetDistance(rows[index]);
      if (distance < LABEL_GAP || label.GetDistance(nearby) > 2.0f * LABEL_GAP ||
          std::any_of(taken.begin(), taken.end(),
                      [&place](const CRect& other) { return place.Intersects(other); }))
        continue;

      // Best is where the filters do something, not at 0 dB, with the line along the whole label.
      const float farthest =
          std::max(rows[index].bottom - label.bottom, label.top - rows[index].top);
      float cost = getCloseness(label.GetDistance(middle)) - getCloseness(farthest) / 2.0f;
      for (size_t i = 0; i < rows.size(); ++i)
      {
        if (i == index)
          continue;
        const float other = label.GetDistance(rows[i]);
        cost += getCloseness(other);
        // The label would seem to belong to this line, which is as near or nearer.
        if (other < distance + LINE_WIDTH)
          cost += 1.0f;
      }
      // Another place has to be clearly better, so that the label does not go to and fro.
      const float margin = place.Intersects(best) ? 0.0f : 0.05f;
      if (cost < lowestCost - margin)
      {
        lowestCost = cost;
        best = place;
      }
    }
  }
  return best;
}
} // unnamed namespace

CGUIGraphControl::CGUIGraphControl(int parentID,
                                   int controlID,
                                   float posX,
                                   float posY,
                                   float width,
                                   float height,
                                   const CLabelInfo& labelInfo,
                                   const Colors& colors)
  : CGUIControl(parentID, controlID, posX, posY, width, height),
    m_labelInfo(labelInfo),
    m_colors(colors),
    m_range(RANGE)
{
  ControlType = GUICONTROL_GRAPH;
}

CGUIGraphControl::CGUIGraphControl(const CGUIGraphControl& control)
  : CGUIControl(control),
    m_labelInfo(control.m_labelInfo),
    m_colors(control.m_colors),
    m_lines(control.m_lines),
    m_area(control.m_area),
    m_range(control.m_range)
{
}

CGUIGraphControl::~CGUIGraphControl() = default;

std::vector<double> CGUIGraphControl::GetFrequencies() const
{
  // One for each unit of the skin.
  std::vector<double> frequencies(std::max(2, static_cast<int>(m_width)));
  for (size_t i = 0; i < frequencies.size(); ++i)
    frequencies[i] = LOWEST_FREQUENCY * std::pow(HIGHEST_FREQUENCY / LOWEST_FREQUENCY,
                                                 static_cast<double>(i) / (frequencies.size() - 1));
  return frequencies;
}

void CGUIGraphControl::SetGains(const std::vector<Line>& lines, const Gains& area)
{
  if (lines == m_lines && area == m_area)
    return;

  m_lines = lines;
  m_area = area;
  // All of the area has to be seen, because that is what somebody is adjusting.
  const bool isWide = std::any_of(m_area.begin(), m_area.end(), IsOutside) ||
                      std::any_of(m_lines.begin(), m_lines.end(),
                                  [](const Line& line) { return IsLineOutside(line.gains); });
  m_range = isWide ? WIDE_RANGE : RANGE;
  m_texture.reset();
  MarkDirtyRegion();
}

bool CGUIGraphControl::UpdateColors(const CGUIListItem* item)
{
  bool changed = false;
  for (auto* color : {&m_colors.background, &m_colors.grid, &m_colors.line, &m_colors.area})
    changed |= color->Update();
  if (changed)
    m_texture.reset();
  changed |= m_labelInfo.UpdateColors();
  return CGUIControl::UpdateColors(nullptr) || changed;
}

void CGUIGraphControl::FreeResources(bool immediately)
{
  CGUIControl::FreeResources(immediately);
  m_texture.reset();
}

void CGUIGraphControl::Draw(unsigned int width, unsigned int height, float unit)
{
  m_texture = CTexture::CreateTexture(width, height);
  m_textureWidth = width;
  m_textureHeight = height;
  m_labels.clear();
  if (!m_texture->GetPixels())
    return;

  const auto getValues = [this](const Gains& gains)
  {
    // A gain can be infinite. A bit outside of the picture is enough, more would widen a notch.
    std::vector<float> values(gains.size());
    std::transform(gains.begin(), gains.end(), values.begin(), [this](double gain)
                   { return static_cast<float>(std::fmin(std::fmax(gain / m_range, -1.2), 1.2)); });
    return values;
  };
  CCanvas canvas(reinterpret_cast<UTILS::COLOR::Color*>(m_texture->GetPixels()),
                 m_texture->GetWidth(), m_texture->GetHeight(), m_texture->GetPitch() / 4);
  canvas.DrawGrid(m_colors.background, m_colors.grid,
                  std::max(1U, static_cast<unsigned int>(std::lround(unit))));
  if (!m_area.empty())
    canvas.DrawArea(getValues(m_area), m_colors.area);
  std::vector<std::vector<float>> lines;
  for (const Line& line : m_lines)
  {
    lines.push_back(getValues(line.gains));
    canvas.DrawLine(lines.back(), m_colors.line, LINE_WIDTH * unit);
  }
  m_texture->ClampToEdge();
  canvas.HideRest();

  if (!m_labelInfo.font)
    return;
  std::vector<CRect> places;
  for (size_t i = 0; i < m_lines.size(); ++i)
  {
    if (m_lines[i].label.empty())
      continue;
    const std::u32string label = g_charsetConverter.utf8ToUtf32(m_lines[i].label);
    const vecText text(label.begin(), label.end());
    // Capital letters take about half of the height of a row.
    const CSize size(m_labelInfo.font->GetTextWidth(text),
                     m_labelInfo.font->GetTextHeight(1) / 2.0f);
    const CRect place = PlaceLabel(lines, i, places, size, {width / unit, height / unit});
    if (place.IsEmpty())
      continue;
    places.push_back(place);
    m_labels.push_back({{(place.x1 + place.x2) / 2.0f, (place.y1 + place.y2) / 2.0f}, text});
  }
}

void CGUIGraphControl::Render()
{
  CGraphicContext& context = CServiceBroker::GetWinSystem()->GetGfxContext();
  if (context.GetRenderOrder() == RENDER_ORDER_FRONT_TO_BACK)
    return;

  // The labels of the scale are around the picture.
  const float textHeight = m_labelInfo.font ? m_labelInfo.font->GetTextHeight(1) : 0.0f;
  const CRect rect(m_posX + 2.0f * textHeight, m_posY + 0.5f * textHeight,
                   m_posX + m_width - textHeight, m_posY + m_height - 1.25f * textHeight);
  const long width = std::lround(rect.Width() / context.GetGUIScaleX());
  const long height = std::lround(rect.Height() / context.GetGUIScaleY());
  if (width <= 0 || height <= 0)
    return;

  // One pixel for each one of the screen.
  if (!m_texture || m_textureWidth != static_cast<unsigned int>(width) ||
      m_textureHeight != static_cast<unsigned int>(height))
    Draw(width, height, 1.0f / context.GetGUIScaleX());

  // Rounded like this it stays that way, and only an animation of the size scales the picture.
  const float left = context.ScaleFinalXCoord(rect.x1, rect.y1);
  const float top = context.ScaleFinalYCoord(rect.x1, rect.y1);
  const float right = context.ScaleFinalXCoord(rect.x2, rect.y2);
  const float bottom = context.ScaleFinalYCoord(rect.x2, rect.y2);
  // All of the texture is drawn, its transparent rest too. A GPU can round a coordinate other than
  // 0 and 1, which would stretch the picture.
  const float ratio = static_cast<float>(m_texture->GetTextureWidth()) / m_texture->GetWidth();
  const CRect screen(CPoint(std::round(left), std::round(top)),
                     CSize(std::round(right - left) * ratio, std::round(bottom - top)));
  const CRect coords(0.0f, 0.0f, 1.0f,
                     static_cast<float>(m_texture->GetHeight()) / m_texture->GetTextureHeight());
  CGUITexture::DrawQuad(screen, context.MergeColor(m_diffuseColor), m_texture.get(), &coords,
                        context.GetTransformDepth());

  if (!m_labelInfo.font)
    return;
  const auto drawText = [this](float x, float y, const std::string& text, uint32_t align)
  {
    CGUITextLayout::DrawText(m_labelInfo.font, x, y, m_labelInfo.textColor, m_labelInfo.shadowColor,
                             text, align | XBFONT_CENTER_Y);
  };
  for (const Mark& mark : MARKS)
    drawText(rect.x1 + static_cast<float>(GetFrequencyPosition(mark.frequency)) * rect.Width(),
             rect.y2 + 0.75f * textHeight, mark.label, XBFONT_CENTER_X);
  for (int step = -GAIN_STEPS; step <= GAIN_STEPS; step += 2)
    drawText(rect.x1 - 0.4f * textHeight,
             (rect.y1 + rect.y2) / 2.0f - step * rect.Height() / (2 * GAIN_STEPS),
             step == 0 ? "0" : StringUtils::Format("{:+.0f}", step * m_range / GAIN_STEPS),
             XBFONT_RIGHT);
  for (const Label& label : m_labels)
    m_labelInfo.font->DrawText(rect.x1 + label.middle.x, rect.y1 + label.middle.y, m_colors.line,
                               m_labelInfo.shadowColor, label.text,
                               XBFONT_CENTER_X | XBFONT_CENTER_Y, 0.0f);
}
