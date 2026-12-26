/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AEEqualizerConfig.h"

#include <memory>
#include <string>

/*!
 * \brief The equalizer presets: text files in the profile, and the settings that name the ones in
 * use. What changes a preset or a setting also tells the audio engine.
 */
class CAEEqualizerPresets
{
public:
  /*!
   * \brief Read the preset the setting \p settingId names.
   * \return a null pointer if there is none or it cannot be used
   */
  static std::shared_ptr<const AEEqualizerConfig> Load(const std::string& settingId);

  /*!
   * \brief Ask for another preset, check it, keep a copy in the profile and use it.
   *
   * Presets can be deleted from the same list. A setting whose preset is gone becomes empty.
   * \return false if nothing was chosen
   */
  static bool Choose(const std::string& settingId);
};
