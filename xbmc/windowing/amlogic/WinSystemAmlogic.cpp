/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WinSystemAmlogic.h"
#include "AMLNativeTransaction.h"
#include "AMLHDRCapabilities.h"

#include <string.h>
#include <float.h>

#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/RetroPlayer/process/amlogic/RPProcessInfoAmlogic.h"
#include "cores/RetroPlayer/rendering/VideoRenderers/RPRendererOpenGLES.h"
#include "cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/VideoRenderers/LinuxRendererGLES.h"
#include "cores/VideoPlayer/VideoRenderers/HwDecRender/RendererAML.h"
#include "filesystem/SpecialProtocol.h"
#include "windowing/GraphicContext.h"
#include "windowing/Resolution.h"
#include "platform/linux/powermanagement/LinuxPowerSyscall.h"
#include "platform/linux/ScreenshotSurfaceAML.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "guilib/DispResource.h"
#include "messaging/ApplicationMessenger.h"
#include "utils/AMLUtils.h"
#include "utils/AMLVideoMute.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackEndDiagnostics.h"
#include "utils/StringUtils.h"
#include "utils/Variant.h"
#include "utils/log.h"
#include "threads/SingleLock.h"
#include "DolbyVisionAML.h"

#include "platform/linux/SysfsPath.h"

#include <linux/fb.h>

#include <algorithm>
#include <cmath>
#include <fstream>

#include "system_egl.h"

namespace
{
// videoscreen.displayreadysource
constexpr int DISPLAY_READY_EPSON = 1;
constexpr int DISPLAY_READY_EXTERNAL = 2;
} // namespace

using namespace KODI;

CWinSystemAmlogic::CWinSystemAmlogic()
:  m_nativeWindow(NULL)
,  m_libinput(new CLibInputHandler)
,  m_force_mode_switch(false)
{
  const char *env_framebuffer = getenv("FRAMEBUFFER");

  // default to framebuffer 0
  m_framebuffer_name = "fb0";
  if (env_framebuffer)
  {
    std::string framebuffer(env_framebuffer);
    std::string::size_type start = framebuffer.find("fb");
    m_framebuffer_name = framebuffer.substr(start);
  }

  m_nativeDisplay = EGL_NO_DISPLAY;

  m_stereo_mode = RENDER_STEREO_MODE_OFF;
  m_delayDispReset = false;

  m_libinput->Start();
}

bool CWinSystemAmlogic::InitWindowSystem()
{
  return InitWindowSystem({});
}

bool CWinSystemAmlogic::InitWindowSystem(CAMLSession::DisplayRequest display)
{
  RefreshHDRCapabilities();

  // Setup DV UI Elements etc.
  m_dolbyVisionAML = std::make_unique<CDolbyVisionAML>();
  if (!m_dolbyVisionAML->Setup(display))
    return false;

  const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

  if (settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_NOISEREDUCTION))
  {
     CLog::Log(LOGDEBUG, "CWinSystemAmlogic::InitWindowSystem -- disabling noise reduction");
     CSysfsPath("/sys/module/di/parameters/nr2_en", 0);
  }

  m_nativeDisplay = EGL_DEFAULT_DISPLAY;

  CDVDVideoCodecAmlogic::Register();
  CLinuxRendererGLES::Register();
  RETRO::CRPProcessInfoAmlogic::Register();
  RETRO::CRPProcessInfoAmlogic::RegisterRendererFactory(new RETRO::CRendererFactoryOpenGLES);
  CRendererAML::Register();
  CScreenshotSurfaceAML::Register();

  if (aml_get_cpufamily_id() <= AML_GXL)
    aml_set_framebuffer_resolution(1920, 1080, m_framebuffer_name);

  auto setting = settings->GetSetting(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK);
  if (setting)
  {
    setting->SetVisible(false);
    settings->SetBool(CSettings::SETTING_VIDEOPLAYER_USEDISPLAYASCLOCK, false);
  }

  // kill a running animation
  CLog::Log(LOGDEBUG,"CWinSystemAmlogic: Sending SIGUSR1 to 'splash-image'");
  std::system("killall -s SIGUSR1 splash-image &> /dev/null");

  // Close the OpenVFD splash and switch the display into time mode.
  CSysfsPath("/tmp/openvfd_service", 0);

  return CWinSystemBase::InitWindowSystem();
}

bool CWinSystemAmlogic::RetireNativeTransactions()
{
  const bool settings = !m_dolbyVisionAML || m_dolbyVisionAML->Retire();
  const bool background = aml_dv_retire_background_work();
  return settings && background;
}

void CWinSystemAmlogic::SetDelayDispReset(bool active)
{
  m_delayDispReset = active;
  // A new mode change restarts the wait: the display resyncs once more.
  m_displayReadyProbe.reset();
  aml_display_ready_arm(false);
  if (active)
  {
    const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    const int source = settings->GetInt("videoscreen.displayreadysource");
    const std::string host = settings->GetString("videoscreen.displayreadyhost");
    if (source == DISPLAY_READY_EPSON && !host.empty())
      m_displayReadyProbe = std::make_unique<CAMLDisplayReadyProbe>(host);
    else if (source == DISPLAY_READY_EXTERNAL)
      aml_display_ready_arm(true);
  }
  if (active)
  {
    // The player may have blacked the output already at its configure.
    auto early = aml_refresh_preblack_take();
    if (!m_delayMuteOwner)
    {
      const bool kept = early != nullptr;
      m_delayMuteOwner = kept ? std::move(early) : aml_video_mute_controller().Acquire();
      CLog::Log(LOGINFO, "CWinSystemAmlogic: refresh change delay - video output black{}",
                kept ? " (kept from the player's configure)" : "");
    }
    else if (early)
      aml_video_mute_controller().Release(early);
    aml_publish_refresh_delay(true);
  }
  else if (m_delayMuteOwner)
  {
    aml_video_mute_controller().Release(std::exchange(m_delayMuteOwner, {}));
    CLog::Log(LOGINFO, "CWinSystemAmlogic: refresh change delay - video output released");
    aml_publish_refresh_delay(false);
  }
}

bool CWinSystemAmlogic::DelayDispResetDone() const
{
  if (m_dispResetTimer.IsTimePast())
    return true;
  if (m_displayReadyProbe && m_displayReadyProbe->IsReady())
    return true;
  return aml_display_ready_signalled();
}

bool CWinSystemAmlogic::DestroyWindowSystem()
{
  if (!RetireNativeTransactions())
    return false;
  SetDelayDispReset(false);
  m_dolbyVisionAML.reset();
  return true;
}

bool CWinSystemAmlogic::CreateNativeWindow(const std::string& name,
                                        bool fullScreen,
                                        RESOLUTION_INFO& res,
                                        CAMLSession::DisplayRequest display)
{
  if (!display)
    return false;
  CAMLNativeTransaction native(display);
  if (!native.TryBegin())
    return false;

  const bool placeholder = IsHeadlessPlaceholder(res);
  // Only honour the user's "delay after refresh change" when the HDMI mode
  // is actually going to change. Otherwise this stalls things like DV-pipeline
  // transitions on live-TV channel zaps (1080i50/25 source, GUI already at
  // 1080p50) where no real mode switch happens and the TV needs no resync.
  int delay = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt("videoscreen.delayrefreshchange");
  if (!placeholder && delay > 0 && aml_display_mode_changing(res))
  {
    SetDelayDispReset(true);
    m_dispResetTimer.Set(std::chrono::milliseconds(static_cast<unsigned int>(delay * 100)));
  }

  PLAYBACK_DIAGNOSTICS::endDisplay.Record(PLAYBACK_DIAGNOSTICS::NowUs(), "native-reset-delay", [&] {
    const auto deadline = std::chrono::duration_cast<std::chrono::microseconds>(
        m_dispResetTimer.GetStartTime() + m_dispResetTimer.GetInitialTimeoutValue() -
        PLAYBACK_DIAGNOSTICS::origin).count();
    return fmt::format("display={} configured_ms={} active={} deadline_us={} target=[{}] forced={}",
        display.serial, delay * 100, m_delayDispReset, m_delayDispReset ? deadline : 0,
        res.strId, m_force_mode_switch);
  });

  // Hold HDR10+ VSIF during mode switch to prevent TVs from receiving it
  // before they have finished processing the resolution/HDR change.
  aml_hdr10plus_vsif_hold(true);

  {
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
    {
      (*i)->OnLostDisplay();
    }
  }

  // A disc session's first DV engage waits for this mode set (aml_dv_open), so
  // the sink locks once, into DV at the title's mode. Without a real mode set
  // it stays pending for CRenderManager::UpdateResolution, which applies it
  // after its trigger reset so the update aml_dv_on() requests is kept.
  const bool modeChanging = !placeholder &&
      (aml_display_mode_changing(res) || (m_force_mode_switch && aml_has_frac_rate_policy()));
  if (modeChanging)
    aml_dv_engage_deferred_disc(true);

  // The HDMI writer can interpret an empty ID as a custom mode. Only
  // configure the framebuffer needed for the temporary EGL surface.
  const bool resolutionSet =
      placeholder ? aml_set_framebuffer_resolution(res, m_framebuffer_name)
                  : aml_set_native_resolution(res, m_framebuffer_name, m_stereo_mode,
                                              m_force_mode_switch);
  m_force_mode_switch = false;
  if (!resolutionSet)
  {
    SetDelayDispReset(false);
    aml_hdr10plus_vsif_hold(false);
    return false;
  }

  m_nWidth = res.iWidth;
  m_nHeight = res.iHeight;
  m_fRefreshRate = res.fRefreshRate;
  if (!m_nativeWindow)
    m_nativeWindow = new fbdev_window;
  m_nativeWindow->width = res.iWidth;
  m_nativeWindow->height = res.iHeight;

  if (!m_delayDispReset)
  {
    std::unique_lock<CCriticalSection> lock(m_resourceSection);
    // tell any shared resources
    for (std::vector<IDispResource *>::iterator i = m_resources.begin(); i != m_resources.end(); ++i)
    {
      (*i)->OnResetDisplay();
    }
    aml_hdr10plus_vsif_hold(false);
  }

  // Make sure DV Display activates if enabled - TODO: Why needed?
  // Not for a native GUI size change at the same mode: its display/mode
  // rewrite becomes a real mode set (HDMI handshake) whenever the hdmitx attr
  // was respelled since the last one (write_resolution_ini at playback start).
  if (!placeholder && (modeChanging || !aml_native_gui_size_changing()))
    aml_dv_display_trigger();

  m_bWindowCreated = true;
  return true;
}

bool CWinSystemAmlogic::DestroyWindow()
{
  if (m_nativeWindow != NULL)
  {
    delete(m_nativeWindow);
    m_nativeWindow = NULL;
  }

  m_bWindowCreated = false;
  return true;
}

namespace
{
bool SameMode(const RESOLUTION_INFO& a, const RESOLUTION_INFO& b)
{
  return a.iWidth == b.iWidth && a.iHeight == b.iHeight && a.iScreenWidth == b.iScreenWidth &&
         a.iScreenHeight == b.iScreenHeight &&
         (a.dwFlags & D3DPRESENTFLAG_MODEMASK) == (b.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
         fabs(a.fRefreshRate - b.fRefreshRate) < FLT_EPSILON;
}

// The HDMI mode Kodi last saved for the kernel to set at boot.
bool GetSavedHdmiMode(RESOLUTION_INFO* res)
{
  std::ifstream ini("/flash/resolution.ini");
  std::string line, mode;
  bool fractional = false;
  while (std::getline(ini, line))
  {
    StringUtils::Trim(line);
    if (line.rfind("kernel_hdmimode=", 0) == 0)
      mode = line.substr(16);
    else if (line.rfind("frac_rate_policy=", 0) == 0)
      fractional = line.substr(17) == "1";
  }
  if (mode.empty() || !aml_mode_to_resolution(mode.c_str(), res))
    return false;
  // Same rule as aml_probe_resolutions: only integer 24/30/60 modes have a
  // fractional twin.
  if (fractional && aml_has_frac_rate_policy() &&
      (res->fRefreshRate == 24 || res->fRefreshRate == 30 || res->fRefreshRate == 60))
    res->fRefreshRate /= 1.001f;
  return true;
}

// A progressive 1080p mode nearest to 60 Hz, for a sink without the saved mode.
bool GetHeadlessFallbackMode(const std::vector<RESOLUTION_INFO>& modes, RESOLUTION_INFO* res)
{
  const RESOLUTION_INFO* best = nullptr;
  for (const auto& r : modes)
  {
    if (r.iScreenWidth != 1920 || r.iScreenHeight != 1080 ||
        (r.dwFlags & D3DPRESENTFLAG_MODEMASK) != 0)
      continue;
    if (!best || fabs(r.fRefreshRate - 60.0f) < fabs(best->fRefreshRate - 60.0f))
      best = &r;
  }
  if (best)
    *res = *best;
  return best != nullptr;
}

// Audio counts too: the forced mode switch reopens the HDMI audio sink, which
// drops about 3 s of sound.
bool IsPlaybackActive()
{
  const auto player = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
  return player && (player->IsPlaying() || player->IsPlayingOpenedVideo() ||
                    player->HasPendingVideoOpen() || player->HasCurrentOpen());
}

// Only the driver's timings are evidence of sink support. The enumeration
// used by the whitelist also contains disp_add, custom and 3D modes.
std::string SinkModes()
{
  auto modes = CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/disp_cap"}.Get<std::string>().value_or("");
  modes.erase(std::remove(modes.begin(), modes.end(), '*'), modes.end());
  return modes.empty() ? modes : "\n" + modes + "\n";
}

bool Advertises(const std::string& modes, const std::string& id)
{
  // Both fractional policies use the same HDMI timing ID. A 420-only VIC
  // still advertises this timing; colour selection belongs to hdmitx.
  const auto timing = StringUtils::EndsWith(id, "hz420") ? id.substr(0, id.size() - 3) : id;
  return !timing.empty() && (modes.find("\n" + timing + "\n") != std::string::npos ||
                             modes.find("\n" + timing + "420\n") != std::string::npos);
}

RESOLUTION CommonGuiMode(const std::string& modes)
{
  auto& display = CDisplaySettings::GetInstance();
  for (const char* id : {"1080p60hz", "1080p50hz", "720p60hz", "720p50hz"})
  {
    if (!Advertises(modes, id))
      continue;
    for (size_t i = RES_CUSTOM; i < display.ResolutionInfoSize(); ++i)
    {
      const auto& info = display.GetResolutionInfo(i);
      if (info.strId == id && (info.fRefreshRate == 60.0f || info.fRefreshRate == 50.0f))
        return static_cast<RESOLUTION>(i);
    }
  }
  return RES_INVALID;
}
} // namespace

RESOLUTION AML::HDMI::TemporaryGuiMode()
{
  const auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
  return window ? window->m_recovery.fallback.load() : RES_INVALID;
}

void AML::HDMI::FilterPlaybackModes(std::vector<CVariant>& choices)
{
  if (TemporaryGuiMode() == RES_INVALID)
    return;

  // Filter the local copy before ranking so a supported refresh match at
  // another resolution can still win. Never edit the user's whitelist.
  const auto modes = SinkModes();
  auto& display = CDisplaySettings::GetInstance();
  choices.erase(std::remove_if(choices.begin(), choices.end(), [&](const CVariant& choice) {
                  const auto index = display.GetResFromString(choice.asString());
                  return !Advertises(modes, display.GetResolutionInfo(index).strId);
                }),
                choices.end());
}

RESOLUTION AML::HDMI::PlaybackMode(RESOLUTION selected)
{
  const auto temporary = TemporaryGuiMode();
  if (temporary == RES_INVALID)
    return selected;

  // Advanced settings can bypass whitelist selection entirely.
  const auto modes = SinkModes();
  auto& display = CDisplaySettings::GetInstance();
  if (Advertises(modes, display.GetResolutionInfo(selected).strId))
    return selected;
  return temporary;
}

void CWinSystemAmlogic::UpdateResolutions()
{
  RefreshHDRCapabilities();
  CWinSystemBase::UpdateResolutions();

  RESOLUTION_INFO resDesktop, curDisplay;
  std::vector<RESOLUTION_INFO> resolutions;

  if (!aml_probe_resolutions(resolutions) || resolutions.empty())
  {
    CLog::Log(LOGWARNING, "{}: ProbeResolutions failed.",__FUNCTION__);
    SetHeadlessDesktop();
    return;
  }

  // A full enumeration replaces the indices used by any temporary mode.
  m_recovery.fallback = RES_INVALID;
  m_recovery.knownModes = SinkModes();
  m_recovery.candidate.clear();
  m_recovery.attempted.clear();
  m_recovery.verify = false;

  bool haveDesktop = false;
  // After a start without a sink, the display mode was never set for this
  // sink (it reads "null" or a stale mode). Use the mode the kernel would set
  // at boot when the sink offers it, else a progressive 1080p mode.
  if (m_headlessDesktop)
  {
    if (GetSavedHdmiMode(&curDisplay))
      haveDesktop = std::any_of(resolutions.begin(), resolutions.end(),
                                [&](const RESOLUTION_INFO& r) { return SameMode(r, curDisplay); });
    if (!haveDesktop)
      haveDesktop = GetHeadlessFallbackMode(resolutions, &curDisplay);
  }
  if (!haveDesktop)
    haveDesktop = aml_get_native_resolution(&curDisplay);
  if (haveDesktop)
  {
    resDesktop = curDisplay;

    // The GUI is rendered at <=1080p and hardware-scaled, so a 2160p50/60
    // desktop buys no GUI sharpness - it only drives the HDMI link to its
    // bandwidth ceiling (594MHz TMDS at 4:2:2/12-bit), which marginal
    // sink/AVR repeater chains fail to lock onto (continuous re-sync in the
    // menus). Default the desktop to the 1080p mode at the same refresh rate
    // instead. This only changes the out-of-the-box default (RES_DESKTOP); an
    // explicitly-selected 2160p50/60 screenmode still wins, the mode stays in
    // the list for manual selection, and whitelist refresh-switching can still
    // drive 2160p50/60 for matching video.
    if (resDesktop.iScreenHeight >= 2160 && resDesktop.fRefreshRate > 40.0f)
    {
      const RESOLUTION_INFO *cand = nullptr;
      for (const auto &r : resolutions)
      {
        if (r.iScreenWidth != 1920 || r.iScreenHeight != 1080)
          continue;
        if ((r.dwFlags & D3DPRESENTFLAG_MODEMASK) != (resDesktop.dwFlags & D3DPRESENTFLAG_MODEMASK))
          continue;
        // pick the closest refresh so 59.94 maps to 59.94, not 60.000
        if (!cand || fabs(r.fRefreshRate - resDesktop.fRefreshRate) < fabs(cand->fRefreshRate - resDesktop.fRefreshRate))
          cand = &r;
      }
      if (cand && fabs(cand->fRefreshRate - resDesktop.fRefreshRate) < 1.0f)
      {
        CLog::Log(LOGINFO, "{}: defaulting desktop to {:d}x{:d}@{:f} instead of native 2160p@{:f} to stay within the HDMI link budget (2160p50/60 stays selectable)",
          __FUNCTION__, cand->iScreenWidth, cand->iScreenHeight, cand->fRefreshRate, resDesktop.fRefreshRate);
        resDesktop = *cand;
      }
    }
  }

  // The whitelist starts at RES_CUSTOM. Keep the complete probe there, even
  // when the native desktop is not the first mode or is no longer available.
  auto& display = CDisplaySettings::GetInstance();
  display.ClearCustomResolutions();
  RESOLUTION desktopIndex = RES_CUSTOM;

  for (size_t i = 0; i < resolutions.size(); i++)
  {
    CServiceBroker::GetWinSystem()->GetGfxContext().ResetOverscan(resolutions[i]);
    display.AddResolutionInfo(resolutions[i]);

    CLog::Log(LOGINFO, "Found resolution {:d} x {:d} with {:d} x {:d}{} @ {:f} Hz",
      resolutions[i].iWidth,
      resolutions[i].iHeight,
      resolutions[i].iScreenWidth,
      resolutions[i].iScreenHeight,
      resolutions[i].dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "",
      resolutions[i].fRefreshRate);

    if (SameMode(resDesktop, resolutions[i]))
    {
      desktopIndex = static_cast<RESOLUTION>(RES_CUSTOM + i);
    }
  }

  const auto& desktop = display.GetResolutionInfo(desktopIndex);
  CLog::Log(LOGINFO, "Found ({:d}x{:d}{}@{:f}) at {:d}, setting to RES_DESKTOP at {:d}",
            desktop.iWidth, desktop.iHeight,
            desktop.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "",
            desktop.fRefreshRate, static_cast<int>(desktopIndex), static_cast<int>(RES_DESKTOP));
  display.GetResolutionInfo(RES_DESKTOP) = desktop;
}

bool CWinSystemAmlogic::IsHeadlessPlaceholder(const RESOLUTION_INFO& res) const
{
  return m_headlessDesktop && res.strId.empty();
}

void CWinSystemAmlogic::SetHeadlessDesktop()
{
  // A sink lost while running keeps the desktop and modes of its last probe.
  auto& desktop = CDisplaySettings::GetInstance().GetResolutionInfo(RES_DESKTOP);
  if (!m_headlessDesktop && !desktop.strId.empty())
    return;

  // Kodi started with no sink (e.g. the display or AVR was off). The default
  // RES_DESKTOP has no overscan, so every GUI font failed to load at a zero
  // scale and the GUI stayed black after the sink appeared. Lay the GUI out
  // at 1080p60 until the sink reports its modes. The empty mode ID keeps the
  // HDMI mode and resolution.ini as they were before.
  RESOLUTION_INFO res;
  if (!aml_mode_to_resolution("1080p60hz", &res))
    return;
  res.strId.clear();
  CServiceBroker::GetWinSystem()->GetGfxContext().ResetOverscan(res);
  desktop = res;
  if (!m_headlessDesktop.exchange(true))
    CLog::Log(LOGWARNING, "{}: no display modes; using a {}x{} GUI placeholder until the display reports its modes",
              __FUNCTION__, res.iWidth, res.iHeight);
}

void CWinSystemAmlogic::PollDisplayRecovery()
{
  if (m_headlessRecoveryQueued || m_recovery.queued)
    return;
  const auto now = std::chrono::steady_clock::now();
  if (now - m_headlessPollTime < std::chrono::seconds(1))
    return;
  m_headlessPollTime = now;

  if (!m_headlessDesktop)
  {
    CheckRuntimeDisplay(false);
    return;
  }

  // Leave any playing or opening media alone; polling resumes after it stops.
  if (IsPlaybackActive() ||
      CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/hpd_state"}.Get<int>().value_or(0) != 1)
  {
    m_headlessModes.clear();
    return;
  }
  // The sink's EDID can arrive after its hot-plug, and some AVRs first report
  // a short list. Wait until two polls in a row see the same modes.
  std::vector<RESOLUTION_INFO> modes;
  std::vector<std::string> ids;
  if (aml_probe_resolutions(modes))
    for (const auto& mode : modes)
      ids.push_back(mode.strId + "@" + std::to_string(mode.fRefreshRate));
  const bool stable = !ids.empty() && ids == m_headlessModes;
  m_headlessModes = std::move(ids);
  if (!stable)
    return;
  m_headlessModes.clear();

  m_headlessRecoveryQueued = true;
  CServiceBroker::GetAppMessenger()->PostCallback([] {
    if (auto* winSystem = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem()))
      winSystem->RecoverFromHeadless();
  });
}

void CWinSystemAmlogic::CheckRuntimeDisplay(bool apply)
{
  auto& state = m_recovery;
  auto& gfx = GetGfxContext();
  auto& display = CDisplaySettings::GetInstance();
  const auto preferred = display.GetCurrentResolution();
  const auto current = gfx.GetVideoResolution();
  if (preferred != state.preferred)
  {
    state.preferred = preferred;
    state.fallback = RES_INVALID;
    state.candidate.clear();
    state.attempted.clear();
    state.verify = false;
  }

  // Never compete with a player, pending modeset, calibration or the mode
  // retained by "adjust refresh rate on start". Repeat all checks at dispatch.
  if (m_headlessDesktop || IsPlaybackActive() || gfx.IsFullScreenVideo() || gfx.IsCalibrating() ||
      IsDisplayChangePending() || !IsDisplayReadyForVideo() || preferred < RES_DESKTOP ||
      !gfx.IsValidResolution(preferred) || current < RES_DESKTOP ||
      (current != preferred && current != state.fallback))
  {
    state.candidate.clear();
    return;
  }
  const auto hpd = CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/hpd_state"}.Get<int>();
  if (hpd != 1)
  {
    if (hpd == 0)
      state.verify = true;
    state.candidate.clear();
    return;
  }

  // A short HPD pulse can fall between polls. Look for an actual capability
  // change even when both sampled link levels were high.
  const auto modes = SinkModes();
  if (!state.verify && state.fallback == RES_INVALID && modes == state.knownModes)
  {
    state.candidate.clear();
    return;
  }
  const auto& gui = display.GetResolutionInfo(preferred);
  const bool restore = Advertises(modes, gui.strId);
  if (modes.empty() || (!restore && !Advertises(state.knownModes, gui.strId)) ||
      CSysfsPath{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap")}.Exists() ||
      CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/edid_parsing"}.Get<std::string>() != "ok")
  {
    state.candidate.clear();
    return;
  }
  const auto edid = CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/rawedid"}.Get<std::string>();
  if (!edid || !AML::HDR::ReadyEDID(*edid))
  {
    state.candidate.clear();
    return;
  }
  const auto snapshot = *edid + modes;
  if (snapshot != state.candidate)
  {
    state.candidate = snapshot;
    state.generation = GetDisplayGeneration();
    return;
  }
  if (state.generation != GetDisplayGeneration())
  {
    state.generation = GetDisplayGeneration();
    return;
  }

  const auto target = restore ? preferred : CommonGuiMode(modes);
  if (target == RES_INVALID)
    return;
  const auto& info = display.GetResolutionInfo(target);
  if (current == target)
  {
    // Framebuffer success alone doesn't confirm the HDMI timing.
    RESOLUTION_INFO native;
    if (aml_get_native_resolution(&native) &&
        native.iScreenWidth == info.iScreenWidth && native.iScreenHeight == info.iScreenHeight &&
        (native.dwFlags & D3DPRESENTFLAG_MODEMASK) == (info.dwFlags & D3DPRESENTFLAG_MODEMASK) &&
        std::abs(native.fRefreshRate - info.fRefreshRate) < 0.01f &&
        CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/disp_mode"}.Get<std::string>() != "VIC:0")
    {
      state.verify = false;
      state.attempted.clear();
      if (restore)
      {
        state.fallback = RES_INVALID;
        state.knownModes = modes;
      }
      return;
    }
  }
  // A modeset may itself cause HPD loss or a delayed display reset. Those
  // interrupt debounce, but must not replenish the retry budget.
  if (state.attempted != snapshot)
  {
    state.attempted = snapshot;
    state.attempts = 0;
  }
  if (state.attempts >= 2 ||
      CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/hpd_state"}.Get<int>() != 1)
    return;
  if (!apply)
  {
    state.queued = true;
    CServiceBroker::GetAppMessenger()->PostCallback([] {
      auto* window = dynamic_cast<CWinSystemAmlogic*>(CServiceBroker::GetWinSystem());
      if (window && window->m_recovery.queued)
      {
        window->m_recovery.queued = false;
        window->CheckRuntimeDisplay(true);
      }
    });
    return;
  }

  ++state.attempts;
  CLog::Log(LOGINFO, "{}: {} GUI mode {} at {} Hz (attempt {})", __FUNCTION__,
            restore ? "restoring" : "temporary", info.strId, info.fRefreshRate, state.attempts);
  // Publish before the synchronous settings-window resize notification.
  const RESOLUTION previous = state.fallback;
  if (!restore)
    state.fallback = target;
  m_force_mode_switch = true;
  const bool switched = gfx.SetVideoResolution(target, true, false);
  m_force_mode_switch = false;
  if (switched)
  {
    state.verify = true;
    if (restore)
      state.fallback = RES_INVALID;
  }
  else
  {
    state.fallback = previous;
    CLog::Log(LOGWARNING, "{}: failed to switch GUI to {}", __FUNCTION__, info.strId);
  }
}

void CWinSystemAmlogic::RecoverFromHeadless()
{
  m_headlessRecoveryQueued = false;
  if (!m_headlessDesktop)
    return;
  // Wait for another display change to finish; the next poll retries.
  if (IsPlaybackActive() || IsDisplayChangePending() ||
      CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/hpd_state"}.Get<int>().value_or(0) != 1)
    return;

  UpdateResolutions();
  auto& display = CDisplaySettings::GetInstance();
  if (display.GetResolutionInfo(RES_DESKTOP).strId.empty())
    return;
  // The probe reset every mode's overscan; restore the user's calibration.
  display.ApplyCalibrations();
  m_headlessDesktop = false;

  auto& gfx = GetGfxContext();
  RESOLUTION res = display.GetDisplayResolution();
  // A saved WINDOW preference is valid to the graphics context but has
  // no physical mode on Amlogic.
  if (res < RES_DESKTOP || !gfx.IsValidResolution(res) || display.GetResolutionInfo(res).strId.empty())
    res = RES_DESKTOP;
  const auto& info = display.GetResolutionInfo(res);
  CLog::Log(LOGINFO, "{}: display connected after a start without one; switching to {} ({})",
            __FUNCTION__, info.strMode, info.strId);
  // The HDMI mode file can already name this mode without the sink having
  // been set up for it; always write it.
  m_force_mode_switch = true;
  const bool switched = gfx.SetVideoResolution(res, true);
  m_force_mode_switch = false;
  if (!switched)
  {
    m_headlessDesktop = true;
    CLog::Log(LOGWARNING, "{}: switching to {} failed; retrying", __FUNCTION__, info.strId);
    return;
  }
  // Replacing RES_DESKTOP in place leaves its index unchanged. In that case
  // SetCurrentResolution would skip persisting the recovered boot mode.
  if (display.GetCurrentResolution() == res)
    write_resolution_ini(display.GetResolutionInfo(res));
  else
    display.SetCurrentResolution(res, false);
}

void CWinSystemAmlogic::RefreshHDRCapabilities()
{
  std::lock_guard<std::mutex> refreshLock(m_hdrRefreshMutex);
  std::string edid;
  int peakNits = 0;
  const auto caps = AML::HDR::ReadStable([](const char* name) -> std::optional<std::string> {
    std::ifstream file(std::string("/sys/class/amhdmitx/amhdmitx0/") + name);
    if (!file.is_open())
      return std::nullopt;
    std::string value;
    std::getline(file, value, '\0');
    if (file.bad() || !file.eof() || AML::HDR::Trim(value).empty())
      return std::nullopt;
    return value;
  }, &edid, &peakNits);
  if (!caps.has_value())
  {
    // Discard the automatic peak during an unavailable/mixed sink snapshot.
    AML::DisplayPeak::Publish(0);
    // Disconnection, EDID-not-ready and failed reads are not a valid loss.
    m_hdrLossCandidate.reset();
    m_hdrRefreshPending.store(true);
    return;
  }
  // Peak belongs to this accepted sink snapshot, independently of format-loss debounce.
  AML::DisplayPeak::Publish(peakNits);
  const auto previous = GetDisplayHDRCapabilities();
  const auto mask = AML::HDR::Mask(*caps);
  if ((AML::HDR::Mask(previous) & ~mask) != 0 || (!m_hdrCapsValid && mask == 0))
  {
    // Resume can expose ready EDID before RX flags are rebuilt. Confirm loss
    // across at least one probe interval; immediate queries cannot confirm it.
    const auto now = std::chrono::steady_clock::now();
    if (!m_hdrLossCandidate.has_value() || AML::HDR::Mask(*m_hdrLossCandidate) != mask ||
        m_hdrLossEDID != edid)
    {
      m_hdrLossCandidate = *caps;
      m_hdrLossEDID = edid;
      m_hdrLossSince = now;
    }
    if (now - m_hdrLossSince < std::chrono::seconds(1))
    {
      m_hdrRefreshPending.store(true);
      return;
    }
  }
  m_hdrLossCandidate.reset();
  {
    std::lock_guard<std::mutex> capsLock(m_hdrCapsMutex);
    m_hdr_caps = *caps;
  }
  m_hdrCapsValid = true;
  m_hdrRefreshPending.store(false);
}

bool CWinSystemAmlogic::IsHDRDisplay()
{
  RefreshHDRCapabilities();
  const auto caps = GetDisplayHDRCapabilities();
  return caps.SupportsHDR10() || caps.SupportsHDR10Plus() || caps.SupportsHLG();
}

CHDRCapabilities CWinSystemAmlogic::GetDisplayHDRCapabilities() const
{
  std::lock_guard<std::mutex> capsLock(m_hdrCapsMutex);
  return m_hdr_caps;
}

float CWinSystemAmlogic::GetDisplayLatency()
{
  return 0.0f; 
}

float CWinSystemAmlogic::GetGuiSdrPeakLuminance() const
{
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const int guiSdrPeak = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISDRPEAKLUMINANCE);

  return ((0.7f * guiSdrPeak + 30.0f) / 100.0f);
}

std::pair<float, float> CWinSystemAmlogic::GetGuiColourAdjustment() const
{
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const int sdrSat = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISDRSATURATION);
  const int hlgPeak = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_HLG);
  const int hlgSat = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_HLG);
  const int dvPeak = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUIPEAKLUMINANCE_DV);
  const int dvSat = settings->GetInt(CSettings::SETTING_VIDEOSCREEN_GUISATURATION_DV);
  if (sdrSat == 100 && hlgPeak == 100 && hlgSat == 100 && dvPeak == 100 && dvSat == 100)
    return {1.0f, 1.0f};

  int peak = 100;
  int saturation = sdrSat;
  // Applied DV output policy takes precedence over the source's HDR type.
  switch (aml_gui_dv_output_mode())
  {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      peak = dvPeak;
      saturation = dvSat;
      break;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
    case DOLBY_VISION_OUTPUT_MODE_SDR8:
      break;
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
    {
      const auto player = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
      if (player && player->IsPlayingVideo() &&
          GetGfxContext().GetHDRType() == StreamHdrType::HDR_TYPE_HLG &&
          GetDisplayHDRCapabilities().SupportsHLG())
      {
        peak = hlgPeak;
        saturation = hlgSat;
      }
      break;
    }
    default:
      return {1.0f, 1.0f};
  }

  // Relative linear-light white, encoded for the existing SDR graphics path.
  // Preserve the old GUI peak/composite/Core2 policy; these are not nits.
  return {std::pow(static_cast<float>(std::clamp(peak, 0, 100)) / 100.0f, 1.0f / 2.2f),
          static_cast<float>(std::clamp(saturation, 0, 200)) / 100.0f};
}

bool CWinSystemAmlogic::Hide()
{
  return false;
}

bool CWinSystemAmlogic::Show(bool show)
{
  CSysfsPath("/sys/class/graphics/" + m_framebuffer_name + "/blank", (show ? 0 : 1));
  return true;
}

void CWinSystemAmlogic::Register(IDispResource *resource)
{
  std::unique_lock<CCriticalSection> lock(m_resourceSection);
  m_resources.push_back(resource);
}

void CWinSystemAmlogic::Unregister(IDispResource *resource)
{
  std::unique_lock<CCriticalSection> lock(m_resourceSection);
  std::vector<IDispResource*>::iterator i = find(m_resources.begin(), m_resources.end(), resource);
  if (i != m_resources.end())
    m_resources.erase(i);
}
