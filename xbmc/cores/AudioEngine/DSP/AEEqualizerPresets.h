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
   * \brief Write \p config into the preset \p path, or into a new one if there is none to write to.
   *
   * The setting may name another preset by now. That one is neither changed nor replaced.
   * \param path the preset that was edited, or an empty string; afterwards the one written to
   * \param isUsable whether it could be loaded. If not, its file stays as it is.
   */
  static bool Save(const std::string& settingId,
                   std::string& path,
                   bool isUsable,
                   const AEEqualizerConfig& config);

  /*!
   * \brief Ask for a name, write \p config into the preset of that name and use it.
   * \return false if nothing was saved
   */
  static bool SaveAs(const std::string& settingId, const AEEqualizerConfig& config);

  /*!
   * \brief Ask for another preset, check it, keep a copy in the profile and use it.
   *
   * Presets can be deleted from the same list. A setting whose preset is gone becomes empty.
   * \return false if nothing was chosen
   */
  static bool Choose(const std::string& settingId);

  /*!
   * \brief The name of the preset the setting names, or an empty string if it names none.
   */
  static std::string GetName(const std::string& settingId);
};
