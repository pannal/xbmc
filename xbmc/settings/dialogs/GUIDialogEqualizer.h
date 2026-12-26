/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/DSP/AEEqualizerConfig.h"
#include "cores/AudioEngine/Utils/AEChannelInfo.h"
#include "settings/dialogs/GUIDialogSettingsManualBase.h"

#include <memory>
#include <string>
#include <vector>

/*!
 * \brief The filters of the equalizer preset in use, each of which has a page of its own.
 *
 * Every change is heard at once. The preset file is not written each time, but at the latest when
 * the window closes.
 */
class CGUIDialogEqualizer : public CGUIDialogSettingsManualBase
{
public:
  CGUIDialogEqualizer();
  ~CGUIDialogEqualizer() override = default;

  // specialization of CGUIWindow
  bool OnMessage(CGUIMessage& message) override;
  bool OnBack(int actionID) override;
  void FrameMove() override;
  void AllocResources(bool forceLoad = false) override;

protected:
  // specialization of CGUIWindow
  void OnInitWindow() override;
  void OnDeinitWindow(int nextWindowID) override;

  // implementations of ISettingCallback
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;
  void OnSettingAction(const std::shared_ptr<const CSetting>& setting) override;

  // specialization of CGUIDialogSettingsBase
  bool AllowResettingSettings() const override { return false; }
  std::string GetSettingsLabel(const std::shared_ptr<ISetting>& setting) override;
  bool Save() override;
  void SetupView() override;

  // specialization of CGUIDialogSettingsManualBase
  void InitializeSettings() override;

private:
  static constexpr int NO_BAND = -1;

  /*! \brief The setting that names the preset in use. */
  const char* GetPresetSetting() const;

  /*! \brief Read the preset in use. */
  void Load();

  /*! \brief Let the audio engine use what the window shows. */
  void Play();

  /*! \brief Play the setup again if the original sound plays for comparison. */
  void EndComparison();

  /*! \brief Play the changed setup and update what depends on it. */
  void Apply();

  /*! \brief Draw the response of the filters, if the skin has a graph for it. */
  void DrawResponse();

  /*! \brief Add a row that shows \p value and opens something. */
  void AddAction(const std::shared_ptr<CSettingGroup>& group,
                 const std::string& id,
                 int label,
                 const std::string& value);

  /*! \brief Add a slider that goes through \p values, from the one that is \p value now. */
  void AddValueSlider(const std::shared_ptr<CSettingGroup>& group,
                      const std::string& id,
                      int label,
                      const std::vector<double>& values,
                      double value,
                      const std::string& text);

  /*! \brief Show \p text as the value of a slider. */
  void SetSliderText(const std::string& id, const std::string& text);

  void ShowOverview(const std::shared_ptr<CSettingCategory>& category);
  void ShowBand(const std::shared_ptr<CSettingCategory>& category);
  void ChangeBand(const std::shared_ptr<const CSetting>& setting);

  /*! \brief Ask for the frequency of the filter on Kodi's number pad. */
  void EnterFrequency();

  /*! \brief Show the overview or the page of a filter, with the focus on the setting \p focus. */
  void ShowPage(int band, const std::string& focus);

  /*! \brief Build the same page again, because the sound or the speakers changed. */
  void ShowPageAgain();

  /*! \brief Go back from the page of a filter to the overview. */
  void LeaveBand();

  std::string GetReduction() const;

  AEEqualizerConfig m_config;
  AEEqualizerConfig m_saved; //!< what the preset file has
  AEEqualizerConfig m_original; //!< what it had when the window got it
  std::string m_preset; //!< the file, empty if there is none
  bool m_isUsable{false}; //!< it could be loaded
  bool m_enabled{false};
  bool m_surround{false};
  bool m_passthrough{false};
  bool m_playing{false};
  bool m_compare{false};
  CAEChannelInfo m_comparedLayout; //!< what the loudness of the original sound was computed for
  CAEChannelInfo m_speakers;

  int m_band{NO_BAND};
  std::string m_focus;
  double m_startFrequency{0.0}; //!< where the slider of the frequency started
  std::vector<double> m_gains; //!< to choose from
  std::vector<double> m_widths;
  std::vector<AEEqualizerChannels> m_channels;
};
