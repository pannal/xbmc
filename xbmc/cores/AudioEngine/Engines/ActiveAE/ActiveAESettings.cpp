/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */


#include "ActiveAESettings.h"

#include "FileItem.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Engines/ActiveAE/ActiveAE.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Omniphony/OmniphonyCache.h"
#include "cores/AudioEngine/Omniphony/OmniphonyHrtf.h"
#include "cores/AudioEngine/Omniphony/OmniphonyRoom.h"
#include "cores/AudioEngine/Utils/AEBluetooth.h"
#include "cores/AudioEngine/Utils/AEStartupPrime.h"
#include "dialogs/GUIDialogFileBrowser.h"
#include "dialogs/GUIDialogOK.h"
#include "dialogs/GUIDialogTextViewer.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/WindowIDs.h"
#include "storage/MediaManager.h"
#include "utils/Variant.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/SettingDefinitions.h"
#include "settings/lib/SettingsManager.h"
#include "utils/log.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"

#include <mutex>
#include <utility>

namespace
{
std::string BluetoothCodecLabel(const std::string& codec)
{
  if (codec == "ldac")
    return "LDAC (High Quality)";
  if (codec == "aptx_hd")
    return "aptX HD";
  if (codec == "aptx")
    return "aptX";
  if (codec == "aac")
    return "AAC";
  return "SBC (Baseline)";
}
} // namespace

namespace ActiveAE
{

namespace
{

/*!
 * \brief Answer a chosen SOFA file or room under \p heading.
 *
 * An answer that says what the file holds runs to more lines than the OK
 * dialog's text box shows without scrolling - a room names every loudspeaker
 * - and that box is the skin's to size. So it opens in the text viewer, the
 * window every skin sizes for a page of text; a bare answer stays in the OK
 * dialog.
 */
void ShowAnswer(int heading, const std::string& text, bool contents)
{
  CGUIDialogTextViewer* viewer =
      contents ? CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogTextViewer>(
                     WINDOW_DIALOG_TEXT_VIEWER)
               : nullptr;
  if (!viewer)
  {
    CGUIDialogOK::ShowAndGetInput(CVariant{heading}, CVariant{text});
    return;
  }
  viewer->SetHeading(g_localizeStrings.Get(heading));
  viewer->SetText(text);
  viewer->UseMonoFont(false);
  viewer->Open();
}

} // unnamed namespace

CActiveAESettings* CActiveAESettings::m_instance = nullptr;

CActiveAESettings::CActiveAESettings(CActiveAE &ae) : m_audioEngine(ae)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  std::unique_lock<CCriticalSection> lock(m_cs);
  m_instance = this;

  std::set<std::string> settingSet;
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_CONFIG);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_SAMPLERATE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_G12BNATIVERATES);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_SPDIFMUTEHDMI);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_CHANNELS);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_PROCESSQUALITY);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_ATEMPOTHRESHOLD);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_GUISOUNDMODE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_STEREOUPMIX);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_AC3PASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_AC3TRANSCODE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_EAC3PASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_DTSPASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_TRUEHDPASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_DTSHDPASSTHROUGH);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_DTSXPAUSE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_AUDIODEVICE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGHDEVICE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_BTCODEC);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_BTVOLUMEBOOST);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_STREAMSILENCE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_STREAMNOISE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_MIXSUBLEVEL);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_LFEMIXTO);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_BOOSTCENTER);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_MAINTAINORIGINALVOLUME);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_DTSHDCOREFALLBACK);
  // Not for the audio engine's sake - object audio is a codec, not a sink
  // format - but because these are the only settings in the group that have to
  // do something the moment they are touched rather than at the next stream.
  // See OnOmniphonyHrtfModeChanged and EnforceExclusiveOutput.
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTFMODE);
  settingSet.insert(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONY);
  settings->GetSettingsManager()->RegisterCallback(this, settingSet);

  settings->GetSettingsManager()->RegisterSettingOptionsFiller("aequalitylevels", SettingOptionsAudioQualityLevelsFiller);
  settings->GetSettingsManager()->RegisterSettingOptionsFiller("audiodevices", SettingOptionsAudioDevicesFiller);
  settings->GetSettingsManager()->RegisterSettingOptionsFiller("audiodevicespassthrough", SettingOptionsAudioDevicesPassthroughFiller);
  settings->GetSettingsManager()->RegisterSettingOptionsFiller("audiostreamsilence", SettingOptionsAudioStreamsilenceFiller);
  settings->GetSettingsManager()->RegisterSettingOptionsFiller("bluetoothcodecs", SettingOptionsBluetoothCodecsFiller);

  MigrateStartupPrimeLengths(*settings);
}

CActiveAESettings::~CActiveAESettings()
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  std::unique_lock<CCriticalSection> lock(m_cs);
  settings->GetSettingsManager()->UnregisterSettingOptionsFiller("aequalitylevels");
  settings->GetSettingsManager()->UnregisterSettingOptionsFiller("audiodevices");
  settings->GetSettingsManager()->UnregisterSettingOptionsFiller("audiodevicespassthrough");
  settings->GetSettingsManager()->UnregisterSettingOptionsFiller("audiostreamsilence");
  settings->GetSettingsManager()->UnregisterSettingOptionsFiller("bluetoothcodecs");
  settings->GetSettingsManager()->UnregisterCallback(this);
  m_instance = nullptr;
}

void CActiveAESettings::OnSettingAction(const std::shared_ptr<const CSetting>& setting)
{
  // The file buttons. Outside the lock: this opens dialogs and writes
  // settings, which re-enter this class.
  if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF)
    ChooseFile(false);
  else if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR)
    ChooseFile(true);
}

bool CActiveAESettings::ChooseFile(bool room)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const char* const pathId = room ? CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR
                                  : CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF;
  const char* const otherId = room ? CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF
                                   : CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR;

  // The drives and the network, from where the file was last chosen.
  VECSOURCES shares;
  CServiceBroker::GetMediaManager().GetLocalDrives(shares);
  CServiceBroker::GetMediaManager().GetNetworkLocations(shares);
  std::string path = settings->GetString(pathId);
  if (!CGUIDialogFileBrowser::ShowAndGetFile(shares, "*.sofa",
                                             g_localizeStrings.Get(room ? 39348 : 39332), path) ||
      path.empty() || URIUtils::HasSlashAtEnd(path))
    return false;

  /*
   * Checked and answered now rather than when a film next starts, because a
   * file that the engine cannot use would otherwise render with the built-in
   * set and never say why. The answer says what the file holds as well as
   * whether it can be used, because the two kinds of file share a container:
   * an HRTF set chosen as a room, or a room as an HRTF set, is the mistake
   * worth catching by name. A file chosen again is matched against what the
   * cache keeps for it, and nothing is made again that is already there. 39332
   * and 39348 rather than the settings' own labels, which carry the dash that
   * marks them as children of the binaural switch and read badly as a
   * heading. A cancel says nothing: the listener knows they cancelled.
   *
   * The pick lasts until the setting names the file: a stream that read the
   * setting before then is given the file this replaces, and what it makes of
   * that file again in the background must not land on this one.
   */
  const COmniphonyCache::Pick pick(
      COmniphonyCache::File(COmniphonyCache::Name(path), room ? ".room" : ".sofa"));
  bool usable;
  if (room)
  {
    const COmniphonyRoom::Outcome outcome = COmniphonyRoom::Choose(path);
    if (outcome.result == COmniphonyRoom::Result::Cancelled)
      return false;
    usable = outcome.result == COmniphonyRoom::Result::Ok ||
             outcome.result == COmniphonyRoom::Result::Cached;
    ShowAnswer(39348, COmniphonyRoom::Explain(outcome), outcome.described);
  }
  else
  {
    const COmniphonyHrtf::Outcome outcome = COmniphonyHrtf::Choose(path);
    if (outcome.result == COmniphonyHrtf::Result::Cancelled)
      return false;
    usable = outcome.result == COmniphonyHrtf::Result::Ok ||
             outcome.result == COmniphonyHrtf::Result::Cached;
    ShowAnswer(39332, COmniphonyHrtf::Explain(outcome), outcome.described);
  }
  if (!usable)
    return false;

  // One response at a time: the other's file is no longer chosen. What the
  // cache keeps of it stays, so choosing it again costs nothing.
  settings->SetString(pathId, path);
  settings->SetString(otherId, "");
  return true;
}

void CActiveAESettings::OnOmniphonyHrtfModeChanged(int mode)
{
  // Set while the mode is put back below, which arrives here again: the mode
  // being restored already has its file, and must not ask for another.
  static bool restoring = false;
  if (restoring)
    return;

  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  if (mode != OMNI_HRTF_PERSONAL && mode != OMNI_HRTF_ROOM)
  {
    // The built-in set needs no file, and a name left in a control would
    // describe one no longer in use. What the cache keeps stays, so that
    // choosing a file again costs nothing.
    settings->SetString(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF, "");
    settings->SetString(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR, "");
    return;
  }

  const bool room = mode == OMNI_HRTF_ROOM;
  const char* const otherId = room ? CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF
                                   : CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR;

  // What was in use before, which a cancel returns to: the other response if
  // its file is still set - it is emptied only once this one has a file - or
  // else the built-in set.
  const int previous = settings->GetString(otherId).empty()
                           ? OMNI_HRTF_BUILTIN
                           : (room ? OMNI_HRTF_PERSONAL : OMNI_HRTF_ROOM);

  // A response with no file is not a state worth keeping, so ask for the file
  // now rather than leaving a mode that describes nothing.
  if (ChooseFile(room))
    return;

  restoring = previous != OMNI_HRTF_BUILTIN;
  settings->SetInt(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTFMODE, previous);
  restoring = false;
}

void CActiveAESettings::EnforceExclusiveOutput(const std::string& changedId)
{
  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  /*
   * Only a turn-on excludes anything, and that asymmetry is what makes this
   * terminate rather than ping-pong: the write below turns the other setting
   * off, this handler is re-entered for it, sees a setting going off, and
   * stops. Nothing here ever turns a setting on, so there is no cycle to break
   * and no re-entry flag to keep.
   */
  if (!settings->GetBool(changedId))
    return;

  const char* other = changedId == CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH
                          ? CSettings::SETTING_AUDIOOUTPUT_OMNIPHONY
                          : CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH;
  if (!settings->GetBool(other))
    return;

  CLog::Log(LOGINFO,
            "CActiveAESettings: {} was turned on, so {} is turned off - a listener has "
            "either an amplifier decoding for them or headphones, not both",
            changedId, other);
  settings->SetBool(other, false);
}

void CActiveAESettings::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTFMODE)
  {
    // Deliberately outside the lock below: this opens a dialog and writes
    // settings, which re-enters this class.
    OnOmniphonyHrtfModeChanged(std::static_pointer_cast<const CSettingInt>(setting)->GetValue());
  }

  // Outside the lock for the same reason - it writes a setting, and that write
  // arrives back here as another change. Only where the binaural codec is built
  // (see DVDCodecs/Audio/CMakeLists.txt): elsewhere its setting is hidden but
  // can still be written, and must not take passthrough away for nothing.
#if defined(TARGET_LINUX) && !defined(TARGET_ANDROID)
  if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_PASSTHROUGH ||
      setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_OMNIPHONY)
  {
    EnforceExclusiveOutput(setting->GetId());
  }
#endif

  std::unique_lock<CCriticalSection> lock(m_cs);

  // Handle Bluetooth codec changes
  if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_BTCODEC)
  {
    const std::string profile = AEBluetoothCodecProfile(
        std::static_pointer_cast<const CSettingString>(setting)->GetValue());

    // Automatic switches nothing: the headset keeps what PulseAudio negotiated.
    if (!profile.empty())
    {
      // Find Bluetooth card and switch profile
      FILE* pipe = popen("pactl list cards short 2>/dev/null | grep bluez", "r");
      if (pipe)
      {
        char buffer[256];
        if (fgets(buffer, sizeof(buffer), pipe) != nullptr)
        {
          std::string line(buffer);
          size_t tabPos = line.find('\t');
          if (tabPos != std::string::npos)
          {
            std::string cardName = line.substr(tabPos + 1);
            cardName = cardName.substr(0, cardName.find('\t'));

            // Switch codec
            std::string cmd = "pactl set-card-profile " + cardName + " " + profile + " 2>/dev/null";
            system(cmd.c_str());
          }
        }
        pclose(pipe);
      }
    }
  }

  if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_G12BNATIVERATES)
    m_audioEngine.SinkCapabilitiesChanged(); // Re-enumerate cached rates before reopening the sink.
  else if (setting->GetId() == CSettings::SETTING_AUDIOOUTPUT_SPDIFMUTEHDMI)
    m_audioEngine.SinkCapabilitiesChanged(); // Reopen the sink, which applies it.
  else
    m_instance->m_audioEngine.OnSettingsChange();
}

void CActiveAESettings::SettingOptionsAudioDevicesFiller(const SettingConstPtr& setting,
                                                         std::vector<StringSettingOption>& list,
                                                         std::string& current,
                                                         void* data)
{
  SettingOptionsAudioDevicesFillerGeneral(setting, list, current, false);
}

void CActiveAESettings::SettingOptionsAudioDevicesPassthroughFiller(
    const SettingConstPtr& setting,
    std::vector<StringSettingOption>& list,
    std::string& current,
    void* data)
{
  SettingOptionsAudioDevicesFillerGeneral(setting, list, current, true);
}

void CActiveAESettings::SettingOptionsAudioQualityLevelsFiller(
    const SettingConstPtr& setting,
    std::vector<IntegerSettingOption>& list,
    int& current,
    void* data)
{
  std::unique_lock<CCriticalSection> lock(m_instance->m_cs);

  if (m_instance->m_audioEngine.SupportsQualityLevel(AE_QUALITY_LOW))
    list.emplace_back(g_localizeStrings.Get(13506), AE_QUALITY_LOW);
  if (m_instance->m_audioEngine.SupportsQualityLevel(AE_QUALITY_MID))
    list.emplace_back(g_localizeStrings.Get(13507), AE_QUALITY_MID);
  if (m_instance->m_audioEngine.SupportsQualityLevel(AE_QUALITY_HIGH))
    list.emplace_back(g_localizeStrings.Get(13508), AE_QUALITY_HIGH);
  if (m_instance->m_audioEngine.SupportsQualityLevel(AE_QUALITY_REALLYHIGH))
    list.emplace_back(g_localizeStrings.Get(13509), AE_QUALITY_REALLYHIGH);
  if (m_instance->m_audioEngine.SupportsQualityLevel(AE_QUALITY_GPU))
    list.emplace_back(g_localizeStrings.Get(38010), AE_QUALITY_GPU);
}

void CActiveAESettings::MigrateStartupPrimeLengths(CSettings& settings)
{
  // Before receiver profiles there was one receiver length plus per-format overrides, where 0
  // meant "use the receiver length". Carry changed values over to the Custom profile once, then
  // put the old settings back to their defaults so this never runs again.
  // PCM had no old setting, so it keeps its Custom default.
  using F = AEStartupPrime::PrimeFamily;
  struct Length
  {
    const char* oldSetting;
    const char* customSetting;
    F family;
  };
  static constexpr Length lengths[] = {
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_AC3,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_AC3, F::AC3},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_EAC3,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_EAC3, F::EAC3},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_DTS,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTS, F::DTS},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_DTSHD,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSHD, F::DTSHD},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_DTSX,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_DTSX, F::DTSX},
      {CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS_TRUEHD,
       CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_CUSTOM_TRUEHD, F::TRUEHD},
  };
  const int oldMain = settings.GetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS);
  bool changed = oldMain != static_cast<int>(AEStartupPrime::DEFAULT_PRIME_MS);
  for (const Length& length : lengths)
    changed |= settings.GetInt(length.oldSetting) != 0;
  if (!changed)
    return;

  const int profile = settings.GetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE);
  bool customAtDefaults = true;
  for (const Length& length : lengths)
    customAtDefaults &= settings.GetInt(length.customSetting) ==
                        static_cast<int>(AEStartupPrime::DefaultCustomMs(length.family));
  const bool carryOver = AEStartupPrime::AdoptsOldLengths(profile, customAtDefaults);
  for (const Length& length : lengths)
  {
    if (carryOver)
      settings.SetInt(length.customSetting,
                      static_cast<int>(AEStartupPrime::EffectivePrimeMs(
                          oldMain, settings.GetInt(length.oldSetting))));
    settings.SetInt(length.oldSetting, 0);
  }
  settings.SetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_MS,
                  static_cast<int>(AEStartupPrime::DEFAULT_PRIME_MS));
  if (carryOver)
  {
    settings.SetInt(CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME_PROFILE,
                    AEStartupPrime::PRIME_PROFILE_CUSTOM);
    CLog::Log(LOGINFO, "ActiveAESettings - startup prime lengths moved to the Custom profile");
  }
}

void CActiveAESettings::SettingOptionsAudioStreamsilenceFiller(
    const SettingConstPtr& setting,
    std::vector<IntegerSettingOption>& list,
    int& current,
    void* data)
{
  std::unique_lock<CCriticalSection> lock(m_instance->m_cs);

  list.emplace_back(g_localizeStrings.Get(20422),
                    XbmcThreads::EndTime<std::chrono::minutes>::Max().count());
  list.emplace_back(g_localizeStrings.Get(13551), 0);

  if (m_instance->m_audioEngine.SupportsSilenceTimeout())
  {
    list.emplace_back(StringUtils::Format(g_localizeStrings.Get(13554), 1), 1);
    for (int i = 2; i <= 10; i++)
    {
      list.emplace_back(StringUtils::Format(g_localizeStrings.Get(13555), i), i);
    }
  }
}

bool CActiveAESettings::IsSettingVisible(const std::string& condition,
                                         const std::string& value,
                                         const SettingConstPtr& setting,
                                         void* data)
{
  if (setting == NULL || value.empty())
    return false;

  std::unique_lock<CCriticalSection> lock(m_instance->m_cs);
  if (!m_instance)
    return false;

  return m_instance->m_audioEngine.IsSettingVisible(value);
}

void CActiveAESettings::SettingOptionsAudioDevicesFillerGeneral(
    const SettingConstPtr& setting,
    std::vector<StringSettingOption>& list,
    std::string& current,
    bool passthrough)
{
  current = std::static_pointer_cast<const CSettingString>(setting)->GetValue();
  std::string firstDevice;

  std::unique_lock<CCriticalSection> lock(m_instance->m_cs);

  bool foundValue = false;
  AEDeviceList sinkList;
  m_instance->m_audioEngine.EnumerateOutputDevices(sinkList, passthrough);
  if (sinkList.empty())
    list.emplace_back("Error - no devices found", "error");
  else
  {
    for (AEDeviceList::const_iterator sink = sinkList.begin(); sink != sinkList.end(); ++sink)
    {
      if (sink == sinkList.begin())
        firstDevice = sink->second;

      list.emplace_back(sink->first, sink->second);

      if (StringUtils::EqualsNoCase(current, sink->second))
        foundValue = true;
    }
  }

  if (!foundValue)
    current = firstDevice;
}

void CActiveAESettings::SettingOptionsBluetoothCodecsFiller(
    const SettingConstPtr& setting,
    std::vector<StringSettingOption>& list,
    std::string& current,
    void* data)
{
  // Offer the choices and nothing else. `current` comes back to the settings
  // layer, which saves it when it differs - and a saved codec switches the
  // headset's profile - so a filler that picked a "better" codec here switched
  // codecs every time the settings page was opened, and a listener who chose
  // SBC could never keep it.
  current = std::static_pointer_cast<const CSettingString>(setting)->GetValue();

  std::string cards;
  if (FILE* pipe = popen("pactl list cards 2>/dev/null", "r"))
  {
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr)
      cards += buffer;
    pclose(pipe);
  }
  else
  {
    CLog::Log(LOGWARNING, "CActiveAESettings: could not run pactl to list Bluetooth codecs");
  }

  list.emplace_back(g_localizeStrings.Get(39214), AE_BLUETOOTH_CODEC_AUTOMATIC);
  for (const std::string& codec : AEBluetoothAvailableCodecs(cards))
    list.emplace_back(BluetoothCodecLabel(codec), codec);
}
}
