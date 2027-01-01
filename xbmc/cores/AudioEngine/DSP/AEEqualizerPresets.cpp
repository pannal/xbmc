/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AEEqualizerPresets.h"

#include "AEEqualizerFile.h"
#include "FileItem.h"
#include "ServiceBroker.h"
#include "URL.h"
#include "Util.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "dialogs/GUIDialogFileBrowser.h"
#include "dialogs/GUIDialogOK.h"
#include "dialogs/GUIDialogSelect.h"
#include "dialogs/GUIDialogYesNo.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIKeyboardFactory.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "storage/MediaManager.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/Variant.h"
#include "utils/log.h"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <utility>
#include <vector>

namespace
{
constexpr auto FOLDER = "special://profile/equalizer/";
constexpr auto EXTENSION = ".txt";
constexpr size_t MAX_FILE = 256 * 1024;

std::shared_ptr<CSettings> GetSettings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings();
}

bool IsKept(const std::string& path)
{
  return URIUtils::PathHasParent(path, FOLDER, true);
}

/*!
 * \brief Read a preset, but no more of it than such a file can hold: any file can be chosen as one.
 */
bool ReadPreset(const std::string& path, std::string& content)
{
  XFILE::CFile file;
  if (!file.Open(path))
    return false;

  content.clear();
  char buffer[4096];
  ssize_t size = 0;
  while (content.size() <= MAX_FILE && (size = file.Read(buffer, sizeof(buffer))) > 0)
    content.append(buffer, size);
  return size >= 0;
}

/*!
 * \brief Write a preset to a new file first, so that a full disk does not cost the old one.
 */
bool WritePreset(const std::string& path, const std::string& content)
{
  if (!XFILE::CDirectory::Exists(FOLDER, false) && !XFILE::CDirectory::Create(FOLDER))
    return false;

  const std::string temporary = path + ".new";
  XFILE::CFile file;
  if (!file.OpenForWrite(temporary, true))
    return false;
  const bool written =
      file.Write(content.data(), content.size()) == static_cast<ssize_t>(content.size());
  file.Close();
  if (written)
  {
    if (XFILE::CFile::Rename(temporary, path))
      return true;
    // Some systems do not rename to a file that exists.
    if (XFILE::CFile::Delete(path) && XFILE::CFile::Rename(temporary, path))
      return true;
  }
  XFILE::CFile::Delete(temporary);
  return false;
}

CAEEqualizerFile::Result ParsePreset(const std::string& content)
{
  if (content.size() <= MAX_FILE)
    return CAEEqualizerFile::Parse(content);
  CAEEqualizerFile::Result result;
  result.error = CAEEqualizerFile::Error::NOT_TEXT;
  return result;
}

std::string Explain(const CAEEqualizerFile::Result& result)
{
  switch (result.error)
  {
    case CAEEqualizerFile::Error::TOO_MANY_FILTERS:
      return StringUtils::Format(g_localizeStrings.Get(38217), CAEEqualizerFile::MAX_BANDS);
    case CAEEqualizerFile::Error::GRAPHIC_EQ:
      return g_localizeStrings.Get(38218);
    case CAEEqualizerFile::Error::UNSUPPORTED_LINE:
      return StringUtils::Format(g_localizeStrings.Get(38219), result.line, result.text);
    default:
      return g_localizeStrings.Get(38216);
  }
}

std::string MakeName(const std::string& path)
{
  std::string name = URIUtils::GetFileName(path);
  if (StringUtils::EndsWithNoCase(name, EXTENSION))
    name.erase(name.size() - std::strlen(EXTENSION));
  return name;
}

/*!
 * \brief Keep a preset called \p name in the profile, so that it stays when its drive goes.
 * \return the path, or an empty string if it could not be written
 */
std::string Keep(const std::string& name, const std::string& content)
{
  const std::string base = CUtil::MakeLegalFileName(name);
  for (int number = 1; number < 1000; ++number)
  {
    // Another file of the same name is another preset.
    const std::string path =
        FOLDER + (number == 1 ? base : StringUtils::Format("{} ({})", base, number)) + EXTENSION;
    if (!XFILE::CFile::Exists(path, false))
      return WritePreset(path, content) ? path : "";
    std::string kept;
    if (ReadPreset(path, kept) && kept == content)
      return path;
  }
  return "";
}

/*!
 * \brief Use the preset \p path. The setting announces another one, but not that the one it names
 * has changed.
 */
void Use(const std::string& settingId, const std::string& path)
{
  if (GetSettings()->GetString(settingId) != path)
    GetSettings()->SetString(settingId, path);
  else if (IAE* engine = CServiceBroker::GetActiveAE())
    engine->LoadEqualizer();
}

/*!
 * \brief The presets in the profile, sorted by name.
 */
std::vector<std::string> GetPresets()
{
  CFileItemList files;
  if (XFILE::CDirectory::Exists(FOLDER, false))
    XFILE::CDirectory::GetDirectory(FOLDER, files, EXTENSION,
                                    XFILE::DIR_FLAG_NO_FILE_DIRS | XFILE::DIR_FLAG_BYPASS_CACHE);
  files.Sort(SortByFile, SortOrderAscending);

  std::vector<std::string> presets;
  for (const auto& file : files)
  {
    if (!file->m_bIsFolder)
      presets.push_back(file->GetPath());
  }
  return presets;
}

/*!
 * \brief Ask which of \p presets to delete. A setting whose preset is gone becomes empty.
 */
void DeletePresets(CGUIDialogSelect& dialog, const std::vector<std::string>& presets)
{
  dialog.Reset();
  dialog.SetHeading(CVariant{117});
  for (const auto& preset : presets)
    dialog.Add(MakeName(preset));
  dialog.SetMultiSelection(true);
  dialog.Open();
  const std::vector<int> selected = dialog.GetSelectedItems();
  if (!dialog.IsConfirmed() || selected.empty() ||
      !CGUIDialogYesNo::ShowAndGetInput(CVariant{122}, CVariant{38251}))
    return;

  bool failed = false;
  for (const int i : selected)
  {
    if (!XFILE::CFile::Delete(presets[i]))
      failed = true;
  }
  for (const auto* settingId : {CSettings::SETTING_AUDIOOUTPUT_EQUALIZERSTEREO,
                                CSettings::SETTING_AUDIOOUTPUT_EQUALIZERSURROUND})
  {
    const std::string path = GetSettings()->GetString(settingId);
    if (IsKept(path) && !XFILE::CFile::Exists(path, false))
      Use(settingId, "");
  }
  if (failed)
    CGUIDialogOK::ShowAndGetInput(CVariant{16205}, CVariant{38252});
}
} // unnamed namespace

std::shared_ptr<const AEEqualizerConfig> CAEEqualizerPresets::Load(const std::string& settingId)
{
  const std::string path = GetSettings()->GetString(settingId);
  if (path.empty())
    return nullptr;

  std::string content;
  if (!ReadPreset(path, content))
  {
    CLog::Log(LOGERROR, "CAEEqualizerPresets: {}: {} could not be read", settingId,
              CURL::GetRedacted(path));
    return nullptr;
  }
  CAEEqualizerFile::Result result = ParsePreset(content);
  if (result.error != CAEEqualizerFile::Error::NONE)
  {
    CLog::Log(LOGERROR, "CAEEqualizerPresets: {}: {} not used, error {} in line {}: {}", settingId,
              CURL::GetRedacted(path), static_cast<int>(result.error), result.line, result.text);
    return nullptr;
  }
  CLog::Log(LOGINFO, "CAEEqualizerPresets: {}: {}, {} filters, preamp {:.1f} dB", settingId,
            CURL::GetRedacted(path), result.config.bands.size(), result.config.preamp);
  return std::make_shared<const AEEqualizerConfig>(std::move(result.config));
}

bool CAEEqualizerPresets::Save(const std::string& settingId,
                               std::string& path,
                               bool isUsable,
                               const AEEqualizerConfig& config)
{
  const std::string content = CAEEqualizerFile::Write(config);
  const std::string previous = path;
  if (isUsable && IsKept(path))
  {
    if (!WritePreset(path, content))
      path.clear();
  }
  else // none yet, or a file that is not ours to change
    path = Keep(path.empty() ? g_localizeStrings.Get(636) : MakeName(path), content);

  if (path.empty())
  {
    CLog::Log(LOGERROR, "CAEEqualizerPresets: {}: the preset could not be saved", settingId);
    path = previous;
    return false;
  }
  if (GetSettings()->GetString(settingId) == previous)
    Use(settingId, path);
  return true;
}

bool CAEEqualizerPresets::SaveAs(const std::string& settingId, const AEEqualizerConfig& config)
{
  std::string name = GetName(settingId);
  if (!CGUIKeyboardFactory::ShowAndGetInput(name, CVariant{38231}, false))
    return false;
  name = CUtil::MakeLegalFileName(StringUtils::Trim(name));
  if (name.empty())
    return false;

  const std::string path = FOLDER + name + EXTENSION;
  if (XFILE::CFile::Exists(path, false) &&
      !CGUIDialogYesNo::ShowAndGetInput(CVariant{name}, CVariant{38246}))
    return false;
  if (!WritePreset(path, CAEEqualizerFile::Write(config)))
  {
    CGUIDialogOK::ShowAndGetInput(CVariant{38214}, CVariant{38221});
    return false;
  }
  Use(settingId, path);
  return true;
}

bool CAEEqualizerPresets::Choose(const std::string& settingId)
{
  auto* dialog = CServiceBroker::GetGUI()->GetWindowManager().GetWindow<CGUIDialogSelect>(
      WINDOW_DIALOG_SELECT);
  if (!dialog)
    return false;

  std::vector<std::string> presets;
  while (true)
  {
    // None, the presets Kodi has, and a way to another file.
    presets = GetPresets();
    dialog->Reset();
    dialog->SetHeading(CVariant{38214});
    dialog->Add(g_localizeStrings.Get(231));
    for (const auto& preset : presets)
      dialog->Add(MakeName(preset));
    dialog->Add(g_localizeStrings.Get(1024));
    const auto selected =
        std::find(presets.begin(), presets.end(), GetSettings()->GetString(settingId));
    dialog->SetSelected(selected != presets.end()
                            ? 1 + static_cast<int>(std::distance(presets.begin(), selected))
                            : 0);
    dialog->EnableButton(!presets.empty(), 117);
    dialog->Open();
    if (!dialog->IsButtonPressed())
      break;
    DeletePresets(*dialog, presets);
  }
  const int choice = dialog->GetSelectedItem();
  if (!dialog->IsConfirmed() || choice < 0)
    return false;
  if (choice == 0)
  {
    Use(settingId, "");
    return true;
  }

  std::string path;
  if (choice <= static_cast<int>(presets.size()))
    path = presets[choice - 1];
  else
  {
    VECSOURCES shares;
    CServiceBroker::GetMediaManager().GetLocalDrives(shares);
    CServiceBroker::GetMediaManager().GetNetworkLocations(shares);
    if (!CGUIDialogFileBrowser::ShowAndGetFile(shares, "*.txt", g_localizeStrings.Get(38214),
                                               path) ||
        path.empty() || URIUtils::HasSlashAtEnd(path))
      return false;
  }

  std::string content;
  if (!ReadPreset(path, content))
  {
    CGUIDialogOK::ShowAndGetInput(CVariant{38214}, CVariant{38220});
    return false;
  }
  const CAEEqualizerFile::Result result = ParsePreset(content);
  if (result.error != CAEEqualizerFile::Error::NONE)
  {
    CGUIDialogOK::ShowAndGetInput(CVariant{38214}, CVariant{Explain(result)});
    return false;
  }
  if (!IsKept(path))
    path = Keep(MakeName(path), content);
  if (path.empty())
  {
    CGUIDialogOK::ShowAndGetInput(CVariant{38214}, CVariant{38221});
    return false;
  }
  Use(settingId, path);
  return true;
}

std::string CAEEqualizerPresets::GetName(const std::string& settingId)
{
  return MakeName(GetSettings()->GetString(settingId));
}
