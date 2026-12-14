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
#include "windowing/GraphicContext.h"
#include "windowing/Resolution.h"
#include "platform/linux/powermanagement/LinuxPowerSyscall.h"
#include "platform/linux/ScreenshotSurfaceAML.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "guilib/DispResource.h"
#include "utils/AMLUtils.h"
#include "utils/AMLVideoMute.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackEndDiagnostics.h"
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

  // Only honour the user's "delay after refresh change" when the HDMI mode
  // is actually going to change. Otherwise this stalls things like DV-pipeline
  // transitions on live-TV channel zaps (1080i50/25 source, GUI already at
  // 1080p50) where no real mode switch happens and the TV needs no resync.
  int delay = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt("videoscreen.delayrefreshchange");
  if (delay > 0 && aml_display_mode_changing(res))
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
  const bool modeChanging =
      aml_display_mode_changing(res) || (m_force_mode_switch && aml_has_frac_rate_policy());
  if (modeChanging)
    aml_dv_engage_deferred_disc(true);

  const bool resolutionSet =
      aml_set_native_resolution(res, m_framebuffer_name, m_stereo_mode, m_force_mode_switch);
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
  if (modeChanging || !aml_native_gui_size_changing())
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

void CWinSystemAmlogic::UpdateResolutions()
{
  RefreshHDRCapabilities();
  CWinSystemBase::UpdateResolutions();

  RESOLUTION_INFO resDesktop, curDisplay;
  std::vector<RESOLUTION_INFO> resolutions;

  if (!aml_probe_resolutions(resolutions) || resolutions.empty())
  {
    CLog::Log(LOGWARNING, "{}: ProbeResolutions failed.",__FUNCTION__);
    return;
  }

  /* ProbeResolutions includes already all resolutions.
   * Only get desktop resolution so we can replace xbmc's desktop res
   */
  if (aml_get_native_resolution(&curDisplay))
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

    if(resDesktop.iWidth == resolutions[i].iWidth &&
       resDesktop.iHeight == resolutions[i].iHeight &&
       resDesktop.iScreenWidth == resolutions[i].iScreenWidth &&
       resDesktop.iScreenHeight == resolutions[i].iScreenHeight &&
       (resDesktop.dwFlags & D3DPRESENTFLAG_MODEMASK) == (resolutions[i].dwFlags & D3DPRESENTFLAG_MODEMASK) &&
       fabs(resDesktop.fRefreshRate - resolutions[i].fRefreshRate) < FLT_EPSILON)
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
