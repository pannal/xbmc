/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AEEqualizerConfig.h"

#include <cstddef>
#include <string>

/*!
 * \brief Reads and writes equalizer presets as Equalizer APO text, which is also what AutoEq
 * (ParametricEQ.txt) and Room EQ Wizard ("Export filter settings as text") write.
 *
 * Lines are read the way Equalizer APO reads them: unknown keys are skipped, so a Room EQ Wizard
 * header does no harm. A line that changes the sound but is not supported refuses the whole file,
 * because leaving it out would play something else than the file describes.
 */
class CAEEqualizerFile
{
public:
  enum class Error
  {
    NONE,
    NOT_TEXT,
    NO_FILTERS,
    TOO_MANY_FILTERS,
    GRAPHIC_EQ, //!< a GraphicEQ line, which needs a different kind of filter
    UNSUPPORTED_LINE,
  };

  struct Result
  {
    Error error{Error::NONE};
    unsigned int line{0}; //!< 1-based, for the errors that name a line
    std::string text; //!< that line, in printable ASCII
    AEEqualizerConfig config;
  };

  static constexpr size_t MAX_BANDS = 64;

  static Result Parse(const std::string& content);
  static std::string Write(const AEEqualizerConfig& config);
};
