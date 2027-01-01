#!/usr/bin/env python3
"""Run the AML probe, display refresh and whitelist selection against synthetic sysfs files."""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / "tools/test-render-slot-publication.py"))["function"]

FIXTURE = r'''
#include "windowing/Resolution.h"
#include "windowing/amlogic/AMLHDMIRecovery.h"
#include "utils/MathUtils.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <strings.h>
#include <utility>
#include <vector>

constexpr int D3DPRESENTFLAG_INTERLACED = 1, D3DPRESENTFLAG_PROGRESSIVE = 4,
    D3DPRESENTFLAG_MODE3DSBS = 8, D3DPRESENTFLAG_MODE3DTB = 16, D3DPRESENTFLAG_MODE3DFP = 32,
    D3DPRESENTFLAG_MODEMASK = 1 | 8 | 16 | 32;
#define HAS_LIBAMCODEC 1
enum { AML_DISPLAY_AXIS_PARAM_WIDTH, AML_DISPLAY_AXIS_PARAM_HEIGHT };
enum { AML_NO_H264_4K2K, AML_HAS_H264_4K2K };
enum { LOGINFO, LOGWARNING, LOGDEBUG };
enum { RENDER_STEREO_MODE_OFF, RENDER_STEREO_MODE_SPLIT_VERTICAL,
       RENDER_STEREO_MODE_SPLIT_HORIZONTAL, RENDER_STEREO_MODE_HARDWAREBASED };
struct CLog { template<class... T> static void Log(int, T&&...) {} };
static bool nativeGui, fractional, stereo;
static const std::string hdmi = "/sys/class/amhdmitx/amhdmitx0/";
static const std::string user = "special://home/userdata/";
static std::map<std::string,std::string> files;
static const char* SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN = "pulldown";
static const char* SETTING_VIDEOSCREEN_WHITELIST_PREFERNATIVE = "native";
static const char* SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE = "double";
int aml_axis_value(int) { return 0; }
int aml_support_h264_4k2k() { return AML_HAS_H264_4K2K; }
bool aml_display_is_widescreen() { return true; }
bool aml_display_support_3d() { return stereo; }
bool aml_has_frac_rate_policy() { return fractional; }
struct CVariant {
  std::string value;
  CVariant(const std::string& id) : value(id) {}
  const std::string& asString() const { return value; }
};
struct CSettings {
  static constexpr int SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING = 1;
  static constexpr int SETTING_VIDEOSCREEN_WHITELIST = 2;
  std::vector<CVariant> whitelist;
  auto GetList(int) { return whitelist; }
  CSettings* GetSettings() { return this; }
  bool GetBool(int) { return nativeGui; }
  bool GetBool(const char* id) { return id != SETTING_VIDEOSCREEN_WHITELIST_PREFERNATIVE; } // Both double-rate and 3:2 pulldown enabled.
};
using CCriticalSection = std::mutex;
static std::vector<std::string> bootModes;
void write_resolution_ini(const RESOLUTION_INFO& res) { bootModes.push_back(res.strId); }
struct CDisplaySettings {
  static CDisplaySettings& GetInstance() { static CDisplaySettings display; return display; }
  mutable std::mutex m_critical;
  std::vector<RESOLUTION_INFO> m_resolutions = std::vector<RESOLUTION_INFO>(RES_CUSTOM);
  size_t ResolutionInfoSize() const { return m_resolutions.size(); }
  RESOLUTION_INFO& GetResolutionInfo(size_t i) { return m_resolutions.at(i); }
  void AddResolutionInfo(const RESOLUTION_INFO&);
  RESOLUTION current=RES_DESKTOP, requested=RES_DESKTOP;
  int calibrations=0;
  RESOLUTION GetCurrentResolution() { return current; }
  RESOLUTION GetDisplayResolution() { return requested; }
  void ApplyCalibrations() { ++calibrations; }
  void SetCurrentResolution(RESOLUTION res, bool save) {
    assert(!save);
    if (res!=current) {
      current=res;
      write_resolution_ini(GetResolutionInfo(res));
    }
  }
  void ClearCustomResolutions();
  std::vector<CVariant> GetWhitelist() const;
  RESOLUTION GetResFromString(const std::string& id) { return GetResolutionFromString(id); }
  static RESOLUTION GetResolutionFromString(const std::string&);
  static RESOLUTION FindBestMatchingResolution(const std::map<RESOLUTION,RESOLUTION_INFO>&,
                                               int,int,float,unsigned);
  std::string GetStringFromRes(RESOLUTION i) {
    const auto& mode = GetResolutionInfo(i);
    char id[64];
    std::snprintf(id, sizeof(id), "%05d%05d%09.5fpstd", mode.iScreenWidth, mode.iScreenHeight,
                  mode.fRefreshRate);
    return id;
  }
};
struct CWinSystemBase { void UpdateResolutions() {} };
struct CWinSystemAmlogic : CWinSystemBase {
  AML::HDMI::Recovery m_recovery;
  void CheckRuntimeDisplay(bool apply);
  uint64_t generation=0;
  uint64_t GetDisplayGeneration() { return generation; }
  bool ready=true, calibrating=false, fullscreen=false;
  bool IsDisplayReadyForVideo() { return ready; }
  bool IsCalibrating() { return calibrating; }
  bool IsFullScreenVideo() { return fullscreen; }
  RESOLUTION actual=RES_DESKTOP;
  bool SetVideoResolution(RESOLUTION res, bool force, bool retry) {
    assert(!retry);
    if (!SetVideoResolution(res,force)) return false;
    actual=res;
    ++generation;
    return true;
  }
  void RefreshHDRCapabilities() {}
  void UpdateResolutions();
  void SetHeadlessDesktop();
  void PollDisplayRecovery();
  void RecoverFromHeadless();
  std::atomic<bool> m_headlessDesktop{false}, m_headlessRecoveryQueued{false};
  std::vector<std::string> m_headlessModes;
  std::chrono::steady_clock::time_point m_headlessPollTime{};
  bool pending=false, succeed=true, m_force_mode_switch=false;
  int switches=0;
  bool IsDisplayChangePending() { return pending; }
  bool IsValidResolution(RESOLUTION res) {
    return res>=RES_WINDOW && size_t(res)<CDisplaySettings::GetInstance().ResolutionInfoSize();
  }
  bool SetVideoResolution(RESOLUTION res, bool force) {
    assert(force && m_force_mode_switch && IsValidResolution(res));
    assert(!CDisplaySettings::GetInstance().GetResolutionInfo(res).strId.empty());
    ++switches;
    return succeed;
  }
  CWinSystemAmlogic& GetGfxContext() { return *this; }
  void ResetOverscan(RESOLUTION_INFO& res) {
    res.Overscan.right=res.iWidth;
    res.Overscan.bottom=res.iHeight;
  }
  RESOLUTION GetVideoResolution() { return actual; }
  int GetRequestedStereoMode() { return RENDER_STEREO_MODE_OFF; }
  bool IsFullScreenRoot() { return true; }
  RESOLUTION_INFO GetResInfo(RESOLUTION i) { return CDisplaySettings::GetInstance().GetResolutionInfo(i); }
  void GetAllowedResolutions(std::vector<RESOLUTION>& modes) {
    for (size_t i=RES_DESKTOP; i<CDisplaySettings::GetInstance().ResolutionInfoSize(); ++i)
      modes.push_back(static_cast<RESOLUTION>(i));
  }
};
struct CApplicationPlayer {
  bool playing=false, opening=false;
  bool IsPlaying() const { return playing; }
  bool IsPlayingOpenedVideo() const { return false; }
  bool HasPendingVideoOpen() const { return opening; }
  bool HasCurrentOpen() const { return false; }
};
static CApplicationPlayer player;
struct CServiceBroker {
  static inline std::function<void()> queued;
  static CServiceBroker& GetAppComponents() { static CServiceBroker broker; return broker; }
  static CServiceBroker* GetAppMessenger() { return &GetAppComponents(); }
  void PostCallback(std::function<void()> fn) { assert(!queued); queued=std::move(fn); }
  template<class T> T* GetComponent() { return &player; }
  static CSettings* GetSettingsComponent() { static CSettings settings; return &settings; }
  static CWinSystemAmlogic* GetWinSystem() { static CWinSystemAmlogic window; return &window; }
};
bool CResolutionUtils::FindResolutionFromOverride(float,int,bool,RESOLUTION&,float&,bool) { return false; }
bool aml_mode_to_resolution(const char*, RESOLUTION_INFO*);
static std::string nativeMode = "2160p60hz";
bool aml_get_native_resolution(RESOLUTION_INFO* info) { return aml_mode_to_resolution(nativeMode.c_str(), info); }
struct CSpecialProtocol {
  static std::string TranslatePath(const char* path) { return path; }
};
struct CSysfsPath {
  std::string path;
  bool Exists() const { return files.count(path); }
  template<typename T> std::optional<T> Get() const {
    if (!Exists()) return std::nullopt;
    if constexpr (std::is_same_v<T,int>) return std::stoi(files.at(path));
    else return files.at(path);
  }
};
namespace StringUtils {
std::string Mid(const std::string& s, size_t pos, size_t n) { return s.substr(pos,n); }
void Trim(std::string& s) {
  s.erase(0, s.find_first_not_of(" \t\r\n"));
  s.erase(s.find_last_not_of(" \t\r\n") + 1);
}
bool EndsWith(const std::string& s, const std::string& suffix) {
  return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}
bool StartsWith(const char* s, const char* prefix) { return std::string(s).find(prefix) == 0; }
bool EqualsNoCase(const std::string& s, const char* other) { return !strcasecmp(s.c_str(), other); }
template<typename... Args> std::string Format(const char*, Args&&...) { return {}; }
std::vector<std::string> Split(const std::string& s, const char* delimiter) {
  std::vector<std::string> lines;
  std::istringstream input(s);
  for (std::string line; std::getline(input, line, *delimiter); ) lines.push_back(line);
  return lines;
}
}
'''

CHECKS = r'''
static void runtime() {
  auto* w=CServiceBroker::GetWinSystem();
  auto& display=CDisplaySettings::GetInstance();
  auto& queued=CServiceBroker::queued;
  auto tick=[&] {
    w->m_headlessPollTime-=std::chrono::seconds(2);
    w->PollDisplayRecovery();
  };
  auto dispatch=[&] { assert(queued); std::exchange(queued,{})(); };
  const std::string tv="2160p60hz*\n1080p60hz\n720p60hz\n2160p24hz\n1080p24hz";
  const std::string avr="720p60hz*\n1080i60hz\n1080p60hz\n1080p24hz";
  files={{hdmi+"hpd_state","1"},{hdmi+"edid_parsing","ok"},{hdmi+"disp_cap",tv},
         {hdmi+"rawedid","00ffffffffffff00"+std::string(240,'0')},{hdmi+"disp_mode","VIC:97"}};
  fractional=true;
  w->UpdateResolutions();
  w->switches=0;
  w->actual=display.current=RES_CUSTOM;
  const auto count=display.ResolutionInfoSize();
  const auto saved=bootModes;
  auto& cap=files[hdmi+"disp_cap"];
  auto& hpd=files[hdmi+"hpd_state"];
  tick();tick();assert(!queued);
  hpd="0";tick();hpd="1";tick();tick();assert(!queued);
  cap=avr;tick();cap=tv;tick();tick();assert(!queued);
  cap=avr;files[hdmi+"edid_parsing"]="ng";tick();tick();assert(!queued);
  files[hdmi+"edid_parsing"]="ok";files[user+"disp_cap"]=tv;tick();tick();assert(!queued);
  files.erase(user+"disp_cap");
  player.playing=true;tick();tick();assert(!queued);
  player.playing=false;tick();tick();player.opening=true;dispatch();
  player.opening=false;tick();tick();w->pending=true;dispatch();w->pending=false;
  tick();tick();w->calibrating=true;dispatch();w->calibrating=false;
  tick();tick();++w->generation;dispatch();
  tick();hpd="0";dispatch();hpd="1";
  tick();tick();cap=tv;dispatch();assert(!w->switches);
  cap=avr;tick();tick();dispatch();
  const auto temporary=AML::HDMI::TemporaryGuiMode();
  assert(temporary==w->actual && display.GetResolutionInfo(temporary).strId=="1080p60hz");
  assert(AML::HDMI::PlaybackMode(RES_CUSTOM)==temporary);
  assert(AML::HDMI::PlaybackMode(RESOLUTION(RES_CUSTOM+4))==RESOLUTION(RES_CUSTOM+4));
  auto& whitelist=CServiceBroker::GetSettingsComponent()->whitelist;
  const auto film4k=RESOLUTION(RES_CUSTOM+7), filmHD=RESOLUTION(RES_CUSTOM+9);
  whitelist={display.GetStringFromRes(film4k), display.GetStringFromRes(filmHD)};
  auto chooseFilm=[] { return CResolutionUtils::ChooseBestResolution(24000.0f/1001,3840,2160,false); };
  assert(chooseFilm()==filmHD && whitelist.size()==2);
  nativeMode="1080p60hz";tick();tick();assert(!queued);
  cap=tv;tick();tick();dispatch();
  assert(AML::HDMI::TemporaryGuiMode()==RES_INVALID && w->actual==RES_CUSTOM);
  nativeMode="2160p60hz";tick();tick();assert(!queued && w->switches==2);
  assert(chooseFilm()==film4k && whitelist.size()==2);
  whitelist.clear();
  assert(display.current==RES_CUSTOM && display.ResolutionInfoSize()==count && bootModes==saved);
  // An HPD pulse with the same EDID needs a modeset only if the output was lost.
  hpd="0";tick();hpd="1";files[hdmi+"disp_mode"]="VIC:0";tick();tick();dispatch();
  files[hdmi+"disp_mode"]="VIC:97";tick();tick();assert(w->switches==3 && !queued);
  // A missed HPD pulse can also leave the preferred timing advertised but unset.
  cap=tv+"\n1080p50hz";nativeMode="null";files[hdmi+"disp_mode"]="VIC:0";
  tick();tick();dispatch();
  nativeMode="2160p60hz";files[hdmi+"disp_mode"]="VIC:97";
  tick();tick();assert(w->switches==4 && !queued);
  // Repeated HPD and reset delays must not replenish failed retries.
  cap=avr;w->succeed=false;
  for (int i=0;i<4;++i) {
    hpd="0";tick();hpd="1";w->ready=false;tick();w->ready=true;
    tick();tick();if(queued)dispatch();
  }
  assert(w->switches==6 && AML::HDMI::TemporaryGuiMode()==RES_INVALID);
  w->succeed=true;
  w->actual=display.current=RES_DESKTOP;
  files.clear();
}

static void headless() {
  auto* window=CServiceBroker::GetWinSystem();
  auto& display=CDisplaySettings::GetInstance();
  auto& queued=CServiceBroker::queued;
  auto tick=[&] {
    window->m_headlessPollTime-=std::chrono::seconds(2);
    window->PollDisplayRecovery();
  };
  auto dispatch=[&] { assert(queued); std::exchange(queued,{})(); };
  fractional=true;
  std::ofstream("resolution.ini") << "kernel_hdmimode=1080p24hz\nfrac_rate_policy=1\n";
  window->UpdateResolutions();
  const auto placeholder=display.GetResolutionInfo(RES_DESKTOP);
  assert(window->m_headlessDesktop && placeholder.strId.empty());
  assert(placeholder.Overscan.right==1920 && placeholder.Overscan.bottom==1080);
  files[hdmi+"disp_cap"]="720p60hz\n1080p60hz";
  tick();tick();assert(!queued);
  files[hdmi+"hpd_state"]="1";
  player.playing=true;tick();tick();assert(!queued);
  player.playing=false;tick();assert(!queued);
  files[hdmi+"disp_cap"]+="\n1080p24hz";
  tick();assert(!queued);
  window->PollDisplayRecovery();assert(!queued); // throttle
  tick();tick();player.opening=true;dispatch();
  assert(!window->switches && window->m_headlessDesktop);
  player.opening=false;tick();tick();files[hdmi+"hpd_state"]="0";dispatch();
  assert(!window->switches && bootModes.empty());
  files[hdmi+"hpd_state"]="1";tick();tick();window->pending=true;dispatch();
  assert(!window->switches && bootModes.empty());
  window->pending=false;window->succeed=false;tick();tick();dispatch();
  assert(window->switches==1 && window->m_headlessDesktop && !window->m_force_mode_switch);
  assert(bootModes.empty());
  window->succeed=true;tick();tick();dispatch();
  assert(window->switches==2 && !window->m_headlessDesktop && !window->m_force_mode_switch);
  assert(display.calibrations==2 && display.GetCurrentResolution()==RES_DESKTOP);
  assert(bootModes==std::vector<std::string>{"1080p24hz"});
  assert(std::abs(display.GetResolutionInfo(RES_DESKTOP).fRefreshRate-23.976f)<0.001f);
  tick();tick();assert(!queued);

  // With no matching boot mode, prefer progressive 1080p. A user-selected
  // mode can still override the desktop and must be persisted exactly once.
  files.clear();
  display.GetResolutionInfo(RES_DESKTOP)={};
  window->UpdateResolutions();
  files={{hdmi+"hpd_state","1"},{hdmi+"disp_cap","720p60hz\n1080i60hz\n1080p50hz"}};
  display.requested=RES_CUSTOM;
  tick();tick();dispatch();
  assert(display.GetResolutionInfo(RES_DESKTOP).strId=="1080p50hz");
  assert(display.current==RES_CUSTOM && bootModes.size()==2 && bootModes.back()=="720p60hz");
  files.clear();
  display.GetResolutionInfo(RES_DESKTOP)={};
  window->UpdateResolutions();
  display.requested=RES_WINDOW;
  files={{hdmi+"hpd_state","1"},{hdmi+"disp_cap","1080p60hz"}};
  tick();tick();dispatch();
  assert(display.current==RES_DESKTOP && bootModes.size()==3 && bootModes.back()=="1080p60hz");
  display.current=display.requested=RES_DESKTOP;
  files.clear();
}

static void probe() {
  const std::string vesa = "640x480p60hz\n800x600p60hz\n1024x768p60hz\n1280x1024p60hz*\n";
  const std::string wide = "2560x1080p50hz\n2560x1080p60hz\nsmpte24hz\n";
  std::vector<RESOLUTION_INFO> modes;
  auto count = [&](const std::string& id) {
    return std::count_if(modes.begin(), modes.end(), [&](const auto& m) {return m.strId == id;});
  };
  for (bool frac : {false,true}) {
    fractional = frac;
    const int n = frac ? 2 : 1;
    files = {{hdmi+"disp_cap", wide+vesa+"1152x864p75hz\n2048x1080p24hz\n3440x1440p60hz"}};
    for (const auto& extra : {std::string{}, vesa+"1280x1024p60hz\n1920x1200p60hz\n"}) {
      assert(aml_probe_resolutions(modes)); // vesa_cap absent, then empty
      assert(count("2560x1080p50hz")==1 && count("2560x1080p60hz")==n);
      assert(count("smpte24hz")==n && modes.size()==size_t(1+2*n));
      files[hdmi+"vesa_cap"] = extra;
    }
    assert(aml_probe_resolutions(modes) && modes.size()==size_t(1+2*n));
    files["/flash/vesa.enable"] = "";
    assert(aml_probe_resolutions(modes));
    assert(count("1280x1024p60hz")==n && count("640x480p60hz")==n);
    assert(count("1152x864p75hz")==1 && count("1920x1200p60hz")==n);
    files.erase("/flash/vesa.enable");
    files[hdmi+"custom_mode"] = "800x600p60hz";
    files[user+"disp_add"] = "1280x1024p60hz";
    assert(aml_probe_resolutions(modes) && count("800x600p60hz")==n && count("1280x1024p60hz")==n);
    files[user+"disp_cap"] = "1024x768p60hz";
    assert(aml_probe_resolutions(modes) && modes.size()==size_t(n) && count("1024x768p60hz")==n);
    stereo = true;
    files[hdmi+"disp_cap_3d"] = "1080p24hz FramePacking";
    assert(aml_probe_resolutions(modes) && modes.size()==size_t(2*n));
    assert((modes.back().dwFlags & D3DPRESENTFLAG_MODE3DFP) && modes.back().iBlanking==45);
    files[user+"disp_cap_3d"] = "720p50hz TopBottom";
    assert(aml_probe_resolutions(modes) && modes.size()==1 && (modes[0].dwFlags & D3DPRESENTFLAG_MODE3DTB));
    stereo = false;
    files = {{hdmi+"disp_cap","null edid\n1280x1024p60hz*"}};
    assert(aml_probe_resolutions(modes) && count("1280x1024p60hz")==n);
    files = {{hdmi+"disp_cap",""}, {hdmi+"vesa_cap","800x600p60hz"}};
    assert(aml_probe_resolutions(modes) && count("800x600p60hz")==n);
  }
}

static void whitelist() {
  fractional = true;
  auto& display = CDisplaySettings::GetInstance();
  auto* window = CServiceBroker::GetWinSystem();
  auto& saved = CServiceBroker::GetSettingsComponent()->whitelist;
  const std::string tv = "2160p60hz\n720p60hz\n1080p24hz\n2160p24hz\n";
  files = {{hdmi+"disp_cap",tv+"1280x1024p60hz*"}, {hdmi+"vesa_cap","1280x1024p60hz"},
           {"/flash/vesa.enable",""}};
  const std::string stale = "0128001024059.94006pstd";
  saved = {stale, std::string("0192001080023.97602pstd"), std::string("0384002160023.97602pstd")};
  auto choose = [&] {
    const auto res = CResolutionUtils::ChooseBestResolution(24000.0f/1001,1280,532,false);
    return display.GetResolutionInfo(res);
  };
  window->UpdateResolutions();
  assert(display.GetWhitelist().size()==3 && choose().iScreenHeight==1024);
  const auto oldSize = display.ResolutionInfoSize();
  files.erase("/flash/vesa.enable");
  window->UpdateResolutions();
  assert(display.ResolutionInfoSize()==oldSize-2);
  assert(display.GetWhitelist().size()==2 && saved.size()==3 && saved.front().asString()==stale);
  assert(display.GetResolutionInfo(display.GetResFromString(stale)).iScreenHeight==720);
  auto selected = choose();
  assert(selected.iScreenHeight==1080 && std::abs(selected.fRefreshRate-23.976f)<0.001f);

  files = {{hdmi+"disp_cap",tv}}; // New sink no longer reports VESA at all.
  window->UpdateResolutions();
  saved.resize(1, CVariant(stale));
  assert(!CResolutionUtils::HasWhitelist() && saved.size()==1);
  assert(choose().iScreenHeight==2160); // default whitelist
  files[user+"disp_add"] = "1280x1024p50hz";
  window->UpdateResolutions();
  assert(!CResolutionUtils::HasWhitelist());
  saved.emplace_back("0128001024050.00000pstd");
  saved.emplace_back("0128001024050.00000pfrp");
  window->UpdateResolutions();
  assert(display.GetWhitelist().size()==1 && CResolutionUtils::HasWhitelist());
  unsigned w=0,h=0;
  CResolutionUtils::GetMaxAllowedScreenResolution(w,h);
  assert(w==1280 && h==1024);
  files.clear();
  window->UpdateResolutions();
  assert(display.GetWhitelist().size()==1); // failed probe retains the previous modes
}

static void ordering() {
  fractional = false;
  auto& display = CDisplaySettings::GetInstance();
  auto* window = CServiceBroker::GetWinSystem();
  nativeMode = "1080p60hz";
  files = {{hdmi+"disp_cap","1280x1024p60hz*\n1080p24hz\n1080p60hz"}};
  window->UpdateResolutions();
  // The whitelist UI starts at RES_CUSTOM. Copying the native desktop must
  // leave the first surviving timing available there.
  assert(display.GetResolutionInfo(RES_DESKTOP).strId=="1080p60hz");
  assert(display.ResolutionInfoSize()==RES_CUSTOM+2);
  assert(display.GetResolutionInfo(RES_CUSTOM).strId=="1080p24hz");
  assert(display.GetResolutionInfo(RES_CUSTOM+1).strId=="1080p60hz");

  nativeMode = "2160p60hz";
  files[hdmi+"disp_cap"] += "\n2160p60hz";
  window->UpdateResolutions();
  assert(display.GetResolutionInfo(RES_DESKTOP).strId=="1080p60hz");
  assert(display.GetResolutionInfo(RES_CUSTOM+2).strId=="2160p60hz");

  nativeMode = "invalid";
  files = {{hdmi+"disp_cap","1280x1024p60hz*"}};
  window->UpdateResolutions();
  assert(display.ResolutionInfoSize()==RES_CUSTOM+1);
  assert(display.GetResolutionInfo(RES_DESKTOP).strId=="1280x1024p60hz");
  assert(display.GetResolutionInfo(RES_CUSTOM).strId=="1280x1024p60hz");

  nativeMode = "1080p60hz";
  files = {{user+"disp_cap","1024x768p60hz\n720p60hz"}};
  window->UpdateResolutions();
  assert(display.GetResolutionInfo(RES_DESKTOP).strId=="1024x768p60hz");
  assert(display.GetResolutionInfo(RES_CUSTOM).strId=="1024x768p60hz");
}

int main() {
  headless();
  runtime();
  for (bool native : {false, true}) {
    nativeGui = native;
    for (bool useFractional : {false, true}) {
      fractional = useFractional;
      for (const auto& [name, rate] : std::vector<std::pair<std::string, int>>{
               {"smpte25hz", 25}, {"smpte30hz", 30}, {"smpte50hz", 50}, {"smpte60hz", 60},
               {"smpte24hz", 24}, {"4k2ksmpte", 24}, {"SMPTE24HZ", 24},
               {"smpte50hz420", 50}, {"smpte60hz420", 60}, {"4096x2160p60hz", 60}}) {
        files[hdmi+"disp_cap"] = name + "*\n0p60hz\n";
        std::vector<RESOLUTION_INFO> modes;
        assert(aml_probe_resolutions(modes));
        bool hasFractional = fractional && (rate == 24 || rate == 30 || rate == 60);
        assert(modes.size() == (hasFractional ? 2u : 1u));
        for (const auto& mode : modes) {
          assert(mode.strId == name && mode.dwFlags == D3DPRESENTFLAG_PROGRESSIVE);
          assert(mode.iScreenWidth == 4096 && mode.iScreenHeight == 2160);
          assert(mode.iWidth == (native ? 4096 : 1920) && mode.iHeight == (native ? 2160 : 1080));
        }
        assert(modes.front().fRefreshRate == rate);
        if (hasFractional) assert(std::abs(modes.back().fRefreshRate - rate / 1.001f) < 0.001f);
      }
    }
  }
  RESOLUTION_INFO result;
  assert(!aml_mode_to_resolution("smpte120hz", &result));
  assert(!aml_mode_to_resolution("smpte25hz420", &result));
  assert(aml_mode_to_resolution("2160p60hz", &result) && result.iScreenWidth == 3840);
  probe();
  whitelist();
  ordering();
}
'''


def main():
    aml = (ROOT / "xbmc/utils/AMLUtils.cpp").read_text()
    resolution = (ROOT / "xbmc/windowing/Resolution.cpp").read_text()
    display = (ROOT / "xbmc/settings/DisplaySettings.cpp").read_text()
    window = (ROOT / "xbmc/windowing/amlogic/WinSystemAmlogic.cpp").read_text()
    hdr = (ROOT / "xbmc/windowing/amlogic/AMLHDRCapabilities.h").read_text()
    methods = [function(resolution, "RESOLUTION_INFO::RESOLUTION_INFO(int width"),
               function(resolution, "RESOLUTION_INFO::RESOLUTION_INFO(const RESOLUTION_INFO&"),
               function(aml, "bool aml_mode_to_resolution("),
               function(aml, "bool aml_is_vesa_resolution("),
               function(aml, "bool aml_probe_resolutions("),
               function(window, "bool SameMode("),
               function(window, "bool GetSavedHdmiMode(").replace('"/flash/resolution.ini"', '"resolution.ini"'),
               function(window, "bool GetHeadlessFallbackMode("),
               function(window, "bool IsPlaybackActive("),
               'namespace AML::HDR {' + function(hdr, 'inline bool ReadyEDID(') + '}',
               function(window, "std::string SinkModes("),
               function(window, "bool Advertises("),
               function(window, "RESOLUTION CommonGuiMode("),
               function(window, "RESOLUTION AML::HDMI::TemporaryGuiMode("),
               function(window, "void AML::HDMI::FilterPlaybackModes("),
               function(window, "RESOLUTION AML::HDMI::PlaybackMode("),
               function(window, "void CWinSystemAmlogic::CheckRuntimeDisplay("),
               function(window, "void CWinSystemAmlogic::SetHeadlessDesktop()"),
               function(window, "void CWinSystemAmlogic::PollDisplayRecovery()"),
               function(window, "void CWinSystemAmlogic::RecoverFromHeadless()"),
               function(window, "void CWinSystemAmlogic::UpdateResolutions()"),
               function(display, "void CDisplaySettings::AddResolutionInfo("),
               function(display, "void CDisplaySettings::ClearCustomResolutions()"),
               function(display, "static std::string ModeFlagsToString("),
               function(display, "std::vector<CVariant> CDisplaySettings::GetWhitelist()"),
               function(display, "float square_error("),
               function(display, "RESOLUTION CDisplaySettings::FindBestMatchingResolution("),
               function(display, "RESOLUTION CDisplaySettings::GetResolutionFromString("),
               function(resolution, "RESOLUTION CResolutionUtils::ChooseBestResolution("),
               function(resolution, "void CResolutionUtils::FindResolutionFromWhitelist("),
               function(resolution, "bool CResolutionUtils::HasWhitelist("),
               function(resolution, "void CResolutionUtils::GetMaxAllowedScreenResolution(")]
    with tempfile.TemporaryDirectory() as directory:
        exe = Path(directory) / "display-modes"
        subprocess.run(["c++", "-std=c++17", "-Wall", "-Werror", "-I", str(ROOT / "xbmc"),
                        "-x", "c++", "-", "-o", str(exe)], input="\n".join([FIXTURE, *methods, CHECKS]),
                       text=True, check=True)
        subprocess.run([str(exe)], cwd=directory, check=True)
    print("PASS: headless and runtime HDMI recovery, AML probe, VESA policy, overrides, display refresh and runtime whitelist selection")


if __name__ == "__main__":
    main()
