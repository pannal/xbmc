/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <limits>
#include <map>

class CMatroskaPacketPosition
{
public:
  int64_t Next(int stream, int64_t position)
  {
    if (stream < 0)
      return -1;
    if (position < 0)
    {
      m_positions.erase(stream);
      return -1;
    }

    auto it = m_positions.find(stream);
    if (it == m_positions.end())
      it = m_positions.emplace(stream, Position{position, 0}).first;
    else if (it->second.position != position)
      it->second = {position, 0};
    else if (it->second.ordinal < std::numeric_limits<int64_t>::max())
      ++it->second.ordinal;
    else
      return -1;
    return it->second.ordinal;
  }

  void Reset() { m_positions.clear(); }

private:
  struct Position
  {
    int64_t position;
    int64_t ordinal;
  };
  std::map<int, Position> m_positions;
};
