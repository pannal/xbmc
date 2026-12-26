/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUIDialogEqualizer.h"

#include "GUIUserMessages.h"
#include "ServiceBroker.h"
#include "addons/Skin.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/AudioEngine/DSP/AEEqualizer.h"
#include "cores/AudioEngine/DSP/AEEqualizerFile.h"
#include "cores/AudioEngine/DSP/AEEqualizerPresets.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "dialogs/GUIDialogNumeric.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIGraphControl.h"
#include "guilib/GUIMessage.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/WindowIDs.h"
#include "settings/SettingControl.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingDefinitions.h"
#include "settings/lib/SettingsManager.h"
#include "settings/windows/GUIControlSettings.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
#include "utils/log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>

namespace
{
constexpr auto SETTING_EQUALIZER = "equalizer.enabled";
constexpr auto SETTING_PRESET = "equalizer.preset";
constexpr auto SETTING_COMPARE = "equalizer.compare";
constexpr auto SETTING_PREAMP = "equalizer.preamp";
constexpr auto SETTING_REDUCTION = "equalizer.reduction";
constexpr auto SETTING_FILTER = "equalizer.filter."; // and its position
constexpr auto SETTING_ADD = "equalizer.add";
constexpr auto SETTING_SAVEAS = "equalizer.saveas";
constexpr auto SETTING_UNDO = "equalizer.undo";

constexpr auto SETTING_BAND_ENABLED = "band.enabled";
constexpr auto SETTING_BAND_TYPE = "band.type";
constexpr auto SETTING_BAND_FREQUENCY = "band.frequency";
constexpr auto SETTING_BAND_FREQUENCY_SLIDER = "band.frequencyslider";
constexpr auto SETTING_BAND_GAIN = "band.gain";
constexpr auto SETTING_BAND_WIDTH = "band.width";
constexpr auto SETTING_BAND_CHANNELS = "band.channels";
constexpr auto SETTING_BAND_DELETE = "band.delete";

constexpr int CONTROL_GRAPH = 20;

// In the order of AEEqualizerBand::Type.
constexpr std::array<int, 10> TYPE_LABELS{38237, 38238, 38239, 38240, 38241,
                                          38249, 38250, 38242, 38243, 38244};

constexpr double LOWEST_FREQUENCY = 20.0;
constexpr double HIGHEST_FREQUENCY = 20000.0;
constexpr int FREQUENCY_STEPS = 24; // per octave

// The estimates for the display hardly depend on the sample rate.
constexpr unsigned int DISPLAY_RATE = 48000;

double Round(double value, double steps)
{
  return std::round(value * steps) / steps;
}

/*!
 * \brief The value \p position steps from \p start. At the start it is that very value, so that
 * trying something out does not change a preset.
 */
double StepFrequency(double start, int position)
{
  if (position == 0)
    return start;
  // The last step ends at the limit, unless the preset has a frequency beyond it.
  const double frequency =
      std::clamp(start * std::exp2(static_cast<double>(position) / FREQUENCY_STEPS),
                 std::min(start, LOWEST_FREQUENCY), std::max(start, HIGHEST_FREQUENCY));
  return Round(frequency, frequency < 100.0 ? 10.0 : 1.0);
}

/*!
 * \brief Every tenth of a dB. The one that looks like \p gain is that very value, so that trying
 * something out does not change a preset.
 */
std::vector<double> GetGains(double gain, int lowest, int highest)
{
  const int own = static_cast<int>(std::lround(gain * 10.0));
  std::vector<double> gains;
  for (int i = std::min(lowest * 10, own); i <= std::max(highest * 10, own); ++i)
    gains.push_back(i == own ? gain : i / 10.0);
  return gains;
}

/*!
 * \brief The same for the width, and \p width is one of them even if it is between two steps. The
 * steps grow, because the larger the number is, the less a hundredth changes the sound.
 */
std::vector<double> GetWidths(double width, int highest)
{
  const int own = static_cast<int>(std::lround(width * 100.0));
  std::vector<double> widths;
  int step = 1;
  for (int i = std::min(10, own); i <= std::max(highest * 100, own); i += step)
  {
    step = i < 150 ? 1 : i < 500 ? 5 : i < 1000 ? 10 : 50;
    widths.push_back(i == own ? width : i / 100.0);
    if (i < own && own < i + step)
      widths.push_back(width);
  }
  return widths;
}

std::string FormatFrequency(const AEEqualizerBand& band)
{
  return StringUtils::Format("{:.5g} Hz", band.frequency);
}

std::string FormatGain(double gain)
{
  return StringUtils::Format("{:+.1f} dB", gain);
}

std::string FormatWidth(const AEEqualizerBand& band)
{
  return StringUtils::Format(band.octaves ? "{:.2f} oct" : "Q {:.2f}", band.width);
}

std::string FormatBand(const AEEqualizerBand& band)
{
  std::vector<std::string> parts;
  if (!band.enabled)
    parts.push_back(g_localizeStrings.Get(1223));
  if (!band.channels.empty())
    parts.push_back(StringUtils::Join(band.channels, " "));
  parts.push_back(FormatFrequency(band));
  if (band.HasGain())
    parts.push_back(FormatGain(band.gain));
  if (band.HasWidth())
    parts.push_back(FormatWidth(band));
  return StringUtils::Join(parts, ", ");
}

bool IsPassthrough()
{
  return CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->IsPassthrough();
}

bool IsPlaying()
{
  return CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>()->IsPlaying();
}

std::shared_ptr<CSettings> GetSettings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings();
}

/*!
 * \brief The channels of all speakers in the settings. While stereo sound or nothing plays, the
 * engine has only two of them.
 */
CAEChannelInfo GetSpeakers(bool surround)
{
  if (!surround)
    return AE_CH_LAYOUT_2_0;
  const int channels = GetSettings()->GetInt(CSettings::SETTING_AUDIOOUTPUT_CHANNELS);
  // With only two in the settings the sound is transcoded to Dolby Digital.
  return channels > AE_CH_LAYOUT_2_0 ? static_cast<AEStdChLayout>(channels) : AE_CH_LAYOUT_5_1;
}

AEEqualizerState GetState()
{
  IAE* engine = CServiceBroker::GetActiveAE();
  AEEqualizerState state = engine ? engine->GetEqualizerState() : AEEqualizerState();
  if (state.layout.Count() == 0)
    state.layout = GetSpeakers(state.surround);
  return state;
}

/*!
 * \brief The gains of each channel at \p frequencies. A peak or a dip between two of them would be
 * cut off if it is narrow, so the nearest one gets its gain.
 */
std::vector<CGUIGraphControl::Gains> GetResponse(const AEEqualizerConfig& config,
                                                 const CAEChannelInfo& layout,
                                                 std::vector<double> frequencies)
{
  const size_t count = frequencies.size();
  for (const AEEqualizerBand& band : config.bands)
    frequencies.push_back(band.frequency);
  std::vector<CGUIGraphControl::Gains> response =
      CAEEqualizer::GetResponse(config, DISPLAY_RATE, layout, frequencies);

  for (size_t i = count; i < frequencies.size(); ++i)
  {
    const auto begin = frequencies.begin();
    const size_t next = std::lower_bound(begin, begin + count, frequencies[i]) - begin;
    if (next == 0 || next == count)
      continue;
    const size_t previous = next - 1;
    const bool isNext = frequencies[i] - frequencies[previous] > frequencies[next] - frequencies[i];
    for (CGUIGraphControl::Gains& gains : response)
    {
      // Only if it is one: on the slope of another filter this would make a step.
      if ((gains[i] > gains[previous]) == (gains[i] > gains[next]))
        gains[isNext ? next : previous] = gains[i];
    }
  }
  for (CGUIGraphControl::Gains& gains : response)
    gains.resize(count);
  return response;
}

template<typename Setting>
auto GetValue(const std::shared_ptr<const CSetting>& setting)
{
  return std::static_pointer_cast<const Setting>(setting)->GetValue();
}
} // unnamed namespace

CGUIDialogEqualizer::CGUIDialogEqualizer()
  : CGUIDialogSettingsManualBase(WINDOW_DIALOG_EQUALIZER, "DialogSettings.xml")
{
}

bool CGUIDialogEqualizer::OnMessage(CGUIMessage& message)
{
  if (message.GetMessage() == GUI_MSG_UPDATE && message.GetSenderId() == GetID())
  {
    if (!IsActive())
      return true;
    SetupView();
    const BaseSettingControlPtr control = GetSettingControl(m_focus);
    if (control)
      SET_CONTROL_FOCUS(control->GetID(), 0);
    return true;
  }
  if (message.GetMessage() == GUI_MSG_CLICKED &&
      message.GetSenderId() == CONTROL_SETTINGS_CANCEL_BUTTON && m_band != NO_BAND)
  {
    LeaveBand();
    return true;
  }
  return CGUIDialogSettingsManualBase::OnMessage(message);
}

bool CGUIDialogEqualizer::OnBack(int actionID)
{
  if (m_band == NO_BAND)
    return CGUIDialogSettingsManualBase::OnBack(actionID);
  LeaveBand();
  return true;
}

void CGUIDialogEqualizer::FrameMove()
{
  // The sound and the settings can change while the window is open, the latter over JSON-RPC.
  // Another dialog on top may belong to an action of this one, which has to end first.
  if (CServiceBroker::GetGUI()->GetWindowManager().IsModalDialogTopmost(GetID()))
  {
    const AEEqualizerState state = GetState();
    const CAEChannelInfo speakers = GetSpeakers(state.surround);
    const bool enabled = GetSettings()->GetBool(CSettings::SETTING_AUDIOOUTPUT_EQUALIZER);
    if (state.surround != m_surround || GetSettings()->GetString(GetPresetSetting()) != m_preset)
    {
      Save();
      Load();
      Play(); // what the engine got last may belong to the other preset
      ShowPage(NO_BAND, m_enabled ? SETTING_PRESET : SETTING_EQUALIZER);
    }
    else if (enabled != m_enabled)
    {
      Save(); // the engine reads the preset again when it is turned on
      m_enabled = enabled;
      ShowPage(NO_BAND, SETTING_EQUALIZER);
    }
    else if (IsPassthrough() != m_passthrough)
    {
      EndComparison();
      m_passthrough = !m_passthrough;
      ShowPageAgain();
    }
    else if (IsPlaying() != m_playing)
    {
      EndComparison();
      m_playing = !m_playing;
      if (m_band == NO_BAND)
        ShowPageAgain();
    }
    else if (speakers != m_speakers)
    {
      m_speakers = speakers;
      ShowPageAgain();
    }
    else if (m_compare && state.layout != m_comparedLayout)
      Play(); // how loud it has to be depends on the channels
  }
  CGUIDialogSettingsManualBase::FrameMove();
}

void CGUIDialogEqualizer::AllocResources(bool forceLoad)
{
  // A skin can have a window with a graph for this. In any other skin it looks like the other
  // settings dialogs.
  constexpr auto OWN_FILE = "DialogEqualizer.xml";
  SetProperty("xmlfile",
              g_SkinInfo && g_SkinInfo->HasSkinFile(OWN_FILE) ? OWN_FILE : "DialogSettings.xml");
  CGUIDialogSettingsManualBase::AllocResources(forceLoad);
}

void CGUIDialogEqualizer::OnInitWindow()
{
  m_band = NO_BAND;
  m_enabled = GetSettings()->GetBool(CSettings::SETTING_AUDIOOUTPUT_EQUALIZER);
  m_passthrough = IsPassthrough();
  m_playing = IsPlaying();
  Load();
  CGUIDialogSettingsManualBase::OnInitWindow();
}

void CGUIDialogEqualizer::OnDeinitWindow(int nextWindowID)
{
  Save();
  CGUIDialogSettingsManualBase::OnDeinitWindow(nextWindowID);
}

const char* CGUIDialogEqualizer::GetPresetSetting() const
{
  return m_surround ? CSettings::SETTING_AUDIOOUTPUT_EQUALIZERSURROUND
                    : CSettings::SETTING_AUDIOOUTPUT_EQUALIZERSTEREO;
}

void CGUIDialogEqualizer::Load()
{
  m_surround = GetState().surround;
  m_speakers = GetSpeakers(m_surround);
  m_preset = GetSettings()->GetString(GetPresetSetting());
  const auto config = CAEEqualizerPresets::Load(GetPresetSetting());
  m_isUsable = config != nullptr;
  m_config = config ? *config : AEEqualizerConfig();
  m_saved = m_original = m_config;
  m_compare = false;
}

bool CGUIDialogEqualizer::Save()
{
  EndComparison();
  if (m_config == m_saved)
    return true;
  if (!CAEEqualizerPresets::Save(GetPresetSetting(), m_preset, m_isUsable, m_config))
  {
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Error, g_localizeStrings.Get(38214),
                                          g_localizeStrings.Get(38221));
    return false;
  }
  m_isUsable = true;
  m_saved = m_config;
  return true;
}

void CGUIDialogEqualizer::Play()
{
  IAE* engine = CServiceBroker::GetActiveAE();
  if (!engine || !GetSettings()->GetBool(CSettings::SETTING_AUDIOOUTPUT_EQUALIZER))
    return;

  AEEqualizerConfig config;
  if (m_compare)
  {
    m_comparedLayout = GetState().layout;
    config.preamp = CAEEqualizer::GetLoudness(m_config, DISPLAY_RATE, m_comparedLayout);
  }
  else
    config = m_config;
  engine->SetEqualizerPreset(m_surround, config != AEEqualizerConfig()
                                             ? std::make_shared<const AEEqualizerConfig>(config)
                                             : nullptr);
}

void CGUIDialogEqualizer::EndComparison()
{
  if (m_compare)
    GetSettingsManager()->SetBool(SETTING_COMPARE, false);
}

void CGUIDialogEqualizer::Apply()
{
  EndComparison();
  Play();
  DrawResponse();
  if (m_band != NO_BAND)
    return;

  GetSettingsManager()->SetString(SETTING_REDUCTION, GetReduction());
  if (const auto undo = GetSetting(SETTING_UNDO))
    undo->SetEnabled(m_config != m_original);
}

void CGUIDialogEqualizer::DrawResponse()
{
  auto* graph = dynamic_cast<CGUIGraphControl*>(GetControl(CONTROL_GRAPH));
  if (!graph)
    return;

  // Without the gain of the preamps, so that 0 dB is where the filters change nothing. Their
  // channels still count, because whether a filter for the back pair is used can depend on them.
  AEEqualizerConfig config;
  if (m_enabled)
  {
    config = m_config;
    config.preamp = 0.0;
    for (AEEqualizerConfig::ChannelGain& preamp : config.channelPreamps)
      preamp.gain = 0.0;
  }

  // Channels with the same filters share a line. With more than one, each shows its channels.
  const std::vector<double> frequencies = graph->GetFrequencies();
  const std::vector<CGUIGraphControl::Gains> gains = GetResponse(config, m_speakers, frequencies);
  const AEEqualizerChannels names = CAEEqualizer::GetChannelNames(config, m_speakers);
  std::vector<CGUIGraphControl::Line> lines;
  for (size_t i = 0; i < gains.size(); ++i)
  {
    const auto line = std::find_if(lines.begin(), lines.end(),
                                   [&](const auto& other) { return other.gains == gains[i]; });
    if (line == lines.end())
      lines.push_back({gains[i], names[i]});
    else
      line->label += " " + names[i];
  }
  if (lines.size() == 1)
    lines.front().label.clear();

  CGUIGraphControl::Gains area;
  if (m_band >= 0 && m_band < static_cast<int>(m_config.bands.size()))
  {
    AEEqualizerConfig filter;
    filter.bands.push_back(m_config.bands[m_band]);
    filter.bands.front().channels.clear();
    area = GetResponse(filter, m_speakers, frequencies).front();
  }
  graph->SetGains(lines, area);
}

std::string CGUIDialogEqualizer::GetReduction() const
{
  // Rounded as it is shown, because a tiny value would become "-0.0 dB".
  const double headroom =
      Round(CAEEqualizer::GetHeadroom(m_config, DISPLAY_RATE, m_speakers), 10.0);
  return StringUtils::Format(g_localizeStrings.Get(14054), 0.0 - headroom);
}

void CGUIDialogEqualizer::ShowPage(int band, const std::string& focus)
{
  m_band = band;
  m_focus = focus;
  // Not now: this can be called by one of the controls it replaces.
  CGUIMessage message(GUI_MSG_UPDATE, GetID(), GetID());
  CServiceBroker::GetGUI()->GetWindowManager().SendThreadMessage(message, GetID());
}

void CGUIDialogEqualizer::ShowPageAgain()
{
  // The focus stays on its row, unless that is the one of the comparison, which can be gone.
  const BaseSettingControlPtr row = GetSettingControl(GetFocusedControlID());
  const std::string focus = row && row->GetSetting() ? row->GetSetting()->GetId() : "";
  ShowPage(m_band, focus == SETTING_COMPARE ? SETTING_PRESET : focus);
}

void CGUIDialogEqualizer::LeaveBand()
{
  ShowPage(NO_BAND, SETTING_FILTER + std::to_string(m_band));
}

void CGUIDialogEqualizer::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  CGUIDialogSettingsManualBase::OnSettingChanged(setting);

  const std::string& settingId = setting->GetId();
  if (settingId == SETTING_EQUALIZER)
  {
    Save(); // the engine reads the preset again when it is turned on
    m_enabled = GetValue<CSettingBool>(setting);
    GetSettings()->SetBool(CSettings::SETTING_AUDIOOUTPUT_EQUALIZER, m_enabled);
    ShowPage(NO_BAND, SETTING_EQUALIZER);
  }
  else if (settingId == SETTING_COMPARE)
  {
    m_compare = GetValue<CSettingBool>(setting);
    Play();
  }
  else if (settingId == SETTING_PREAMP)
  {
    m_config.preamp = m_gains[GetValue<CSettingInt>(setting)];
    SetSliderText(settingId, FormatGain(m_config.preamp));
    Apply();
  }
  else
    ChangeBand(setting);
}

void CGUIDialogEqualizer::ChangeBand(const std::shared_ptr<const CSetting>& setting)
{
  if (m_band < 0 || m_band >= static_cast<int>(m_config.bands.size()))
    return;

  AEEqualizerBand& band = m_config.bands[m_band];
  const std::string& settingId = setting->GetId();
  if (settingId == SETTING_BAND_ENABLED)
    band.enabled = GetValue<CSettingBool>(setting);
  else if (settingId == SETTING_BAND_TYPE)
  {
    band.type = static_cast<AEEqualizerBand::Type>(GetValue<CSettingInt>(setting));
    if (band.octaves && band.IsShelf())
    {
      band.width = std::max(0.01, Round(0.5 / std::sinh(std::log(2.0) / 2.0 * band.width), 100.0));
      band.octaves = false;
    }
    ShowPage(m_band, SETTING_BAND_TYPE); // not every type has a gain and a width
  }
  else if (settingId == SETTING_BAND_FREQUENCY)
  {
    // The slider changed the text, or the text was reset, which has to reset the slider as well.
    if (GetValue<CSettingString>(setting) != FormatFrequency(band))
      GetSettingsManager()->SetInt(SETTING_BAND_FREQUENCY_SLIDER, 0);
    return;
  }
  else if (settingId == SETTING_BAND_FREQUENCY_SLIDER)
  {
    band.frequency = StepFrequency(m_startFrequency, GetValue<CSettingInt>(setting));
    GetSettingsManager()->SetString(SETTING_BAND_FREQUENCY, FormatFrequency(band));
  }
  else if (settingId == SETTING_BAND_GAIN)
  {
    band.gain = m_gains[GetValue<CSettingInt>(setting)];
    SetSliderText(settingId, FormatGain(band.gain));
  }
  else if (settingId == SETTING_BAND_WIDTH)
  {
    band.width = m_widths[GetValue<CSettingInt>(setting)];
    SetSliderText(settingId, FormatWidth(band));
  }
  else if (settingId == SETTING_BAND_CHANNELS)
    band.channels = m_channels[GetValue<CSettingInt>(setting)];
  else
    return;
  Apply();
}

void CGUIDialogEqualizer::EnterFrequency()
{
  // It starts empty, because the number pad puts new digits after the ones that are there.
  std::string number;
  const std::string heading = StringUtils::Format(
      "{} ({:.0f} - {:.0f} Hz)", g_localizeStrings.Get(38233), LOWEST_FREQUENCY, HIGHEST_FREQUENCY);
  if (!CGUIDialogNumeric::ShowAndGetNumber(number, heading) || number.empty() || m_band < 0 ||
      m_band >= static_cast<int>(m_config.bands.size()))
    return;

  const double frequency = std::strtol(number.c_str(), nullptr, 10);
  m_config.bands[m_band].frequency = std::clamp(frequency, LOWEST_FREQUENCY, HIGHEST_FREQUENCY);
  Apply();
  ShowPage(m_band, SETTING_BAND_FREQUENCY); // the slider starts from here
}

void CGUIDialogEqualizer::OnSettingAction(const std::shared_ptr<const CSetting>& setting)
{
  if (!setting)
    return;

  CGUIDialogSettingsManualBase::OnSettingAction(setting);

  const std::string& settingId = setting->GetId();
  if (settingId == SETTING_PRESET)
  {
    Save();
    if (!CAEEqualizerPresets::Choose(GetPresetSetting()))
      return;
    Load();
    ShowPage(NO_BAND, SETTING_PRESET);
  }
  else if (settingId == SETTING_ADD)
  {
    m_config.bands.emplace_back();
    Apply();
    ShowPage(static_cast<int>(m_config.bands.size()) - 1, SETTING_BAND_TYPE);
  }
  else if (settingId == SETTING_SAVEAS)
  {
    if (!CAEEqualizerPresets::SaveAs(GetPresetSetting(), m_config))
      return;
    Load();
    ShowPage(NO_BAND, SETTING_PRESET);
  }
  else if (settingId == SETTING_UNDO)
  {
    m_config = m_original;
    Apply();
    ShowPage(NO_BAND, SETTING_PRESET);
  }
  else if (settingId == SETTING_BAND_FREQUENCY)
    EnterFrequency();
  else if (settingId == SETTING_BAND_DELETE)
  {
    if (m_band < 0 || m_band >= static_cast<int>(m_config.bands.size()))
      return;
    m_config.bands.erase(m_config.bands.begin() + m_band);
    Play();
    if (m_config.bands.empty())
      ShowPage(NO_BAND, SETTING_ADD);
    else
      ShowPage(NO_BAND, SETTING_FILTER +
                            std::to_string(std::min<size_t>(m_band, m_config.bands.size() - 1)));
  }
  else if (StringUtils::StartsWith(settingId, SETTING_FILTER))
  {
    EndComparison();
    ShowPage(std::atoi(settingId.c_str() + std::strlen(SETTING_FILTER)), SETTING_BAND_ENABLED);
  }
}

std::string CGUIDialogEqualizer::GetSettingsLabel(const std::shared_ptr<ISetting>& setting)
{
  if (setting->GetId() == SETTING_BAND_FREQUENCY_SLIDER)
    return ""; // it belongs to the row above
  const std::string label = CGUIDialogSettingsManualBase::GetSettingsLabel(setting);
  if (!StringUtils::StartsWith(setting->GetId(), SETTING_FILTER))
    return label;
  const int position = std::atoi(setting->GetId().c_str() + std::strlen(SETTING_FILTER));
  return StringUtils::Format("{}. {}", position + 1, label);
}

void CGUIDialogEqualizer::SetupView()
{
  CGUIDialogSettingsManualBase::SetupView();

  // Closer to the number it moves, but not so close that its highlight covers letters there.
  const BaseSettingControlPtr slider = GetSettingControl(SETTING_BAND_FREQUENCY_SLIDER);
  if (slider)
  {
    CGUIControl* control = slider->GetControl();
    control->SetPosition(control->GetXPosition(),
                         control->GetYPosition() - 0.15f * control->GetHeight());
  }

  if (m_band == NO_BAND)
    SetHeading(38210);
  else
    SetHeading(StringUtils::Format("{} {}", g_localizeStrings.Get(587), m_band + 1));
  SET_CONTROL_HIDDEN(CONTROL_SETTINGS_OKAY_BUTTON);
  SET_CONTROL_HIDDEN(CONTROL_SETTINGS_CUSTOM_BUTTON);
  SET_CONTROL_LABEL(CONTROL_SETTINGS_CANCEL_BUTTON, 15067);
  DrawResponse();
}

void CGUIDialogEqualizer::InitializeSettings()
{
  CGUIDialogSettingsManualBase::InitializeSettings();

  const std::shared_ptr<CSettingCategory> category = AddCategory("equalizer", -1);
  if (!category)
  {
    CLog::Log(LOGERROR, "CGUIDialogEqualizer: unable to setup settings");
    return;
  }

  if (m_band >= 0 && m_band < static_cast<int>(m_config.bands.size()))
    ShowBand(category);
  else
    ShowOverview(category);
}

void CGUIDialogEqualizer::AddAction(const std::shared_ptr<CSettingGroup>& group,
                                    const std::string& id,
                                    int label,
                                    const std::string& value)
{
  AddInfoLabelButton(group, id, label, SettingLevel::Basic, value)
      ->GetControl()
      ->SetFormat("action");
}

void CGUIDialogEqualizer::AddValueSlider(const std::shared_ptr<CSettingGroup>& group,
                                         const std::string& id,
                                         int label,
                                         const std::vector<double>& values,
                                         double value,
                                         const std::string& text)
{
  const auto current = std::find(values.begin(), values.end(), value);
  AddSlider(group, id, label, SettingLevel::Basic,
            static_cast<int>(std::distance(values.begin(), current)), text, 0, 1,
            static_cast<int>(values.size()) - 1);
}

void CGUIDialogEqualizer::SetSliderText(const std::string& id, const std::string& text)
{
  std::static_pointer_cast<CSettingControlSlider>(GetSetting(id)->GetControl())
      ->SetFormatString(text);
}

void CGUIDialogEqualizer::ShowOverview(const std::shared_ptr<CSettingCategory>& category)
{
  m_band = NO_BAND;
  const auto general = AddGroup(category, m_passthrough ? 38245 : -1);
  AddToggle(general, SETTING_EQUALIZER, 38211, SettingLevel::Basic, m_enabled);
  if (!m_enabled)
    return;

  const std::string preset = CAEEqualizerPresets::GetName(GetPresetSetting());
  AddAction(general, SETTING_PRESET, m_surround ? 38248 : 38247,
            preset.empty() ? g_localizeStrings.Get(231) : preset);
  // Only while there is a difference to hear.
  if (m_playing && !m_passthrough && !(m_config.bands.empty() && m_config.channelPreamps.empty()))
    AddToggle(general, SETTING_COMPARE, 38226, SettingLevel::Basic, m_compare);

  const auto filters = AddGroup(category);
  AddInfoLabelButton(filters, SETTING_REDUCTION, 38228, SettingLevel::Basic, GetReduction())
      ->SetEnabled(false); // only shows a value
  m_gains = GetGains(m_config.preamp, -30, 10);
  AddValueSlider(filters, SETTING_PREAMP, 38227, m_gains, m_config.preamp,
                 FormatGain(m_config.preamp));
  for (size_t i = 0; i < m_config.bands.size(); ++i)
  {
    const AEEqualizerBand& band = m_config.bands[i];
    AddAction(filters, SETTING_FILTER + std::to_string(i),
              TYPE_LABELS[static_cast<size_t>(band.type)], FormatBand(band));
  }
  if (m_config.bands.size() < CAEEqualizerFile::MAX_BANDS)
    AddButton(filters, SETTING_ADD, 38229, SettingLevel::Basic);

  const auto actions = AddGroup(category);
  AddButton(actions, SETTING_SAVEAS, 38231, SettingLevel::Basic);
  AddButton(actions, SETTING_UNDO, 38232, SettingLevel::Basic)->SetEnabled(m_config != m_original);
}

void CGUIDialogEqualizer::ShowBand(const std::shared_ptr<CSettingCategory>& category)
{
  const AEEqualizerBand& band = m_config.bands[m_band];
  const auto group = AddGroup(category, m_passthrough ? 38245 : -1);

  AddToggle(group, SETTING_BAND_ENABLED, 305, SettingLevel::Basic, band.enabled);

  TranslatableIntegerSettingOptions types;
  for (size_t i = 0; i < TYPE_LABELS.size(); ++i)
    types.emplace_back(TYPE_LABELS[i], static_cast<int>(i));
  AddList(group, SETTING_BAND_TYPE, 467, SettingLevel::Basic, static_cast<int>(band.type), types,
          467);

  AddAction(group, SETTING_BAND_FREQUENCY, 38233, FormatFrequency(band));
  // A slider that multiplies: from one step to the next the ratio is always the same. The text is
  // not empty, because then its position would be shown.
  m_startFrequency = band.frequency;
  const double down = std::floor(FREQUENCY_STEPS * std::log2(LOWEST_FREQUENCY / m_startFrequency));
  const double up = std::ceil(FREQUENCY_STEPS * std::log2(HIGHEST_FREQUENCY / m_startFrequency));
  AddSlider(group, SETTING_BAND_FREQUENCY_SLIDER, 38233, SettingLevel::Basic, 0, " ",
            std::min(0, static_cast<int>(down)), 1, std::max(0, static_cast<int>(up)));
  if (band.HasGain())
  {
    m_gains = GetGains(band.gain, -20, 20);
    AddValueSlider(group, SETTING_BAND_GAIN, 38234, m_gains, band.gain, FormatGain(band.gain));
  }
  if (band.HasWidth())
  {
    m_widths = GetWidths(band.width, band.octaves ? 10 : 30); // 20 Hz to 20 kHz are ten octaves
    AddValueSlider(group, SETTING_BAND_WIDTH, 38235, m_widths, band.width, FormatWidth(band));
  }

  // All, each one, the pairs, and what the preset has.
  const AEEqualizerChannels names = CAEEqualizer::GetChannelNames(m_config, m_speakers);
  m_channels.assign(1, {});
  for (const std::string& name : names)
    m_channels.push_back({name});
  for (const AEEqualizerChannels& pair :
       {AEEqualizerChannels{"L", "R"}, AEEqualizerChannels{"SL", "SR"},
        AEEqualizerChannels{"RL", "RR"}})
  {
    if (names.size() > 2 && std::find(names.begin(), names.end(), pair[0]) != names.end() &&
        std::find(names.begin(), names.end(), pair[1]) != names.end())
      m_channels.push_back(pair);
  }
  auto current = std::find(m_channels.begin(), m_channels.end(), band.channels);
  if (current == m_channels.end())
    current = m_channels.insert(current, band.channels);
  IntegerSettingOptions channels;
  for (const AEEqualizerChannels& choice : m_channels)
    channels.emplace_back(choice.empty() ? g_localizeStrings.Get(593)
                                         : StringUtils::Join(choice, " "),
                          static_cast<int>(channels.size()));
  AddList(group, SETTING_BAND_CHANNELS, 38236, SettingLevel::Basic,
          static_cast<int>(std::distance(m_channels.begin(), current)), channels, 38236);

  AddButton(group, SETTING_BAND_DELETE, 38230, SettingLevel::Basic);
}
