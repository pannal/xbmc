#!/usr/bin/env python3
"""Compile Kodi's screensaver activation with host stubs for the GUI and add-ons.

Test selection and dispatch after the idle timeout, without rendering or running
Python add-ons. A paused video still reports IsPlayingVideo() at this point.
"""

from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]

STUBS = r'''
#include <cassert>
#include <iostream>
#include <memory>
#include <string>

constexpr int WINDOW_LOGIN_SCREEN = 1, WINDOW_SCREENSAVER = 2, LOGDEBUG = 0;
constexpr auto SCRIPT_ALARM = "sssssscreensaver";
namespace ANNOUNCEMENT { enum { GUI }; }
namespace PVR::GUI { struct Channels {}; }
namespace ADDON
{
enum class AddonType { SCREENSAVER };
enum class OnlyEnabled { CHOICE_YES };
struct CAddon
{
  std::string path;
  std::string LibPath() const { return path; }
};
using AddonPtr = std::shared_ptr<CAddon>;
}

struct State
{
  std::string mode;
  bool video, dim, scan, modal;
  int announcements{}, windows{}, alarms{}, stops{}, scripts{};
} state;

struct CSettings
{
  enum { SETTING_SCREENSAVER_MODE, SETTING_SCREENSAVER_USEDIMONPAUSE };
  std::string GetString(int key) const { assert(key == SETTING_SCREENSAVER_MODE); return state.mode; }
  bool GetBool(int key) const { assert(key == SETTING_SCREENSAVER_USEDIMONPAUSE); return state.dim; }
};
struct CApplicationPlayer { bool IsPlayingVideo() const { return state.video; } };
struct CServiceBroker
{
  static CServiceBroker& GetAppComponents() { static CServiceBroker services; return services; }
  static auto GetSettingsComponent() { return &GetAppComponents(); }
  static auto GetAnnouncementManager() { return &GetAppComponents(); }
  static auto GetGUI() { return &GetAppComponents(); }
  static auto& GetPVRManager() { return GetAppComponents(); }
  static auto& GetAddonMgr() { return GetAppComponents(); }
  auto& GetWindowManager() { return *this; }
  auto GetSettings() { return std::make_shared<CSettings>(); }
  template<class T> auto GetComponent() const { return std::make_shared<T>(); }
  template<class T> auto& Get() { return *this; }
  bool IsRunningChannelScan() const { return state.scan; }
  int GetActiveWindow() const { return 0; }
  bool HasModalDialog(bool ignoreClosing) const { assert(ignoreClosing); return state.modal; }
  void ActivateWindow(int id) { assert(id == WINDOW_SCREENSAVER); ++state.windows; }
  void Announce(int, const std::string& event)
  {
    assert(event == "OnScreensaverActivated");
    ++state.announcements;
  }
  bool GetAddon(const std::string& id, ADDON::AddonPtr& addon, ADDON::AddonType, ADDON::OnlyEnabled)
  {
    assert(id == state.mode);
    if (id == "missing")
      return false;
    addon = std::make_shared<ADDON::CAddon>();
    addon->path = id == "native" ? "saver.so" : "saver.py";
    return id != "disabled"; // GetAddon can populate its output before checking enabled state.
  }
};
struct CScriptInvocationManager
{
  static auto& GetInstance() { static CScriptInvocationManager manager; return manager; }
  bool HasLanguageInvoker(const std::string& path) const { return path == "saver.py"; }
  bool Stop(const std::string& path) { assert(path == "saver.py"); ++state.stops; return false; }
  void ExecuteAsync(const std::string& path, ADDON::AddonPtr addon)
  {
    assert(path == "saver.py" && addon->LibPath() == path);
    ++state.scripts;
  }
};
struct Alarm { void Stop(const std::string&, bool) { ++state.alarms; } } g_alarmClock;
struct CLog { static void Log(int, const char*, const std::string&) {} };
struct CApplicationPowerHandling
{
  bool m_screensaverActive{};
  int m_iScreenSaveLock{};
  std::string m_screensaverIdInUse;
  ADDON::AddonPtr m_pythonScreenSaver;
  void ActivateScreenSaver(bool forceType);
};
'''

CASES = r'''
int main()
{
  const std::string dim = "screensaver.xbmc.builtin.dim";
  const std::string black = "screensaver.xbmc.builtin.black";
  int cases = 0, failures = 0;
  for (const std::string mode : {"native", "script", "missing", "disabled", "",
                                 dim.c_str(), black.c_str()})
  for (bool video : {false, true})
  for (bool useDim : {false, true})
  for (bool scan : {false, true})
  for (bool modal : {false, true})
  for (bool preview : {false, true})
  {
    ++cases;
    state = {mode, video, useDim, scan, modal};
    CApplicationPowerHandling power;
    power.ActivateScreenSaver(preview);

    const bool builtin = mode.empty() || mode == dim || mode == black;
    const bool override = !builtin && !preview &&
                          (scan || (video && useDim) || (modal && mode != "native"));
    const bool script = mode == "script" && !override;
    const bool window = !builtin && !override && !script;
    if (!power.m_screensaverActive || state.announcements != 1 ||
        power.m_screensaverIdInUse != (override ? dim : mode) ||
        bool(power.m_pythonScreenSaver) != script || state.scripts != script ||
        state.alarms != script || state.stops != script || state.windows != window)
    {
      ++failures;
      std::cerr << "mode=" << mode << " video=" << video << " useDim=" << useDim
                << " scan=" << scan << " modal=" << modal << " preview=" << preview
                << " selected=" << power.m_screensaverIdInUse << " windows=" << state.windows
                << " scripts=" << state.scripts << " script flag=" << bool(power.m_pythonScreenSaver)
                << '\n';
    }
  }
  std::cout << cases << " screensaver cases, " << failures << " failures\n";
  return failures != 0;
}
'''


def main():
    source = (ROOT / "xbmc/application/ApplicationPowerHandling.cpp").read_text()
    start = source.index("void CApplicationPowerHandling::ActivateScreenSaver(")
    end = source.index("\n}", start) + 2
    with tempfile.TemporaryDirectory(prefix="screensaver-selection-") as temp:
        binary = Path(temp) / "test"
        subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-x", "c++",
                        "-", "-o", str(binary)], input=STUBS + source[start:end] + CASES,
                       text=True, check=True)
        return subprocess.run([str(binary)]).returncode


if __name__ == "__main__":
    raise SystemExit(main())
