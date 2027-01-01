/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <stdexcept>
#include <utility>
#include <regex>
#include <chrono>
#include <vector>
#include <numeric>
#include <cmath>
#include <algorithm>
#include <linux/version.h>
#include <atomic>
#include <mutex>
#include <thread>

#include "AMLUtils.h"
#include "AMLVideoMute.h"
#include "utils/DetectorAdmission.h"
#include "utils/ActiveAreaDetector.h"
#include <map>
#include "URL.h"
#include "utils/URIUtils.h"
#include "PM4KStartup.h"
#include "ActiveAreaCache.h"
#include "DVBackendState.h"
#include "utils/PlaybackDiagnostics.h"
#include "utils/PlaybackEndDiagnostics.h"
#include "AMLActiveAreaVDIN.h"
#include "AMLNativeWorker.h"

#include "application/Application.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPlayer.h"
#include "cores/DataCacheCore.h"
#include "utils/log.h"
#include "utils/JobManager.h"
#include "utils/StringUtils.h"
#include "windowing/GraphicContext.h"
#include "utils/RegExp.h"
#include "filesystem/SpecialProtocol.h"
#include "rendering/RenderSystem.h"
#include "settings/DisplaySettings.h"
#include "messaging/ApplicationMessenger.h"
#include "windowing/WinSystem.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "ServiceBroker.h"

#include "settings/AdvancedSettings.h"
#include "HDR10PlusConvert.h"

#include "platform/linux/SysfsPath.h"
#include "threads/Thread.h"
#include "threads/PerformanceCores.h"
#include "filesystem/File.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}

#include "linux/fb.h"
#include <sys/ioctl.h>
#include <amcodec/codec.h>

static bool vs10_conversion = false;
// Only true after aml_dv_set_vs10_mode() flips from VS10 HDR10 mapping to
// Bypass mid-playback; aml_kodi_reset_cd_cs() then restores IPT at close.
// Default must be false or the IPT restore fires spuriously on the first
// HDR10 close of the session (see aml_kodi_reset_cd_cs).
static bool vs10_conversion_reset_hdr10 = false;
static std::atomic<bool> s_pm4kActive{false};

static std::shared_ptr<CSettings> settings()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings();
}

// Cached DV mode — updated by aml_dv_on/aml_dv_off, avoids per-frame sysfs reads.
static unsigned int s_dvModeCached = DOLBY_VISION_OUTPUT_MODE_BYPASS;
// Read-only GUI view of the same applied policy, without render-time sysfs I/O.
static std::atomic<unsigned int> s_guiDvOutputMode{DOLBY_VISION_OUTPUT_MODE_BYPASS};

// Tracks whether DV playback is active (between aml_dv_open/aml_dv_close).
// Used by CreateNewWindow to avoid restoring IPT during playback-start mode switches.
static bool s_dvPlaybackActive = false;
// A Blu-ray disc session holds DV_MODE_ON_DEMAND's DV output across the
// decoder closes of its segment swaps (aml_dv_set_disc_hold). Guarded by the
// DV-core lock, like s_dvPlaybackActive.
static bool s_dvDiscHold = false;
// The current playback's source is SDR (set in aml_dv_open): pure SDR always
// stays on the original library (dovi.ko), there is no option for it.
// Guarded by the DV-core lock.
static bool s_dvSourceSdr = false;
// The first DV engage of a disc session or blacked-out native-DV startup, deferred to the
// mode set that follows (aml_dv_engage_deferred_disc). Guarded by the DV-core
// lock.
static bool s_dvDiscDeferred = false;
static std::shared_ptr<const void> s_dvPlaybackSession; // atomic publication; no native reads
static unsigned int s_dvDiscDeferredMode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
// Set while that engage runs inside the mode set: the HDMI output is
// re-evaluated by the mode set itself, at the new mode.
static bool s_dvEngagingAtModeSet = false;
// When that deferral was made (steady clock, ms; 0 = none), for the last-resort
// engage from CRenderManager::FrameMove. Read without the DV-core lock.
static std::atomic<int64_t> s_dvDiscDeferredSinceMs{0};

// Published with the decoder identity. Programming DV is only one part of the
// transition: the renderer completes it after the resulting display work. A
// consumed/failed engage must not look like successful completion to blackout.
struct AMLDVOutputTransition
{
  AMLDVOutputTransition(std::shared_ptr<const void> owner, unsigned int mode)
    : session(std::move(owner)), requestedMode(mode)
  {
  }
  const std::shared_ptr<const void> session;
  const unsigned int requestedMode;
  std::atomic<bool> programmed{false};
};
static std::shared_ptr<AMLDVOutputTransition> s_dvOutputTransition;

static int64_t aml_steady_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Last canonical /sys/class/display/mode value we wrote.
//
// aml_set_display_resolution does a "null then target" sequence (line ~2884
// writes "null" deliberately to force the kernel display driver to drop the
// current mode, then immediately writes the new target). Other code paths
// (aml_dv_off line ~1281, aml_dv_display_trigger ~1385) round-trip the
// current value through sysfs to nudge the driver — Get-then-Set the same
// string. If those round-trips happen to read during the brief intermediate
// "null" window of aml_set_display_resolution, they write "null" BACK,
// re-asserting the modeless state that aml_set_display_resolution was about
// to recover from. The display engine then sits modeless: vsync stalls,
// decoder backpressures, video frozen / audio continuing — the "vlix bug"
// (BACK→replay on same-resolution DV content). See test1 trace at 21:02:59:
// mode goes null at .162 (Kodi intermediate), recovers to 2160p24hz at .285,
// then null again at .536 — this second null is the round-trip site catching
// the brief window between .162 and .285 in a different thread.
//
// To make "stuck at null" structurally impossible: track the last-known-good
// mode that was actually written, and have a single helper that round-trips
// through sysfs but recovers via s_lastDisplayMode if the read came back as
// "null". The intermediate-null write inside aml_set_display_resolution
// itself is preserved (it's the legitimate kernel-drop step), but the value
// of s_lastDisplayMode is updated only when we write a real target — so the
// helper always has a non-null value to fall back to once the system has
// ever set a real mode.
static std::mutex s_lastDisplayModeMutex;
static std::string s_lastDisplayMode;

// Serializes ALL mutations of the DV-core sysfs state across the threads that
// touch it: the VideoPlayer codec thread (aml_dv_open/aml_dv_close), the
// announcement thread (aml_dv_start via Player.OnStop / OnWake) and the
// windowing/render thread (aml_dv_display_trigger after a resolution switch).
// Without this, a back-to-back DV->DV switch can interleave one path's
// aml_dv_off() Bypass cycle into another path's aml_dv_on() register sequence,
// leaving the core enabled with inconsistent matrices (gray/green corrupted
// output). Recursive because aml_dv_start()/aml_dv_open() legitimately nest
// aml_dv_off()/aml_dv_on(). Lock ordering is always s_dvStartMutex ->
// s_dvCoreMutex (only aml_dv_start takes both, in that order), never the
// reverse, so the two cannot deadlock.
//
// Lock-ordering rule for everything inside a CDVCoreGuard scope: NEVER call
// GUI/windowmanager APIs while holding the DV-core lock. The render thread
// takes the gfx context lock first (SetVideoResolution -> CreateNewWindow ->
// aml_dv_display_trigger -> DV-core lock); a holder of the DV-core lock that
// then needs the gfx lock (GetWindow/GetProperty) closes an ABBA cycle and
// freezes the whole UI (vlix Back->replay picture freeze, 2026-06-12).
static std::recursive_timed_mutex s_dvCoreMutex;
// Tag of the current outermost holder, for the blocked-acquire diagnostic.
// Diagnostic-only (relaxed): a racing read may see a just-released holder.
static std::atomic<const char*> s_dvCoreHolder{nullptr};

// RAII guard for s_dvCoreMutex with convoy diagnostics. A DV off/on cycle
// advances kernel-side per-vsync, so a queue of serialized DV ops can hold the
// core lock for whole frames — long enough to stall the render thread's
// SetFullScreen path behind a codec-thread close/reopen (FEL black-screen
// class). Log when acquiring had to wait on another thread (>50ms) and when a
// critical section held the lock long (>100ms, outermost acquisition only —
// nested recursive re-entries are free and would double-count).
class CDVCoreGuard
{
public:
  explicit CDVCoreGuard(const char* tag) : m_tag(tag)
  {
    const auto t0 = std::chrono::steady_clock::now();
    // Poll instead of a bare lock(): the convoy/held warnings below only fire
    // after acquire/release, which a deadlock never reaches — a lock-order
    // inversion used to freeze silently. A blocked acquire now identifies
    // itself and the holder in the log every 5s while it waits.
    while (!s_dvCoreMutex.try_lock_for(std::chrono::seconds(5)))
    {
      const auto waitS = std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::steady_clock::now() - t0).count();
      const char* holder = s_dvCoreHolder.load(std::memory_order_relaxed);
      CLog::Log(LOGERROR,
                "AMLUtils::{} - blocked {}s waiting for DV-core lock held by {} - "
                "possible lock-order deadlock",
                m_tag, waitS, holder ? holder : "<unknown>");
    }
    const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    if (waitMs > 50)
      CLog::Log(LOGWARNING, "AMLUtils::{} - waited {}ms for DV-core lock (convoy)",
                m_tag, waitMs);
    m_prevHolder = s_dvCoreHolder.exchange(m_tag, std::memory_order_relaxed);
    m_outermost = (s_lockDepth++ == 0);
    if (m_outermost)
      m_acquired = std::chrono::steady_clock::now();
  }
  ~CDVCoreGuard()
  {
    --s_lockDepth;
    if (m_outermost)
    {
      const auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - m_acquired).count();
      if (heldMs > 100)
        CLog::Log(LOGWARNING, "AMLUtils::{} - held DV-core lock for {}ms", m_tag, heldMs);
    }
    s_dvCoreHolder.store(m_prevHolder, std::memory_order_relaxed);
    s_dvCoreMutex.unlock();
  }
  CDVCoreGuard(const CDVCoreGuard&) = delete;
  CDVCoreGuard& operator=(const CDVCoreGuard&) = delete;
private:
  static thread_local int s_lockDepth;
  const char* m_tag;
  const char* m_prevHolder{nullptr};
  bool m_outermost{false};
  std::chrono::steady_clock::time_point m_acquired{};
};
thread_local int CDVCoreGuard::s_lockDepth = 0;

// Forward-declared: defined below near aml_dv_display_trigger, called from
// aml_dv_off (above) too. Round-trips display/mode through sysfs but recovers
// to last-known-good if the read returned "null".
static void aml_display_mode_round_trip(const char* fn);
static void aml_dv_trigger_update_resolution(StreamHdrType hdrType);

// Diagnostic: dump full DV/HDMI kernel state and our cached state to debug log.
// Forward-declared so it's callable from set_vs10_mode (defined before the
// helper's body, which sits next to aml_dv_off where all statics are in scope).
// Externally visible (declared in AMLUtils.h) so CVideoSyncAML can trigger a
// snapshot when it detects a stall on FBIO_WAITFORVSYNC_64.
void aml_dv_dump_state(const char* tag);

static void aml_dv_reset_osd_max()
{
  int max(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE_ON_LUMINANCE));
  aml_dv_set_osd_max(max);
}

static void aml_dv_toggle_frame(unsigned int mode, CSysfsPath* bypassStatus = nullptr)
{
  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  if (dolby_vision_flags.Exists())
  {
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_TOGGLE_FRAME);
    CLog::Log(LOGINFO, "AMLUtils::{} - Toggle Frame - start - for mode [{}]", __FUNCTION__, aml_dv_output_mode_to_string(mode));
    const auto start = std::chrono::steady_clock::now();
    bool reportedEarlyClear = false;
    while (true)
    {
      const bool pending =
          (dolby_vision_flags.Get<unsigned int>().value() & FLAG_TOGGLE_FRAME) != 0;
      // The decoder and a vsync already processing the previous mode can
      // both clear the shared toggle. Keep processing enabled until
      // the kernel reports BYPASS_PROCESS (0) after its exit packet handling.
      // dv_video_on only tracks core1 and can already be zero here.
      const auto status = bypassStatus ? bypassStatus->Get<unsigned int>() : std::nullopt;
      const bool disabled = bypassStatus && !aml_is_dv_enable();
      const bool retired = !bypassStatus || (status ? *status == 0 : disabled);
      if (retired && (!pending || disabled))
      {
        // The kernel can finish and disable itself between the mode and
        // toggle writes. No further vsync will consume that late request.
        if (pending)
        {
          // Retirement also clears FLAG_MUTE. Preserve the kernel's new flags.
          const auto flags = dolby_vision_flags.Get<unsigned int>().value();
          if (flags & FLAG_TOGGLE_FRAME)
            dolby_vision_flags.Set(flags & ~FLAG_TOGGLE_FRAME);
        }
        CLog::Log(LOGINFO, "AMLUtils::{} - Toggle Frame - done - for mode [{}]", __FUNCTION__, aml_dv_output_mode_to_string(mode));
        break;
      }
      if (!retired && !pending && !reportedEarlyClear)
      {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - toggle cleared before bypass completed", __FUNCTION__);
        reportedEarlyClear = true;
      }
      if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(3))
      {
        CLog::Log(LOGINFO, "AMLUtils::{} - Toggle Frame - wait time elapsed - for mode [{}]", __FUNCTION__, aml_dv_output_mode_to_string(mode));
        // A missing vsync must not leave the request pending for the next open.
        const auto flags = dolby_vision_flags.Get<unsigned int>().value();
        if (flags & FLAG_TOGGLE_FRAME)
          dolby_vision_flags.Set(flags & ~FLAG_TOGGLE_FRAME);
        CLog::Log(LOGWARNING, "AMLUtils::{} - toggle timeout, flags={:#x}, status={}",
                  __FUNCTION__, flags, status ? std::to_string(*status) : "unavailable");
        break;
      }
      usleep(10000); // wait 10ms
      // An in-flight metadata pass can also publish the previous mode
      // over the forced bypass request. Only retry a displaced request.
      if (bypassStatus && aml_dv_dolby_vision_mode() != mode)
      {
        CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_mode", mode);
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_TOGGLE_FRAME);
      }
    }
  }
}

static void aml_dv_wait_dv_std_vsif_packet()
{
  // Wait for DV Std vsif packet being sent on HDMI.
  CSysfsPath hdmi_pkt{"/sys/kernel/debug/amhdmitx/hdmi_pkt"};
  if (hdmi_pkt.Exists())
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - DV VSIF Packet - start", __FUNCTION__);
    std::chrono::time_point<std::chrono::system_clock> now(std::chrono::system_clock::now());
    while(true) { 
      std::string valstr = hdmi_pkt.Get<std::string>().value();
      if (valstr.find("DV STD hdmitx_parsing_vsifpkt") != std::string::npos) {
        CLog::Log(LOGINFO, "AMLUtils::{} - DV VSIF Packet - done", __FUNCTION__);
        break;
      }
      if ((std::chrono::system_clock::now() - now) >= std::chrono::milliseconds(3000)) {
        CLog::Log(LOGINFO, "AMLUtils::{} - DV VSIF Packet - wait time elapsed", __FUNCTION__);
        break;
      } 
      usleep(10000); // wait 10ms
    }
  }
}

void aml_reset_audio_from_vs10_change()
{
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(1);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
}

void aml_set_audio_ddr_urgent(bool enable)
{
  // The audio DMA (FRDDR) shares the system DMC "DEVICE" port (bit 7). Under heavy
  // 4K/Dolby Vision decode the super-urgent display reads can saturate DDR at peak
  // frames and starve the small audio FIFO for a few hundred microseconds, producing
  // a rare split-second HDMI audio dropout. Lift the DEVICE port to super-urgent so
  // audio's tiny requests are served in the top tier alongside the display — audio is
  // ~3 MB/s and cannot starve the display, which pulls hundreds of MB/s.
  CSysfsPath urgent{"/sys/class/aml_ddr/urgent"};
  if (!urgent.Exists())
    return;

  // format: "<port_bitmask_hex> <level>"; bit 7 = DEVICE port. 4 = super-urgent;
  // 0 clears bits[18:16] back to the firmware default (honour the request's own
  // urgency) — i.e. the original un-prioritised state. NOT 1, which would force
  // non-urgent and never return the register to its native 0.
  urgent.Set(std::string(enable ? "80 4" : "80 0"));
}

void aml_dv_set_vs10_mode(unsigned int mode, StreamHdrType hdrType, bool hardwareDecoder)
{
  aml_dv_dump_state("vs10_change/pre");
  enum DV_TYPE dv_type(static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)));
  if (dv_type == DV_TYPE_VS10_ONLY) return;

  // VS10 conversion is a hardware video-layer (VD1) feature: the DV core maps the
  // YUV that the amcodec decoder places on VD1. Software-decoded streams (codecs
  // the AML decoder declines, e.g. small MPEG-4/XVID) are composited by GLES
  // straight into the GUI/EGL plane and never reach VD1. Engaging the DV core
  // (IPT/HDR10/SDR10 tunnel) for them makes the sink de-tunnel plain SDR pixels as
  // Dolby Vision -> magenta/yellow chroma corruption. Refuse the conversion modes
  // for SW decode; Bypass (turn DV off) stays allowed so the toggle can still undo.
  if (mode != DOLBY_VISION_OUTPUT_MODE_BYPASS &&
      !hardwareDecoder)
  {
    CLog::Log(LOGINFO, "AMLUtils::{} - refusing VS10 mode [{}] for software-decoded video (no hardware video layer)",
              __FUNCTION__, aml_dv_output_mode_to_string(mode));
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Info,
                                          g_localizeStrings.Get(60344),
                                          g_localizeStrings.Get(60345));
    return;
  }

  CSysfsPath dolby_vision_mode{"/sys/module/amdolby_vision/parameters/dolby_vision_mode"};
  unsigned int existing_mode = dolby_vision_mode.Get<unsigned int>().value();
  if ((existing_mode != mode) && (mode == DOLBY_VISION_OUTPUT_MODE_BYPASS) && (hdrType == StreamHdrType::HDR_TYPE_HDR10))
    vs10_conversion_reset_hdr10 = true;
  else
    vs10_conversion_reset_hdr10 = false;

  if (mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
  {
    if ((existing_mode == mode) || ((mode == DOLBY_VISION_OUTPUT_MODE_IPT) && (hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)))
      vs10_conversion = false;
    else
      vs10_conversion = true;

    if ((existing_mode != DOLBY_VISION_OUTPUT_MODE_HDR10) &&
        (mode == DOLBY_VISION_OUTPUT_MODE_SDR10) && (hdrType == StreamHdrType::HDR_TYPE_HDR10))
      aml_dv_on(DOLBY_VISION_OUTPUT_MODE_HDR10, /*force_hdmi=*/false, /*colour_mode=*/mode);

    aml_dv_on(mode);
  }
  else
  {
    if (aml_is_dv_enable())
      aml_dv_off(/*skip_hdmi_update=*/false, /*restore_vs10_colour=*/true);
    vs10_conversion = false;
    // The IPT action publishes a DV renderer target. Returning to the source
    // must publish its HDR type as well, after native DV teardown completes.
    aml_dv_trigger_update_resolution(hdrType);
  }

  aml_reset_audio_from_vs10_change();
  aml_dv_dump_state("vs10_change/post");
}

void aml_dv_wait_video_off(int timeout)
{
  // Wait for dv_video_on to unset.
  CSysfsPath dv_video_on{"/sys/class/amdolby_vision/dv_video_on"};
  if (dv_video_on.Exists())
  {      
    CLog::Log(LOGINFO, "AMLUtils::{} - DV Video Off - start", __FUNCTION__);
    std::chrono::time_point<std::chrono::system_clock> now(std::chrono::system_clock::now());
    while(true) { 
      if (dv_video_on.Get<int>().value() == 0) {
        CLog::Log(LOGINFO, "AMLUtils::{} - DV Video Off - done", __FUNCTION__);
        break;
      }
      if ((std::chrono::system_clock::now() - now) >= std::chrono::seconds(timeout)) {
        CLog::Log(LOGINFO, "AMLUtils::{} - DV Video Off - wait time elapsed", __FUNCTION__);
        break;
      } 
      usleep(10000); // wait 10ms
    }
  }
}

int aml_blackout_policy(int new_blackout)
{
  CSysfsPath blackout_policy{"/sys/class/video/blackout_policy"};
  if (blackout_policy.Exists())
  {
    int existing_blackout = blackout_policy.Get<int>().value();
    blackout_policy.Set(new_blackout);
    // INFO on purpose: blackout_policy=1 is what blanks the video plane on a
    // decoder close — the timestamp of this write vs the black-screen onset is
    // a primary diagnostic for the FEL black-with-audio reports.
    CLog::Log(LOGINFO, "AMLUtils::{} - blackout_policy {} -> {}",
              __FUNCTION__, existing_blackout, new_blackout);
    return existing_blackout;
  }
  return 0;
}

static unsigned int aml_vs10_by_hdrtype(StreamHdrType hdrType, unsigned int bitDepth)
{
  unsigned int vs10_mode = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  switch (hdrType) {
    case StreamHdrType::HDR_TYPE_NONE:
      if (bitDepth == 10)
        vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR10);
      else
        vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR8);
      break;
    case StreamHdrType::HDR_TYPE_HDR10:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
      break;
    case StreamHdrType::HDR_TYPE_HDR10PLUS:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS);
      break;
    case StreamHdrType::HDR_TYPE_HLG:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDRHLG);
      break;
    case StreamHdrType::HDR_TYPE_DOLBYVISION:
      vs10_mode = aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
      break;
  }

  if ((vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS) &&
       ((hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION) ||
        ((hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) && (vs10_mode == DOLBY_VISION_OUTPUT_MODE_SDR10)) ||
        ((hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) && (vs10_mode == DOLBY_VISION_OUTPUT_MODE_HDR10))))
    vs10_conversion = true;
  else
    vs10_conversion = false;

  return vs10_mode;
}

static void aml_dv_trigger_update_resolution(StreamHdrType hdrType)
{
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  appPlayer->TriggerUpdateResolutionHdr(hdrType);
}

int aml_get_cpufamily_id()
{
  static int aml_cpufamily_id = -1;
  if (aml_cpufamily_id == -1)
  {
    std::ifstream cpuinfo("/proc/cpuinfo");
    std::regex re(".*: (.*)$");

    for (std::string line; std::getline(cpuinfo, line);)
    {
      if (line.find("Serial") != std::string::npos)
      {
        std::smatch match;

        if (std::regex_match(line, match, re) && match.size() == 2)
        {
          std::ssub_match value = match[1];
          std::string cpu_family = value.str().substr(0, 2);
          aml_cpufamily_id = std::stoi(cpu_family, nullptr, 16);
          break;
        }
      }
    }
  }
  return aml_cpufamily_id;
}

bool aml_display_is_widescreen()
{
  bool is_widescreen = true;
  CSysfsPath edid{"/sys/class/amhdmitx/amhdmitx0/edid"};

  if (edid.Exists())
  {
    // Match on the "size(mm):" suffix only: our 4.9 kernel misspells the label
    // as "Physcial size(mm):" (hdmi_tx_edid.c, hdmitx_edid_dump), so searching
    // for the correct spelling never hits and the helper silently reports every
    // display as widescreen. The suffix matches either spelling, so this keeps
    // working if the kernel is ever corrected.
    auto valstr = edid.Get<std::string>();
    size_t pos = valstr ? valstr->find("size(mm):") : std::string::npos;
    if (pos != std::string::npos)
    {
      int width_mm = 0, height_mm = 0;
      if (sscanf(valstr->c_str() + pos, "size(mm): %d x %d", &width_mm, &height_mm) == 2 &&
          width_mm > 0 && height_mm > 0)
      {
          float ratio = static_cast<float>(width_mm) / height_mm;
          // 16:9 range (with some tolerance)
          is_widescreen = (ratio > 1.65f) ? 1 : 0;
          CLog::Log(LOGDEBUG, "AMLUtils: display {} wide screen ({}x{}mm)",
            is_widescreen ? "is" : "is not", width_mm, height_mm);
      }
    }
  }

  return is_widescreen;
}

bool aml_display_support_hdr_pq()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
  {
    std::string valstr = hdr_cap.Get<std::string>().value();
    support = (valstr.find("SMPTE ST 2084: 1") != std::string::npos);
  }
  return support;
}

bool aml_display_support_hdr_hlg()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
  {
    std::string valstr = hdr_cap.Get<std::string>().value();
    support = (valstr.find("Hybrid Log-Gamma: 1") != std::string::npos);
  }
  return support;
}

bool aml_display_support_hdr10plus()
{
  bool support = false;
  CSysfsPath hdr_cap{"/sys/class/amhdmitx/amhdmitx0/hdr_cap"};
  if (hdr_cap.Exists())
  {
    std::string valstr = hdr_cap.Get<std::string>().value();
    support = (valstr.find("HDR10Plus Supported: 1") != std::string::npos);
  }
  return support;
}

bool aml_display_support_dv_ll()
{
  int support_ll = 0;
  CRegExp regexp;
  regexp.RegComp("LL_YCbCr_422_12BIT");
  std::string valstr;
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (dv_cap.Exists())
  {
    valstr = dv_cap.Get<std::string>().value();
    support_ll = (regexp.RegFind(valstr) >= 0) ? 1 : 0;
  }

  return support_ll;
}

bool aml_display_support_dv_std()
{
  int support_std = 0;
  CRegExp regexp;
  regexp.RegComp("DV_RGB_444_8BIT");
  std::string valstr;
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (dv_cap.Exists())
  {
    valstr = dv_cap.Get<std::string>().value();
    support_std = (regexp.RegFind(valstr) >= 0) ? 1 : 0;
  }
  return support_std;
}

bool aml_display_support_dv()
{
  int support_dv = 0;
  CRegExp regexp;
  regexp.RegComp("The Rx don't support DolbyVision");
  std::string valstr;
  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  if (dv_cap.Exists())
  {
    valstr = dv_cap.Get<std::string>().value();
    support_dv = (regexp.RegFind(valstr) >= 0) ? 0 : 1;
  }
  return support_dv;
}

bool aml_display_support_12bit(int force_cs)
{
  // CS-aware EDID gate for the 12-bit Deep Color toggle.  force_cs uses the
  // same indexing as SETTING_COREELEC_AMLOGIC_FORCE_CS: 0=Auto, 1=rgb,
  // 2=420, 3=422, 4=444.  When the user has an explicit chroma we verify
  // 12-bit is listed for *that* chroma — otherwise injecting "<cs>,12bit"
  // would produce a broken signal on TVs that only support 12-bit on a
  // different chroma.  When on Auto we inject "422,12bit" ourselves, so
  // require 422,12bit support; per HDMI spec a TV that supports 4:2:2 at
  // all always lists 422,12bit (kernel's dc_cap show: hdmi_tx_main.c:3502).
  CSysfsPath dc_cap{"/sys/class/amhdmitx/amhdmitx0/dc_cap"};
  if (!dc_cap.Exists())
    return false;
  std::string valstr = dc_cap.Get<std::string>().value();
  switch (force_cs)
  {
    case 1: return valstr.find("rgb,12bit") != std::string::npos;
    case 2: return valstr.find("420,12bit") != std::string::npos;
    case 3: return valstr.find("422,12bit") != std::string::npos;
    case 4: return valstr.find("444,12bit") != std::string::npos;
    default: return valstr.find("422,12bit") != std::string::npos;
  }
}

bool aml_display_support_3d()
{
  static int support_3d = -1;

  if (support_3d == -1)
  {
    CSysfsPath amhdmitx0_support_3d{"/sys/class/amhdmitx/amhdmitx0/support_3d"};
    if (amhdmitx0_support_3d.Exists())
      support_3d = amhdmitx0_support_3d.Get<int>().value();
    else
      support_3d = 0;

    CLog::Log(LOGDEBUG, "AMLUtils: display support 3D: {}", bool(!!support_3d));
  }

  return (support_3d == 1);
}

static bool aml_support_vcodec_profile(const char *regex)
{
  int profile = 0;
  CRegExp regexp;
  regexp.RegComp(regex);
  std::string valstr;
  CSysfsPath vcodec_profile{"/sys/class/amstream/vcodec_profile"};
  if (vcodec_profile.Exists())
  {
    valstr = vcodec_profile.Get<std::string>().value();
    profile = (regexp.RegFind(valstr) >= 0) ? 1 : 0;
  }

  return profile;
}

bool aml_support_hevc()
{
  static int has_hevc = -1;

  if (has_hevc == -1)
      has_hevc = aml_support_vcodec_profile("\\bhevc\\b:");

  return (has_hevc == 1);
}

bool aml_support_hevc_4k2k()
{
  static int has_hevc_4k2k = -1;

  if (has_hevc_4k2k == -1)
    has_hevc_4k2k = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*(4k|8k)");

  return (has_hevc_4k2k == 1);
}

bool aml_support_hevc_8k4k()
{
  static int has_hevc_8k4k = -1;

  if (has_hevc_8k4k == -1)
    has_hevc_8k4k = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*8k");

  return (has_hevc_8k4k == 1);
}

bool aml_support_hevc_10bit()
{
  static int has_hevc_10bit = -1;

  if (has_hevc_10bit == -1)
    has_hevc_10bit = aml_support_vcodec_profile("\\bhevc\\b:(?!\\;).*10bit");

  return (has_hevc_10bit == 1);
}

AML_SUPPORT_H264_4K2K aml_support_h264_4k2k()
{
  static AML_SUPPORT_H264_4K2K has_h264_4k2k = AML_SUPPORT_H264_4K2K_UNINIT;

  if (has_h264_4k2k == AML_SUPPORT_H264_4K2K_UNINIT)
  {
    has_h264_4k2k = AML_NO_H264_4K2K;

    if (aml_support_vcodec_profile("\\bh264\\b:4k"))
      has_h264_4k2k = AML_HAS_H264_4K2K_SAME_PROFILE;
    else if (aml_support_vcodec_profile("\\bh264_4k2k\\b:"))
      has_h264_4k2k = AML_HAS_H264_4K2K;
  }
  return has_h264_4k2k;
}

bool aml_support_vp9()
{
  static int has_vp9 = -1;

  if (has_vp9 == -1)
    has_vp9 = aml_support_vcodec_profile("\\bvp9\\b:(?!\\;).*compressed");

  return (has_vp9 == 1);
}

bool aml_support_av1()
{
  static int has_av1 = -1;

  if (has_av1 == -1)
    has_av1 = aml_support_vcodec_profile("\\bav1\\b:(?!\\;).*compressed");

  return (has_av1 == 1);
}

// Initialized during admitted Setup and refreshed by the bounded decoder sampler.
// Settings conditions, help and GUI labels only read these CPU caches.
static std::atomic<bool> s_dvNewBackendAvailable{false};
static std::atomic<int> s_dvNewBackendAvailability{-1}; // -1: unsupported/unknown
static std::atomic<bool> s_dvStaticRpu{false};
// HDR10 scene peak the kernel last received, from the decoder-side sampler.
static std::atomic<int> s_dvMeasPeak{0};
// Per-picture L1 (CB1), same sampler: kernel active flag and last L1 (bit 48 = valid).
static std::atomic<bool> s_dvCb1Active{false};
static std::atomic<uint64_t> s_dvCb1L1{0};

void aml_dv_set_static_rpu(bool value)
{
  s_dvStaticRpu.store(value, std::memory_order_release);
}
// HDR10+ -> DV per-scene conversion armed for this playback (not the static RPU).
static std::atomic<bool> s_dvHdr10PlusConvert{false};

void aml_dv_set_hdr10plus_convert(bool value)
{
  s_dvHdr10PlusConvert.store(value, std::memory_order_release);
}
// The kernel exposes xbmc_dv_new_sdr_route only when it can route SDR output to dovi5.
static std::atomic<bool> s_dvNewSdrRouteSupported{false};

struct AMLDVBackendSnapshot
{
  std::shared_ptr<const void> session;
  int backend;
  int64_t sampled;
  bool sourceFormat{false};
  bool paused{false};
};
static std::shared_ptr<const AMLDVBackendSnapshot> s_dvBackendSnapshot;

std::string aml_dv_backend_available_label()
{
  const int available = s_dvNewBackendAvailability.load(std::memory_order_acquire);
  return available < 0 ? "" : available == 1 ? "1" : "0";
}

// Decoder thread, at most every 250 ms: the GUI label only reads these caches.
void aml_dv_tonemap_sample(int64_t& lastSample)
{
  const int64_t now = aml_steady_ms();
  if (lastSample && now - lastSample < 250)
    return;
  lastSample = now;
  CSysfsPath measPeak{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_hdr10_meas_peak"};
  s_dvMeasPeak.store(measPeak.Exists() ? measPeak.Get<int>().value_or(0) : 0,
                     std::memory_order_release);

  // CB1 only drives Kodi's static RPU: nothing to read, and nothing stale to show, otherwise.
  bool active = false;
  uint64_t l1 = 0;
  if (s_dvStaticRpu.load(std::memory_order_acquire))
  {
    CSysfsPath flag{"/sys/module/amdolby_vision/parameters/dv_cb1_active"};
    active = flag.Exists() && flag.Get<char>().value_or('N') == 'Y';
    CSysfsPath cur{"/sys/module/amdolby_vision/parameters/dv_cb1_l1_cur"};
    unsigned int mn, mx, av;
    if (active && cur.Exists() &&
        sscanf(cur.Get<std::string>().value_or("-").c_str(), "%u %u %u", &mn, &mx, &av) == 3)
      l1 = (uint64_t{1} << 48) | (uint64_t{mn & 0xffff} << 32) |
           (uint64_t{mx & 0xffff} << 16) | (av & 0xffff);
  }
  s_dvCb1Active.store(active, std::memory_order_release);
  s_dvCb1L1.store(l1, std::memory_order_release);
}

void aml_dv_tonemap_reset()
{
  s_dvMeasPeak.store(0, std::memory_order_release);
  s_dvCb1Active.store(false, std::memory_order_release);
  s_dvCb1L1.store(0, std::memory_order_release);
}

std::string aml_dv_tonemap_label(StreamHdrType type, StreamHdrType sourceType, unsigned int masteringPeak)
{
  const std::string backend = aml_dv_backend_label();
  if (backend != "dovi5")
    return backend;
  // Kodi's static RPU: the source is HDR10/HDR10+ and the curve is DV. Only set for
  // such sources and cleared at close; the playing type of an HDR10 source turns
  // into Dolby Vision once the RPU is added, so it is not checked here.
  if (s_dvStaticRpu.load(std::memory_order_acquire))
    return aml_dv_cb1_active() ? "dovi5, CB1" : "dovi5, static RPU";
  // The playing type of a converted HDR10+ source moves between HDR10, HDR10+ and
  // Dolby Vision during playback: rely on the source type and the armed conversion.
  if (type == StreamHdrType::HDR_TYPE_DOLBYVISION ||
      (sourceType == StreamHdrType::HDR_TYPE_HDR10PLUS &&
       s_dvHdr10PlusConvert.load(std::memory_order_acquire)))
    return "dovi5, dynamic metadata";
  if (type != StreamHdrType::HDR_TYPE_HDR10)
    return backend;

  // Same precedence as the kernel: the measured peak, then the mastering peak.
  const int measured = s_dvMeasPeak.load(std::memory_order_acquire);
  if (measured > 0)
    return StringUtils::Format("dovi5, peak {} nits", measured);
  if (masteringPeak > 0)
    return StringUtils::Format("dovi5, mastering {} nits", masteringPeak);
  return backend;
}

static std::shared_ptr<const AMLDVBackendSnapshot> aml_dv_backend_current()
{
  auto snapshot = std::atomic_load(&s_dvBackendSnapshot);
  if (!snapshot || snapshot->session != std::atomic_load(&s_dvPlaybackSession) ||
      (!snapshot->paused && aml_steady_ms() - snapshot->sampled > 1000))
    return nullptr;
  return snapshot;
}

std::string aml_dv_backend_label()
{
  const auto snapshot = aml_dv_backend_current();
  return !snapshot ? "" : snapshot->backend == 1 ? "dovi5" : "dovi";
}

std::string aml_dv_source_format_label()
{
  const auto snapshot = aml_dv_backend_current();
  return !snapshot ? "" : snapshot->sourceFormat ? "1" : "0";
}

void aml_dv_backend_invalidate(const std::shared_ptr<const void>& session)
{
  auto expected = std::atomic_load(&s_dvBackendSnapshot);
  while (expected && expected->session == session &&
         !std::atomic_compare_exchange_weak(&s_dvBackendSnapshot, &expected,
                                           std::shared_ptr<const AMLDVBackendSnapshot>{}))
  {
  }
}

void aml_dv_backend_pause(const std::shared_ptr<const void>& session, bool paused)
{
  auto expected = std::atomic_load(&s_dvBackendSnapshot);
  while (session && session == std::atomic_load(&s_dvPlaybackSession) &&
         expected && expected->session == session && expected->paused != paused)
  {
    // Pause can retain only a fresh, confirmed observation. Resume discards it:
    // the next admitted decoder sample must establish the current identity.
    std::shared_ptr<const AMLDVBackendSnapshot> desired;
    if (paused && aml_steady_ms() - expected->sampled <= 1000)
      desired = std::make_shared<const AMLDVBackendSnapshot>(
          AMLDVBackendSnapshot{session, expected->backend, expected->sampled,
                               expected->sourceFormat, true});
    if (std::atomic_compare_exchange_weak(&s_dvBackendSnapshot, &expected, desired))
      return;
    // Invalidation/replacement wins over retention; never resurrect its snapshot.
  }
}

static std::optional<DVBackendState> aml_dv_read_backend_state()
{
  CSysfsPath state{"/sys/class/amdolby_vision/backend_state"};
  const auto text = state.Get<std::string>();
  return text ? DVBackendState::Parse(*text) : std::nullopt;
}

// Called before codec_init/codec_reset under native admission. Only a newer
// provider lifetime with successfully programmed video settings may be shown.
uint64_t aml_dv_backend_epoch()
{
  const auto state = aml_dv_read_backend_state();
  return state ? state->epoch : 0;
}

void aml_dv_backend_sample(const std::shared_ptr<const void>& session,
                           uint64_t baseline, int64_t& lastSample)
{
  if (!session || session != std::atomic_load(&s_dvPlaybackSession))
    return;
  const int64_t now = aml_steady_ms();
  if (lastSample && now - lastSample < 250)
    return;
  lastSample = now;

  // Registration can be withdrawn; labels and the existing routing condition
  // share the capability cache, without performing I/O from their readers.
  CSysfsPath capability{"/sys/module/amdolby_vision/parameters/dv_new_backend_available"};
  const auto capabilityText = capability.Get<std::string>();
  const auto available = capabilityText ? DVBackendState::ParseAvailability(*capabilityText) : std::nullopt;
  s_dvNewBackendAvailable.store(available && *available == 1, std::memory_order_release);
  s_dvNewBackendAvailability.store(available && *available <= 1 ? static_cast<int>(*available) : -1,
                                   std::memory_order_release);

  const auto state = aml_dv_read_backend_state();
  if (!baseline || !state || state->epoch <= baseline || state->backend < 0)
  {
    aml_dv_backend_invalidate(session);
    return;
  }
  CSysfsPath sourceFormat{"/sys/module/amdolby_vision/parameters/xbmc_dv_source_applied"};
  const bool isSourceFormat =
      sourceFormat.Exists() && sourceFormat.Get<std::string>().value_or("N") == "Y";
  // A close/reopen can revoke the owner while the sysfs reads are in flight.
  // GUI readers independently compare the owner before exposing this snapshot.
  if (session == std::atomic_load(&s_dvPlaybackSession))
    std::atomic_store(&s_dvBackendSnapshot,
        std::make_shared<const AMLDVBackendSnapshot>(AMLDVBackendSnapshot{session, state->backend, now, isSourceFormat}));
}

// Native Setup holds admission; eligible routes automatically use the new backend.
void aml_dv_enable_new_backend()
{
  CSysfsPath enabled{"/sys/module/amdolby_vision/parameters/dv_new_blob_enable"};
  if (enabled.Exists())
    enabled.Set(true);
}

bool aml_dv_new_backend_available()
{
  return s_dvNewBackendAvailable.load(std::memory_order_acquire);
}

bool aml_dv_new_sdr_route_available()
{
  return s_dvNewSdrRouteSupported.load(std::memory_order_acquire) && aml_dv_new_backend_available();
}

bool aml_dv_sdr_new_backend_type_ok(int type)
{
  return type == DV_TYPE_PLAYER_LED_LLDV || type == DV_TYPE_PLAYER_LED_HDR ||
         type == DV_TYPE_PLAYER_LED_HDR2;
}

bool aml_support_dolby_vision()
{
  static int support_dv = -1;

  if (support_dv == -1)
  {
    CSysfsPath support_info{"/sys/class/amdolby_vision/support_info"};
    support_dv = 0;
    if (support_info.Exists())
    {
      support_dv = (int)((support_info.Get<int>().value() & 7) == 7);
      if (support_dv == 1) {
        // The kernel reports availability only with both original and new
        // function tables registered. Missing legacy-target node stays false.
        CSysfsPath new_backend{"/sys/module/amdolby_vision/parameters/dv_new_backend_available"};
        const auto capabilityText = new_backend.Get<std::string>();
        const auto available = capabilityText ? DVBackendState::ParseAvailability(*capabilityText) : std::nullopt;
        s_dvNewBackendAvailable.store(available && *available == 1, std::memory_order_release);
        s_dvNewBackendAvailability.store(available && *available <= 1 ? static_cast<int>(*available) : -1,
                                         std::memory_order_release);
        s_dvNewSdrRouteSupported.store(
            CSysfsPath{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_sdr_route"}.Exists(),
            std::memory_order_release);
        CSysfsPath ko_info{"/sys/class/amdolby_vision/ko_info"};
        if (ko_info.Exists())
          CLog::Log(LOGDEBUG, "Amlogic Dolby Vision info: {}", ko_info.Get<std::string>().value().c_str());
      }
    }
  }

  return (support_dv == 1);
}

static std::atomic<bool> s_dvGraphicsStableAvailable{false};

bool aml_dv_graphics_stability_supported()
{
  return s_dvGraphicsStableAvailable.load(std::memory_order_acquire);
}

// Setup, wake and playback/deferred settings callers already hold native admission.
void aml_dv_apply_graphics_stability()
{
  CSysfsPath control{"/sys/module/amdolby_vision/parameters/dv_graphics_stable"};
  CSysfsPath capability{"/sys/module/amdolby_vision/parameters/dv_graphics_stable_available"};
  const auto available = capability.Exists() ? capability.Get<std::string>() : std::nullopt;
  const bool supported = control.Exists() && available && (*available == "Y" || *available == "1");
  s_dvGraphicsStableAvailable.store(supported, std::memory_order_release);
  if (supported)
    control.Set(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_GRAPHICS_STABLE));
}

static std::atomic<bool> s_dvSourceFormatAvailable{false};

bool aml_dv_source_format_supported()
{
  return s_dvSourceFormatAvailable.load(std::memory_order_acquire);
}

// Same callers as the graphics stability; the driver picks it up on the next frame.
void aml_dv_apply_source_format()
{
  CSysfsPath control{"/sys/module/amdolby_vision/parameters/xbmc_dv_source_transport"};
  const bool supported = control.Exists();
  s_dvSourceFormatAvailable.store(supported, std::memory_order_release);
  if (supported)
    control.Set(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_SOURCE_FORMAT) ? 'Y' : 'N');
}

bool aml_dolby_vision_enabled()
{
  static int dv_enabled = -1;
  bool dv_user_enabled(aml_dv_mode() != DV_MODE_OFF);

  if (dv_enabled == -1)
    dv_enabled = (!!aml_support_dolby_vision());

  return ((dv_enabled && !!dv_user_enabled) == 1);
}

std::string aml_dv_output_mode_to_string(unsigned int mode)
{
  std::string mode_string = "Unknown";
  switch (mode) {
    case DOLBY_VISION_OUTPUT_MODE_IPT:
      mode_string = "0-IPT";
      break;
    case DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL:
      mode_string = "1-IPT Tunnel";
      break;
    case DOLBY_VISION_OUTPUT_MODE_HDR10:
      mode_string = "2-HDR10";
      break;
    case DOLBY_VISION_OUTPUT_MODE_SDR10:
      mode_string = "3-SDR10";
      break;
    case DOLBY_VISION_OUTPUT_MODE_BYPASS:
      mode_string = "5-Bypass";
      break;
  }
  return mode_string;
}

std::string aml_dv_mode_to_string(enum DV_MODE mode)
{
  std::string mode_string = "Unknown";
  switch (mode) {
    case DV_MODE::DV_MODE_ON:
      mode_string = "0-On";
      break;
    case DV_MODE::DV_MODE_ON_DEMAND:
      mode_string = "1-On Demand";
      break;
    case DV_MODE::DV_MODE_OFF:
      mode_string = "2-Off";
      break;
  }
  return mode_string;
}

std::string aml_dv_type_to_string(enum DV_TYPE type)
{
  std::string type_string = "Unknown";
  switch (type) {
    case DV_TYPE::DV_TYPE_DISPLAY_LED:
      type_string = "0-Display Led (DV-Std)";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_LLDV:
      type_string = "1-Player Led (DV-LL)";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_HDR:
      type_string = "2-Player Led (HDR)";
      break;
    case DV_TYPE::DV_TYPE_VS10_ONLY:
      type_string = "3-VS10 Only";
      break;
    case DV_TYPE::DV_TYPE_PLAYER_LED_HDR2:
      type_string = "4-Player Led (HDR2)";
      break;
  }
  return type_string;
}

void set_vsvdb_payload_ver(enum DV_TYPE dv_type, int max_lum_nits_value, int source_max_pq,
                           const AMLDVCapability& cap)
{
  int cs(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_CS));

  // A saved Epson preset must not force V2 while using the sink automatically.
  const bool epson = cs == 10 &&
      (settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT) ||
       settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID));
  if (epson ||
      (dv_type == DV_TYPE_DISPLAY_LED) ||
      (max_lum_nits_value < 400) ||
      ((max_lum_nits_value > 6450) && (source_max_pq == 4095)))
  {
    CalculateVSVDBPayload_2(cap);
  }
  else
  {
    CalculateVSVDBPayload(cap);
  }
}

// Push the freshly derived VSVDB payload to a running DV core so a Max
// luminance change applies without restarting playback. The kernel reloads
// the VSVDB while xbmc_dv_vsvdb_inject_num < 24 (load_dolby_vsvdb) and its
// vsvdb_changed flag reconfigures the core on the next frame. VP modes use a
// fixed payload chosen in aml_dv_on, so they are left alone.
// The legacy DV-LL source-luminance clamp and its HDR10 metadata run only
// while their own counters are < 24, so they are reset like aml_dv_on does;
// otherwise a reload after the first 24 frames would skip the clamp. The
// reload counter is cleared last, once the payload and the clamp are armed.
void aml_dv_refresh_vsvdb_live()
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!aml_is_dv_enable())
    return;

  const unsigned int dv_vp =
      CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp").Get<unsigned int>().value_or(0);
  if (dv_vp != 0)
    return;

  const std::string payload(settings()->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_PAYLOAD));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload", payload);
  // Select the same source as a fresh engage before restarting the load window.
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject",
             settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_source_lum_limit_num", 0u);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", 0u);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num", 0u);
  CLog::Log(LOGINFO, "AMLUtils::{} - VSVDB max {} nits, payload [{}] pushed live", __FUNCTION__,
            settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM), payload);
}

// Static flag for kernel-side 422 forcing during DV/HDR10+ playback
static bool aml_linux_force_422 = false;

static constexpr char L5_CLAMP_PATH[] = "/sys/module/amdolby_vision/parameters/xbmc_clamp_l5";

bool aml_dv_l5_clamp_supported()
{
  static const bool supported = access(L5_CLAMP_PATH, F_OK) == 0;
  return supported;
}

static bool aml_dv_l5_clamp_requested()
{
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_CLAMP_L5) &&
         aml_dv_type() == DV_TYPE_DISPLAY_LED &&
         settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0 &&
         aml_dv_l5_clamp_supported();
}

void aml_dv_apply_l5_sysfs()
{
  bool dv_level5_enabled(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5));
  bool dv_source_level_5(dv_level5_enabled && settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5", dv_source_level_5);
  if (aml_dv_l5_clamp_supported())
    CSysfsPath(L5_CLAMP_PATH, dv_source_level_5 && aml_dv_l5_clamp_requested());

  bool dv_source_level_5_osdst(dv_source_level_5 && settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5_OSDST));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_osdst", dv_source_level_5_osdst);

  int dv_l5_subs_signal_mode = dv_source_level_5 ? settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_SIGNAL_SUBS) : 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_subt", dv_l5_subs_signal_mode > 0);

  /* xbmc_detect_active_area is the kernel-side master enable for the L5
   * substitution path. The user's auto-detect setting is one source of
   * substitution values; service.p3i.override is another. Either one
   * needs the master enable on. */
  // Auto-letterbox stands on its own — it enables the substitution master
  // regardless of the L5 setting (the detect/override sources still require it).
  bool dv_detect_active_area =
      (dv_level5_enabled &&
       (settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DETECT_ACTIVE_AREA) ||
        aml_dv_l5_override_active())) ||
      aml_dv_auto_letterbox_active();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detect_active_area", dv_detect_active_area);
  CLog::Log(LOGDEBUG, "AMLUtils::aml_dv_apply_l5_sysfs - l5_enabled={} src_l5={} osdst={} subt_mode={} detect={}",
            dv_level5_enabled, dv_source_level_5, dv_source_level_5_osdst,
            dv_l5_subs_signal_mode, dv_detect_active_area);
}

unsigned int aml_dv_on(unsigned int mode, bool force_hdmi, int colour_mode)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  aml_dv_apply_graphics_stability();
  aml_dv_apply_source_format();
  aml_dv_apply_l5_sysfs();
  aml_dv_apply_l5_override_sysfs();
  /* No-op unless the auto-letterbox path is actually driving the override. */
  aml_dv_auto_letterbox_watch_start();

  unsigned int xbmc_dv_vsvdb_source_lum_limit_num = 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_source_lum_limit_num", xbmc_dv_vsvdb_source_lum_limit_num);

  const auto cap = aml_read_dv_cap();
  enum DV_COLORIMETRY colorimetry = DV_COLORIMETRY_AMLOGIC;
  if (cap.Valid() && cap.dv_ver_i == 2) colorimetry = DV_COLORIMETRY_REMOVE;
  CSysfsPath("/sys/module/hdmitx20/parameters/dovi_tv_led_bt2020", (colorimetry == DV_COLORIMETRY_BT2020NC) ? 'Y' : 'N');
  CSysfsPath("/sys/module/hdmitx20/parameters/dovi_tv_led_no_colorimetry", (colorimetry == DV_COLORIMETRY_REMOVE) ? 'Y' : 'N');

  DOVIStreamMetadata dovi_stream_metadata;
  dovi_stream_metadata = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata();
  int source_max_pq = static_cast<int>(dovi_stream_metadata.source_max_pq);
  enum DV_TYPE dv_type(static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)));
  int max_lum_nits_value(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM));

  bool dv_type_vp_auto(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE_VP_AUTO));
  unsigned int dv_vp(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR));

  if (vs10_conversion || (dv_vp != 0) || (dv_type == DV_TYPE_DISPLAY_LED) || (max_lum_nits_value < max_pq_to_nits(source_max_pq)))
    dv_type_vp_auto = false;

  if (dv_type_vp_auto)
  {
    switch (dv_type)
    {
      case DV_TYPE_PLAYER_LED_HDR:
        dv_vp = 1;
        break;
      case DV_TYPE_PLAYER_LED_HDR2:
        dv_vp = 2;
        break;
      case DV_TYPE_PLAYER_LED_LLDV:
        dv_vp = 3;
        break;
      default:
        break;
    }
  }

  // FPS-based VP adjustment: high FPS content uses different VP modes
  if ((CServiceBroker::GetDataCacheCore().GetVideoFps() > 41.0f) && ((dv_vp == 4) || (dv_vp == 5)))
  {
    if (dv_vp == 4) dv_vp = 6;
    else if (dv_vp == 5) dv_vp = 7;
  }

  // During VS10 conversion, map VP mode to corresponding DV type and clear VP
  if (vs10_conversion && (dv_vp != 0))
  {
    switch (dv_vp)
    {
      case 1:
        dv_type = DV_TYPE_PLAYER_LED_HDR;
        break;
      case 2:
        dv_type = DV_TYPE_PLAYER_LED_HDR2;
        break;
      case 3:
      case 4:
      case 6:
        dv_type = DV_TYPE_PLAYER_LED_LLDV;
        break;
      default:
        break;
    }
    dv_vp = 0;
    vs10_conversion = false;
  }

  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", dv_vp);

  // VP tone mapping level controls core bypass stages:
  //   > 1: CVM bypass in core1/core2
  //   > 2: CSC bypass in core1
  //   > 3: core3 forced to IPT 12-bit bypass (0x00)
  // P5: cap at 3 (IPT base layer, diag block handles HDR10 conversion)
  // P8: keep at 4 (YUV HDR10 base layer, needs core3 IPT bypass)
  // VP=5/7 (LLDV 444, FPS-adjusted only): cap at 2.
  unsigned int dv_vp_tm(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR_TM));
  dv_vp_tm = 4;
  CSysfsPath dvprofile{"/sys/module/amdolby_vision/parameters/xbmc_dv_profile"};
  if (dvprofile.Exists())
  {
    unsigned int dv_profile = dvprofile.Get<unsigned int>().value();
    if ((dv_vp != 0) && (dv_vp_tm > 3) && (dv_profile == 5)) dv_vp_tm = 3;
    if ((dv_vp != 0) && (dv_vp_tm > 2) && ((dv_vp == 5) || (dv_vp == 7))) dv_vp_tm = 2;
  }
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm", dv_vp_tm);

  // Override DV type based on VP mode
  if (dv_vp > 2) dv_type = DV_TYPE_PLAYER_LED_LLDV;
  else if (dv_vp == 1) dv_type = DV_TYPE_PLAYER_LED_HDR;
  else if (dv_vp == 2) dv_type = DV_TYPE_PLAYER_LED_HDR2;

  // Tell kernel the DV type
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_type", static_cast<unsigned int>(dv_type));

  // Force CD/CS for all DV modes
  aml_kodi_set_cd_cs(1, colour_mode < 0 ? mode : colour_mode);

  // For VS10 non-IPT output (HDR10, SDR), the DV module is active but the
  // kernel HDMI TX may still have a stale DV EOTF from a previous IPT mode.
  // Tell the kernel to skip DV tunnel overrides so normal colour params apply.
  bool dv_non_ipt = (mode >= DOLBY_VISION_OUTPUT_MODE_HDR10 && mode <= DOLBY_VISION_OUTPUT_MODE_SDR8);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_non_ipt", dv_non_ipt);

  // Enable VPP 12-bit precision preservation when the "12-bit Deep Color
  // pipeline" toggle is on.  For DV tunnel modes (IPT, IPT_TUNNEL) we skip
  // the EDID 12-bit wire check: amdolby_vision.c:2570-2573 gates
  // VPU_HDMI_FMT_CTRL bit 4 off for those modes, so xbmc_dv_deep_color only
  // affects VPP internal precision (DAT_CONV + DOLBY_CTRL), never the wire.
  // DV-Std tunnels through RGB 4:4:4 8-bit regardless; DV-LL is already
  // 422,12bit on the wire — in both cases VPP 12-bit preservation is a
  // strict quality win and doesn't depend on the sink advertising wire
  // 12-bit.  For VS10 non-IPT the HDMI TX dither bit does apply, so we
  // keep the EDID 12-bit gate there to avoid dither noise on a 10-bit wire.
  bool dv_deep_color = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_PREFER_12BIT)
                    && (!dv_non_ipt
                        || aml_display_support_12bit(
                             settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS)));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color", dv_deep_color);

  // Enable HDR10 metadata injection for DV LL output (VP/HDR modes)
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll",
             (dv_type == DV_TYPE_PLAYER_LED_HDR || dv_type == DV_TYPE_PLAYER_LED_HDR2) ? 'Y' : 'N');
  unsigned int xbmc_dv_hdr10_for_dv_ll_inject_num = 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", xbmc_dv_hdr10_for_dv_ll_inject_num);

  bool dv_dolby_vsvdb_inject(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT));
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject", dv_dolby_vsvdb_inject);
  unsigned int xbmc_dv_vsvdb_inject_num = 0;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num", xbmc_dv_vsvdb_inject_num);

  set_vsvdb_payload_ver(dv_type, max_lum_nits_value, source_max_pq, cap);

  std::string dv_dolby_vsvdb_payload(settings()->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_PAYLOAD));
  if ((dv_vp != 0) && (dv_vp_tm > 1))
    dv_dolby_vsvdb_payload = "27FE012E5699AA";
  else if ((dv_vp != 0) && (dv_vp_tm == 1))
    dv_dolby_vsvdb_payload = "27FE012D5699AA";
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload", dv_dolby_vsvdb_payload);

  // setup display led or player led
  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  CSysfsPath dolby_vision_ll_policy{"/sys/module/amdolby_vision/parameters/dolby_vision_ll_policy"};

  if (dolby_vision_flags.Exists() && dolby_vision_ll_policy.Exists())
  {
    if (dv_type == DV_TYPE_DISPLAY_LED) // Display Led (DV-Std)
    {
      dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_RGB_OUTPUT));
      dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_DOVI_LL));
      dolby_vision_ll_policy.Set(DOLBY_VISION_LL_DISABLE);
    }
    else // Player Led (DV-LL and HDR) or VS10 Only.
    {
      if ((dv_vp == 5) || (dv_vp == 7))
      {
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_FORCE_DOVI_LL);
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_FORCE_RGB_OUTPUT);
        dolby_vision_ll_policy.Set(DOLBY_VISION_LL_RGB444);
      }
      else
      {
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_RGB_OUTPUT));
        dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_FORCE_DOVI_LL);
        dolby_vision_ll_policy.Set(DOLBY_VISION_LL_YUV422);
      }
    }

    // For SDR output, clear FLAG_FORCE_CVM so the kernel's skip_cvm_tbl can
    // bypass Color Volume Management for SDR→SDR (avoids DV compositor
    // over-processing that users perceive as sharpening/contrast artifacts).
    if (mode == DOLBY_VISION_OUTPUT_MODE_SDR10 || mode == DOLBY_VISION_OUTPUT_MODE_SDR8)
      dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_CVM));
    else
      dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() | FLAG_FORCE_CVM);
  }

  // switch mode to IPT Tunnel if IPT and type is DV_TYPE_DISPLAY_LED.
  if ((mode == DOLBY_VISION_OUTPUT_MODE_IPT) && (dv_type == DV_TYPE_DISPLAY_LED))
    mode = DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;

  // change mode and enable.
  CSysfsPath dolby_vision_mode{"/sys/module/amdolby_vision/parameters/dolby_vision_mode"};
  unsigned int existing_mode = dolby_vision_mode.Get<unsigned int>().value();
  bool modeChange(existing_mode != mode);
  CLog::Log(LOGDEBUG, "AMLUtils::{} - mode change [{}], existing mode [{}], this mode [{}]", __FUNCTION__, modeChange, aml_dv_output_mode_to_string(existing_mode), aml_dv_output_mode_to_string(mode));
  if (modeChange) CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_mode", mode);
  s_dvModeCached = mode;
  s_guiDvOutputMode.store(mode, std::memory_order_relaxed);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FORCE_OUTPUT_MODE);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_enable", "Y");

  // Set OSD brightness for the current mode.
  // IMPORTANT: dolby_vision_graphic_max must be written LAST because it's the only
  // brightness param with kernel change detection (is_graphic_changed → force_set_lut).
  // Writing it last ensures dv_graphic_blend_test and dv_HDR10_graphics_max are already
  // correct when the kernel recalculates the LUT. Otherwise a vsync between the
  // graphic_max reset and the blend_test write causes a premature LUT update with
  // wrong values, and force_set_lut is consumed before the correct params are in place.
  //
  // VP modes always use the DV OSD Brightness slider (dolby_vision_graphic_max) — the
  // kernel scales the g_2_l degamma table by this value. The HDR10-specific slider is
  // only conditionally visible and not applicable to VP.

  // Refresh the SDR brightness boost param on every DV engage regardless of
  // mode/VP — the kernel only applies it for SDR output, but writing it
  // unconditionally prevents a stale value when the SDR branch below is
  // skipped (e.g. VP enabled while playing HDR10->SDR).
  aml_dv_set_sdr_source_max_nits(aml_dv_sdr_boost_param());
  aml_dv_set_sdr_keep_ext(settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_PER_FRAME_METADATA));
  aml_dv_set_sdr_new_backend(
      settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
          aml_dv_sdr_new_backend_type_ok(dv_type),
      aml_dv_static_trim_wanted());
  aml_dv_set_target_min_lum(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_TARGET_MIN_LUM));

  if (dv_vp != 0)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test", 0);
    aml_dv_set_osd_brightness(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_OSD_BRIGHTNESS));
  }
  else if (mode == DOLBY_VISION_OUTPUT_MODE_HDR10)
  {
    aml_dv_set_hdr10_osd_brightness(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10_OSD_BRIGHTNESS));
  }
  else if (mode != DOLBY_VISION_OUTPUT_MODE_SDR10 && mode != DOLBY_VISION_OUTPUT_MODE_SDR8)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test", 0);
    aml_dv_set_osd_brightness(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_OSD_BRIGHTNESS));
  }
  else
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test", 0);
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", 0);
  }

  // force_hdmi: re-run the HDMI re-assertion (toggle_frame + attr/eotf) for the
  // CURRENT output mode even when the mode is unchanged. Used by
  // aml_dv_display_trigger() after a resolution switch to re-establish the
  // HDR/VS10 signaling at the final mode — the dolby_vision_mode sysfs is NOT
  // rewritten (no real mode change), only the HDMI output is re-asserted.
  if (modeChange || force_hdmi) {
    aml_dv_toggle_frame(mode);

    // Re-trigger update resolution when mode IPT Tunnel and in Display Led (DV-Std).
    // Work around CD 12 bit issue for DV-Std shoule be CD 8 bit.
    // Wait for Dolby VSIF being output before trigging the update resolution so logic has correct input to work from.
    // The update resolution will cause the hdmi mode switch logic in the kernel to set the colour bit depth correctly in DV-Std.
    if ((mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) && (dv_type == DV_TYPE_DISPLAY_LED))
      aml_dv_wait_dv_std_vsif_packet();

    if ((mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) || (mode == DOLBY_VISION_OUTPUT_MODE_IPT)) {
      // Skip on a forced re-assert: we're already at the final resolution, so
      // the update is redundant — and re-triggering it from the post-switch
      // hook (aml_dv_display_trigger) would re-enter CreateNewWindow and loop.
      if (!force_hdmi && !s_dvEngagingAtModeSet)
        aml_dv_trigger_update_resolution(StreamHdrType::HDR_TYPE_DOLBYVISION); // Required for 60Hz VS10 > DV.
      if (!s_dvEngagingAtModeSet)
        aml_dv_display_auto_now();
    }
    else if (dv_non_ipt) {
      // Any transition into a VS10 non-IPT output mode needs the HDMI TX
      // re-evaluated.  Coming from IPT the attr is stale from the DV tunnel;
      // coming from Bypass (DV_MODE_ON_DEMAND between playbacks) the attr
      // still reflects the prior non-DV output so the kernel DV pipeline
      // activates while HDMI keeps sending the old signal -> colour
      // corruption (purple/green playback).  Write user's colour settings
      // and trigger mode re-evaluation in one atomic attr write.
      // Mirror the native path's 12-bit Deep Color logic (see
      // DisplaySettings::write_resolution_ini): toggle forces 12-bit on the
      // depth axis; injects 4:2:2 on chroma only when force_cs is Auto.
      // Rarely fires here because aml_kodi_set_cd_cs(1) for Player-LED VS10
      // already forced force_cs/limit_cd before this branch runs — covers the
      // edge cases (e.g. DV→SDR outside Player-LED) for consistency.
      int force_cs = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS);
      int limit_cd = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD);
      const std::string force_cs_str[] = { "rgb", "420", "422", "444" };
      const std::string limit_cd_str[] = { "8bit", "10bit", "12bit", "16bit" };
      const bool deep_color = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_PREFER_12BIT)
                           && aml_display_support_12bit(force_cs);
      std::string fmt_attr;
      if (force_cs > 0)
        fmt_attr += force_cs_str[force_cs - 1];
      else if (deep_color)
        fmt_attr += "422";
      if (deep_color) {
        if (!fmt_attr.empty()) fmt_attr += ",";
        fmt_attr += "12bit";
      } else if (limit_cd > 0) {
        if (!fmt_attr.empty()) fmt_attr += ",";
        fmt_attr += limit_cd_str[limit_cd - 1];
      }
      // An empty selection must explicitly reset to Auto: bare "now"
      // only refreshes the existing HDMI attributes.
      fmt_attr += ",now";
      CSysfsPath("/sys/class/amhdmitx/amhdmitx0/attr", fmt_attr);
    }
  }

  aml_dv_dump_state("dv_on/post");
  return mode;
}

AMLDVCapability aml_read_dv_cap()
{
  AMLDVCapability result;
  CSysfsPath edid_dump{"/sys/class/amhdmitx/amhdmitx0/edid"};
  const auto edid = edid_dump.Exists() ? edid_dump.Get<std::string>() : std::nullopt;
  if (edid)
  {
    const size_t marker = edid->find("Rx Manufacturer Name:");
    if (marker != std::string::npos)
    {
      const size_t start = edid->find_first_not_of(" \t", marker + 21);
      const size_t end = edid->find('\n', start);
      if (start != std::string::npos && end != std::string::npos && end > start)
        result.edid_pnpid = edid->substr(start, end - start);
    }
  }

  CSysfsPath dv_cap{"/sys/devices/virtual/amhdmitx/amhdmitx0/dv_cap"};
  const auto text = dv_cap.Exists() ? dv_cap.Get<std::string>() : std::nullopt;
  if (!text)
    return result;
  if (text->find("The Rx don't support DolbyVision") != std::string::npos)
  {
    result.status = AMLDVCapability::Status::UNSUPPORTED;
    return result;
  }

  // Parse into a private candidate: a late parse failure cannot publish a mix of
  // this sink's fields and a previous sink's capability. Bound all LUT indices.
  auto candidate = result;
  try
  {
    auto integer = [&](const char* marker, int maximum) {
      const size_t pos = text->find(marker);
      if (pos == std::string::npos)
        throw std::invalid_argument("missing DV capability field");
      const int value = std::stoi(text->substr(pos + strlen(marker)));
      if (value < 0 || value > maximum)
        throw std::out_of_range("DV capability field");
      return value;
    };
    candidate.dv_ver_i = integer(": V", 2);
    candidate.dv_len_i = integer("h: ", 254) + 1;
    const size_t payload = text->find("B: ");
    if (payload == std::string::npos)
      throw std::invalid_argument("missing VSVDB");
    candidate.dv_vsvdb_s = text->substr(payload + 3, 2 * candidate.dv_len_i);
    if (candidate.dv_vsvdb_s.size() != static_cast<size_t>(2 * candidate.dv_len_i) ||
        candidate.dv_vsvdb_s.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
      throw std::invalid_argument("short VSVDB");
    candidate.dv_max_v1_i = integer("M: ", 127);
    candidate.dv_max_v2_i = integer("Q: ", candidate.dv_ver_i == 2 ? 31 : 4095);
    candidate.dv_rx_i = integer("Rx: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.dv_ry_i = integer("Ry: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.dv_gx_i = integer("Gx: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.dv_gy_i = integer("Gy: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.dv_bx_i = integer("Bx: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.dv_by_i = integer("By: ", candidate.dv_ver_i == 0 ? 4095 : 255);
    candidate.status = AMLDVCapability::Status::READY;
    return candidate;
  }
  catch (const std::exception& e)
  {
    result.status = AMLDVCapability::Status::INVALID;
    CLog::Log(LOGERROR, "AMLUtils::{} - failed to parse dv_cap: {}", __FUNCTION__, e.what());
    return result;
  }
}

void aml_dv_send_md_levels()
{
  DOVIStreamMetadata dovi_stream_metadata;
  dovi_stream_metadata = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamMetadata();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_max_pq", dovi_stream_metadata.source_max_pq);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_source_min_pq", dovi_stream_metadata.source_min_pq);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_lum", dovi_stream_metadata.level6_max_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_min_lum", dovi_stream_metadata.level6_min_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_cll", dovi_stream_metadata.level6_max_cll);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_md_level_6_max_fall", dovi_stream_metadata.level6_max_fall);
}

bool aml_hdr10_metadata_limits_supported()
{
  return CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_lum_override").Exists() &&
         CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_cll_override").Exists();
}

void aml_apply_hdr10_metadata_limits()
{
  if (!aml_hdr10_metadata_limits_supported())
    return;

  // Outgoing HDMI policy only. Keep source metadata for DV/VS10 unchanged.
  // A disabled master clears stale driver caps without changing saved values.
  const bool enabled = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_LIMITER);
  const int maxLum = enabled ? std::clamp(
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_LUMINANCE), 0, 10000) : 0;
  const int maxCll = enabled ? std::clamp(
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_HDR10_MAX_CLL), 0, 10000) : 0;
  CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_lum_override").Set(maxLum);
  CSysfsPath("/sys/module/hdmitx20/parameters/xbmc_hdr10_max_cll_override").Set(maxCll);
}

void aml_dv_send_hdr10_data()
{
  HDRStaticMetadataInfo hdrStaticMetadataInfo;
  hdrStaticMetadataInfo = CServiceBroker::GetDataCacheCore().GetVideoHDRStaticMetadataInfo();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_lum", hdrStaticMetadataInfo.max_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_min_lum", hdrStaticMetadataInfo.min_lum);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_cll", hdrStaticMetadataInfo.max_cll);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_max_fall", hdrStaticMetadataInfo.max_fall);
}

void aml_dv_send_el_type()
{
  DOVIStreamInfo dovi_stream_info;
  dovi_stream_info = CServiceBroker::GetDataCacheCore().GetVideoDoViStreamInfo();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_el_type", dovi_stream_info.dovi_el_type);
}

void aml_dv_send_profile(int dvprofile)
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_profile", static_cast<unsigned int>(dvprofile));
}

// The hardware decoders do not report the stream's chroma_sample_loc_type,
// which the video layer needs to place the chroma samples; -1 = unknown, the
// video layer then keeps its default (between the lines, on the even pixels).
void aml_set_chroma_loc_type(int type)
{
  CSysfsPath("/sys/module/amvideo/parameters/xbmc_chroma_loc_type", type);
}

// aml_linux_force_422 moved before aml_dv_on()

static int s_lastSubtitles = -1;
static int s_lastOsd = -1;

void aml_dv_reset_l5_signals()
{
  s_lastSubtitles = -1;
  s_lastOsd = -1;
}

// Snapshot DV/HDMI kernel state + our cached state to one debug line.
// Called at every state-transition site so multi-playback traces can be diffed.
void aml_end_display_diagnostics_pump()
{
  auto& trace = PLAYBACK_DIAGNOSTICS::endDisplay;
  if (!PLAYBACK_DIAGNOSTICS::Enabled())
  {
    PLAYBACK_DIAGNOSTICS::ConsumeDisplayTraceRequest();
    trace.Cancel();
    return;
  }
  const bool requested = PLAYBACK_DIAGNOSTICS::ConsumeDisplayTraceRequest();
  const auto now = PLAYBACK_DIAGNOSTICS::NowUs();
  const bool wasActive = trace.Active(now);
  auto* window = CServiceBroker::GetWinSystem();
  if (window)
    trace.Generation(window->GetDisplayGeneration());
  // Called only by Run, outside Render/Flip, graphics/resource/DV locks. These
  // audited values are sequential observations, not an atomic hardware snapshot
  // or proof of receiver lock/pixels. attr can modify the default format cache;
  // rxsense_state writes PHY registers. Neither belongs in an observer.
  if (const char* reason = trace.SnapshotReason(now))
  {
    auto read = [](const char* path) {
      auto value = CSysfsPath{path}.Get<std::string>();
      std::string text = value && !value->empty() ? value->substr(0, 80) : "unavailable";
      for (auto& ch : text)
        if (ch == '\n' || ch == '\r')
          ch = ' ';
      return text;
    };
    // Call directly, including at timeout: Record() rejects events once the
    // deadline passes, but an absent-render/zero-swap snapshot still matters.
    const std::string displayState = window ? window->GetDisplayDiagnosticState() : "unavailable";
    CLog::Log(LOGDEBUG, "p3i-end-display t_us={} trace={} display={} output={} state=[{}] "
        "dv_mode=[{}] dv_enable=[{}] xosd=[{}] fb_state=[{}] fb_scale=[{}] "
        "video_disable=[{}] blackout=[{}] mode=[{}] tx_config=[{}] hpd=[{}] "
        "fb_blank=unobserved attr=unobserved(lazy-getter)",
        now, trace.Id(), trace.Display(), reason,
        displayState,
        read("/sys/module/amdolby_vision/parameters/dolby_vision_mode"),
        read("/sys/module/amdolby_vision/parameters/dolby_vision_enable"),
        read("/sys/module/amdolby_vision/parameters/dolby_vision_xbmc_osd"),
        read("/sys/class/graphics/fb0/state"), read("/sys/class/graphics/fb0/free_scale"),
        read("/sys/class/video/disable_video"), read("/sys/class/video/blackout_policy"),
        read("/sys/class/display/mode"), read("/sys/class/amhdmitx/amhdmitx0/config"),
        read("/sys/class/amhdmitx/amhdmitx0/hpd_state"));
  }
  trace.Expire(now);
  const auto emit = [](const PLAYBACK_DIAGNOSTICS::EndDisplayTrace::Entry& entry) {
    CLog::Log(LOGDEBUG, "p3i-end-display t_us={} trace={} display={} event={} {}",
              entry.at, entry.trace, entry.display, entry.kind, entry.detail);
  };
  trace.Drain(emit);
  if (const auto lost = trace.TakeLost())
    CLog::Log(LOGDEBUG, "p3i-end-display queue_lost={}", lost);

  // Preserve the old expiry snapshot/summary before arming. Requests consumed
  // during an active window never extend it or schedule another window.
  if (requested && !wasActive)
  {
    trace.Begin(PLAYBACK_DIAGNOSTICS::NowUs(), "manual");
    // Emit the start receipt before the next Render could block. The first
    // snapshot is taken by the next pump, with a fresh post-request budget.
    trace.Drain(emit);
  }
}

void aml_dv_dump_state(const char* tag)
{
  auto rd = [](const char* path) -> std::string {
    CSysfsPath p{path};
    if (!p.Exists()) return "-";
    auto v = p.Get<std::string>();
    if (!v.has_value()) return "?";
    std::string s = std::move(v.value());
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
      s.pop_back();
    return s;
  };

  CLog::Log(LOGDEBUG,
    "AMLUtils::aml_dv_dump_state [{}] "
    "k: mode={} en={} pol={} fl={} ll={} "
    "vp={} vp_tm={} type={} prof={} non_ipt={} deep_c={} f422={} "
    "hdr10_ll={} hdr10_ll_inj_n={} vsvdb_inj={} vsvdb_inj_n={} vsvdb=[{}] "
    "tvled_bt2020={} tvled_no_col={} "
    "gmax={} blend={} xosd={} subs={} attr=[{}] hdmi_cfg=[{}] | "
    "tx: hpd={} rxsense={} rhpd={} used={} disp_mode={} sink_type={} | "
    "geom: fb_win=[{}] fb_fs=[{}] fb_fs_en={} vid_axis=[{}] vid_dis={} | "
    "l5: meta5={} l5_osdst={} l5_subt={} detect={} clamp={} ovr_t={} ovr_b={} ovr_l={} ovr_r={} ovr_force={} ovr_add={} | "
    "c: lastOsd={} lastSubs={} dvMode={} f422={} vs10conv={} dvActive={}",
    tag,
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_mode"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_enable"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_policy"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_flags"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_ll_policy"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_vp"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_type"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_profile"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_non_ipt"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload"),
    rd("/sys/module/hdmitx20/parameters/dovi_tv_led_bt2020"),
    rd("/sys/module/hdmitx20/parameters/dovi_tv_led_no_colorimetry"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max"),
    rd("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_xbmc_osd"),
    rd("/sys/module/amdolby_vision/parameters/dolby_vision_subtitles"),
    "unobserved(lazy-getter)",
    rd("/sys/class/amhdmitx/amhdmitx0/config"),
    // Cached/qualified transmitter state, not receiver lock or picture proof.
    // Even a suppressed LOGDEBUG call evaluates these arguments; never sample
    // active receiver-sense or a lazy format-cache getter here.
    rd("/sys/class/amhdmitx/amhdmitx0/hpd_state"),
    "unobserved(active-getter)",
    rd("/sys/class/amhdmitx/amhdmitx0/rhpd_state"),
    rd("/sys/class/amhdmitx/amhdmitx0/hdmi_used"),
    rd("/sys/class/amhdmitx/amhdmitx0/disp_mode"),
    rd("/sys/class/amhdmitx/amhdmitx0/sink_type"),
    rd("/sys/class/graphics/fb0/window_axis"),
    rd("/sys/class/graphics/fb0/free_scale_axis"),
    rd("/sys/class/graphics/fb0/free_scale"),
    rd("/sys/class/video/axis"),
    rd("/sys/class/video/disable_video"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_osdst"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_subt"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_detect_active_area"),
    rd(L5_CLAMP_PATH),
    rd("/sys/module/amdolby_vision/parameters/xbmc_override_l5_top"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_override_l5_bottom"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_override_l5_left"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_override_l5_right"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_force_l5_override"),
    rd("/sys/module/amdolby_vision/parameters/xbmc_l5_override_additive"),
    s_lastOsd, s_lastSubtitles, s_dvModeCached,
    aml_linux_force_422 ? 1 : 0, vs10_conversion ? 1 : 0,
    s_dvPlaybackActive ? 1 : 0);
}

AMLHDMILinkSample aml_hdmi_link_probe(const char* ctx)
{
  // Runs from the GUI present hook (every frame, in menus and playback alike),
  // so keep it cheap: throttle to ~1Hz and bail before touching sysfs.
  static std::mutex s_probeMutex;
  std::lock_guard<std::mutex> lock(s_probeMutex);

  static std::chrono::steady_clock::time_point s_lastCheck{};
  auto now = std::chrono::steady_clock::now();
  if (s_lastCheck.time_since_epoch().count() != 0 &&
      now - s_lastCheck < std::chrono::seconds(1))
    return AMLHDMILinkSample::SKIPPED;
  s_lastCheck = now;

  auto rd = [](const char* path) -> std::string {
    CSysfsPath p{path};
    if (!p.Exists()) return "-";
    auto v = p.Get<std::string>();
    if (!v.has_value()) return "?";
    std::string s = std::move(v.value());
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
      s.pop_back();
    return s;
  };

  const std::string hpd = rd("/sys/class/amhdmitx/amhdmitx0/hpd_state");
  const std::string rhpd = rd("/sys/class/amhdmitx/amhdmitx0/rhpd_state");
  const std::string used = rd("/sys/class/amhdmitx/amhdmitx0/hdmi_used");
  const std::string disp_mode = rd("/sys/class/amhdmitx/amhdmitx0/disp_mode");
  const std::string sink_type = rd("/sys/class/amhdmitx/amhdmitx0/sink_type");

  std::string state = StringUtils::Format(
    "hpd={} rxsense=unobserved(active-getter) rhpd={} used={} disp_mode={} sink_type={}",
    hpd, rhpd, used, disp_mode, sink_type);

  // Only log when something actually changes — quiet on a stable link.
  static std::string s_lastState;
  static bool s_haveBaseline = false;
  if (s_haveBaseline && state == s_lastState)
    return AMLHDMILinkSample::UNCHANGED;

  // These cached flags/mode can report loss, but cannot establish link health.
  // Receiver-sense is deliberately not sampled: its G12B getter programs PHY.
  const bool degraded =
      hpd == "0" || rhpd == "0" ||
      disp_mode.empty() || disp_mode == "null" || disp_mode == "-" || disp_mode == "?";

  CLog::Log(degraded ? LOGWARNING : LOGINFO,
    "AMLUtils::aml_hdmi_link_probe [{}] {}{}",
    ctx, s_haveBaseline ? "link changed -> " : "baseline ", state);

  s_lastState = std::move(state);
  s_haveBaseline = true;
  return AMLHDMILinkSample::CHANGED;
}

// The FORCE_CS value that the playback override last wrote; its LIMIT_CD is always 3 (12bit).
static int s_cd_cs_override = 0;

// Save the user's colour settings and write the playback ones. While an override
// is active, a setting it did not write is a change the user made during playback.
static void aml_override_cd_cs(int force_cs)
{
  const auto advSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  const bool active = advSettings->GetLimitCD() || advSettings->GetForceCS();
  const int user_cs = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS);
  const int user_cd = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD);

  if (!active || user_cs != s_cd_cs_override)
    advSettings->SetForceCSPrevVal(user_cs);
  if (!active || user_cd != 3)
    advSettings->SetLimitCDPrevVal(user_cd);

  s_cd_cs_override = force_cs;
  settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, force_cs);
  settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, 3); // 12bit
}

static void aml_restore_cd_cs(bool keep_hdr10plus_override)
{
  const auto advSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  if (keep_hdr10plus_override && advSettings->GetLimitCD())
  {
    // Only the player-led override ends; its colour gives way to the HDR10+ one.
    if (advSettings->GetForceCS())
    {
      aml_override_cd_cs(3); // 422
      advSettings->SetForceCS(false);
    }
    return;
  }

  if (advSettings->GetLimitCD() || advSettings->GetForceCS())
  {
    // Keep what the user changed during playback.
    if (settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD) == 3)
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, advSettings->GetLimitCDPrevVal());
    if (settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS) == s_cd_cs_override)
      settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, advSettings->GetForceCSPrevVal());

    advSettings->SetLimitCD(false);
    advSettings->SetForceCS(false);
    advSettings->SetLimitCDPrevVal(0);
    advSettings->SetForceCSPrevVal(0);
  }
}

void aml_dv_off(bool skip_hdmi_update, bool restore_vs10_colour)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  aml_dv_backend_invalidate(std::atomic_load(&s_dvPlaybackSession));
  aml_dv_detect_active_area_stop();
  aml_dv_auto_letterbox_watch_stop();

  // change mode and disable.
  CSysfsPath dolby_vision_mode{"/sys/module/amdolby_vision/parameters/dolby_vision_mode"};
  unsigned int existing_mode = dolby_vision_mode.Get<unsigned int>().value();
  CSysfsPath status{"/sys/module/amdolby_vision/parameters/dolby_vision_status"};
  const bool hasStatus = status.Exists();
  // Mode is the requested value. An already requested bypass can still be
  // executing, and a failed status read cannot confirm its completion.
  const bool modeChange = existing_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS ||
                          (hasStatus && aml_is_dv_enable() && status.Get<unsigned int>() != 0);

  CLog::Log(LOGDEBUG, "AMLUtils::{} - mode change [{}], existing mode [{}], this mode [{}]",
    __FUNCTION__, modeChange,
    aml_dv_output_mode_to_string(existing_mode),
    aml_dv_output_mode_to_string(DOLBY_VISION_OUTPUT_MODE_BYPASS));

  CSysfsPath dolby_vision_flags{"/sys/module/amdolby_vision/parameters/dolby_vision_flags"};
  CSysfsPath dolby_vision_ll_policy{"/sys/module/amdolby_vision/parameters/dolby_vision_ll_policy"};
  if (dolby_vision_flags.Exists() && dolby_vision_ll_policy.Exists())
  {
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_RGB_OUTPUT));
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~(FLAG_FORCE_DOVI_LL));
    // FLAG_TOGGLE_FRAME (0x80000000) is a pending-toggle request the kernel
    // sets via dolby_vision_set_toggle_flag(1) and clears once the toggle is
    // consumed in the per-frame processing loop (amdolby_vision.c:7256/7325).
    // If new_dovi_setting.video_width/height stay 0 because frames never
    // started flowing during the prior DV session (typical of stop-then-
    // re-play with HDR10+→DV / VS10 conversions), the consume path never
    // fires and the flag survives across dv_off into the next dv_on. That
    // stuck flag then blocks the next playback's frame-toggle, manifests
    // as FBIO_WAITFORVSYNC_64 returning stale timestamps, and produces the
    // "audio works, picture frozen / HDMI requires power-cycle" symptom
    // reported by multiple testers (see kodi.log signature: fl=2147500037
    // and fl=2147483653 = 0x80000005). Force-clear here so each playback
    // starts with a clean state machine.
    dolby_vision_flags.Set(dolby_vision_flags.Get<unsigned int>().value() & ~FLAG_TOGGLE_FRAME);
    dolby_vision_ll_policy.Set(DOLBY_VISION_LL_DISABLE);
  }

  CSysfsPath amdolby_vision_debug{"/sys/class/amdolby_vision/debug"};
  if (amdolby_vision_debug.Exists()) CSysfsPath("/sys/class/amdolby_vision/debug", "enable_fel 0");

  // Retire the cores while the kernel's DV processing loop can still run.
  // FOLLOW_SOURCE is not an off request: a live HDR10 source can select VS10
  // HDR10, acknowledge the toggle and leave core1 on. Disabling processing
  // then freezes dv_video_on and blocks ordinary HDR/SDR output restoration.
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FORCE_OUTPUT_MODE);
  if (modeChange)
  {
    dolby_vision_mode.Set(DOLBY_VISION_OUTPUT_MODE_BYPASS);
    aml_dv_toggle_frame(DOLBY_VISION_OUTPUT_MODE_BYPASS, hasStatus ? &status : nullptr);
  }
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_enable", "N");

  // Finally reset back to bypass for consistency.
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FORCE_OUTPUT_MODE);
  if (modeChange) CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_mode", DOLBY_VISION_OUTPUT_MODE_BYPASS);
  s_dvModeCached = DOLBY_VISION_OUTPUT_MODE_BYPASS;
  s_guiDvOutputMode.store(DOLBY_VISION_OUTPUT_MODE_BYPASS, std::memory_order_relaxed);

  aml_linux_force_422 = false;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", aml_linux_force_422);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_non_ipt", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_deep_color", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vp_tm", 0);
  // Clear DV-LL HDR10/VSVDB InfoFrame injection flags. aml_dv_on sets these
  // for Player-LED HDR/HDR2 output; without unwinding them, the kernel keeps
  // these module-level enables hot after DV is otherwise off (verified via
  // dv_dump_state across the Ted→Novocaine live-swap repro). Does not by
  // itself flush the HDMI TX's own emit-state, but unblocks that as a next
  // step and removes one source of contradictory signaling.
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll", 'N');
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_hdr10_for_dv_ll_inject_num", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_inject_num", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_vsvdb_payload", std::string{});
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_osdst", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_meta_level_5_subt", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_subtitles", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_xbmc_osd", 0);
  aml_dv_reset_l5_signals();

  // Trigger HDMI TX re-evaluation so kernel applies the new (non-DV) output
  // mode.  Skipped when the caller will immediately re-enable DV (e.g.
  // aml_dv_start restoring IPT for DV_MODE_ON) — the subsequent aml_dv_on
  // handles the HDMI update, and sending an intermediate SDR signal here
  // corrupts the HDMI TX color-space state on some displays.
  if (modeChange && !skip_hdmi_update)
  {
    // Live bypass leaves the decoder open. Release its VS10 colour override
    // before refreshing HDMI, while retaining any native HDR10+ override.
    if (restore_vs10_colour)
      aml_restore_cd_cs(/*keep_hdr10plus_override=*/true);

    aml_dv_display_auto_now();
    const RESOLUTION_INFO res_info = CDisplaySettings::GetInstance().GetResolutionInfo(CDisplaySettings::GetInstance().GetCurrentResolution());
    write_resolution_ini(res_info);
  }

  // Re-write the display mode to force VPP reconfiguration after DV is
  // disabled.  display_auto_now only triggers HDMI TX re-evaluation via
  // amhdmitx0/attr — the VPP pipeline (DAT_CONV, DOLBY_CTRL, HDMI_FMT_CTRL
  // registers) also needs resetting, which the display/mode re-write triggers.
  // Without this, stale VPP state (e.g. 12-bit dither passthrough) persists
  // into SDR output, causing color corruption.
  // Skipped with skip_hdmi_update (DV_MODE_ON) — the display mode re-write
  // may cascade into HDMI TX changes; the subsequent aml_dv_on + display
  // trigger in CreateNewWindow handles VPP reset for that path.
  if (modeChange && !skip_hdmi_update)
  {
    aml_display_mode_round_trip(__FUNCTION__);
  }

  aml_dv_dump_state("dv_off/post");
}

unsigned int aml_dv_dolby_vision_mode()
{
  CSysfsPath dolby_vision_mode{"/sys/module/amdolby_vision/parameters/dolby_vision_mode"};
  return dolby_vision_mode.Get<unsigned int>().value();
}

unsigned int aml_gui_dv_output_mode()
{
  return s_guiDvOutputMode.load(std::memory_order_relaxed);
}

void aml_dv_open(StreamHdrType hdrType, unsigned int bitDepth, AVColorPrimaries colorPrimaries, bool swDecoded,
                 std::shared_ptr<const void> session, StreamHdrType originalSourceHdrType, bool startupBlackout)
{
  // Detect PM4K once at playback start for OSD visibility override.
  // MUST stay above the CDVCoreGuard: GetWindow()/GetProperty() take the gfx
  // context lock / window critsec, which the main thread holds while it takes
  // the DV-core lock (SetVideoResolution -> CreateNewWindow ->
  // aml_dv_display_trigger). Doing this under the guard is an ABBA deadlock —
  // the vlix Back->replay picture freeze.
  CGUIWindow* pm4kHome = CServiceBroker::GetGUI()->GetWindowManager().GetWindow(WINDOW_HOME);
  const bool pm4kActive =
      pm4kHome && !pm4kHome->GetProperty("script.plex.is_active").asString().empty();

  CDVCoreGuard dvlock(__FUNCTION__);
  // Bitstream conversion can replace hints with DV, but cannot turn an
  // HDR10+/VS10 conversion into an authored native-DV source for routing.
  CSysfsPath native_source{"/sys/module/amdolby_vision/parameters/xbmc_dv_source_native"};
  if (native_source.Exists())
    native_source.Set(!swDecoded && originalSourceHdrType == StreamHdrType::HDR_TYPE_DOLBYVISION ? 1u : 0u);
  aml_dv_dump_state("dv_open/pre");
  std::atomic_store(&s_dvPlaybackSession, std::move(session));
  std::atomic_store(&s_dvOutputTransition, std::shared_ptr<AMLDVOutputTransition>{});
  s_dvPlaybackActive = true;
  s_pm4kActive.store(pm4kActive, std::memory_order_relaxed);
  s_dvSourceSdr = (hdrType == StreamHdrType::HDR_TYPE_NONE);

  enum DV_MODE dv_mode(aml_dv_mode());
  CLog::Log(LOGINFO, "AMLUtils::{} - Checking DV for DV mode: [{}], DV type: [{}]", __FUNCTION__, aml_dv_mode_to_string(dv_mode), aml_dv_type_to_string(aml_dv_type()));
  if (dv_mode == DV_MODE_ON || dv_mode == DV_MODE_ON_DEMAND) {

    // Software-decoded content has no AML hardware video layer (VD1): SW frames are
    // composited by GLES into the GUI plane and never reach VD1, which is what the DV
    // core converts. Engaging any VS10 conversion (IPT/HDR10/SDR10) would make the sink
    // de-tunnel plain SDR pixels as Dolby Vision -> magenta/yellow corruption. Force
    // Bypass (DV off) regardless of the VS10 SDR/HDR mapping setting. swDecoded comes
    // straight from the call site (CLinuxRendererGLES = SW/GLES path; AMLCodec = VD1),
    // so it is authoritative even when a background HW title leaves the global decoder
    // flag set. The live VS10 toggle is guarded separately in aml_dv_set_vs10_mode().
    if (swDecoded)
    {
      CLog::Log(LOGINFO, "AMLUtils::{} - software-decoded video, forcing VS10 Bypass (no hardware video layer)", __FUNCTION__);
      if (aml_is_dv_enable())
        aml_dv_off();
      aml_dv_dump_state("dv_open/post(sw_decode_bypass)");
      return;
    }

    // SDR BT.2020 content: bypass VS10 — the DV library assumes SDR is BT.709
    // and can't handle BT.2020 gamut correctly. Bypass preserves original signaling.
    if (hdrType == StreamHdrType::HDR_TYPE_NONE && colorPrimaries == AVCOL_PRI_BT2020)
    {
      CLog::Log(LOGINFO, "AMLUtils::{} - SDR BT.2020 detected, bypassing VS10 to preserve gamut", __FUNCTION__);
      if (aml_is_dv_enable())
        aml_dv_off();
      aml_dv_dump_state("dv_open/post(sdr_bt2020_bypass)");
      return;
    }

    unsigned int vs10_mode = aml_vs10_by_hdrtype(hdrType, bitDepth);

    // First DV engage of a disc session (DV not up yet): engaging here would
    // raise DV at the display mode the GUI is in, and the mode set for the
    // title follows 1-1.5 s later, so the sink would lock twice (into DV at
    // the GUI's mode, then again at the title's). Enable the core now - the
    // decoder sets up DV decoding only when it is enabled - but leave the
    // output in bypass, and switch the output mode in the mode set
    // (aml_dv_engage_deferred_disc).
    // Also when an earlier segment's engage is still deferred (it closed before
    // its mode set): the core is enabled then, but its output is not.
    const bool outputUp = aml_is_dv_enable() && !s_dvDiscDeferred;
    const auto owner = std::atomic_load(&s_dvPlaybackSession);
    // Preserve ordinary VS10, always-on DV and unmasked startup behavior. Native
    // DV with blackout can use the disc path without holding DV across closes.
    const bool nativeStartup = startupBlackout && owner &&
                               hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                               originalSourceHdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                               (vs10_mode == DOLBY_VISION_OUTPUT_MODE_IPT ||
                                vs10_mode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL);
    const bool defer = vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS && (s_dvDiscHold || nativeStartup) &&
                       dv_mode == DV_MODE_ON_DEMAND && !outputUp;
    if (defer)
    {
      s_dvDiscDeferred = true;
      s_dvDiscDeferredMode = vs10_mode;
      s_dvDiscDeferredSinceMs = aml_steady_ms();
      if (owner)
        std::atomic_store(&s_dvOutputTransition,
                          std::make_shared<AMLDVOutputTransition>(owner, vs10_mode));
      CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_policy", DOLBY_VISION_FORCE_OUTPUT_MODE);
      CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_enable", "Y");
      CLog::Log(LOGINFO, "AMLUtils::{} - DV output mode [{}] deferred to the mode set",
                __FUNCTION__, aml_dv_output_mode_to_string(vs10_mode));
    }
    else
    {
      s_dvDiscDeferred = false;
      s_dvDiscDeferredSinceMs = 0;
      if (vs10_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS)
        vs10_mode = aml_dv_on(vs10_mode);
      else if (aml_is_dv_enable()) // DV BYPASS, and it is on - then switch it off.
        aml_dv_off();
    }

    bool content_is_dv(hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);
    CLog::Log(LOGINFO, "AMLUtils::{} - DV is [{}], requested with vs10 mode: [{}], set for: [{}]",  __FUNCTION__, aml_is_dv_enable(), aml_dv_output_mode_to_string(vs10_mode), content_is_dv ? "content" : "mapping");
  }
  aml_dv_dump_state("dv_open/post");
}

void aml_dv_clear_source_native(const std::shared_ptr<const void>& session)
{
  if (!session)
    return;

  CDVCoreGuard dvlock(__FUNCTION__);
  if (session != std::atomic_load(&s_dvPlaybackSession))
    return;
  CSysfsPath native_source{"/sys/module/amdolby_vision/parameters/xbmc_dv_source_native"};
  if (native_source.Exists())
    native_source.Set(0u);
  CLog::Log(LOGINFO, "AMLUtils::{} - HDR10+ conversion replaces the title's Dolby Vision", __FUNCTION__);
}

void aml_dv_close()
{
  // Stop the auto-letterbox watcher unconditionally, before the DV_MODE_ON
  // early-return below: it's normally only reached as a side effect of
  // aml_dv_off(), which that branch deliberately skips (see comment below),
  // leaving the watcher thread running past a playback that has already
  // closed. Called outside CDVCoreGuard here: the watcher's poll loop
  // doesn't need the DV-core lock, and joining a thread under that lock
  // risks deadlock if it ever did.
  aml_dv_auto_letterbox_watch_stop();

  CDVCoreGuard dvlock(__FUNCTION__);
  // Clear provenance before every early-return/held-GUI route. The existing
  // admitted close owner and DV-core guard serialize this with the next open.
  CSysfsPath native_source{"/sys/module/amdolby_vision/parameters/xbmc_dv_source_native"};
  if (native_source.Exists())
    native_source.Set(0u);
  aml_dv_dump_state("dv_close/pre");
  std::atomic_store(&s_dvPlaybackSession, std::shared_ptr<const void>{});
  std::atomic_store(&s_dvOutputTransition, std::shared_ptr<AMLDVOutputTransition>{});
  s_dvPlaybackActive = false;
  s_pm4kActive.store(false, std::memory_order_relaxed);

  // DV_MODE_ON: leave DV enabled in its current output mode.  This avoids
  // costly HDMI mode-switch cycles (off->IPT->playback-mode) during live-TV
  // channel changes where a new aml_dv_open() follows immediately.
  // IPT is restored for the GUI by the Player.OnStop announcement handler
  // in CDolbyVisionAML when playback truly ends.
  if (aml_dv_mode() == DV_MODE_ON)
  {
    aml_dv_dump_state("dv_close/post(dv_mode_on_skip)");
    return;
  }

  // Disc session: the same, for the segment swaps of a Blu-ray. Each swap
  // closes the decoder; switching DV off there sends the sink DV -> SDR and
  // the next segment's aml_dv_open() back to DV within a few hundred ms, a
  // double HDMI re-lock that was seen to leave the sink at "no signal" until
  // the next mode set. A next segment whose output mode differs still
  // switches in its own aml_dv_open(). aml_dv_set_disc_hold(false) releases.
  if (s_dvDiscHold && aml_dv_mode() == DV_MODE_ON_DEMAND)
  {
    // A deferred first engage stays pending: a short first segment can close
    // before its mode set, and the next one takes the deferral over.
    // What aml_dv_off() would stop: the next segment may not restart the
    // active-area detect, and its L5 values must not carry over.
    aml_dv_detect_active_area_stop();
    aml_dv_dump_state("dv_close/post(disc_hold_skip)");
    return;
  }

  s_dvDiscDeferred = false;
  s_dvDiscDeferredSinceMs = 0;

  // On Demand mode with active SDR output state:
  // Avoid shutting down the DV pipeline on playback stop when the core is
  // currently running in an SDR-ish output mode, preventing unnecessary
  // HDMI mode switches/blinks when returning to the SDR GUI.
  if (aml_dv_mode() == DV_MODE_ON_DEMAND && aml_is_dv_enable())
  {
    // Ensure this optimization is opt-in via a setting to protect VS10-only / non-DV setups
    bool keep_sdr_state = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_KEEP_SDR_STATE);

    int current_dv_mode = aml_dv_dolby_vision_mode();
    if (keep_sdr_state && (current_dv_mode == DOLBY_VISION_OUTPUT_MODE_SDR10 || current_dv_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS))
    {
      // What aml_dv_off() would stop: the active-area detect must not keep
      // running in the GUI, and its L5 values must not carry over.
      aml_dv_detect_active_area_stop();
      aml_dv_dump_state("dv_close/post(dv_mode_on_demand_sdr_skip)");
      return;
    }
  }

  if (aml_is_dv_enable())
    aml_dv_off();
  aml_dv_dump_state("dv_close/post");
}

void aml_dv_set_disc_hold(bool hold)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (hold)
  {
    s_dvDiscHold = aml_dv_mode() == DV_MODE_ON_DEMAND;
    CLog::Log(LOGINFO, "AMLUtils::{} - disc session DV hold {}", __FUNCTION__,
              s_dvDiscHold ? "on" : "off (DV mode is not on demand)");
    return;
  }

  const bool wasHeld = s_dvDiscHold;
  s_dvDiscHold = false;
  if (!wasHeld)
    return; // A non-disc startup can also own a deferred output transition.
  std::atomic_store(&s_dvOutputTransition, std::shared_ptr<AMLDVOutputTransition>{});
  s_dvDiscDeferred = false;
  s_dvDiscDeferredSinceMs = 0;

  // The last decoder may have closed under the hold, leaving DV on for the GUI.
  // A decoder still open switches it off in its own aml_dv_close(). Not only
  // on demand: a mode changed to off mid-disc would otherwise leave DV on, as
  // aml_dv_open() does nothing in that mode. Mode on keeps it for the GUI.
  const bool release = !s_dvPlaybackActive && aml_dv_mode() != DV_MODE_ON &&
                       aml_is_dv_enable();
  CLog::Log(LOGINFO, "AMLUtils::{} - disc session DV hold released{}", __FUNCTION__,
            release ? ", switching DV off" : "");
  if (release)
  {
    aml_dv_off();
    aml_dv_dump_state("disc_hold/release");
  }
}

void aml_dv_cancel_deferred_session(const std::shared_ptr<const void>& session)
{
  auto expected = session;
  std::atomic_compare_exchange_strong(&s_dvPlaybackSession, &expected,
                                     std::shared_ptr<const void>{});
  auto transition = std::atomic_load(&s_dvOutputTransition);
  if (transition && transition->session == session)
    std::atomic_compare_exchange_strong(&s_dvOutputTransition, &transition,
                                       std::shared_ptr<AMLDVOutputTransition>{});
}

bool aml_dv_output_transition_pending(const std::shared_ptr<const void>& session)
{
  const auto transition = std::atomic_load(&s_dvOutputTransition);
  return session && transition && transition->session == session;
}

void aml_dv_complete_output_transition(const std::shared_ptr<const void>& session)
{
  auto transition = std::atomic_load(&s_dvOutputTransition);
  if (session && transition && transition->session == session && transition->programmed.load())
    std::atomic_compare_exchange_strong(&s_dvOutputTransition, &transition,
                                       std::shared_ptr<AMLDVOutputTransition>{});
}

void aml_dv_begin_startup_output_transition(const std::shared_ptr<const void>& session,
                                          bool startupBlackout)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (!startupBlackout || !session || session != std::atomic_load(&s_dvPlaybackSession))
    return;

  // An applied first frame can precede the fullscreen refresh switch even in
  // Bypass/SDR. Gate it on display completion without DV programming, retaining
  // any native-DV transition already established by aml_dv_open().
  auto transition = std::make_shared<AMLDVOutputTransition>(
      session, DOLBY_VISION_OUTPUT_MODE_BYPASS);
  transition->programmed = true;
  std::shared_ptr<AMLDVOutputTransition> expected;
  std::atomic_compare_exchange_strong(&s_dvOutputTransition, &expected, transition);
}

bool aml_dv_deferred_disc_pending(const std::shared_ptr<const void>& session, bool staleOnly)
{
  if (!session || session != std::atomic_load(&s_dvPlaybackSession))
    return false;
  const int64_t since = s_dvDiscDeferredSinceMs.load();
  return since != 0 && (!staleOnly || aml_steady_ms() - since >= 3000);
}

void aml_dv_engage_deferred_disc(bool atModeSet, const std::shared_ptr<const void>& session)
{
  CDVCoreGuard dvlock(__FUNCTION__);
  // The admitted window mode-set owns current display state. A renderer must
  // instead match the original decoder identity carried by its picture.
  if (!atModeSet && (!session || session != std::atomic_load(&s_dvPlaybackSession)))
    return;
  if (!s_dvDiscDeferred)
    return;
  // Between two segments (no decoder open) it stays pending for the next one;
  // that segment's aml_dv_open() re-arms the last-resort timer.
  if (!s_dvPlaybackActive)
  {
    s_dvDiscDeferredSinceMs = 0;
    return;
  }
  s_dvDiscDeferred = false;
  s_dvDiscDeferredSinceMs = 0;
  if (!aml_is_dv_enable())
    return;

  CLog::Log(LOGINFO, "AMLUtils::{} - engaging DV output mode [{}] {}", __FUNCTION__,
            aml_dv_output_mode_to_string(s_dvDiscDeferredMode),
            atModeSet ? "before the mode set" : "without a mode set");
  s_dvEngagingAtModeSet = atModeSet;
  try
  {
    aml_dv_on(s_dvDiscDeferredMode);
  }
  catch (...)
  {
    s_dvEngagingAtModeSet = false;
    throw;
  }
  s_dvEngagingAtModeSet = false;
  const auto transition = std::atomic_load(&s_dvOutputTransition);
  if (transition && transition->session == std::atomic_load(&s_dvPlaybackSession))
    transition->programmed = true;
  aml_dv_dump_state("disc_deferred/engaged");
}

void aml_dv_engage_stale_deferred_disc(const std::shared_ptr<const void>& session)
{
  if (!aml_dv_deferred_disc_pending(session, true))
    return;
  CLog::Log(LOGINFO, "AMLUtils::{} - no mode set within 3000 ms", __FUNCTION__);
  aml_dv_engage_deferred_disc(false, session);
}

bool aml_dv_playback_active()
{
  return s_dvPlaybackActive;
}

void aml_dv_set_osd_max(int max)
{
  // Set the OSD DV graphic max.
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", max);
}

void aml_dv_set_osd_brightness(int nits)
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", nits);
}

void aml_dv_set_hdr10_osd_brightness(int nits)
{
  CSysfsPath("/sys/module/amdolby_vision/parameters/dv_graphic_blend_test", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_graphic_max", nits);
}

int aml_dv_sdr_boost_param()
{
  // Resolve the SDR brightness boost settings to the kernel param value:
  // Off -> 0, Auto -> 1 (kernel caps at the content's MaxCLL), Manual ->
  // the assumed source peak in nits from the sub-slider.
  int mode = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_BOOST);
  if (mode == 2)
    return settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_SRC_MAX_NITS);
  return mode;
}

// "HDR10 curve" list: 0 static RPU, 1 static RPU + per-picture L1 (CB1),
// 2 scene peak meter. Every other option of the newer backend is fixed
// in aml_dv_set_sdr_new_backend().
int aml_dv_hdr10_curve()
{
  const int curve =
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND_HDR10_CURVE);
  return (curve >= DV_HDR10_CURVE_STATIC && curve <= DV_HDR10_CURVE_METER)
             ? curve
             : DV_HDR10_CURVE_STATIC_CB1;
}

// HDR10 to SDR on the newer backend with the measured scene peak option: the
// codec then turns on the decoder's double write and runs CAMLPeakMeter.
bool aml_dv_hdr10_meas_peak_wanted()
{
  const int vs10 = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
         aml_dv_hdr10_curve() == DV_HDR10_CURVE_METER &&
         (vs10 == 3 || vs10 == 4) &&
         CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_new_hdr10_meas_peak").Exists();
}

// HDR10 to SDR on the newer backend with the static RPU option: the bitstream
// converter adds one constant Dolby Vision RPU to every frame. The stream then
// takes the DV route, so DV sources must go to SDR too, or the output would change.
bool aml_dv_hdr10_static_rpu_wanted()
{
  const int vs10 = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10);
  const int vs10dv = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
         aml_dv_hdr10_curve() != DV_HDR10_CURVE_METER &&
         (vs10 == 3 || vs10 == 4) && (vs10dv == 3 || vs10dv == 4) &&
         (aml_dv_type() != DV_TYPE_DISPLAY_LED);
}

// cb1 on top of the HDR10 static RPU: the HEVC decoder measures each picture
// ahead of display (cb1_meas) and the kernel puts that L1 into the static
// RPU by pts (xbmc_dv_cb1_l1). Missing nodes = stock modules, nothing to do.
bool aml_dv_hdr10_cb1_wanted()
{
  return aml_dv_hdr10_static_rpu_wanted() &&
         aml_dv_hdr10_curve() == DV_HDR10_CURVE_STATIC_CB1 &&
         CSysfsPath("/sys/module/amvdec_h265/parameters/cb1_meas").Exists() &&
         CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_cb1_l1").Exists();
}

// The kernel answers Y while per-picture L1 reaches the static RPU (hit or hold).
// GUI accessor: reads the decoder-sampled cache only.
bool aml_dv_cb1_active()
{
  return s_dvCb1Active.load(std::memory_order_acquire);
}

// The per-picture L1 the kernel last put into the static RPU (12-bit PQ), for
// the player process info: Kodi only sees the static L1 it generated itself.
// False unless CB1 drives the static RPU of the current playback.
bool aml_dv_cb1_l1(uint16_t& minPq, uint16_t& maxPq, uint16_t& avgPq)
{
  const uint64_t l1 = s_dvCb1L1.load(std::memory_order_acquire);
  if (!(l1 >> 48) || !s_dvStaticRpu.load(std::memory_order_acquire))
    return false;
  minPq = static_cast<uint16_t>(l1 >> 32);
  maxPq = static_cast<uint16_t>(l1 >> 16);
  avgPq = static_cast<uint16_t>(l1);
  return true;
}

// Same static RPU for HDR10+: its per-scene metadata is dropped instead of
// being converted to a per-scene Dolby Vision RPU.
bool aml_dv_hdr10plus_static_rpu_wanted()
{
  return aml_dv_hdr10_static_rpu_wanted() &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND_HDR10PLUS_STATIC);
}

// Dolby Vision to SDR on the newer backend with the static trim option: the kernel
// adds the 100-nit trim to metadata without one (xbmc_dv_new_static_trim).
bool aml_dv_static_trim_wanted()
{
  const int vs10dv = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
         aml_dv_hdr10_curve() != DV_HDR10_CURVE_METER &&
         (vs10dv == 3 || vs10dv == 4) && (aml_dv_type() != DV_TYPE_DISPLAY_LED);
}

void aml_dv_set_sdr_new_backend(bool enable, bool staticTrim)
{
  // Fixed since the "HDR10 curve" list: every VS10 source but pure SDR (which
  // stays on the original library), mastering peak, 0-nit HDR10/HDR10+ source
  // black.
  CSysfsPath route{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_sdr_route"};
  if (route.Exists())
    route.Set(enable ? 1u : 0u);
  CSysfsPath vs10{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_vs10_route"};
  if (vs10.Exists())
    vs10.Set(enable && !s_dvSourceSdr ? 1u : 0u);
  CSysfsPath black0{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_src_black0"};
  if (black0.Exists())
    black0.Set(enable ? 1u : 0u);
  // Same 100-nit trim as the HDR10 static RPU, added kernel-side to DV metadata
  // that has none (converted HDR10+, RPUs made without a trim pass).
  CSysfsPath trim{"/sys/module/amdolby_vision/parameters/xbmc_dv_new_static_trim"};
  if (trim.Exists())
    trim.Set(enable && staticTrim ? 1u : 0u);
}

void aml_dv_set_sdr_keep_ext(bool keep)
{
  // VS10 DV->SDR: keep the source's L1/L2 extension metadata so the DV
  // library does per-shot dynamic display management with the colorist's
  // SDR trims, instead of the static tone curve the avdvplus R8 strip
  // leaves behind.
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_sdr_keep_ext", keep ? 1 : 0);
}

void aml_dv_set_sdr_source_max_nits(int value)
{
  // VS10 ->SDR brightness boost: cap the source's declared peak luminance
  // (DV source_max_pq / HDR10 mastering peak) kernel-side before the DV
  // library tone-maps, so it compresses less and lifts the SDR output.
  // Content brighter than the cap clips. 0 = off, 1 = auto (content
  // MaxCLL), >= 100 = manual nits. This is the working lever for dim VS10
  // SDR output - the *->SDR column of dolby_vision_target_lum_max is
  // ignored by the DV library (proven on-device, 10 vs 4000 identical).
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_dv_sdr_src_max_nits", value);
}

void aml_dv_set_target_min_lum(int value)
{
  // Target display min luminance for the VS10 tone curve, 0.0001 nit
  // units. Amlogic's stock 50 (0.005 nits) floors PQ output black at
  // 10-bit code ~77 — visible black crush below code ~80 (github #83).
  // Default 1 (0.0001 nits) keeps the floor at PQ code ~65, one step
  // above reference black.
  CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_target_min", value);
}

bool aml_is_dv_enable()
{
  CSysfsPath dolby_vision_enable{"/sys/module/amdolby_vision/parameters/dolby_vision_enable"};
  return (dolby_vision_enable.Exists() && StringUtils::EqualsNoCase(dolby_vision_enable.Get<std::string>().value(), "Y"));
}

// Round-trip /sys/class/display/mode through sysfs to nudge the kernel
// display driver (re-applying the current mode re-asserts driver state).
// CRITICAL: if the read returns "null" — we landed in the brief window
// between aml_set_display_resolution's intermediate "null" write and its
// target write — never write "null" BACK. That re-assertion is what
// locks the display engine modeless and produces the vlix-class freeze.
// Recover via s_lastDisplayMode (the last canonical target we wrote)
// instead. If we have nothing to recover to (first call before any
// target was ever written), skip the write entirely.
static void aml_reapply_native_gui_osd(const char* fn);

static void aml_display_mode_round_trip(const char* fn)
{
  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (!display_mode.Exists()) return;
  const std::string cur = display_mode.Get<std::string>().value_or("");
  if (cur != "null" && !cur.empty())
  {
    display_mode.Set(cur);
    aml_reapply_native_gui_osd(fn);
    return;
  }
  std::lock_guard<std::mutex> lk(s_lastDisplayModeMutex);
  if (!s_lastDisplayMode.empty() && s_lastDisplayMode != "null")
  {
    CLog::Log(LOGWARNING,
              "AMLUtils::{} - display/mode read as '{}' during round-trip, "
              "recovering to last-known [{}] instead of re-asserting null",
              fn, cur.empty() ? "(empty)" : cur, s_lastDisplayMode);
    display_mode.Set(s_lastDisplayMode);
    aml_reapply_native_gui_osd(fn);
  }
  else
  {
    CLog::Log(LOGWARNING,
              "AMLUtils::{} - display/mode read as '{}' during round-trip, "
              "no last-known mode to recover to; skipping write",
              fn, cur.empty() ? "(empty)" : cur);
  }
}

void aml_dv_display_trigger()
{
  CDVCoreGuard dvlock(__FUNCTION__);
  if (aml_is_dv_enable()) {
    aml_display_mode_round_trip(__FUNCTION__);

    // Opt-in (Player-LED projectors): re-assert the VS10/HDR output AFTER the
    // resolution switch has landed. At playback start aml_dv_on() configures
    // the HDR10/VS10 output while still at the GUI resolution; the panel then
    // switches to the playback resolution and nothing re-applies the DV config
    // at the final mode, leaving the HDR signaling (AVI/DRM/VSIF) inconsistent.
    // Some projectors with auto dynamic-range detection then flip-flop SDR<->HDR
    // continuously. Re-asserting here reproduces what a manual VS10 mode toggle
    // does (which is the known on-device workaround). Covers the Player-LED
    // output modes that get configured at the GUI resolution: IPT (DoVi) and
    // HDR10/SDR10/SDR8 (VS10 conversion). Excludes native-DV tunnel
    // (IPT_TUNNEL = Display-LED) — a DV TV handles DV signaling robustly and
    // doesn't exhibit the projector auto-DR flip, so it neither needs nor
    // should get an extra DV re-assert. (The setting is also only visible for
    // Player-LED, so this is belt-and-suspenders for a Player-LED->Display-LED
    // switch with the value left enabled.)
    if (settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_REASSERT_AFTER_MODESWITCH)) {
      unsigned int mode = aml_dv_dolby_vision_mode();
      if (mode != DOLBY_VISION_OUTPUT_MODE_BYPASS &&
          mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
      {
        CLog::Log(LOGDEBUG, "AMLUtils::{} - reassert-after-modeswitch: re-asserting VS10/HDR output [{}] at final resolution",
                  __FUNCTION__, aml_dv_output_mode_to_string(mode));
        aml_dv_on(mode, /*force_hdmi=*/true);
      }
    }
  }
}

void aml_hdr10plus_vsif_hold(bool hold)
{
  CSysfsPath p{"/sys/module/hdmitx20/parameters/hdr10plus_vsif_hold"};
  if (p.Exists())
    p.Set(hold ? 1 : 0);
}

void aml_dv_display_auto_now()
{
  // Refresh HDMI using the existing attributes and current DV transport policy.
  CSysfsPath attr{"/sys/class/amhdmitx/amhdmitx0/attr"};
  if (attr.Exists()) attr.Set("now");
}

// Serializes aml_dv_start() and aml_dv_wait_for_pipeline() so EGL context
// recreation doesn't race with DV pipeline restoration.
static std::mutex s_dvStartMutex;

// Body of aml_dv_start(). Caller must hold BOTH s_dvStartMutex and
// s_dvCoreMutex (ordering: start -> core, never the reverse).
static void _dv_start_locked()
{
  if (aml_is_dv_enable())
  {
    unsigned int mode = aml_dv_dolby_vision_mode();
    if (mode != DOLBY_VISION_OUTPUT_MODE_IPT && mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL)
    {
      // The kernel needs the full Bypass toggle + disable cycle to set
      // mode_changed and CP_FLAG_CHANGE_ALL for proper register updates.
      // For DV_MODE_ON, skip the display_auto_now in aml_dv_off — it sends
      // an intermediate SDR signal that corrupts HDMI TX color-space on
      // some displays.  aml_dv_on(IPT) below handles its own HDMI update.
      aml_dv_off(/*skip_hdmi_update=*/aml_dv_mode() == DV_MODE_ON);

      if (aml_dv_mode() == DV_MODE_ON)
        aml_dv_on(DOLBY_VISION_OUTPUT_MODE_IPT);
    }
    // else: already IPT/IPT_TUNNEL -- nothing to switch, avoids an
    // unnecessary DV off/on cycle.
  }
  else if (aml_dv_mode() == DV_MODE_ON)
  {
    aml_dv_on(DOLBY_VISION_OUTPUT_MODE_IPT);
  }

  // Always re-apply the configured GUI OSD max luminance LAST, after any
  // mode switch above -- not before it. aml_dv_on() itself re-applies the
  // "DV OSD peak brightness" (nits) setting to the very same shared
  // dolby_vision_graphic_max kernel parameter whenever it (re-)engages IPT
  // (see its "mode != SDR10 && mode != SDR8" branch, which IPT falls into),
  // so resetting the GUI luminance *before* calling aml_dv_on() above got
  // immediately clobbered by that call whenever an actual mode switch was
  // needed -- only the (very common) already-IPT case, which skips
  // aml_dv_on() entirely above, was unaffected. This is why the previous fix
  // still showed inconsistent GUI luminance after stopping playback,
  // depending on whether a mode switch happened to be needed at that moment.
  if (aml_dv_mode() == DV_MODE_ON)
    aml_dv_reset_osd_max();
}

void aml_dv_start()
{
  std::lock_guard<std::mutex> lock(s_dvStartMutex);
  // Ordering: s_dvStartMutex -> s_dvCoreMutex (never the reverse). The nested
  // aml_dv_off()/aml_dv_on() inside re-acquire s_dvCoreMutex recursively.
  CDVCoreGuard dvlock(__FUNCTION__);
  aml_dv_apply_graphics_stability();
  aml_dv_apply_source_format();
  _dv_start_locked();
}

bool aml_dv_restore_gui_ipt(const char* reason)
{
  std::lock_guard<std::mutex> lock(s_dvStartMutex);
  CDVCoreGuard dvlock(__FUNCTION__);

  // Re-validate UNDER the DV-core lock. The callers (Player.OnStop
  // announcement handler, CWinSystemAmlogicGLESContext::SetFullScreen) used
  // to evaluate these conditions unlocked and then call aml_dv_start(): a
  // concurrent aml_dv_open() winning the race between check and cycle
  // re-created the mid-playback off->Bypass->on corruption (gray/green /
  // black output) through a narrower window than the one 123ad70121 closed,
  // and a restore queued behind a codec-thread close/reopen executed stale
  // instead of no-oping. Holding the lock across check+cycle makes the
  // decision and the action atomic: a restore that lost the race to a new
  // playback sees playback-active under the lock and skips.
  if (aml_dv_mode() != DV_MODE_ON || !aml_is_dv_enable() || aml_dv_playback_active())
  {
    CLog::Log(LOGDEBUG,
              "AMLUtils::{} - [{}] skip: DV state changed while queued "
              "(mode/enable/playback-active)",
              __FUNCTION__, reason);
    return false;
  }

  unsigned int mode = aml_dv_dolby_vision_mode();
  bool needs_mode_switch = mode != DOLBY_VISION_OUTPUT_MODE_IPT &&
                            mode != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;

  if (needs_mode_switch)
    CLog::Log(LOGINFO, "AMLUtils::{} - [{}] restoring GUI IPT (from mode {})",
              __FUNCTION__, reason, aml_dv_output_mode_to_string(mode));
  else
    // Already in a GUI-suitable output mode — no mode switch needed, but
    // _dv_start_locked() still re-applies the OSD max luminance that
    // playback may have relaxed.
    CLog::Log(LOGDEBUG, "AMLUtils::{} - [{}] already IPT, re-applying OSD max luminance only",
              __FUNCTION__, reason);

  _dv_start_locked();
  return needs_mode_switch;
}

void aml_dv_wait_for_pipeline()
{
  // Block until any in-progress aml_dv_start() completes. Called from
  // CreateNewWindow to prevent EGL surface creation while the DV pipeline
  // is transitioning through Bypass mode (causes color corruption).
  const auto t0 = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(s_dvStartMutex);
  const auto waitMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - t0).count();
  if (waitMs > 50)
    CLog::Log(LOGWARNING,
              "AMLUtils::{} - blocked {}ms behind an in-flight DV start/restore",
              __FUNCTION__, waitMs);
}

void aml_dv_set_subtitles(bool visible)
{
  int val = visible ? 1 : 0;
  if (val != s_lastSubtitles)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_subtitles", val);
    s_lastSubtitles = val;
  }
}

// Published by the render thread. Disc navigation graphics are OSD, independent
// of the user's subtitle enable/active-area policy.
static std::atomic_bool s_discMenuVisible{false};

void aml_set_disc_menu_visible(bool visible)
{
  s_discMenuVisible.store(visible, std::memory_order_relaxed);
}

void aml_dv_set_xbmc_osd(bool playerDebugVisible)
{
  auto &wm = CServiceBroker::GetGUI()->GetWindowManager();
  CGUIWindow* home = wm.GetWindow(WINDOW_HOME);

  bool osd_active;
  if (s_pm4kActive.load(std::memory_order_relaxed) && home)
  {
    osd_active = home->GetProperty("script.plex.osd_active").asString() == "1";
  }
  else
  {
    // Codec logos are not dialogs or the video menu, so a skin flags them via
    // skin.codeclogosonscreen while they are on screen. A skin that does so also
    // sets skin.codeclogososd once (at Home load) to opt out of the blunt
    // AVChangeExtended fallback, which otherwise zeroes L5 for the whole av.change
    // window on every DV start regardless of logos. Skins that don't set it keep
    // the old behavior — backward compatible.
    const bool codecLogosOnScreen =
        home && home->GetProperty("skin.codeclogosonscreen").asString() == "1";
    const bool skinHandlesOsd =
        home && home->GetProperty("skin.codeclogososd").asString() == "1";
    osd_active = wm.HasVisibleDialog() ||
                 wm.IsWindowVisible(WINDOW_VIDEO_MENU) ||
                 codecLogosOnScreen ||
                 (!skinHandlesOsd && CServiceBroker::GetDataCacheCore().GetAVChangeExtended());
  }

  // Startup detection uses a native modeless dialog, including during PM4K
  // playback where the addon's OSD property otherwise overrides native dialogs.
  const CGUIWindow* progress = wm.GetWindow(WINDOW_DIALOG_EXT_PROGRESS);
  const bool detectorProgressVisible =
      progress && wm.IsWindowVisible(WINDOW_DIALOG_EXT_PROGRESS) &&
      !progress->GetProperty("activeareastartup").asString().empty();
  const bool processInfoVisible = wm.IsWindowVisible(WINDOW_DIALOG_PLAYER_PROCESS_INFO);
  int val = (osd_active || processInfoVisible || playerDebugVisible || detectorProgressVisible ||
             s_discMenuVisible.load(std::memory_order_relaxed)) ? 1 : 0;
  if (val != s_lastOsd)
  {
    CSysfsPath("/sys/module/amdolby_vision/parameters/dolby_vision_xbmc_osd", val);
    s_lastOsd = val;
    aml_dv_dump_state(val ? "xbmc_osd/on" : "xbmc_osd/off");
  }
}

bool aml_dv_use_active_area()
{
  // s_dvModeCached avoids per-frame sysfs reads (updated by aml_dv_on/off).
  // Settings are read live so toggling between playbacks takes effect immediately.
  return s_dvModeCached == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5) &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_RESTRICT_SUBS_ACTIVE_AREA);
}

int aml_dv_l5_subs_signal_mode()
{
  if (s_dvModeCached != DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL ||
      !settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5))
    return 0;
  return settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_SIGNAL_SUBS);
}

bool aml_dv_active_area_detection_requested()
{
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5) &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DETECT_ACTIVE_AREA) &&
         !aml_dv_l5_override_active();
}

bool aml_dv_detect_active_area_enabled()
{
  return s_dvModeCached == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL &&
         aml_dv_active_area_detection_requested();
}

static bool aml_dv_live_l5_output(const std::shared_ptr<const void>& session)
{
  if (!session || session != std::atomic_load(&s_dvPlaybackSession))
    return false;

  // The decoder needs its private luma surface at open, before the display
  // mode set can engage TV-led output for a blacked-out On Demand startup.
  const auto transition = std::atomic_load(&s_dvOutputTransition);
  const bool pendingTVLed = transition && transition->session == session &&
      !transition->programmed.load() &&
      (transition->requestedMode == DOLBY_VISION_OUTPUT_MODE_IPT ||
       transition->requestedMode == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) &&
      aml_dv_type() == DV_TYPE_DISPLAY_LED &&
      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) == 0;
  return (pendingTVLed || aml_gui_dv_output_mode() == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL) &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_STD_SOURCE_LEVEL_5);
}

bool aml_dv_live_frame_l5_eligible(const std::shared_ptr<const void>& session)
{
  return aml_dv_live_l5_output(session) && aml_dv_active_area_detection_requested();
}

// Only request per-picture measurements. File scans and missing L5 fill
// remain controlled by the active-area detection setting.
bool aml_dv_live_l5_clamp_eligible(const std::shared_ptr<const void>& session)
{
  return aml_dv_l5_clamp_requested() && aml_dv_live_l5_output(session) &&
         settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5) &&
         !aml_dv_l5_override_active();
}

/* Parse the override setting into (active, top, bottom, left, right).
 * "active" means the user has set a value — including "0,0,0,0", which
 * is a legitimate override meaning "treat the stream as having no bars".
 * Empty / unparseable = inactive (use whatever the stream's L5 says). */
static bool _l5_override_parse(uint16_t& top, uint16_t& bottom,
                               uint16_t& left, uint16_t& right)
{
  const std::string s =
      settings()->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_OVERRIDE);
  if (s.empty()) return false;
  unsigned int t = 0, b = 0, l = 0, r = 0;
  if (std::sscanf(s.c_str(), "%u,%u,%u,%u", &t, &b, &l, &r) != 4) return false;
  if (t > 0xFFFF || b > 0xFFFF || l > 0xFFFF || r > 0xFFFF) return false;
  top    = static_cast<uint16_t>(t);
  bottom = static_cast<uint16_t>(b);
  left   = static_cast<uint16_t>(l);
  right  = static_cast<uint16_t>(r);
  return true;
}

bool aml_dv_l5_override_active()
{
  uint16_t t = 0, b = 0, l = 0, r = 0;
  return _l5_override_parse(t, b, l, r);
}

bool aml_dv_get_l5_override(uint16_t& top, uint16_t& bottom, uint16_t& left, uint16_t& right)
{
  return _l5_override_parse(top, bottom, left, right);
}

/* ---- Auto-letterbox L5 for cropped (non-16:9) content ---------------------
 * When a Dolby Vision encode has its black bars cropped off (e.g. 3840x1600),
 * the player pads it back to a 16:9 output and a DV positive-lift trim would
 * raise those added bars to grey. We synthesise the L5 active-area offsets from
 * the coded aspect (matching R9 / the TV's internal player) and push them
 * through the override channel (xbmc_override_l5_* + force) so the DV core masks
 * the bars black. Pure geometry — no file scan, the detector is never engaged. */
static CAMLNativeWorker s_autoLbWorker;
static std::shared_ptr<std::atomic<bool>> s_autoLbGeneration = std::make_shared<std::atomic<bool>>(false);
static std::atomic<int> s_autoLbWidth{0};
static std::atomic<int> s_autoLbHeight{0};
static std::atomic<bool> s_autoLbNativeDV{false};
/* Cleared by the plausibility watch below when the stream's source L5 turns out
 * to already account for the crop — adding our gap on top would double the bars,
 * so the override goes back to replacing rather than composing. */
static std::atomic<bool> s_autoLbAdditive{true};

void aml_dv_set_active_area_geometry(int width, int height, bool nativeDV)
{
  // Invalidate the old run before publishing a replacement stream's geometry.
  std::atomic_load(&s_autoLbGeneration)->store(true);
  s_autoLbWidth.store(width);
  s_autoLbHeight.store(height);
  s_autoLbNativeDV.store(nativeDV);
  /* New stream — the previous one's verdict must not carry over. */
  s_autoLbAdditive.store(true);
  std::atomic_store(&s_autoLbGeneration, std::make_shared<std::atomic<bool>>(false));
}

/* Compute the synthesised L5 offsets for the current stream. Returns false (and
 * leaves outputs 0) when the auto-letterbox path should not react: not native
 * DV, the feature or L5 disabled, a manual override is set (it wins), unknown
 * geometry, or the coded frame is ~16:9 (nothing to mask). */
static bool _auto_letterbox_geometry(uint16_t& top, uint16_t& bottom,
                                     uint16_t& left, uint16_t& right)
{
  top = bottom = left = right = 0;
  if (!s_autoLbNativeDV.load())
    return false;
  /* Stands on its own — intentionally NOT gated on the L5 master setting. */
  if (!settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_L5_AUTO_LETTERBOX))
    return false;
  if (aml_dv_l5_override_active()) /* manual per-folder override wins */
    return false;

  const int w = s_autoLbWidth.load();
  const int h = s_autoLbHeight.load();
  if (w <= 0 || h <= 0)
    return false;

  /* Gap needed to reach 16:9 at the coded width/height; one pair is non-zero.
   * E.g. 3840x1600 -> refH=2160, tbGap=(2160-1600)/2=280 (matches R9). */
  const int refH = w * 9 / 16;   /* implied 16:9 height for this width */
  const int refW = h * 16 / 9;   /* implied 16:9 width for this height */
  const int tbGap = (refH > h) ? (refH - h) / 2 : 0;
  const int lrGap = (refW > w) ? (refW - w) / 2 : 0;
  if (tbGap <= 20 && lrGap <= 20)
    return false; /* ~16:9 — not cropped, nothing to do */

  top = bottom = static_cast<uint16_t>(std::min(tbGap, 0xFFFF));
  left = right = static_cast<uint16_t>(std::min(lrGap, 0xFFFF));
  return true;
}

bool aml_dv_auto_letterbox_active()
{
  uint16_t t = 0, b = 0, l = 0, r = 0;
  return _auto_letterbox_geometry(t, b, l, r);
}

bool aml_dv_auto_letterbox_get(uint16_t& top, uint16_t& bottom,
                               uint16_t& left, uint16_t& right)
{
  return _auto_letterbox_geometry(top, bottom, left, right);
}

/* ---- Auto-letterbox plausibility watch ------------------------------------
 * Additive composition assumes the two L5 channels describe *different* bars:
 * ours the player-added padding, the RPU's the per-scene bars baked into the
 * picture. Some cropped encodes break that assumption — their source L5 was
 * authored against the uncropped frame, so it already is the crop. Adding our
 * gap on top doubles it and eats real picture (3840x1600 carrying source
 * 280/280 composes to 560, leaving a 3.69:1 active area — wider than anything
 * ever shot). Watch the per-frame source L5 for a while and drop back to a
 * plain replacing override when the two channels are clearly describing the
 * same bars: the geometry gap is derived from the actual coded frame, so it
 * stays trustworthy even though the file's own L5 no longer is.
 *
 * Complementary checks:
 *   - implausible aspect: read as coded-frame offsets (what the spec says they
 *     are), the source L5 implies an active area outside the aspect band the
 *     pixel detector already trusts (s_commonAR tops out at 2.76:1). Skipped
 *     when the coded frame is itself outside that band, where the test would
 *     fire on every frame's real bars;
 *   - equality: the source offsets match the gap we synthesised. Needed for
 *     small gaps, where doubling stays plausible (3840x2024, gap 68, source 68
 *     -> 2.03:1, a perfectly real aspect);
 *   - crop-axis mismatch: a cropped frame near a common aspect has substantial
 *     one-sided source offsets only on the axis with no player-added padding.
 *     E.g. 1918x802 with R=464 still implies a plausible 1.81:1 area, but cuts
 *     nearly a quarter of the uncropped width off one side.
 * A plausible sample resets the run. Suspicious offsets need ~3 s of continuous
 * agreement; this establishes persistence, not that a scene change occurred.
 * An out-of-band aspect acts on ~1 s. These are heuristics, not proof that an
 * authored active area is invalid. The error is
 * biased on purpose: dropping composition wrongly leaves in-picture bars
 * lift-grey (cosmetic), while composing wrongly crops picture. */
static constexpr uint32_t AUTO_LB_AR_MAX = 2900; /* x1000, matches the detector band */
static constexpr uint32_t AUTO_LB_AR_MIN = 1200;
/* Common aspect ratios x1000, also used by the pixel detector for snapping. */
static const uint32_t s_commonAR[] = {
  1333, 1370, 1667, 1778, 1850, 1896, 2000, 2200, 2350, 2390, 2400, 2550, 2760
};
static constexpr int AUTO_LB_POLL_MS = 500;
static constexpr int AUTO_LB_MAX_POLLS = 120; /* give up after ~60 s */
static constexpr int AUTO_LB_TRIP_SAMPLES = 6; /* ~3 s of agreement before acting */
static constexpr int AUTO_LB_IMPOSSIBLE_SAMPLES = 2; /* ~1 s when the value can't be real */

/* One sample of the current frame's source L5. Fills src[] (T,B,L,R) and reason,
 * and returns how strongly this sample says the offsets cannot be describing
 * bars inside the coded picture:
 *   AUTO_LB_SAMPLE_OK       - plausible, composition stands;
 *   AUTO_LB_SAMPLE_SUSPECT  - duplicate padding or a crop-axis mismatch;
 *                             real content can do this, so require persistence;
 *   AUTO_LB_SAMPLE_IMPOSSIBLE - empty area or an aspect outside our accepted band. */
enum
{
  AUTO_LB_SAMPLE_OK = 0,
  AUTO_LB_SAMPLE_SUSPECT = 1,
  AUTO_LB_SAMPLE_IMPOSSIBLE = 2,
};

static int _auto_letterbox_duplicate_sample(uint16_t gapTop, uint16_t gapBottom,
                                            uint16_t gapLeft, uint16_t gapRight,
                                            int w, int h, uint16_t src[4],
                                            const char*& reason)
{
  auto meta = CServiceBroker::GetDataCacheCore().GetVideoDoViFrameMetadata();
  src[0] = meta.level5_active_area_top_offset;
  src[1] = meta.level5_active_area_bottom_offset;
  src[2] = meta.level5_active_area_left_offset;
  src[3] = meta.level5_active_area_right_offset;

  if (!meta.has_level5_metadata)
    return AUTO_LB_SAMPLE_OK;
  if (!(src[0] || src[1] || src[2] || src[3]))
    return AUTO_LB_SAMPLE_OK; /* no source bars — nothing can be doubled */

  /* Aspect implied by reading the offsets against the coded picture. The
   * padding cancels out, so this is the same number the sink would see:
   * out_h - 2*gap - top - bottom == h - top - bottom. */
  const int activeW = w - static_cast<int>(src[2]) - static_cast<int>(src[3]);
  const int activeH = h - static_cast<int>(src[0]) - static_cast<int>(src[1]);
  if (activeW <= 0 || activeH <= 0)
  {
    reason = "source L5 leaves no active area in the coded picture";
    return AUTO_LB_SAMPLE_IMPOSSIBLE;
  }

  const uint32_t impliedAR = (static_cast<uint32_t>(activeW) * 1000) / activeH;
  const uint32_t codedAR = (static_cast<uint32_t>(w) * 1000) / h;
  /* Bars only ever push the implied aspect away from the coded one, so this
   * test discriminates nothing once the coded frame is itself outside the band
   * — an extreme encode's real bars would read as "impossible" on every frame.
   * Those files are left to the equality test below. */
  if (codedAR <= AUTO_LB_AR_MAX && impliedAR > AUTO_LB_AR_MAX)
  {
    reason = "source L5 implies an impossibly wide active area";
    return AUTO_LB_SAMPLE_IMPOSSIBLE;
  }
  if (codedAR >= AUTO_LB_AR_MIN && impliedAR < AUTO_LB_AR_MIN)
  {
    reason = "source L5 implies an impossibly narrow active area";
    return AUTO_LB_SAMPLE_IMPOSSIBLE;
  }

  // A cropped frame can still contain valid per-scene bars. Only distrust
  // offsets on the unpadded axis when the frame is near a common aspect (1%),
  // that pair is strongly one-sided, and the other source pair is zero.
  // Keeping mixed-axis and symmetric source bars avoids discarding known
  // variable-aspect content merely because its outer black bars were cropped.
  bool commonAspect = false;
  for (const uint32_t ar : s_commonAR)
  {
    const uint32_t distance = std::abs(static_cast<int>(codedAR) - static_cast<int>(ar));
    if (distance * 100 <= ar)
    {
      commonAspect = true;
      break;
    }
  }
  auto oneSided = [](uint16_t a, uint16_t b, int dimension) {
    const int larger = std::max(a, b);
    const int smaller = std::min(a, b);
    return larger > std::max(4, dimension * 2 / 100) &&
           smaller <= std::max(4, larger / 10);
  };
  if (commonAspect && (gapTop || gapBottom) && !gapLeft && !gapRight &&
      !src[0] && !src[1] && oneSided(src[2], src[3], w))
  {
    reason = "one-sided source L5 on the unpadded horizontal axis of cropped video";
    return AUTO_LB_SAMPLE_SUSPECT;
  }
  if (commonAspect && (gapLeft || gapRight) && !gapTop && !gapBottom &&
      !src[2] && !src[3] && oneSided(src[0], src[1], h))
  {
    reason = "one-sided source L5 on the unpadded vertical axis of cropped video";
    return AUTO_LB_SAMPLE_SUSPECT;
  }

  /* Within 2% of the gap (min 4px) counts as "the same bars". */
  auto sameAs = [](uint16_t a, uint16_t b) {
    const int tol = std::max(4, static_cast<int>(b) * 2 / 100);
    return std::abs(static_cast<int>(a) - static_cast<int>(b)) <= tol;
  };
  if ((gapTop || gapBottom) && sameAs(src[0], gapTop) && sameAs(src[1], gapBottom))
  {
    reason = "source L5 equals the synthesised top/bottom gap";
    return AUTO_LB_SAMPLE_SUSPECT;
  }
  if ((gapLeft || gapRight) && sameAs(src[2], gapLeft) && sameAs(src[3], gapRight))
  {
    reason = "source L5 equals the synthesised left/right gap";
    return AUTO_LB_SAMPLE_SUSPECT;
  }
  return AUTO_LB_SAMPLE_OK;
}

static void _auto_letterbox_watch_run(const CAMLNativeWorker::Run& run, int w, int h)
{
  uint16_t gapTop = 0, gapBottom = 0, gapLeft = 0, gapRight = 0;
  {
    CAMLNativeTransaction native;
    if (!run.Admit(native) || !_auto_letterbox_geometry(gapTop, gapBottom, gapLeft, gapRight))
      return;
  }

  int agree = 0;
  for (int poll = 0; poll < AUTO_LB_MAX_POLLS; ++poll)
  {
    if (!run.WaitFor(std::chrono::milliseconds(AUTO_LB_POLL_MS)))
      return;
    // Cached metadata sampling does not touch the driver. Fencing native
    // presentation here would interrupt playback even for no-op samples.
    if (!CServiceBroker::IsServiceManagerUp())
      return;
    /* Settings / override can change mid-playback — stop once we're not the
     * ones driving the override any more. */
    if (!aml_dv_auto_letterbox_active())
      return;

    uint16_t src[4] = {0, 0, 0, 0};
    const char* reason = nullptr;
    const int verdict = _auto_letterbox_duplicate_sample(gapTop, gapBottom,
                                                         gapLeft, gapRight,
                                                         w, h, src, reason);
    if (verdict == AUTO_LB_SAMPLE_OK)
    {
      agree = 0;
      continue;
    }
    /* Out-of-band values use the shorter confirmation; a heuristic mismatch
     * must persist longer before we discard source offsets for this stream. */
    const int needed = (verdict == AUTO_LB_SAMPLE_IMPOSSIBLE) ? AUTO_LB_IMPOSSIBLE_SAMPLES
                                                              : AUTO_LB_TRIP_SAMPLES;
    if (++agree < needed)
      continue;

    // Only the override write needs native exclusion. Recheck after waiting:
    // cancellation, settings or the source metadata may have changed meanwhile.
    CAMLNativeTransaction native;
    if (!run.Admit(native) || !CServiceBroker::IsServiceManagerUp() ||
        !aml_dv_auto_letterbox_active())
      return;
    if (_auto_letterbox_duplicate_sample(gapTop, gapBottom, gapLeft, gapRight,
                                        w, h, src, reason) != verdict)
    {
      agree = 0;
      continue;
    }

    CLog::Log(LOGINFO, "AMLUtils::auto-letterbox - {} ({}x{}, source T={} B={} L={} R={} vs "
              "gap T={} B={} L={} R={}) — dropping additive composition, the geometry "
              "gap now replaces source L5",
              reason, w, h, src[0], src[1], src[2], src[3],
              gapTop, gapBottom, gapLeft, gapRight);
    s_autoLbAdditive.store(false);
    aml_dv_apply_l5_override_sysfs();
    return;
  }
}

void aml_dv_auto_letterbox_watch_start()
{
  s_autoLbWorker.Stop();
  if (s_autoLbWorker.Closed() || !aml_dv_auto_letterbox_active())
    return;
  const int w = s_autoLbWidth.load();
  const int h = s_autoLbHeight.load();
  s_autoLbWorker.Start([w, h](const CAMLNativeWorker::Run& run) {
    _auto_letterbox_watch_run(run, w, h);
  }, std::atomic_load(&s_autoLbGeneration));
}

void aml_dv_auto_letterbox_watch_stop()
{
  s_autoLbWorker.Stop();
}

bool aml_dv_auto_letterbox_additive()
{
  return s_autoLbAdditive.load();
}



/* Cached detected values — written by background detection thread,
 * read by CalcOverlayActiveArea on the render thread. */
static std::atomic<bool> s_detectStable{false};
static std::atomic<int> s_detectState{DV_DETECT_FAILED};
static std::atomic<uint16_t> s_detectedTop{0};
static std::atomic<uint16_t> s_detectedBottom{0};
static std::atomic<uint16_t> s_detectedLeft{0};
static std::atomic<uint16_t> s_detectedRight{0};

static CAMLNativeWorker s_detectWorker;
static CAMLNativeWorker s_liveFELWorker;
static CAMLNativeWorker s_bindingWorker;
static std::mutex s_bindingDispatchMutex;
static std::condition_variable s_bindingChanged;
static bool s_bindingStarted{false};
static bool s_bindingRequested{false};
static bool detect_schedule_binding();
static void detect_clear_injection_locked(bool nativeSource);
struct DetectResult
{
  uint16_t top, bottom, left, right;
  bool highConfidence{false}; // all requested scenes support invariant native geometry
};
// Only explicit square-pixel geometry proves that the non-16:9 frame already
// has its padding supplied by the renderer. Unknown/anamorphic aspect is not
// evidence of a crop. Keep the existing near-16:9 tolerance in coded pixels.
static bool detect_coded_crop(int width, int height, double displayAspect)
{
  if (width < 64 || height < 64 || width > 65535 || height > 65535 ||
      !std::isfinite(displayAspect) || displayAspect <= 0.0 ||
      std::abs(displayAspect * height - width) > 1.0)
    return false;
  return (width * 9 / 16 - height) / 2 > 20 ||
         (height * 16 / 9 - width) / 2 > 20;
}

struct DetectSource
{
  explicit DetectSource(std::string value, int w = 0, int h = 0,
                        bool native = false, bool probe = false,
                        std::shared_ptr<const void> selected = {}, int index = -1, int codec = 0,
                        double aspect = 0.0)
    : path(std::move(value)), width(w), height(h), nativeDV(native), allowProbe(probe),
      selection(selected ? std::move(selected) : std::make_shared<const unsigned char>(0)),
      streamIndex(index), codecHint(codec), displayAspect(aspect),
      codedCrop(detect_coded_crop(w, h, aspect)) {}
  std::shared_ptr<DETECTOR_ADMISSION::PlaybackPolicy> policy{std::make_shared<DETECTOR_ADMISSION::PlaybackPolicy>()};
  std::shared_ptr<DETECTOR_PLAYBACK::Binding> binding;
  uint64_t selectionId{DETECTOR_PLAYBACK::NextIdentity()};
  std::atomic<bool> boundUsable{false}; // selected stream/geometry validated
  bool standalone{false}; // explicit jobs never borrow playback state or publish L5
  DETECTOR_ADMISSION::PositionDeadline positionDeadline;
  DETECTOR_ADMISSION::PositionDeadline metadataDeadline;
  std::atomic<bool> metadataTimedOut{false};
  std::atomic<bool> preCropped{false};
  double scannedAspect{0.0}; // published under the source mutex before completion
  std::atomic<bool> timedOut{false};
  std::atomic<bool> uniqueStream{false};
  std::atomic<int> scanState{DV_DETECT_RUNNING};
  std::atomic<int> scannedWidth{0}, scannedHeight{0}, scannedStream{-1}, scannedCodec{0};
  const std::string path;
  const int width;
  const int height;
  const bool nativeDV;
  const bool allowProbe;
  const std::shared_ptr<const void> selection;
  const int streamIndex;
  const int codecHint;
  const double displayAspect;
  const bool codedCrop;
  bool usesAMLVideoPlane{false}; // set at configuration before worker admission
  unsigned int decoderBorderToken{0};
  bool hevcFrameL5{false};
  bool liveFELWithL5Scan{false};
  bool nativeP81{false};
  std::shared_ptr<const void> dvSession;
  bool subtitleOnly{false}; // live route's file fallback, set by its worker before scanning
  const std::shared_ptr<std::atomic<bool>> superseded{std::make_shared<std::atomic<bool>>(false)};
  std::atomic<bool> pending{false};
  bool startupVideoReady{false}; // current epoch, protected by s_detectSourceMutex
  uint64_t pm4kStartupToken{0}; // immutable after worker launch
  bool startupScan{false}; // captured before worker launch; unchanged until join
  std::atomic<int> completedPositions{0};
  // Shared across configuration of the same startup selection, never a new file.
  std::shared_ptr<std::atomic<bool>> startupWait{std::make_shared<std::atomic<bool>>(false)};
  std::shared_ptr<std::atomic<bool>> startupHeld{std::make_shared<std::atomic<bool>>(false)};
  std::shared_ptr<std::atomic<bool>> startupAdmission{std::make_shared<std::atomic<bool>>(false)};
  std::shared_ptr<const DetectResult> result; // protected by s_detectSourceMutex
  // Accepted file-wide geometry may outlive a cancelled probe, never its admission.
  std::shared_ptr<const DetectResult> retained;
  // Subtitle placement has a separate error contract. These must never pass
  // through detect_publish or become strict/native retained geometry.
  std::shared_ptr<const DetectResult> subtitleResult;
  std::shared_ptr<const DetectResult> retainedSubtitle;
  std::optional<DetectResult> liveResult; // display geometry for the current presentation only
  bool LiveBordersBlocked() const
  {
    // A file-scan deadline does not invalidate the decoder's geometry.
    return policy->skip || policy->ended || (!liveFELWithL5Scan && policy->timedOut);
  }
};
static std::mutex s_detectSourceMutex;
static std::shared_ptr<DetectSource> s_detectSource = std::make_shared<DetectSource>("");

static void detect_binding_failed_locked(const std::shared_ptr<DetectSource>& source)
{
  if (!source->binding)
    return;
  source->binding->state = DETECTOR_PLAYBACK::State::FAILED;
  source->boundUsable = false;
  source->result.reset();
  source->subtitleResult.reset();
  source->retained.reset();
  source->retainedSubtitle.reset();
  source->binding->subtitleAvailable = false;
  source->binding->nativeAvailable = false;
  source->binding->geometryAvailable = false;
  if (source == s_detectSource)
  {
    s_detectStable = false;
    s_detectState = DV_DETECT_FAILED;
  }
}

// CPU-only validation/publication. The independent application worker performs
// any native effects; merely asking for status or binding never touches sysfs.
static bool detect_install_binding_locked(const std::shared_ptr<DetectSource>& source)
{
  source->boundUsable = false;
  const auto binding = source->binding;
  if (!binding)
    return false;
  binding->subtitleAvailable = false;
  binding->nativeAvailable = false;
  binding->geometryAvailable = false;
  if (source->policy->ended || binding->state == DETECTOR_PLAYBACK::State::STALE ||
      binding->state == DETECTOR_PLAYBACK::State::INCOMPATIBLE ||
      binding->state == DETECTOR_PLAYBACK::State::FAILED)
    return false;
  if (binding->state == DETECTOR_PLAYBACK::State::APPLIED)
    binding->state = DETECTOR_PLAYBACK::State::ACCEPTED;
  if (source->width == 0 && source->height == 0)
    return false; // temporary decoder-close suspension, not a new geometry
  const auto& value = *binding->result;
  if (!value.Valid() || binding->target != source->path || binding->stream != source->streamIndex ||
      value.codec != source->codecHint || value.width != source->width || value.height != source->height ||
      !std::isfinite(source->displayAspect) || source->displayAspect <= 0.0 ||
      std::abs(value.displayAspect - source->displayAspect) * source->height > 1.0)
  {
    binding->state = DETECTOR_PLAYBACK::State::INCOMPATIBLE;
    return false;
  }
  if (!source->allowProbe)
    return false; // unsupported decoder route; data must not bypass that contract
  source->boundUsable = true;
  binding->playback = source->policy->id;
  binding->selection = source->selectionId;
  binding->state = DETECTOR_PLAYBACK::State::ACCEPTED;
  if (value.hasStrict)
    source->result = std::make_shared<const DetectResult>(DetectResult{
        value.strict[0], value.strict[1], value.strict[2], value.strict[3], value.highConfidence});
  if (value.hasSubtitle)
    source->subtitleResult = std::make_shared<const DetectResult>(DetectResult{
        value.subtitle[0], value.subtitle[1], value.subtitle[2], value.subtitle[3]});
  s_detectStable = value.hasStrict;
  s_detectState = value.hasStrict ? DV_DETECT_OK : value.preCropped ? DV_DETECT_SKIP_NON16X9 : DV_DETECT_SKIPPED;
  source->startupAdmission->store(false);
  source->startupHeld->store(false);
  source->startupWait->store(false);
  return true;
}

static bool detect_native_fill_only(const DetectSource& source)
{
  return source.nativeP81 && !source.binding;
}

static bool detect_native_result_enabled(const std::shared_ptr<DetectSource>& source)
{
  if (source->binding && source->binding->state == DETECTOR_PLAYBACK::State::FAILED)
    return false;
  if (detect_native_fill_only(*source))
    return aml_dv_live_frame_l5_eligible(source->dvSession);
  return aml_dv_detect_active_area_enabled() || (source->boundUsable && source->nativeDV &&
      s_dvModeCached == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL &&
      settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5) && !aml_dv_l5_override_active());
}
// One scanner reservation across automatic playback and explicit jobs. A busy
// caller never cancels or joins the other owner on its request thread.
static std::atomic<bool> s_detectorScannerBusy{false};
static std::shared_ptr<const void> detect_reserve_scanner()
{
  bool expected = false;
  if (!s_detectorScannerBusy.compare_exchange_strong(expected, true))
    return {};
  static const unsigned char token = 0;
  return std::shared_ptr<const void>(&token, [](const void*) { s_detectorScannerBusy.store(false); });
}

static std::atomic<bool> s_detectInjected{false};

// Caller holds the source mutex and has entered native admission.
static void detect_apply_l5_override_locked();

// Requires native admission and s_detectSourceMutex. All users of the force
// namespace select one owner here, including a legitimate all-zero result.
static void detect_apply_l5_override_locked()
{
  uint16_t top = 0, bottom = 0, left = 0, right = 0;
  bool active = _l5_override_parse(top, bottom, left, right);
  bool autoLb = false;
  bool detected = false;
  if (!active)
  {
    autoLb = _auto_letterbox_geometry(top, bottom, left, right);
    active = autoLb;
  }
  if (!active && detect_native_result_enabled(s_detectSource) && s_detectSource->nativeDV &&
      !detect_native_fill_only(*s_detectSource) &&
      s_detectSource->allowProbe && !s_detectSource->superseded->load() &&
      s_detectSource->result && s_detectSource->result->highConfidence)
  {
    const auto& result = *s_detectSource->result;
    top = result.top; bottom = result.bottom;
    left = result.left; right = result.right;
    active = detected = true;
  }

  // The driver only fills an absent/all-zero L5 through xbmc_detected_l5_*.
  // Its existing absolute override path can also replace authored nonzero L5.
  // Disable forcing while updating the values; this is not an atomic driver
  // transaction. Existing OSD/subtitle suppression remains in the driver.
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_force_l5_override", false);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_override_l5_top", top);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_override_l5_bottom", bottom);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_override_l5_left", left);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_override_l5_right", right);
  const bool additive = autoLb && s_autoLbAdditive.load();
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_l5_override_additive", additive);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_force_l5_override", active);
  CLog::Log(LOGDEBUG, "AMLUtils::aml_dv_apply_l5_override_sysfs - active={} auto={} "
                     "detected={} additive={} t={} b={} l={} r={}",
            active, autoLb, detected, additive, top, bottom, left, right);
}

void aml_dv_apply_l5_override_sysfs()
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  detect_apply_l5_override_locked();
}


std::shared_ptr<const void> aml_subtitle_active_area_source()
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return s_detectSource->selection;
}

std::shared_ptr<const void> aml_subtitle_active_area_source(int streamIndex, int codec)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  // A stream switch must retire same-file/same-dimensions results as well.
  // Unknown demux identities cannot safely retain geometry across an open.
  if (streamIndex < 0 || s_detectSource->streamIndex != streamIndex ||
      s_detectSource->codecHint != codec)
  {
    const auto binding = s_detectSource->streamIndex < 0 ? s_detectSource->binding : nullptr;
    if (!binding)
      DETECTOR_PLAYBACK::Retire(s_detectSource->binding);
    const auto policy = s_detectSource->policy;
    const auto pm4kStartupToken = s_detectSource->pm4kStartupToken;
    const auto startupWait = s_detectSource->startupWait;
    const auto startupAdmission = s_detectSource->startupAdmission;
    startupAdmission->store(startupWait->load());
    s_detectSource->superseded->store(true);
    s_detectSource = std::make_shared<DetectSource>(s_detectSource->path, 0, 0, false, false,
                                                   std::shared_ptr<const void>{}, streamIndex, codec);
    s_detectSource->policy = policy;
    s_detectSource->binding = binding;
    s_detectSource->pm4kStartupToken = pm4kStartupToken;
    s_detectSource->startupWait = startupWait;
    s_detectSource->startupAdmission = startupAdmission;
    s_detectStable.store(false);
    CServiceBroker::GetDataCacheCore().ClearVideoDoViFrameMetadata();
  }
  return s_detectSource->selection;
}

bool aml_subtitle_active_area_configure(int width, int height, bool nativeDV, bool allowProbe,
                                      const std::shared_ptr<const void>& expectedSource,
                                      double displayAspect, bool usesAMLVideoPlane, bool nativeP81,
                                      const std::shared_ptr<const void>& dvSession)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (!expectedSource || expectedSource != s_detectSource->selection)
    return false;
  const auto previous = s_detectSource;
  previous->superseded->store(true);
  s_detectSource = std::make_shared<DetectSource>(previous->path, width, height,
                                                 nativeDV, allowProbe, expectedSource,
                                                 previous->streamIndex, previous->codecHint,
                                                 displayAspect);
  s_detectSource->policy = previous->policy;
  s_detectSource->usesAMLVideoPlane = usesAMLVideoPlane;
  s_detectSource->nativeP81 = nativeP81;
  s_detectSource->dvSession = dvSession;
  s_detectSource->binding = previous->binding;
  s_detectSource->selectionId = previous->selectionId;
  s_detectSource->startupVideoReady = previous->startupVideoReady;
  s_detectSource->pm4kStartupToken = previous->pm4kStartupToken;
  s_detectSource->startupWait = previous->startupWait;
  s_detectSource->startupHeld = previous->startupHeld;
  s_detectSource->startupAdmission = previous->startupAdmission;
  if (s_detectSource->codedCrop || s_detectSource->policy->Blocked())
  {
    s_detectSource->startupAdmission->store(false);
    s_detectSource->startupHeld->store(false);
    s_detectState.store(s_detectSource->codedCrop ? DV_DETECT_SKIP_NON16X9 :
                        s_detectSource->policy->timedOut ? DV_DETECT_TIMED_OUT : DV_DETECT_SKIPPED);
  }
  if (allowProbe && !s_detectSource->codedCrop && !s_detectSource->policy->Blocked() && previous->width == width &&
      previous->height == height && previous->displayAspect == displayAspect &&
      previous->nativeDV == nativeDV && previous->nativeP81 == nativeP81 &&
      previous->allowProbe == allowProbe)
  {
    s_detectSource->retained = previous->retained;
    s_detectSource->retainedSubtitle = previous->retainedSubtitle;
  }
  s_detectStable.store(false);
  if (detect_install_binding_locked(s_detectSource) && !detect_schedule_binding())
    detect_binding_failed_locked(s_detectSource);
  return true;
}

void aml_subtitle_active_area_reset(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (!expectedSource || expectedSource != s_detectSource->selection)
    return;
  const auto previous = s_detectSource;
  previous->superseded->store(true);
  s_detectSource = std::make_shared<DetectSource>(previous->path, previous->width, previous->height,
      previous->nativeDV, previous->allowProbe, expectedSource,
      previous->streamIndex, previous->codecHint, previous->displayAspect);
  s_detectSource->policy = previous->policy;
  s_detectSource->usesAMLVideoPlane = previous->usesAMLVideoPlane;
  s_detectSource->decoderBorderToken = previous->decoderBorderToken;
  s_detectSource->hevcFrameL5 = previous->hevcFrameL5;
  s_detectSource->liveFELWithL5Scan = previous->liveFELWithL5Scan;
  s_detectSource->nativeP81 = previous->nativeP81;
  s_detectSource->dvSession = previous->dvSession;
  s_detectSource->binding = previous->binding;
  s_detectSource->selectionId = previous->selectionId;
  s_detectSource->startupVideoReady = previous->startupVideoReady;
  s_detectSource->pm4kStartupToken = previous->pm4kStartupToken;
  s_detectSource->startupWait = previous->startupWait;
  s_detectSource->startupHeld = previous->startupHeld;
  s_detectSource->startupAdmission = previous->startupAdmission;
  s_detectSource->retained = previous->retained;
  s_detectSource->retainedSubtitle = previous->retainedSubtitle;
  if (detect_install_binding_locked(s_detectSource) && !detect_schedule_binding())
    detect_binding_failed_locked(s_detectSource);
}

void aml_subtitle_active_area_invalidate(bool preserveGeometry, bool restartProbe)
{
  // No join, I/O or native admission on the seek/lifecycle request thread.
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  s_detectSource->startupVideoReady = false;
  s_detectSource->startupHeld->store(false);
  if (restartProbe && s_detectSource->startupWait->load())
    s_detectSource->startupAdmission->store(true);
  if (preserveGeometry)
  {
    if (!s_detectSource->superseded->load() && s_detectSource->result)
      s_detectSource->retained = s_detectSource->result;
    if (!s_detectSource->superseded->load() && s_detectSource->subtitleResult)
      s_detectSource->retainedSubtitle = s_detectSource->subtitleResult;
  }
  else
  {
    s_detectSource->retained.reset();
    s_detectSource->retainedSubtitle.reset();
  }
  s_detectSource->superseded->store(true);
  s_detectSource->result.reset();
  s_detectSource->subtitleResult.reset();
  s_detectStable.store(false);
  CServiceBroker::GetDataCacheCore().ClearVideoDoViFrameMetadata();
}

bool aml_subtitle_native_dv()
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return s_detectSource->nativeDV && s_detectSource->width > 0 && s_detectSource->height > 0;
}

void aml_subtitle_active_area_startup_begin(uint64_t pm4kStartupToken)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  s_detectSource->pm4kStartupToken = PM4K_STARTUP::Claim(pm4kStartupToken);
  s_detectSource->startupVideoReady = false;
  // Native mode is resolved later by decoder open; do not use its cached mode
  // to decide whether startup must wait for admission.
  const bool requested = settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) ||
                         aml_dv_active_area_detection_requested();
  const bool wait = requested && !s_detectSource->binding && !s_detectSource->policy->Blocked() && settings()->GetBool(CSettings::SETTING_SUBTITLES_WAITACTIVEAREA);
  s_detectSource->startupWait->store(wait);
  s_detectSource->startupHeld->store(false);
  s_detectSource->startupAdmission->store(wait);
}

int aml_subtitle_active_area_startup_modes(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (!expectedSource || expectedSource != s_detectSource->selection)
    return 0;
  return (settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) ? 1 : 0) |
         (s_detectSource->nativeDV && aml_dv_detect_active_area_enabled() ? 2 : 0);
}

void aml_subtitle_active_area_startup_set_video_ready(const std::shared_ptr<const void>& expectedSource,
                                                     bool ready)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (expectedSource && expectedSource == s_detectSource->selection)
    s_detectSource->startupVideoReady = ready;
}

bool aml_subtitle_active_area_startup_external_pending(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return expectedSource && expectedSource == s_detectSource->selection &&
         PM4K_STARTUP::Pending(s_detectSource->pm4kStartupToken);
}

void aml_subtitle_active_area_startup_set_held(const std::shared_ptr<const void>& expectedSource,
                                              bool held)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (expectedSource && expectedSource == s_detectSource->selection)
    s_detectSource->startupHeld->store(held && s_detectSource->startupWait->load() &&
                                      !s_detectSource->codedCrop && !s_detectSource->policy->Blocked());
}

bool aml_subtitle_active_area_startup_try_hold(const std::shared_ptr<const void>& expectedSource,
                                             const std::function<void()>& pause)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  const auto& source = s_detectSource;
  if (!expectedSource || expectedSource != source->selection || source->codedCrop || source->policy->Blocked() ||
      !source->startupWait->load() ||
      (!source->startupAdmission->load() &&
       (source->superseded->load() || !source->pending.load())) ||
      !source->startupVideoReady || PM4K_STARTUP::Pending(source->pm4kStartupToken))
    return false;
  // A same-selection geometry update cannot turn eligible content into a
  // known crop between this decision and the player's pause. The callback
  // only queues stream speeds and updates the clock; never wait for a decoder.
  pause();
  source->startupHeld->store(true);
  return true;
}

bool aml_subtitle_active_area_startup_held(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return expectedSource && expectedSource == s_detectSource->selection &&
         s_detectSource->startupWait->load() && s_detectSource->startupHeld->load();
}

void aml_subtitle_active_area_startup_admitted(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (expectedSource && expectedSource == s_detectSource->selection &&
      !s_detectSource->superseded->load())
    s_detectSource->startupAdmission->store(false);
}

bool aml_subtitle_active_area_startup_progress(const std::shared_ptr<const void>& expectedSource,
                                             int& completed, int& total)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  completed = total = 0;
  if (!expectedSource || expectedSource != s_detectSource->selection ||
      !s_detectSource->startupWait->load() || s_detectSource->codedCrop || s_detectSource->policy->Blocked())
    return false;
  // Cancelling one run for a seek is not completion of the startup selection.
  // total=0 distinguishes deferred admission from an actual 14-position scan.
  if (s_detectSource->startupAdmission->load())
    return true;
  if (s_detectSource->superseded->load() || !s_detectSource->pending.load())
    return false;
  total = 14; // the scanner's fixed sample-position policy
  completed = std::clamp(s_detectSource->completedPositions.load(), 0, total);
  return true;
}

bool aml_subtitle_active_area_startup_pending(const std::shared_ptr<const void>& expectedSource)
{
  int completed, total;
  return aml_subtitle_active_area_startup_progress(expectedSource, completed, total);
}

void aml_subtitle_active_area_startup_complete(const std::shared_ptr<const void>& expectedSource)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (expectedSource && expectedSource == s_detectSource->selection)
  {
    s_detectSource->startupWait->store(false);
    s_detectSource->startupHeld->store(false);
  }
}

static bool detect_startup_wait_active(const CAMLNativeWorker::Run& run)
{
  if (run.Cancelled())
    return false;
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return !s_detectSource->superseded->load() && s_detectSource->startupHeld->load() &&
         s_detectSource->pending.load();
}

static bool detect_wait_for_startup_hold(const CAMLNativeWorker::Run& run,
                                         const std::function<bool()>& stop = {})
{
  for (;;)
  {
    if (stop && stop())
      return false;
    {
      std::lock_guard<std::mutex> lock(s_detectSourceMutex);
      if (run.Cancelled())
        return false;
      if (s_detectSource->startupScan && !s_detectSource->startupWait->load())
        return false; // terminal playback retires even an orphaned addon signal
      if (!PM4K_STARTUP::Pending(s_detectSource->pm4kStartupToken) &&
          (!s_detectSource->pm4kStartupToken || s_detectSource->startupVideoReady))
      {
        if (!s_detectSource->startupScan)
          return true; // ordinary background detection keeps its buffer protection
        if (s_detectSource->startupHeld->load())
          return true;
      }
      // PM4K must reach AVStarted and finish its startup seeks without a
      // detector pause or competing media I/O, including background mode.
    }
    // Only the scanner waits. Decoder/player/native owners must be able to
    // finish synchronization or cancel and join this run without waiting for it.
    if (!run.WaitFor(std::chrono::milliseconds(10)))
      return false;
  }
}

bool aml_subtitle_detect_active_area_get(int width, int height, uint16_t& top,
    uint16_t& bottom, uint16_t& left, uint16_t& right, bool allowSubtitleEstimate,
    bool* preferLiveFEL)
{
  top = bottom = left = right = 0;
  if (preferLiveFEL)
    *preferLiveFEL = false;
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  const auto& source = s_detectSource;
  const bool subtitleDetection = settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA);
  if (source->binding && source->binding->state == DETECTOR_PLAYBACK::State::FAILED)
    return false;
  const bool live = subtitleDetection && !source->binding && !source->superseded->load() &&
                    source->liveResult.has_value() && !source->LiveBordersBlocked() &&
                    (!source->decoderBorderToken || !source->nativeDV || allowSubtitleEstimate);
  const bool enabled = live || source->boundUsable || (source->nativeDV ? (aml_dv_detect_active_area_enabled() ||
      (allowSubtitleEstimate && subtitleDetection)) : subtitleDetection);
  // Retention is only set by an explicit pure seek/reset and remains bound to
  // this selection/dimension/native/probe identity, independent of worker state.
  auto accepted = !source->superseded->load() && source->result ?
      source->result : source->retained;
  // Strict full-frame evidence overrides estimates. A positive native crop
  // can prove only one axis; adapted text keeps its independently published
  // envelope on the other axis, including variable framing.
  if ((allowSubtitleEstimate || (source->subtitleOnly && !source->nativeDV)) &&
      (!accepted || accepted->top || accepted->bottom ||
                                accepted->left || accepted->right))
  {
    const auto subtitle = !source->superseded->load() && source->subtitleResult ?
        source->subtitleResult : source->retainedSubtitle;
    if (subtitle)
      accepted = subtitle;
  }
  if (!enabled || !source->allowProbe ||
      (!live && !source->boundUsable && source->policy->Blocked()) ||
      source->width != width || source->height != height)
    return false;
  if (!live && !accepted)
    return false;
  const auto& result = live ? *source->liveResult : *accepted;
  if (preferLiveFEL)
    *preferLiveFEL = live && source->liveFELWithL5Scan;
  top = result.top; bottom = result.bottom; left = result.left; right = result.right;
  return true;
}

bool aml_dv_detect_active_area_override_get(int width, int height, uint16_t& top,
    uint16_t& bottom, uint16_t& left, uint16_t& right)
{
  top = bottom = left = right = 0;
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  const auto& source = s_detectSource;
  const auto accepted = !source->superseded->load() && source->result ?
      source->result : source->retained;
  if (!source->nativeDV || !source->allowProbe || (!source->boundUsable && source->policy->Blocked()) || !detect_native_result_enabled(source) ||
      detect_native_fill_only(*source) ||
      source->width != width || source->height != height ||
      !accepted || !accepted->highConfidence)
    return false;
  top = accepted->top; bottom = accepted->bottom;
  left = accepted->left; right = accepted->right;
  return true;
}

bool aml_dv_detect_active_area_stable()
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  return s_detectSource->nativeDV && (s_detectSource->boundUsable || !s_detectSource->policy->Blocked()) &&
         !s_detectSource->superseded->load() && s_detectStable.load();
}

int aml_dv_detect_active_area_state()
{
  if (!aml_subtitle_native_dv())
    return DV_DETECT_INACTIVE;
  {
    std::lock_guard<std::mutex> lock(s_detectSourceMutex);
    if (!detect_native_result_enabled(s_detectSource))
      return DV_DETECT_INACTIVE;
  }
  return s_detectState.load();
}

void aml_dv_detect_active_area_get(uint16_t& top, uint16_t& bottom, uint16_t& left, uint16_t& right)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  top = bottom = left = right = 0;
  if (s_detectSource->nativeDV && (s_detectSource->boundUsable || !s_detectSource->policy->Blocked()) &&
      !s_detectSource->superseded->load() && s_detectSource->result)
  {
    const auto& result = *s_detectSource->result;
    top = result.top; bottom = result.bottom; left = result.left; right = result.right;
  }
}

/* Mid-read cache guard.  The between-seek wait (detect_wait_for_cache) can't
 * interrupt a single in-flight read: on a slow device one far-offset keyframe
 * read can take tens of seconds and drain a shallow buffer to underrun, stalling
 * playback before the next seek is even reached.  So while a scan is reading,
 * the ffmpeg interrupt callback watches the player's buffer and aborts the read
 * the moment it falls below this level — detection becomes best-effort and never
 * starves playback on hardware too slow to scan concurrently. */
static constexpr int kDetectCacheCriticalPct = 40;
static std::atomic<bool> s_detectThrottleActive{false}; /* scan reading w/ throttle on */
static std::atomic<bool> s_detectCacheStarved{false};   /* interrupt fired on low cache */
static std::atomic<int64_t> s_detectLastCacheCheckMs{0};

static int64_t detect_steady_ms()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

static int detect_check_interrupted(void* opaque, const std::function<bool()>& stop)
{
  // A post-read abort can discard bytes after the VFS cursor advanced.
  // Keep the entire scan cancelled, even if FFmpeg retries after a refill.
  // Scanner admission clears this flag for the next run.
  if (s_detectCacheStarved.load())
    return 1;
  const auto* run = static_cast<const CAMLNativeWorker::Run*>(opaque);
  if ((stop && stop()) || !run || !detect_wait_for_startup_hold(*run, stop))
    return 1;
  /* Abort the in-flight read if playback's buffer goes critical.  Rate-limited:
   * the interrupt callback is polled in tight I/O loops, and the cache query
   * takes a (brief) player lock. */
  if (s_detectThrottleActive.load() && !detect_startup_wait_active(*run))
  {
    const int64_t now = detect_steady_ms();
    if (now - s_detectLastCacheCheckMs.load() >= 150)
    {
      s_detectLastCacheCheckMs.store(now);
      auto& components = CServiceBroker::GetAppComponents();
      const auto appPlayer = components.GetComponent<CApplicationPlayer>();
      const int level = appPlayer && appPlayer->IsPlaying() ? appPlayer->GetCacheLevel() : 100;
      if (level < kDetectCacheCriticalPct)
      {
        // A hold can be lost between the admission check and cache query.
        // Wait for resynchronization instead of terminating startup detection.
        if (!detect_wait_for_startup_hold(*run, stop))
          return 1;
        if (detect_startup_wait_active(*run))
          return 0;
        s_detectCacheStarved.store(true);
        CLog::Log(LOGDEBUG, "DetectActiveArea: cancelling scan at {}% playback cache", level);
        return 1;
      }
    }
  }
  return 0;
}

static int detect_interrupt_cb(void* opaque)
{
  return detect_check_interrupted(opaque, {});
}

/* AVIO callbacks for reading through Kodi's VFS (handles nfs://, smb://, etc.) */
struct DetectInput
{
  XFILE::CFile& file;
  const CAMLNativeWorker::Run& run;
  DetectSource* source{nullptr};
};

static bool detect_input_deadline(DetectInput& input)
{
  if (input.run.Cancelled())
    return true;
  if (!input.source)
    return false;
  if (input.source->metadataDeadline.Expired())
  {
    input.source->metadataTimedOut = true;
    input.source->timedOut = true;
    return true;
  }
  if (!input.source->positionDeadline.Expired())
    return false;
  input.source->timedOut.store(true);
  // Only the exact current automatic run may poison this playback. A late
  // completion/callback from a cancelled source cannot affect its replacement.
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (!input.run.Cancelled() && (input.source->standalone || input.source == s_detectSource.get()))
    input.source->policy->timedOut.store(true);
  return true;
}

static int detect_input_interrupt_cb(void* opaque)
{
  auto& input = *static_cast<DetectInput*>(opaque);
  if (detect_input_deadline(input))
    return 1;
  if (input.source && input.source->standalone)
    return 0; // no current player's buffer, startup or metadata belongs to a job
  return detect_check_interrupted(const_cast<CAMLNativeWorker::Run*>(&input.run),
                                 [&input] { return detect_input_deadline(input); });
}

static int detect_avio_read(void *opaque, uint8_t *buf, int size)
{
  auto& input = *static_cast<DetectInput*>(opaque);
  if (detect_input_interrupt_cb(&input))
    return AVERROR_EXIT;
  int ret = input.file.Read(buf, size);
  if (detect_input_interrupt_cb(&input))
    return AVERROR_EXIT;
  return (ret == 0) ? AVERROR_EOF : ret;
}

static int64_t detect_avio_seek(void *opaque, int64_t pos, int whence)
{
  auto& input = *static_cast<DetectInput*>(opaque);
  if (detect_input_interrupt_cb(&input))
    return AVERROR_EXIT;
  const auto result = whence == AVSEEK_SIZE ? input.file.GetLength() :
      input.file.Seek(pos, whence & ~AVSEEK_FORCE);
  return detect_input_interrupt_cb(&input) ? AVERROR_EXIT : result;
}

static bool detect_throttle_enabled()
{
  return settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DETECT_THROTTLE);
}

/* Playback-cache thresholds for the cache-aware detect throttle (percent). */
static constexpr int kDetectCacheTargetPct = 80; /* only seek when the buffer is this full */
static constexpr int kDetectCacheFloorPct  = 50; /* still below this after waiting = too slow */

/* Cache-aware throttle: block until the player's buffer reaches targetPct so
 * our competing reads don't starve playback.  Returns the cache level reached
 * [0..100], or -1 if cancelled.  Caps at maxWaitMs so a marginal source can't
 * hang detection forever.
 *
 * The old fixed inter-seek sleep was tuned for *network* bandwidth contention
 * and does nothing when the bottleneck is a slow/shared local device thrashed
 * by two concurrent seeking readers (e.g. a USB-2.0 enclosure): a single
 * far-offset keyframe read can take 5-10s and drain a shallow cache to empty,
 * producing a multi-second playback stall.  Gating each seek on the actual
 * playback cache level lets the device refill the player's buffer between
 * samples instead. */
static int detect_wait_for_cache(const CAMLNativeWorker::Run& run, int targetPct, int maxWaitMs)
{
  auto& components = CServiceBroker::GetAppComponents();
  const auto appPlayer = components.GetComponent<CApplicationPlayer>();
  const int step = 100;
  int waited = 0;
  for (;;)
  {
    if (!detect_wait_for_startup_hold(run))
      return -1;
    // Startup holds the clock/A/V, so there is no draining playback to protect.
    if (detect_startup_wait_active(run))
      return 100;
    /* No active playback to protect (stopped / never started) — proceed. */
    if (!appPlayer || !appPlayer->IsPlaying())
      return 100;
    const int level = appPlayer->GetCacheLevel();
    if (level >= targetPct || waited >= maxWaitMs)
    {
      if (!detect_wait_for_startup_hold(run))
        return -1;
      return detect_startup_wait_active(run) ? 100 : level;
    }
    if (!run.WaitFor(std::chrono::milliseconds(step)))
      return -1;
    waited += step;
  }
}

static void detect_publish(const CAMLNativeWorker::Run& run,
                           const std::shared_ptr<DetectSource>& source,
                           uint16_t detTop, uint16_t detBottom,
                           uint16_t detLeft, uint16_t detRight, bool highConfidence = false)
{
  {
    std::lock_guard<std::mutex> lock(s_detectSourceMutex);
    if (detect_native_fill_only(*source) && !highConfidence)
      return;
    if (source->standalone)
    {
      if (!run.Cancelled() && !source->timedOut &&
          detTop + detBottom < source->scannedHeight && detLeft + detRight < source->scannedWidth)
      {
        source->result = std::make_shared<const DetectResult>(DetectResult{detTop, detBottom, detLeft, detRight, highConfidence});
        source->scanState.store(DV_DETECT_OK);
      }
      return;
    }
    if (run.Cancelled() || source != s_detectSource || source->superseded->load() ||
        detTop + detBottom >= source->height || detLeft + detRight >= source->width)
      return;
    source->result = std::make_shared<const DetectResult>(DetectResult{detTop, detBottom, detLeft, detRight, highConfidence});
    source->scanState.store(DV_DETECT_OK);
    s_detectedTop.store(detTop); s_detectedBottom.store(detBottom);
    s_detectedLeft.store(detLeft); s_detectedRight.store(detRight);
    s_detectState.store(DV_DETECT_OK);
    s_detectStable.store(true);
  }
  // Geometry-only scans never enter native admission or write Dolby state.
  if (!source->nativeDV || !detect_native_result_enabled(source))
    return;
  CAMLNativeTransaction native;
  if (!run.Admit(native))
    return;
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (run.Cancelled() || source != s_detectSource || source->superseded->load() ||
      !detect_native_result_enabled(source))
    return;
  const auto metadata = CServiceBroker::GetDataCacheCore().GetVideoDoViFrameMetadata();
  if (!highConfidence && metadata.has_level5_metadata && !metadata.level5_detected &&
      (metadata.level5_active_area_top_offset || metadata.level5_active_area_bottom_offset ||
       metadata.level5_active_area_left_offset || metadata.level5_active_area_right_offset))
    return;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_top", detTop);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_bottom", detBottom);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_left", detLeft);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_right", detRight);
  if (highConfidence && !detect_native_fill_only(*source))
    detect_apply_l5_override_locked();
  s_detectInjected.store(true);
}

static void detect_publish_subtitle(const CAMLNativeWorker::Run& run,
                                    const std::shared_ptr<DetectSource>& source,
                                    const DetectResult& result)
{
  // CPU-only storage: no native admission, native state, sysfs or public picture
  // geometry. The renderer must explicitly request this placement estimate.
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (source->standalone)
  {
    if (!run.Cancelled() && !source->timedOut &&
        result.top + result.bottom < source->scannedHeight &&
        result.left + result.right < source->scannedWidth)
      source->subtitleResult = std::make_shared<const DetectResult>(result);
    return;
  }
  if (run.Cancelled() || source != s_detectSource || source->superseded->load() ||
      !source->allowProbe || result.top + result.bottom >= source->height ||
      result.left + result.right >= source->width)
    return;
  source->subtitleResult = std::make_shared<const DetectResult>(result);
}

static bool detect_schedule_binding()
{
  std::lock_guard<std::mutex> dispatch(s_bindingDispatchMutex);
  if (s_bindingWorker.Closed())
    return false;
  if (!s_bindingStarted)
  {
    // One joinable dispatcher for the process. No RPC thread ever joins a
    // scanner blocked in VFS. Retirement still waits for owned work to finish.
    try
    {
      s_bindingStarted = s_bindingWorker.Start(
          [](const CAMLNativeWorker::Run& run)
          {
            while (!run.Cancelled())
            {
              {
                std::unique_lock<std::mutex> guard(s_bindingDispatchMutex);
                s_bindingChanged.wait_for(guard, std::chrono::milliseconds(100),
                                          [&run] { return s_bindingRequested || run.Cancelled(); });
                if (run.Cancelled())
                  break;
                if (!s_bindingRequested)
                  continue;
                s_bindingRequested = false;
              }
              // The displaced source is already superseded. Never stop the global
              // automatic worker here: this queued request may outlive replacement
              // and that worker may now belong to an unrelated playback.
              if (run.Cancelled())
                break;
              std::shared_ptr<DetectSource> source;
              try
              {
                {
                  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
                  source = s_detectSource;
                  if (source->superseded->load() || !source->boundUsable || !source->binding ||
                      source->binding->state != DETECTOR_PLAYBACK::State::ACCEPTED)
                    continue;
                  detect_install_binding_locked(source);
                }
                const auto value = source->binding->result;
                if (source->nativeDV)
                {
                  CAMLNativeTransaction native;
                  if (!run.Admit(native))
                    break;
                  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
                  if (source != s_detectSource || source->superseded->load())
                    continue;
                  detect_clear_injection_locked(true);
                }
                if (value->hasSubtitle)
                  detect_publish_subtitle(run, source,
                                          {value->subtitle[0], value->subtitle[1],
                                           value->subtitle[2], value->subtitle[3]});
                if (value->hasStrict)
                  detect_publish(run, source, value->strict[0], value->strict[1], value->strict[2],
                                 value->strict[3], value->highConfidence);
                // Even a geometry-only completion uses existing native padding/owner
                // selection. It never presents coded zero offsets as sampled evidence.
                CAMLNativeTransaction native;
                if (source->nativeDV && !run.Admit(native))
                  break;
                std::lock_guard<std::mutex> guard(s_detectSourceMutex);
                if (run.Cancelled() || source != s_detectSource || source->superseded->load() ||
                    !source->boundUsable ||
                    source->binding->state != DETECTOR_PLAYBACK::State::ACCEPTED)
                  continue;
                if (source->nativeDV)
                  detect_apply_l5_override_locked();
                source->binding->subtitleAvailable = value->hasStrict || value->hasSubtitle;
                source->binding->geometryAvailable = value->preCropped;
                source->binding->nativeAvailable = source->nativeDV && value->hasStrict &&
                                                   detect_native_result_enabled(source) &&
                                                   s_detectInjected.load();
                source->binding->state = DETECTOR_PLAYBACK::State::APPLIED;
              }
              catch (...)
              {
                {
                  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
                  if (source && source == s_detectSource && !source->superseded->load())
                    detect_binding_failed_locked(source);
                }
                // Publication can fail after a partial native write. Drop the
                // failed result before restoring the manual/padding owner, and
                // never clear parameters after a newer source has taken over.
                try
                {
                  CAMLNativeTransaction native;
                  if (source && source->nativeDV && run.Admit(native))
                  {
                    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
                    if (source == s_detectSource && !source->superseded->load() &&
                        source->binding->state == DETECTOR_PLAYBACK::State::FAILED)
                      detect_clear_injection_locked(true);
                  }
                }
                catch (...)
                {
                  CLog::Log(LOGERROR, "DetectActiveArea: failed to restore native result ownership");
                }
                CLog::Log(LOGERROR, "DetectActiveArea: explicit result application failed");
              }
            }
          });
    }
    catch (...)
    {
      return false;
    }
  }
  if (!s_bindingStarted)
    return false;
  s_bindingRequested = true;
  s_bindingChanged.notify_one();
  return true;
}

enum class DetectEdgeReason
{
  ORIGINAL,
  REFINED,
  BRIGHT_OUTER,
  NO_TRANSITION,
  AXIS_UNUSED,
  RETURN_TO_BLACK,
  CENTRE_UNSUPPORTED,
  STRIPS_UNSUPPORTED,
  PICTURE_UNSUPPORTED
};

struct DetectEdgeMeasurement
{
  uint16_t original{0};
  uint16_t value{UINT16_MAX}; // unknown, never a full-frame zero or a consensus vote
  DetectEdgeReason reason{DetectEdgeReason::ORIGINAL};
  int lane{-1};
  int depth{-1};
  int support{-1}; // not evaluated until all strips have been inspected
  uint16_t earliest{UINT16_MAX};
  uint16_t returnLevel{UINT16_MAX};
  uint16_t borders[9];
  uint16_t departures[9];

  explicit DetectEdgeMeasurement(uint16_t edge) : original(edge)
  {
    std::fill_n(borders, 9, UINT16_MAX);
    std::fill_n(departures, 9, UINT16_MAX);
  }

  bool RejectedSpatialEvidence() const
  {
    return reason == DetectEdgeReason::RETURN_TO_BLACK ||
           reason == DetectEdgeReason::CENTRE_UNSUPPORTED ||
           reason == DetectEdgeReason::STRIPS_UNSUPPORTED ||
           reason == DetectEdgeReason::PICTURE_UNSUPPORTED;
  }
};

static const char* detect_edge_reason(DetectEdgeReason reason)
{
  switch (reason)
  {
    case DetectEdgeReason::ORIGINAL: return "original";
    case DetectEdgeReason::REFINED: return "refined";
    case DetectEdgeReason::BRIGHT_OUTER: return "bright-outer";
    case DetectEdgeReason::NO_TRANSITION: return "no-transition";
    case DetectEdgeReason::AXIS_UNUSED: return "axis-unused";
    case DetectEdgeReason::RETURN_TO_BLACK: return "return-to-black";
    case DetectEdgeReason::CENTRE_UNSUPPORTED: return "centre-unsupported";
    case DetectEdgeReason::STRIPS_UNSUPPORTED: return "strips-unsupported";
    case DetectEdgeReason::PICTURE_UNSUPPORTED: return "picture-unsupported";
  }
  return "unknown";
}

static std::string detect_edge_lanes(const DetectEdgeMeasurement& edge)
{
  std::string text;
  for (int lane = 0; lane < 9; ++lane)
  {
    if (lane)
      text += ',';
    auto value = [](uint16_t number) {
      return number == UINT16_MAX ? std::string("?") : std::to_string(number);
    };
    text += value(edge.borders[lane]) + ':' + value(edge.departures[lane]);
  }
  return text;
}

enum class DetectAxisConfidence
{
  UNCERTAIN,
  STABLE,
  VARIABLE
};

struct DetectPairEvidence
{
  uint16_t candidate{0};
  int first{0}, second{0}, paired{0};
  int unknownFirst{0}, unknownSecond{0}, zeroFirst{0}, zeroSecond{0};
};

// Diagnostic hypotheses only. Independent endpoint support never substitutes
// for paired observations in the confidence decision.
static DetectPairEvidence detect_pair_evidence(const uint16_t* first, const uint16_t* second,
                                               int count)
{
  DetectPairEvidence best;
  for (int i = 0; i < count; ++i)
  {
    best.unknownFirst += first[i] == UINT16_MAX;
    best.unknownSecond += second[i] == UINT16_MAX;
    best.zeroFirst += first[i] == 0;
    best.zeroSecond += second[i] == 0;
  }
  for (int i = 0; i < count; ++i)
  {
    const uint16_t candidates[] = {first[i], second[i]};
    for (const auto candidate : candidates)
    {
      if (candidate <= 5 || candidate == UINT16_MAX)
        continue;
      int f = 0, s = 0, paired = 0;
      for (int j = 0; j < count; ++j)
      {
        const bool fm = first[j] != UINT16_MAX && std::abs(static_cast<int>(first[j]) - candidate) <= 5;
        const bool sm = second[j] != UINT16_MAX && std::abs(static_cast<int>(second[j]) - candidate) <= 5;
        f += fm;
        s += sm;
        paired += fm && sm && std::abs(static_cast<int>(first[j]) - second[j]) <= 5;
      }
      if (paired > best.paired || (paired == best.paired && f + s > best.first + best.second))
      {
        best.candidate = candidate;
        best.first = f;
        best.second = s;
        best.paired = paired;
      }
    }
  }
  return best;
}

// A bright centre can put the midpoint threshold well above dark image content
// at an encoded bar's real edge. Refine that estimate using distributed strips
// and a bounded departure from near-black. This can only reduce an edge: the
// original full-frame/smaller-bound evidence must never be hidden.
template<typename Luma>
static DetectEdgeMeasurement detect_refine_edge(const Luma& getY, int width, int height,
                                                bool vertical, bool reverse, uint16_t original,
                                                bool found, bool enabled = true)
{
  DetectEdgeMeasurement result(original);
  if (!enabled)
  {
    result.reason = DetectEdgeReason::AXIS_UNUSED;
    return result;
  }
  if (!found)
  {
    result.reason = DetectEdgeReason::NO_TRANSITION;
    return result;
  }
  result.value = original;
  if (original == 0)
    return result;
  constexpr int lanes = 9;
  constexpr int tolerance = 5;
  const int length = vertical ? height : width;
  const int cross = vertical ? width : height;
  const int strip = std::min(64, cross / 2);
  auto average = [&](int lane, int depth) -> uint32_t {
    const int start = lane * (cross - strip) / (lanes - 1);
    const int pos = reverse ? length - 1 - depth : depth;
    uint32_t sum = 0;
    for (int i = 0; i < strip; ++i)
      sum += vertical ? getY(pos, start + i) : getY(start + i, pos);
    return sum / strip;
  };
  // Classify the outer edge before an inward strip can reject refinement.
  // Known zero from any bright outer strip must not depend on lane order.
  for (int lane = 0; lane < lanes; ++lane)
  {
    const uint32_t border = average(lane, 0);
    result.borders[lane] = static_cast<uint16_t>(border);
    // A bright outer strip is direct full-frame/bar-intrusion evidence.
    if (border > 24)
    {
      result.value = 0;
      result.reason = DetectEdgeReason::BRIGHT_OUTER;
      result.lane = lane;
      result.depth = 0;
      return result;
    }
  }
  uint16_t earliest = original;
  for (int lane = 0; lane < lanes; ++lane)
  {
    const uint32_t border = result.borders[lane];
    for (int depth = 1; depth < original; ++depth)
    {
      // Six 8-bit luma codes tolerate compressed black without making the
      // threshold depend on an unrelated bright object at the frame centre.
      const uint32_t level = average(lane, depth);
      if (level > border + 6)
      {
        if (result.departures[lane] == UINT16_MAX)
        {
          result.departures[lane] = static_cast<uint16_t>(depth);
          earliest = std::min(earliest, result.departures[lane]);
          result.earliest = earliest;
        }
      }
      // A caption or compression stripe can span several strips. Returning
      // to near-black before the original edge contradicts a sustained image
      // boundary; fail closed instead of hiding genuine larger framing.
      else if (result.departures[lane] != UINT16_MAX)
      {
        result.value = UINT16_MAX;
        result.reason = DetectEdgeReason::RETURN_TO_BLACK;
        result.lane = lane;
        result.depth = depth;
        result.returnLevel = static_cast<uint16_t>(level);
        return result;
      }
    }
  }
  if (earliest == original)
    return result;
  int support = 0;
  for (const auto edge : result.departures)
    if (edge <= earliest + tolerance)
      ++support;
  // Require the centre strip to corroborate the distributed departure too:
  // side graphics touching the picture can persist through a genuinely wider
  // bar without a return to black. Unsupported earlier content is veto evidence.
  result.support = support;
  if (result.departures[lanes / 2] > earliest + tolerance)
  {
    result.value = UINT16_MAX;
    result.reason = DetectEdgeReason::CENTRE_UNSUPPORTED;
    return result;
  }
  // Distributed agreement supports a shallower boundary. A lone smaller
  // departure could be a caption/object in a bar: leave no positive crop on
  // this edge rather than allowing the centre estimate to erase that evidence.
  result.value = support >= 3 ? earliest : UINT16_MAX;
  result.reason = support >= 3 ? DetectEdgeReason::REFINED : DetectEdgeReason::STRIPS_UNSUPPORTED;
  return result;
}

// Placement-only photometry, never native L5 evidence. Strong departures use
// the conservative six-code threshold; dim picture may subsequently fall below
// it without returning to the observed black distribution. Individual peripheral
// strips can cross black objects inside the picture. Keep centre evidence and
// at least three departed strips above calibrated black when any strip returns;
// every inward row must also retain strong picture evidence. Inspect through
// the midpoint, beyond the legacy edge, so a stripe cannot end its validation.
// Graphics can still imitate picture: this estimates where to place subtitles,
// not an authored crop. It never exceeds the original/earliest observed edge.
template<typename Luma>
static DetectEdgeMeasurement detect_subtitle_edge(const Luma& getY, int width, int height,
                                                  bool vertical, bool reverse,
                                                  const DetectEdgeMeasurement& strict)
{
  if (strict.reason == DetectEdgeReason::NO_TRANSITION ||
      strict.reason == DetectEdgeReason::AXIS_UNUSED || strict.value == 0)
    return strict;
  DetectEdgeMeasurement result(strict.original);
  constexpr int lanes = 9;
  const int length = vertical ? height : width;
  const int cross = vertical ? width : height;
  const int strip = std::min(64, cross / 2);
  auto sum = [&](int lane, int depth) -> uint32_t {
    const int start = lane * (cross - strip) / (lanes - 1);
    const int pos = reverse ? length - 1 - depth : depth;
    uint32_t value = 0;
    for (int i = 0; i < strip; ++i)
      value += vertical ? getY(pos, start + i) : getY(start + i, pos);
    return value;
  };
  uint32_t blackMax[lanes];
  for (int lane = 0; lane < lanes; ++lane)
  {
    blackMax[lane] = sum(lane, 0);
    result.borders[lane] = static_cast<uint16_t>(blackMax[lane] / strip);
  }
  uint16_t earliest = strict.original;
  for (int depth = 1; depth < length / 2; ++depth)
  {
    uint32_t levels[lanes];
    bool strong = false;
    for (int lane = 0; lane < lanes; ++lane)
    {
      levels[lane] = sum(lane, depth);
      if (levels[lane] / strip > static_cast<uint32_t>(result.borders[lane]) + 6)
      {
        strong = true;
        if (result.departures[lane] == UINT16_MAX)
          result.departures[lane] = static_cast<uint16_t>(depth);
        earliest = std::min(earliest, result.departures[lane]);
      }
    }
    result.earliest = earliest;
    // All lanes establish the common black prefix before any lane calibrates
    // from this row. Later-departing dark picture must not enter that prefix.
    if (depth < earliest)
    {
      for (int lane = 0; lane < lanes; ++lane)
        blackMax[lane] = std::max(blackMax[lane], levels[lane]);
      continue;
    }
    if (!strong)
    {
      result.reason = DetectEdgeReason::PICTURE_UNSUPPORTED;
      result.depth = depth;
      return result;
    }
    int pictureSupport = 0;
    int returnedLane = -1;
    for (int lane = 0; lane < lanes; ++lane)
    {
      // Preserve fractional strip means. One normalized code above the maximum
      // observed prefix accommodates quantization without reusing the much
      // wider departure threshold as the definition of a black return.
      if (depth > result.departures[lane] && levels[lane] <= blackMax[lane] + strip)
      {
        if (returnedLane < 0 || lane == lanes / 2)
          returnedLane = lane;
      }
      if (result.departures[lane] <= depth && levels[lane] > blackMax[lane] + strip)
        ++pictureSupport;
    }
    if (returnedLane >= 0 &&
        (levels[lanes / 2] <= blackMax[lanes / 2] + strip || pictureSupport < 3))
    {
      result.reason = DetectEdgeReason::RETURN_TO_BLACK;
      result.lane = returnedLane;
      result.depth = depth;
      result.returnLevel = static_cast<uint16_t>(levels[returnedLane] / strip);
      return result;
    }
  }
  result.support = 0;
  for (const auto departure : result.departures)
    if (departure <= earliest + 5)
      ++result.support;
  if (earliest < strict.original)
  {
    if (result.departures[lanes / 2] > earliest + 5)
    {
      result.reason = DetectEdgeReason::CENTRE_UNSUPPORTED;
      return result;
    }
    if (result.support < 3)
    {
      result.reason = DetectEdgeReason::STRIPS_UNSUPPORTED;
      return result;
    }
  }
  result.value = earliest;
  result.reason = DetectEdgeReason::REFINED;
  return result;
}

static DetectAxisConfidence detect_axis_consensus(const uint16_t* first,
                                                  const uint16_t* second,
                                                  int count, uint16_t& border)
{
  constexpr int tolerance = 5; // coded pixels
  border = 0;
  // Unknowns neither vote nor erase a known framing contradiction. Keep every
  // seek position in the denominator; check known vetoes before abstaining.
  bool unknown = false;
  for (int i = 0; i < count; ++i)
    if (first[i] == UINT16_MAX || second[i] == UINT16_MAX)
      unknown = true;
  int bestSupport = 0;
  uint16_t candidate = 0;
  for (int i = 0; i < count; ++i)
  {
    if (first[i] == UINT16_MAX || second[i] == UINT16_MAX)
      continue;
    if (std::abs(static_cast<int>(first[i]) - second[i]) > tolerance)
      continue;
    const uint16_t value = std::min(first[i], second[i]);
    int support = 0;
    for (int j = 0; j < count; ++j)
    {
      if (first[j] != UINT16_MAX && second[j] != UINT16_MAX &&
          std::abs(static_cast<int>(first[j]) - second[j]) <= tolerance &&
          std::abs(static_cast<int>(first[j]) - value) <= tolerance &&
          std::abs(static_cast<int>(second[j]) - value) <= tolerance)
        ++support;
    }
    if (support > bestSupport || (support == bestSupport && value < candidate))
    {
      bestSupport = support;
      candidate = value;
    }
  }
  // Joint evidence from a strict majority; never synthesize an opposite edge
  // from independent modes or reorder the original paired observations.
  if (bestSupport < count / 2 + 1)
    return DetectAxisConfidence::UNCERTAIN;
  if (candidate > tolerance)
  {
    for (int i = 0; i < count; ++i)
    {
      // Smaller bounds include full-frame scenes, nonzero aspect changes and
      // content/captions intruding into a bar. A majority cannot overrule them.
      if ((first[i] != UINT16_MAX && first[i] + tolerance < candidate) ||
          (second[i] != UINT16_MAX && second[i] + tolerance < candidate))
        return DetectAxisConfidence::VARIABLE;
      // Both edges moving inward may be genuine narrower/asymmetric framing.
      // Only unilateral larger estimates are tolerated as dark-scene outliers.
      if (first[i] != UINT16_MAX && second[i] != UINT16_MAX &&
          first[i] > candidate + tolerance && second[i] > candidate + tolerance)
        return DetectAxisConfidence::VARIABLE;
    }
    if (!unknown)
      border = candidate;
  }
  return unknown ? DetectAxisConfidence::UNCERTAIN : DetectAxisConfidence::STABLE;
}

static bool detect_samples_consensus(const uint16_t* top, const uint16_t* bottom,
                                    const uint16_t* left, const uint16_t* right,
                                    int count, DetectResult& result)
{
  result = {};
  if (count < 6 || count > 14)
    return false;
  uint16_t vertical = 0, horizontal = 0;
  const auto v = detect_axis_consensus(top, bottom, count, vertical);
  const auto h = detect_axis_consensus(left, right, count, horizontal);
  if (v == DetectAxisConfidence::VARIABLE || h == DetectAxisConfidence::VARIABLE ||
      (v == DetectAxisConfidence::UNCERTAIN && h == DetectAxisConfidence::UNCERTAIN))
    return false;
  result = {vertical, vertical, horizontal, horizontal};
  return true;
}

static bool detect_subtitle_consensus(const uint16_t* top, const uint16_t* bottom,
                                      const uint16_t* left, const uint16_t* right,
                                      const bool* rejected, int count, DetectResult& result)
{
  if (!detect_samples_consensus(top, bottom, left, right, count, result) ||
      std::any_of(rejected, rejected + count, [](bool value) { return value; }))
    return false;
  // No aspect-ratio snap, and no inward movement within the temporal tolerance.
  // Preserve every smaller measured edge, independently on all four sides.
  for (int i = 0; i < count; ++i)
  {
    result.top = std::min(result.top, top[i]);
    result.bottom = std::min(result.bottom, bottom[i]);
    result.left = std::min(result.left, left[i]);
    result.right = std::min(result.right, right[i]);
  }
  return true;
}

struct DetectSpatialSample
{
  uint16_t edge[4] = {UINT16_MAX, UINT16_MAX, UINT16_MAX, UINT16_MAX};
  bool strong{false};
  bool window{false}; // proven rectangular inset, adapted text only
  bool raised{false}; // calibrated flat grey matte, adapted text only
};

// Distributed probes keep a bright centre or a dark object from defining an
// entire edge. Values are in the scanner's common eight-bit luma domain.
template<class Luma>
static DetectSpatialSample detect_spatial_sample(const Luma& getY, int width, int height)
{
  DetectSpatialSample sample;
  bool strong = true;
  for (int edge = 0; edge < 4; ++edge)
  {
    const bool vertical = edge < 2;
    const int depth = vertical ? height : width;
    const int breadth = vertical ? width : height;
    auto pixel = [&](int row, int lane) {
      const int cross = breadth / 10 + lane * (breadth - 2 * (breadth / 10) - 1) / 31;
      const int along = edge % 2 ? depth - row - 1 : row;
      return vertical ? getY(along, cross) : getY(cross, along);
    };
    uint32_t outer[96];
    for (int row = 0; row < 3; ++row)
      for (int lane = 0; lane < 32; ++lane)
        outer[row * 32 + lane] = pixel(row, lane);
    std::sort(std::begin(outer), std::end(outer));
    const uint32_t black = outer[85];
    if (black > 24)
    {
      sample.edge[edge] = 0;
      continue;
    }
    int consecutive = 0;
    int strongConsecutive = 0;
    for (int row = 0; row < depth / 3 + 2; ++row)
    {
      int coverage = 0;
      for (int lane = 0; lane < 32; ++lane)
        coverage += pixel(row, lane) > black + 6;
      consecutive = coverage >= 9 ? consecutive + 1 : 0;
      strongConsecutive = coverage >= 24 ? strongConsecutive + 1 : 0;
      if (consecutive >= 3)
      {
        sample.edge[edge] = static_cast<uint16_t>(row - 2);
        if (row > 6 && strongConsecutive < 3)
          strong = false;
        break;
      }
    }
    if (sample.edge[edge] == UINT16_MAX)
      strong = false;
  }
  sample.strong = strong;
  // Some encodes place uniformly raised grey mattes outside the picture.
  // Accept only paired flat prefixes with matching levels and sustained picture
  // departures. This calibration protects text and never establishes native L5.
  for (int axis = 0; axis < 2; ++axis)
  {
    const bool vertical = axis == 0;
    const int depth = vertical ? height : width;
    const int breadth = vertical ? width : height;
    uint16_t calibrated[2] = {UINT16_MAX, UINT16_MAX};
    uint32_t levels[2] = {};
    for (int side = 0; side < 2; ++side)
    {
      auto pixel = [&](int row, int lane) {
        const int cross = breadth / 10 + lane * (breadth - 2 * (breadth / 10) - 1) / 31;
        const int along = side ? depth - row - 1 : row;
        return vertical ? getY(along, cross) : getY(cross, along);
      };
      uint32_t outer[96];
      for (int row = 0; row < 3; ++row)
        for (int lane = 0; lane < 32; ++lane)
          outer[row * 32 + lane] = pixel(row, lane);
      std::sort(std::begin(outer), std::end(outer));
      const uint32_t black = outer[85];
      levels[side] = black;
      if (black <= 24 || black > 48 || outer[95] - outer[0] > 2)
        continue;
      int consecutive = 0;
      for (int row = 0; row < depth / 3 + 2; ++row)
      {
        int coverage = 0;
        for (int lane = 0; lane < 32; ++lane)
          coverage += pixel(row, lane) > black + 6;
        consecutive = coverage >= 16 ? consecutive + 1 : 0;
        if (consecutive >= 3)
        {
          calibrated[side] = static_cast<uint16_t>(row - 2);
          break;
        }
      }
      if (calibrated[side] == UINT16_MAX || calibrated[side] <= 8)
        continue;
      for (int row = 0; row < calibrated[side] - 2; ++row)
      {
        int coverage = 0;
        for (int lane = 0; lane < 32; ++lane)
          coverage += pixel(row, lane) > black + 6;
        if (coverage > 2)
        {
          calibrated[side] = UINT16_MAX;
          break;
        }
      }
    }
    if (calibrated[0] != UINT16_MAX && calibrated[1] != UINT16_MAX &&
        calibrated[0] > 8 && calibrated[1] > 8 &&
        std::abs(static_cast<int>(calibrated[0]) - calibrated[1]) <= 4 &&
        std::abs(static_cast<int>(levels[0]) - static_cast<int>(levels[1])) <= 2)
    {
      sample.edge[axis * 2] = calibrated[0];
      sample.edge[axis * 2 + 1] = calibrated[1];
      sample.raised = true;
    }
  }
  // Orthogonal bars reduce the full-frame departure coverage of a windowbox.
  // Prove its black prefixes and picture departures within the proposed window
  // instead. This permits a rare/asymmetric inset for text without giving it
  // any native crop authority. Two transition rows allow compressed soft edges.
  const auto* bounds = sample.edge;
  bool window = std::all_of(bounds, bounds + 4,
      [](uint16_t value) { return value > 8 && value != UINT16_MAX; }) &&
      bounds[0] + bounds[1] < height && bounds[2] + bounds[3] < width;
  for (int edge = 0; window && edge < 4; ++edge)
  {
    const bool vertical = edge < 2;
    const int depth = vertical ? height : width;
    const int start = vertical ? bounds[2] : bounds[0];
    const int end = vertical ? width - bounds[3] : height - bounds[1];
    const int breadth = end - start;
    auto pixel = [&](int row, int lane) {
      const int cross = start + breadth / 10 +
          lane * (breadth - 2 * (breadth / 10) - 1) / 31;
      const int along = edge % 2 ? depth - row - 1 : row;
      return vertical ? getY(along, cross) : getY(cross, along);
    };
    uint32_t outer[96];
    for (int row = 0; row < 3; ++row)
      for (int lane = 0; lane < 32; ++lane)
        outer[row * 32 + lane] = pixel(row, lane);
    std::sort(std::begin(outer), std::end(outer));
    const uint32_t black = outer[85];
    window = black <= 24;
    for (int row = 0; window && row < bounds[edge] + 3; ++row)
    {
      int coverage = 0;
      for (int lane = 0; lane < 32; ++lane)
        coverage += pixel(row, lane) > black + 6;
      if (row < bounds[edge] - 2)
        window = coverage <= 2;
      else if (row >= bounds[edge])
        window = coverage >= 16;
    }
  }
  sample.window = window;
  return sample;
}

// An envelope is only for adapted text. Native cropping additionally needs
// every sampled scene to support one invariant geometry and the strict path.
static bool detect_tiered_consensus(const DetectSpatialSample* samples, int count,
                                    DetectResult& text, bool& invariant)
{
  text = {};
  invariant = count >= 6;
  bool accepted = false;
  int firstKnown = -1;
  int fullEdge[4] = {};
  for (int i = 0; i < count; ++i)
  {
    const auto& sample = samples[i];
    const auto* p = sample.edge;
    if (sample.raised)
      invariant = false;
    const bool paired = std::all_of(p, p + 4, [](uint16_t v) { return v != UINT16_MAX; }) &&
        std::abs(static_cast<int>(p[0]) - p[1]) <= 4 &&
        std::abs(static_cast<int>(p[2]) - p[3]) <= 4;
    if (sample.window && !paired)
    {
      // A spatially proven window may be asymmetric or appear only once.
      // Its adapted-text envelope never establishes invariant native geometry.
      invariant = false;
      accepted = true;
      text.top = std::max(text.top, p[0]);
      text.bottom = std::max(text.bottom, p[1]);
      text.left = std::max(text.left, p[2]);
      text.right = std::max(text.right, p[3]);
    }
    if (!paired)
    {
      invariant = false;
      continue;
    }
    if (firstKnown < 0)
      firstKnown = i;
    for (int e = 0; e < 4; ++e)
    {
      fullEdge[e] += p[e] == 0;
      if (std::abs(static_cast<int>(p[e]) - samples[firstKnown].edge[e]) > 4)
        invariant = false;
    }
    int support = 0;
    for (int j = 0; j < count; ++j)
    {
      bool match = true;
      for (int e = 0; e < 4; ++e)
        match &= samples[j].edge[e] != UINT16_MAX &&
            std::abs(static_cast<int>(p[e]) - samples[j].edge[e]) <= 4;
      support += match;
    }
    if (!sample.strong && support < 2)
    {
      if (!sample.window)
        continue;
      invariant = false;
    }
    accepted = true;
    text.top = std::max(text.top, p[0]);
    text.bottom = std::max(text.bottom, p[1]);
    text.left = std::max(text.left, p[2]);
    text.right = std::max(text.right, p[3]);
  }
  // A few pixels of intermittent raster/graphic-edge darkness are not a
  // file-wide border when multiple scenes show picture at that coded edge.
  // Stable thin bars have no such full-frame observations and remain intact.
  if (text.top <= 8 && fullEdge[0] >= 2) text.top = 0;
  if (text.bottom <= 8 && fullEdge[1] >= 2) text.bottom = 0;
  if (text.left <= 8 && fullEdge[2] >= 2) text.left = 0;
  if (text.right <= 8 && fullEdge[3] >= 2) text.right = 0;
  return accepted;
}

// Cropping one proven axis does not require cropping an unrelated dark edge.
// Every admitted position must corroborate the positive axis, including the
// strict proposed-prefix caption checks. Unknown or changing opposite-axis evidence is
// retained as zero native crop; it still contributes to the text envelope.
static bool detect_strict_positive_axis(const uint16_t* first, const uint16_t* second,
                                       const bool* rejected, const DetectSpatialSample* spatial,
                                       int count, int edge, uint16_t& border)
{
  border = 0;
  if (count < 6 || count > 14 ||
      std::any_of(rejected, rejected + count, [](bool value) { return value; }) ||
      detect_axis_consensus(first, second, count, border) != DetectAxisConfidence::STABLE ||
      border <= 4)
    return false;
  for (int i = 0; i < count; ++i)
  {
    if (spatial[i].raised)
      return false;
    const auto* pair = spatial[i].edge + edge;
    if (pair[0] == UINT16_MAX || pair[1] == UINT16_MAX ||
        std::abs(static_cast<int>(pair[0]) - pair[1]) > 4 ||
        std::abs(static_cast<int>(pair[0]) - border) > 4 ||
        std::abs(static_cast<int>(pair[1]) - border) > 4)
      return false;
  }
  return true;
}

struct DetectPositionProgress
{
  std::atomic<int>& completed;
  const int position;
  ~DetectPositionProgress() { completed.store(position); }
};

static void detect_finish_scan_state(const std::shared_ptr<DetectSource>& source,
                                     const CAMLNativeWorker::Run& run)
{
  if (!source->standalone)
  {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    if (!run.Cancelled() && source == s_detectSource && !source->superseded->load())
      s_detectState.store(source->scanState.load());
  }
}

// Container headers can prove a crop without opening a decoder or seeking any
// sample frames. Unknown/conflicting/anamorphic aspect is deliberately not proof.
static bool detect_metadata_crop(const std::shared_ptr<DetectSource>& source,
                                 const AVFormatContext* context)
{
  if (!source->standalone || !context ||
      (source->streamIndex < 0 && (context->ctx_flags & AVFMTCTX_NOHEADER)))
    return false;
  int selected = -1;
  int videos = 0;
  for (unsigned i = 0; i < context->nb_streams; ++i)
  {
    const auto* stream = context->streams[i];
    if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
        (stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
      continue;
    ++videos;
    if (source->streamIndex >= 0 && source->streamIndex != static_cast<int>(i))
      continue;
    if (selected >= 0)
      return false;
    selected = static_cast<int>(i);
  }
  if (selected < 0)
    return false;
  const auto* stream = context->streams[selected];
  const auto* parameters = stream->codecpar;
  const auto sar = stream->sample_aspect_ratio.num > 0 && stream->sample_aspect_ratio.den > 0 ?
      stream->sample_aspect_ratio : parameters->sample_aspect_ratio;
  const auto parameterSAR = parameters->sample_aspect_ratio;
  if (sar.num <= 0 || sar.den <= 0 || sar.num != sar.den ||
      (parameterSAR.num > 0 && parameterSAR.den > 0 && parameterSAR.num != parameterSAR.den) ||
      parameters->codec_id <= 0 || parameters->height <= 0)
    return false;
  const double aspect = static_cast<double>(parameters->width) / parameters->height;
  if (!detect_coded_crop(parameters->width, parameters->height, aspect))
    return false;
  source->scannedWidth = parameters->width;
  source->scannedHeight = parameters->height;
  source->scannedStream = selected;
  source->scannedCodec = parameters->codec_id;
  source->scannedAspect = aspect;
  source->uniqueStream = videos == 1 && !(context->ctx_flags & AVFMTCTX_NOHEADER);
  source->preCropped = true;
  source->scanState = DV_DETECT_SKIP_NON16X9;
  return true;
}

static void DetectActiveAreaFromFile(const std::shared_ptr<DetectSource>& source,
                                     const CAMLNativeWorker::Run& run)
{
  const std::string& filePath = source->path;
  const auto probeName = URIUtils::GetFileName(CURL(filePath).GetFileName());
  AVFormatContext* fmtCtx = nullptr;
  AVCodecContext* codecCtx = nullptr;
  AVFrame* frame = nullptr;
  AVPacket pkt;
  AVIOContext* avioCtx = nullptr;
  XFILE::CFile file;
  DetectInput input{file, run, source.get()};
  std::function<bool()> interrupted = [&input] { return detect_input_interrupt_cb(&input) != 0; };
  bool retry = false;
  auto& state = source->scanState;
  int codedWidth = source->width, codedHeight = source->height;
  uint8_t* avioBuf = nullptr;
  const int bufSize = 32768;
  int videoIdx = -1;
  uint16_t detTop = 0, detBottom = 0, detLeft = 0, detRight = 0;
  bool nativeHighConfidence = false;
  const bool throttle = !source->standalone && (!source->nativeDV || detect_throttle_enabled());
  if (throttle)
    CLog::Log(LOGDEBUG, "DetectActiveArea: cache-aware I/O throttle enabled");

  /* BDMV/DVD: the file path is a bluray:// or dvd:// playlist URL that
   * our AVIO wrapper can't resolve — the VFS handler needs the full Kodi
   * playback context.  Skip early instead of failing at avformat_open. */
  if (StringUtils::StartsWithNoCase(filePath, "bluray://") ||
      StringUtils::StartsWithNoCase(filePath, "dvd://"))
  {
    CLog::Log(LOGINFO, "DetectActiveArea: disc source ({}) — skipping",
              filePath.substr(0, filePath.find("//")+2));
    state.store(DV_DETECT_SKIPPED);
    goto cleanup;
  }

  if (!source->standalone && !detect_wait_for_startup_hold(run))
    goto cleanup;

  /* Cache-aware throttle: wait for playback to build a safety margin before we
   * start competing for the device.  If the cache can't even reach the floor
   * within the cap, the device is too slow to scan without starving playback —
   * skip rather than cause a stall. */
  if (throttle)
  {
    const int lvl = detect_wait_for_cache(run, kDetectCacheTargetPct, 12000);
    if (lvl < 0)
      goto cleanup; /* cancelled */
    if (lvl < kDetectCacheFloorPct)
    {
      CLog::Log(LOGINFO, "DetectActiveArea: playback cache stuck at {}% after wait — "
                "device too slow to scan without starving playback, skipping", lvl);
      state.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }
    CLog::Log(LOGDEBUG, "DetectActiveArea: throttle — playback cache at {}%, starting scan", lvl);
  }

  /* Arm the mid-read cache guard for everything from here on (open, find-stream,
   * and the per-seek reads) so detect_interrupt_cb can abort an in-flight read
   * that drains playback's buffer. */
  s_detectThrottleActive.store(throttle);

  /* Open through Kodi VFS — supports nfs://, smb://, local paths, etc. */
  if (source->standalone)
    source->metadataDeadline.Start(std::chrono::seconds(10));
  if (detect_input_interrupt_cb(&input))
    goto cleanup;
  if (!file.Open(filePath, XFILE::READ_NO_CACHE) || detect_input_interrupt_cb(&input))
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: failed to open detector input");
    goto cleanup;
  }

  // Optional same-thread backend polling. Curl supports it across reconnects;
  // other synchronous VFS implementations may only be checked after return.
  file.IoControl(XFILE::IOCTRL_READ_INTERRUPT, &interrupted);
  file.IoControl(XFILE::IOCTRL_SET_RETRY, &retry);

  avioBuf = static_cast<uint8_t*>(av_malloc(bufSize));
  if (!avioBuf)
    goto cleanup;

  avioCtx = avio_alloc_context(avioBuf, bufSize, 0, &input,
                               detect_avio_read, nullptr, detect_avio_seek);
  if (!avioCtx)
  {
    av_free(avioBuf);
    goto cleanup;
  }

  fmtCtx = avformat_alloc_context();
  if (!fmtCtx)
    goto cleanup;
  fmtCtx->pb = avioCtx;
  /* avformat_open_input sets this itself when pb is pre-supplied, but the
   * cancel check below can reach avformat_close_input on a never-opened
   * context — without the flag that path frees our custom pb (and hands the
   * stack VFS context to ffurl_close).  Set it explicitly so we own avioCtx on
   * every exit path. */
  fmtCtx->flags |= AVFMT_FLAG_CUSTOM_IO;
  fmtCtx->interrupt_callback.callback = detect_input_interrupt_cb;
  fmtCtx->interrupt_callback.opaque = &input;

  if (run.Cancelled())
    goto cleanup;

  // A standalone header-only crop probe has a separate ten-second soft budget.
  // Synchronous VFS calls can overrun; callbacks/post-call checks still cancel
  // safely. The ordinary scanner's open/find-info contract is unchanged.
  if (avformat_open_input(&fmtCtx, probeName.c_str(), nullptr, nullptr) < 0 ||
      detect_input_interrupt_cb(&input))
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: failed to probe detector input");
    goto cleanup;
  }

  if (detect_metadata_crop(source, fmtCtx))
    goto cleanup;
  source->metadataDeadline.Clear();

  /* MPEG-TS (m2ts/ts) has no reliable seek index — byte-position estimation
   * often produces stale frames (decoder returns same frame repeatedly).
   * Skip rather than waste I/O on unreliable seeks. */
  if (fmtCtx->iformat && fmtCtx->iformat->name &&
      (strstr(fmtCtx->iformat->name, "mpegts") ||
       strstr(fmtCtx->iformat->name, "m2ts")))
  {
    CLog::Log(LOGINFO, "DetectActiveArea: MPEG-TS container ({}) — skipping, "
              "seek unreliable", fmtCtx->iformat->name);
    state.store(DV_DETECT_SKIPPED);
    goto cleanup;
  }

  if (avformat_find_stream_info(fmtCtx, nullptr) < 0)
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: failed to find stream info");
    goto cleanup;
  }

  if (source->streamIndex < 0 && (fmtCtx->ctx_flags & AVFMTCTX_NOHEADER))
  {
    state.store(DV_DETECT_SKIPPED); // future streams can invalidate default selection
    goto cleanup;
  }

  source->uniqueStream = std::count_if(fmtCtx->streams, fmtCtx->streams + fmtCtx->nb_streams,
      [](const AVStream* stream) { return stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
          !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC); }) == 1 &&
      !(fmtCtx->ctx_flags & AVFMTCTX_NOHEADER);
  for (unsigned i = 0; i < fmtCtx->nb_streams; i++)
  {
    if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
        !(fmtCtx->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC))
    {
      if (source->streamIndex >= 0 && i != static_cast<unsigned>(source->streamIndex))
        continue;
      // Without a selected-demux-stream identity, multi-video files are ambiguous.
      if (videoIdx >= 0)
      {
        state.store(DV_DETECT_SKIPPED);
        goto cleanup;
      }
      videoIdx = i;
    }
  }
  if (videoIdx < 0)
  {
    CLog::Log(LOGWARNING, "DetectActiveArea: no video stream found");
    goto cleanup;
  }

  if (source->codecHint > 0 &&
      fmtCtx->streams[videoIdx]->codecpar->codec_id != source->codecHint)
  {
    state.store(DV_DETECT_SKIPPED);
    goto cleanup;
  }

  {
    const AVCodec* codec = avcodec_find_decoder(fmtCtx->streams[videoIdx]->codecpar->codec_id);
    if (!codec)
    {
      CLog::Log(LOGWARNING, "DetectActiveArea: no decoder for codec id {}",
                fmtCtx->streams[videoIdx]->codecpar->codec_id);
      goto cleanup;
    }

    codecCtx = avcodec_alloc_context3(codec);
    if (!codecCtx)
      goto cleanup;

    avcodec_parameters_to_context(codecCtx, fmtCtx->streams[videoIdx]->codecpar);
    /* Use 2 threads for software decode — fast enough, doesn't starve playback */
    codecCtx->thread_count = 2;
    /* Only decode keyframes — we need one frame per seek position, not a
     * full GOP. Dramatically reduces decode time for P7 FEL content where
     * the decoder otherwise processes entire reference frame chains. */
    codecCtx->skip_frame = AVDISCARD_NONKEY;
    codecCtx->skip_loop_filter = AVDISCARD_ALL;

    if (avcodec_open2(codecCtx, codec, nullptr) < 0)
    {
      CLog::Log(LOGWARNING, "DetectActiveArea: failed to open codec");
      goto cleanup;
    }
  }

  if (source->standalone)
  {
    codedWidth = codecCtx->width;
    codedHeight = codecCtx->height;
  }
  source->scannedWidth = codedWidth;
  source->scannedHeight = codedHeight;
  source->scannedStream = videoIdx;
  source->scannedCodec = codecCtx->codec_id;
  {
    const auto sar = fmtCtx->streams[videoIdx]->sample_aspect_ratio;
    const auto fallback = codecCtx->sample_aspect_ratio;
    const auto pixelAspect = sar.num > 0 && sar.den > 0 ? sar : fallback;
    source->scannedAspect = pixelAspect.num > 0 && pixelAspect.den > 0 && codedHeight > 0 ?
        static_cast<double>(codedWidth) * pixelAspect.num / pixelAspect.den / codedHeight : 0.0;
  }

  CLog::Log(LOGDEBUG, "DetectActiveArea: opened {}x{} codec id {} for scanning",
            codecCtx->width, codecCtx->height, codecCtx->codec_id);

  frame = av_frame_alloc();
  if (!frame)
    goto cleanup;

  av_init_packet(&pkt);

  /* Sample at 14 spread positions for robustness against fades, title cards,
   * or dark scenes. If a frame doesn't have enough contrast for reliable
   * border detection, retry at +1% offsets to stay in the same scene.
   * All samples are collected (no early exit) to detect variable AR content. */
  {
    const int seekPercents[] = {0, 15, 30, 45, 60, 75, 88, 5, 22, 38, 52, 67, 81, 89};
    const int numSeeks = 14;
    const int maxRetries = 8;
    const uint32_t minContrast = 10; /* minimum border-vs-content difference for detection */
    uint16_t samples_top[14] = {}, samples_bottom[14] = {};
    uint16_t samples_left[14] = {}, samples_right[14] = {};
    bool samples_rejected[14] = {};
    bool vertical_rejected[14] = {}, horizontal_rejected[14] = {};
    uint16_t guarded_top[14] = {}, guarded_bottom[14] = {};
    uint16_t guarded_left[14] = {}, guarded_right[14] = {};
    uint16_t subtitle_top[14] = {}, subtitle_bottom[14] = {};
    uint16_t subtitle_left[14] = {}, subtitle_right[14] = {};
    bool subtitle_rejected[14] = {};
    DetectSpatialSample spatial[14];
    int validSamples = 0;
    bool authoredPositive = false;
    int lastWidth = 0, lastHeight = 0;
    /* Stale-frame detection: catches broken-seek cases (format-specific
     * quirks beyond the MPEG-TS skip) where the decoder returns the same
     * frame repeatedly.  If we see identical pixel values across several
     * seek positions, abort — it's not producing fresh data. */
    uint32_t staleRow0 = UINT32_MAX, staleMid = UINT32_MAX, staleLast = UINT32_MAX;
    int staleCount = 0;
    const int maxStale = 5;
    bool staleAbort = false;

    for (int s = 0; s < numSeeks && validSamples < numSeeks; s++)
    {
      if (run.Cancelled() || s_detectCacheStarved.load())
        break;
      // Retries and unusable frames still complete one requested position.
      DetectPositionProgress progress{source->completedPositions, s + 1};

      /* Cache-aware throttle: before each seek, wait for the player buffer to
       * refill so our reads don't drain it below empty.  Replaces the old fixed
       * 500ms yield, which was far shorter than a single far-offset keyframe
       * read and so never prevented starvation on slow local devices. */
      if (throttle && s > 0 && detect_wait_for_cache(run, kDetectCacheTargetPct, 8000) < 0)
        break; /* cancelled */

      // One budget covers this requested position and all scene retries.
      // Deliberate admission/cache waiting above is outside that budget.
      source->positionDeadline.Start(std::chrono::seconds(source->policy->seconds));
      bool usable = false;
      int measuredSeekPct = seekPercents[s];

      for (int retry = 0; retry <= maxRetries && !usable; retry++)
      {
        /* detect_interrupt_cb aborts an in-flight read on critical cache; stop
         * retrying immediately rather than re-seek and thrash the device more. */
        if (detect_input_interrupt_cb(&input))
          goto cleanup;
        int seekPct = seekPercents[s] + retry;
        if (seekPct > 90) break;

        if (fmtCtx->duration > 0)
        {
          avcodec_flush_buffers(codecCtx);
          av_seek_frame(fmtCtx, -1,
                        fmtCtx->duration * seekPct / 100,
                        AVSEEK_FLAG_BACKWARD);
          if (detect_input_interrupt_cb(&input))
            goto cleanup;
        }
        else if (s > 0 || retry > 0)
          break; /* unseekable — one attempt only */

        /* Decode one frame. Count only video packets toward the limit —
         * multi-stream remuxes (DV P7 with 12+ streams) can have very few
         * video packets per 100 total. Also drain the decoder properly:
         * it may need several packets before producing a frame. */
        bool gotFrame = false;
        for (int vidPkts = 0; vidPkts < 50 && !gotFrame; )
        {
          if (detect_input_interrupt_cb(&input))
            goto cleanup;
          if (av_read_frame(fmtCtx, &pkt) < 0)
          {
            if (detect_input_interrupt_cb(&input))
              goto cleanup;
            break;
          }
          if (detect_input_interrupt_cb(&input))
          {
            av_packet_unref(&pkt);
            goto cleanup;
          }
          if (pkt.stream_index != videoIdx)
          {
            av_packet_unref(&pkt);
            continue;
          }
          vidPkts++;
          avcodec_send_packet(codecCtx, &pkt);
          av_packet_unref(&pkt);
          if (detect_input_interrupt_cb(&input))
            goto cleanup;
          while (avcodec_receive_frame(codecCtx, frame) == 0)
          {
            gotFrame = true;
            break;
          }
        }

        /* Flush: the decoder may hold a decoded frame waiting for the next
         * packet (dual-RPU DV, B-frame reordering). Send NULL to drain. */
        if (!gotFrame)
        {
          if (detect_input_interrupt_cb(&input))
            goto cleanup;
          avcodec_send_packet(codecCtx, nullptr);
          if (detect_input_interrupt_cb(&input))
            goto cleanup;
          if (avcodec_receive_frame(codecCtx, frame) == 0)
            gotFrame = true;
        }

        if (detect_input_interrupt_cb(&input))
          goto cleanup;
        if (!gotFrame || !frame->data[0] || frame->width < 64 || frame->height < 64)
          continue;

        if (frame->width != codedWidth || frame->height != codedHeight ||
            (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P &&
             frame->format != AV_PIX_FMT_YUV422P && frame->format != AV_PIX_FMT_YUVJ422P &&
             frame->format != AV_PIX_FMT_YUV444P && frame->format != AV_PIX_FMT_YUVJ444P &&
             frame->format != AV_PIX_FMT_NV12 && frame->format != AV_PIX_FMT_NV21 &&
             frame->format != AV_PIX_FMT_YUV420P10LE && frame->format != AV_PIX_FMT_P010LE))
        {
          state.store(DV_DETECT_SKIPPED);
          goto cleanup;
        }
        lastWidth = frame->width;
        lastHeight = frame->height;
        const int stride = frame->linesize[0];
        const uint8_t* yData = frame->data[0];
        const bool isP010 = frame->format == AV_PIX_FMT_P010LE;
        const bool is10bit = isP010 || frame->format == AV_PIX_FMT_YUV420P10LE;
        if (stride < lastWidth * (is10bit ? 2 : 1))
        {
          state.store(DV_DETECT_SKIPPED);
          goto cleanup;
        }
        const int shift = isP010 ? 8 : (is10bit ? 2 : 0);
        const int sampleW = std::min(64, lastWidth / 2);
        const int sampleStartX = lastWidth / 2 - sampleW / 2;

        auto getY = [&](int row, int col) -> uint32_t {
          if (is10bit)
            return reinterpret_cast<const uint16_t*>(yData + row * stride)[col] >> shift;
          return yData[row * stride + col];
        };

        uint32_t row0Y = getY(0, lastWidth / 2);
        uint32_t midY = getY(lastHeight / 2, lastWidth / 2);
        uint32_t lastY = getY(lastHeight - 1, lastWidth / 2);
        uint32_t borderY = std::min(row0Y, lastY);
        uint32_t vContrast = (midY > borderY) ? (midY - borderY) : 0;

        /* Horizontal contrast: for pillarbox content (e.g. 4:3 in 16:9),
         * vertical contrast may be low but L/R edge-vs-center differs. */
        uint32_t col0Y = getY(lastHeight / 2, 0);
        uint32_t colLastY = getY(lastHeight / 2, lastWidth - 1);
        uint32_t colBorderY = std::min(col0Y, colLastY);
        uint32_t hContrast = (midY > colBorderY) ? (midY - colBorderY) : 0;
        uint32_t contrast = std::max(vContrast, hContrast);

        CLog::Log(LOGDEBUG, "DetectActiveArea: sample at {}%: {}x{} fmt={} shift={} "
                  "row0={} mid={} last={} contrast={} (v={} h={})",
                  seekPct, lastWidth, lastHeight, frame->format, shift,
                  row0Y, midY, lastY, contrast, vContrast, hContrast);

        /* Stale-frame check: if the decoder keeps returning the exact same
         * pixel values, seeks aren't working.  Abort rather than waste I/O. */
        if (row0Y == staleRow0 && midY == staleMid && lastY == staleLast)
        {
          if (++staleCount >= maxStale)
          {
            CLog::Log(LOGWARNING, "DetectActiveArea: decoder returning identical "
                      "frames ({} times) — seeks not working, aborting",
                      staleCount);
            staleAbort = true;
            break;
          }
        }
        else
        {
          staleCount = 0;
          staleRow0 = row0Y; staleMid = midY; staleLast = lastY;
        }

        if (contrast < minContrast)
        {
          CLog::Log(LOGDEBUG, "DetectActiveArea: insufficient contrast at {}% ({}), retrying",
                    seekPct, contrast);
          continue;
        }
        usable = true;
        measuredSeekPct = seekPct;
      }

      if (detect_input_interrupt_cb(&input))
        goto cleanup;
      if (staleAbort)
      {
        state.store(DV_DETECT_FAILED);
        goto cleanup;
      }

      if (!usable)
      {
        source->positionDeadline.Clear();
        continue;
      }

      /* Re-derive frame accessors from the decoded frame (still valid) */
      const int stride = frame->linesize[0];
      const uint8_t* yData = frame->data[0];
      const bool isP010 = frame->format == AV_PIX_FMT_P010LE;
      const bool is10bit = isP010 || frame->format == AV_PIX_FMT_YUV420P10LE;
      const int shift = isP010 ? 8 : (is10bit ? 2 : 0);
      const int sampleW = std::min(64, lastWidth / 2);
      const int sampleStartX = lastWidth / 2 - sampleW / 2;

      auto getY = [&](int row, int col) -> uint32_t {
        if (is10bit)
          return reinterpret_cast<const uint16_t*>(yData + row * stride)[col] >> shift;
        return yData[row * stride + col];
      };

      /* Adaptive scan threshold: midpoint between border and content levels.
       * Handles dark DV content (Foundation: border=16, content=28 → threshold=22)
       * where a fixed threshold of 32 would miss the transition entirely. */
      uint32_t borderAvg = 0, contentAvg = 0;
      for (int i = 0; i < sampleW; i++) borderAvg += getY(0, sampleStartX + i);
      for (int i = 0; i < sampleW; i++) contentAvg += getY(lastHeight / 2, sampleStartX + i);
      borderAvg /= sampleW;
      contentAvg /= sampleW;
      uint32_t scanThreshold = (borderAvg + contentAvg) / 2;

      uint16_t sTop = 0, sBottom = 0, sLeft = 0, sRight = 0;
      bool foundTop = false, foundBottom = false, foundLeft = false, foundRight = false;

      for (int row = 0; row < lastHeight / 2; row++)
      {
        uint32_t sum = 0;
        for (int i = 0; i < sampleW; i++) sum += getY(row, sampleStartX + i);
        if (sum / sampleW > scanThreshold) { sTop = static_cast<uint16_t>(row); foundTop = true; break; }
      }
      for (int row = lastHeight - 1; row >= lastHeight / 2; row--)
      {
        uint32_t sum = 0;
        for (int i = 0; i < sampleW; i++) sum += getY(row, sampleStartX + i);
        if (sum / sampleW > scanThreshold) { sBottom = static_cast<uint16_t>(lastHeight - 1 - row); foundBottom = true; break; }
      }
      /* Skip L/R scan when frame is already wider than 16:9 — pillarbox
       * is impossible on a 16:9 display, and dark edges cause false positives. */
      if (lastWidth * 1000 / lastHeight < 1778)
      {
        const int sampleH = std::min(64, lastHeight / 2);
        const int sampleStartY = lastHeight / 2 - sampleH / 2;

        /* Separate L/R threshold from column-based sampling — the row-based
         * scanThreshold is calibrated for letterbox (horizontal border brightness)
         * and can be completely wrong for pillarbox. Justice League: row-based
         * threshold ≈30 missed 480px bars because bar/content were both dark
         * horizontally but had clear vertical contrast at the L/R edges. */
        uint32_t lrBorderAvg = 0, lrContentAvg = 0;
        for (int i = 0; i < sampleH; i++) lrBorderAvg += getY(sampleStartY + i, 0);
        for (int i = 0; i < sampleH; i++) lrContentAvg += getY(sampleStartY + i, lastWidth / 2);
        lrBorderAvg /= sampleH;
        lrContentAvg /= sampleH;
        uint32_t lrThreshold = (lrBorderAvg + lrContentAvg) / 2;

        for (int col = 0; col < lastWidth / 2; col++)
        {
          uint32_t sum = 0;
          for (int i = 0; i < sampleH; i++) sum += getY(sampleStartY + i, col);
          if (sum / sampleH > lrThreshold) { sLeft = static_cast<uint16_t>(col); foundLeft = true; break; }
        }
        for (int col = lastWidth - 1; col >= lastWidth / 2; col--)
        {
          uint32_t sum = 0;
          for (int i = 0; i < sampleH; i++) sum += getY(sampleStartY + i, col);
          if (sum / sampleH > lrThreshold) { sRight = static_cast<uint16_t>(lastWidth - 1 - col); foundRight = true; break; }
        }
      }

      const bool horizontalEnabled = lastWidth * 1000 / lastHeight < 1778;
      const DetectEdgeMeasurement measurements[] = {
          detect_refine_edge(getY, lastWidth, lastHeight, true, false, sTop, foundTop),
          detect_refine_edge(getY, lastWidth, lastHeight, true, true, sBottom, foundBottom),
          detect_refine_edge(getY, lastWidth, lastHeight, false, false, sLeft, foundLeft, horizontalEnabled),
          detect_refine_edge(getY, lastWidth, lastHeight, false, true, sRight, foundRight, horizontalEnabled)};
      spatial[validSamples] = detect_spatial_sample(getY, lastWidth, lastHeight);
      CLog::Log(LOGINFO, "DetectActiveArea: distributed sample={} seek={}% pts={} "
                "T={} B={} L={} R={} strong={}", validSamples + 1, measuredSeekPct,
                frame->best_effort_timestamp, spatial[validSamples].edge[0],
                spatial[validSamples].edge[1], spatial[validSamples].edge[2],
                spatial[validSamples].edge[3], spatial[validSamples].strong);
      // Validate only the proposed black prefix. A legacy centre-line edge
      // can lie deep inside dark picture, where a return to black is unrelated
      // to the proposed crop. Reuse the strict caption/spatial guard on every
      // distributed candidate; content within that prefix still vetoes it.
      const auto* proposed = spatial[validSamples].edge;
      const DetectEdgeMeasurement guarded[] = {
          detect_refine_edge(getY, lastWidth, lastHeight, true, false, proposed[0], proposed[0] != UINT16_MAX),
          detect_refine_edge(getY, lastWidth, lastHeight, true, true, proposed[1], proposed[1] != UINT16_MAX),
          detect_refine_edge(getY, lastWidth, lastHeight, false, false, proposed[2], proposed[2] != UINT16_MAX),
          detect_refine_edge(getY, lastWidth, lastHeight, false, true, proposed[3], proposed[3] != UINT16_MAX)};
      guarded_top[validSamples] = guarded[0].value;
      guarded_bottom[validSamples] = guarded[1].value;
      guarded_left[validSamples] = guarded[2].value;
      guarded_right[validSamples] = guarded[3].value;
      sTop = measurements[0].value;
      sBottom = measurements[1].value;
      sLeft = measurements[2].value;
      sRight = measurements[3].value;
      const bool rejectedSpatial = std::any_of(std::begin(measurements), std::end(measurements),
          [](const auto& edge) { return edge.RejectedSpatialEvidence(); });
      const DetectEdgeMeasurement subtitleMeasurements[] = {
          detect_subtitle_edge(getY, lastWidth, lastHeight, true, false, measurements[0]),
          detect_subtitle_edge(getY, lastWidth, lastHeight, true, true, measurements[1]),
          detect_subtitle_edge(getY, lastWidth, lastHeight, false, false, measurements[2]),
          detect_subtitle_edge(getY, lastWidth, lastHeight, false, true, measurements[3])};

      samples_top[validSamples] = sTop;
      samples_bottom[validSamples] = sBottom;
      samples_left[validSamples] = sLeft;
      samples_right[validSamples] = sRight;
      samples_rejected[validSamples] = rejectedSpatial;
      vertical_rejected[validSamples] = guarded[0].RejectedSpatialEvidence() ||
                                       guarded[1].RejectedSpatialEvidence();
      horizontal_rejected[validSamples] = guarded[2].RejectedSpatialEvidence() ||
                                         guarded[3].RejectedSpatialEvidence();
      subtitle_top[validSamples] = subtitleMeasurements[0].value;
      subtitle_bottom[validSamples] = subtitleMeasurements[1].value;
      subtitle_left[validSamples] = subtitleMeasurements[2].value;
      subtitle_right[validSamples] = subtitleMeasurements[3].value;
      subtitle_rejected[validSamples] = std::any_of(
          std::begin(subtitleMeasurements), std::end(subtitleMeasurements),
          [](const auto& edge) { return edge.RejectedSpatialEvidence(); });
      // Bounded to four records per admitted seek position (at most 28/run),
      // no extra frames/I/O or media URL. '?' means unvisited/no departure.
      const char* names[] = {"T", "B", "L", "R"};
      for (int edge = 0; edge < 4; ++edge)
      {
        const auto& measurement = measurements[edge];
        CLog::Log(LOGINFO, "DetectActiveArea: evidence sample={} seek={}% pts={} tb={}/{} "
                  "edge={} original={} result={} reason={} lane={} depth={} support={} earliest={} return-luma={} "
                  "lanes(border:first)=[{}] subtitle-result={} subtitle-reason={}",
                  validSamples + 1, measuredSeekPct, frame->best_effort_timestamp,
                  fmtCtx->streams[videoIdx]->time_base.num, fmtCtx->streams[videoIdx]->time_base.den,
                  names[edge], measurement.original,
                  measurement.value == UINT16_MAX ? -1 : static_cast<int>(measurement.value),
                  detect_edge_reason(measurement.reason), measurement.lane, measurement.depth,
                  measurement.support,
                  measurement.earliest == UINT16_MAX ? -1 : static_cast<int>(measurement.earliest),
                  measurement.returnLevel == UINT16_MAX ? -1 : static_cast<int>(measurement.returnLevel),
                  detect_edge_lanes(measurement),
                  subtitleMeasurements[edge].value == UINT16_MAX ? -1 :
                      static_cast<int>(subtitleMeasurements[edge].value),
                  detect_edge_reason(subtitleMeasurements[edge].reason));
      }
      validSamples++;

      CLog::Log(LOGDEBUG, "DetectActiveArea: sample {}: T={} B={} L={} R={}",
                validSamples, sTop == UINT16_MAX ? -1 : static_cast<int>(sTop),
                sBottom == UINT16_MAX ? -1 : static_cast<int>(sBottom),
                sLeft == UINT16_MAX ? -1 : static_cast<int>(sLeft),
                sRight == UINT16_MAX ? -1 : static_cast<int>(sRight));

      /* No early exit — always collect all available samples.
       * Variable AR content (IMAX + scope) needs every sample to detect
       * the full-frame outlier that prevents a false scope crop. */

      // Current source metadata keeps native authority. Adapted text still
      // needs an independent bounded pixel scan when authored offsets are too
      // small; it cannot replace native L5 or an explicit manual override.
      if (source->nativeDV && !source->standalone && !source->subtitleOnly)
      {
        const auto srcMeta = CServiceBroker::GetDataCacheCore().GetVideoDoViFrameMetadata();
        if (srcMeta.has_level5_metadata && !srcMeta.level5_detected &&
            (srcMeta.level5_active_area_top_offset || srcMeta.level5_active_area_bottom_offset ||
             srcMeta.level5_active_area_left_offset || srcMeta.level5_active_area_right_offset))
        {
          authoredPositive = true;
          if (!detect_native_result_enabled(source) &&
              !settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA))
          {
            CLog::Log(LOGINFO, "DetectActiveArea: source L5 present; subtitle detection disabled");
            state.store(DV_DETECT_SKIPPED);
            s_detectStable.store(true);
            goto cleanup;
          }
        }
      }
      if (detect_input_interrupt_cb(&input))
        goto cleanup;
      source->positionDeadline.Clear();
    }

    if (s_detectCacheStarved.load())
    {
      CLog::Log(LOGINFO, "DetectActiveArea: aborted mid-scan — playback buffer went "
                "critical; device too slow to scan concurrently, skipping");
      state.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }

    if (validSamples == 0)
    {
      CLog::Log(LOGWARNING, "DetectActiveArea: no usable frames decoded from {}x{} "
                "(all {} positions had insufficient contrast or decode failures)",
                codecCtx->width, codecCtx->height, numSeeks);
      goto cleanup;
    }

    DetectResult subtitleConsensus{};
    bool spatialInvariant = false;
    const bool spatialAccepted = detect_tiered_consensus(spatial, validSamples,
                                                        subtitleConsensus, spatialInvariant);
    const bool subtitleAccepted = spatialAccepted ||
        detect_subtitle_consensus(subtitle_top, subtitle_bottom, subtitle_left, subtitle_right,
                                  subtitle_rejected, validSamples, subtitleConsensus);
    if (subtitleAccepted)
    {
      detect_publish_subtitle(run, source, subtitleConsensus);
      CLog::Log(LOGINFO, "DetectActiveArea: subtitle estimate T={} B={} L={} R={} "
                "({} samples; no native L5 publication)", subtitleConsensus.top,
                subtitleConsensus.bottom, subtitleConsensus.left, subtitleConsensus.right,
                validSamples);
    }
    if (source->subtitleOnly)
    {
      state.store(subtitleAccepted ? DV_DETECT_OK : DV_DETECT_SKIPPED);
      goto cleanup;
    }
    if (authoredPositive && (!detect_native_result_enabled(source) ||
                             validSamples != numSeeks || !spatialAccepted || !spatialInvariant))
    {
      CLog::Log(LOGINFO, "DetectActiveArea: source L5 retained; pixel estimate used only for text");
      state.store(DV_DETECT_SKIPPED);
      s_detectStable.store(true);
      goto cleanup;
    }

    bool positiveAxisOnly = false;
    DetectResult positiveAxes{};
    if (spatialAccepted)
    {
      uint16_t vertical = 0, horizontal = 0;
      // This recovery requires every requested position, not a majority or a
      // reduced denominator after rejecting a caption/dark scene.
      const bool provenVertical = validSamples == numSeeks &&
          detect_strict_positive_axis(guarded_top, guarded_bottom, vertical_rejected,
                                      spatial, validSamples, 0, vertical);
      const bool provenHorizontal = validSamples == numSeeks &&
          detect_strict_positive_axis(guarded_left, guarded_right, horizontal_rejected,
                                      spatial, validSamples, 2, horizontal);
      if (!provenVertical && !provenHorizontal && !spatialInvariant)
      {
        CLog::Log(LOGINFO, "DetectActiveArea: variable or incomplete distributed evidence; "
                  "subtitle envelope only, no native crop");
        state.store(DV_DETECT_SKIP_IMAX);
        goto cleanup;
      }
      if (provenVertical || provenHorizontal)
      {
        positiveAxes = {provenVertical ? vertical : uint16_t{0},
                        provenVertical ? vertical : uint16_t{0},
                        provenHorizontal ? horizontal : uint16_t{0},
                        provenHorizontal ? horizontal : uint16_t{0}};
        positiveAxisOnly = true;
      }
    }

    /* Require enough usable samples for confident detection. If too many
     * positions failed (dark DV content), the unanalysed portions may
     * contain fullscreen scenes we can't see — e.g. Foundation's dark
     * intro is fullscreen but too dark for contrast-based analysis. */
    {
      const int minUsable = numSeeks - 1; /* at most 1 failed position */
      if (validSamples < minUsable)
      {
        CLog::Log(LOGINFO, "DetectActiveArea: insufficient coverage ({}/{} positions usable, "
                  "need {}) — skipping to avoid uncertain detection",
                  validSamples, numSeeks, minUsable);
        state.store(DV_DETECT_SKIPPED);
        goto cleanup;
      }
    }

    const auto verticalEvidence = detect_pair_evidence(samples_top, samples_bottom, validSamples);
    CLog::Log(LOGINFO, "DetectActiveArea: vertical hypothesis={} top-support={} bottom-support={} "
              "paired={} known-zero={}/{} unknown={}/{} positions={} (diagnostic only)",
              verticalEvidence.candidate, verticalEvidence.first, verticalEvidence.second,
              verticalEvidence.paired, verticalEvidence.zeroFirst, verticalEvidence.zeroSecond,
              verticalEvidence.unknownFirst, verticalEvidence.unknownSecond, validSamples);

    // Do not discard a position containing possible caption/framing evidence,
    // shrink the denominator, or let that uncertainty form a full-frame vote.
    if (!positiveAxisOnly && std::any_of(samples_rejected, samples_rejected + validSamples,
                    [](bool rejected) { return rejected; }))
    {
      CLog::Log(LOGINFO, "DetectActiveArea: rejected spatial evidence among {} positions — "
                "retaining uncertainty; no conservative geometry published", validSamples);
      state.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }

    DetectResult consensus = positiveAxes;
    if (!positiveAxisOnly && !detect_samples_consensus(samples_top, samples_bottom, samples_left, samples_right,
                                  validSamples, consensus))
    {
      CLog::Log(LOGINFO, "DetectActiveArea: no conservative paired border consensus in {} samples — "
                "skipping uncertain or variable framing", validSamples);
      state.store(DV_DETECT_SKIP_IMAX);
      goto cleanup;
    }
    nativeHighConfidence = validSamples == numSeeks && spatialAccepted && spatialInvariant &&
        !std::any_of(vertical_rejected, vertical_rejected + validSamples,
                     [](bool rejected) { return rejected; }) &&
        !std::any_of(horizontal_rejected, horizontal_rejected + validSamples,
                     [](bool rejected) { return rejected; });
    if (authoredPositive && !nativeHighConfidence)
    {
      state.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }
    if (detect_native_fill_only(*source) && !nativeHighConfidence)
    {
      CLog::Log(LOGINFO, "DetectActiveArea: no invariant geometry for native P8.1 L5 fallback");
      state.store(DV_DETECT_SKIP_IMAX);
      goto cleanup;
    }
    detTop = consensus.top;
    detBottom = consensus.bottom;
    detLeft = consensus.left;
    detRight = consensus.right;
    if (spatialAccepted &&
        ((subtitleConsensus.top || subtitleConsensus.bottom ||
          subtitleConsensus.left || subtitleConsensus.right) &&
         !(detTop || detBottom || detLeft || detRight)))
    {
      // A strict zero and a corroborated positive spatial mode disagree.
      // Keep the text estimate separate instead of making either a native crop.
      state.store(DV_DETECT_SKIPPED);
      goto cleanup;
    }
    if (!(detTop || detBottom || detLeft || detRight))
    {
      uint16_t unused = 0;
      const auto vertical = detect_axis_consensus(samples_top, samples_bottom, validSamples, unused);
      const auto horizontal = detect_axis_consensus(samples_left, samples_right, validSamples, unused);
      CLog::Log(LOGINFO, "DetectActiveArea: no positive border consensus in {} positions "
                "(vertical={} horizontal={}); no detected inset", validSamples,
                static_cast<int>(vertical), static_cast<int>(horizontal));
    }

    /* Validate and snap to common AR */
    if (detTop || detBottom || detLeft || detRight)
    {
      const uint32_t activeW = lastWidth - detLeft - detRight;
      const uint32_t activeH = lastHeight - detTop - detBottom;

      if (activeW > 0 && activeH > 0)
      {
        const uint32_t arX1000 = (activeW * 1000) / activeH;
        const uint32_t frameAR = (lastWidth * 1000) / lastHeight;

        if (arX1000 >= 1200 && arX1000 <= 2900)
        {
          uint32_t bestAR = arX1000, bestDist = UINT32_MAX;
          for (auto ar : s_commonAR)
          {
            uint32_t dist = (arX1000 > ar) ? (arX1000 - ar) : (ar - arX1000);
            if (dist < bestDist) { bestDist = dist; bestAR = ar; }
          }
          if (bestDist * 100 > arX1000 * 5)
            bestAR = arX1000;

          if (bestAR >= frameAR)
          {
            uint32_t snapH = (lastWidth * 1000 + bestAR / 2) / bestAR;
            if (snapH > (uint32_t)lastHeight) snapH = lastHeight;
            uint16_t tb = static_cast<uint16_t>((lastHeight - snapH) / 2);
            detTop = tb; detBottom = tb; detLeft = 0; detRight = 0;
          }
          else
          {
            uint32_t snapW = (lastHeight * bestAR + 500) / 1000;
            if (snapW > (uint32_t)lastWidth) snapW = lastWidth;
            uint16_t lr = static_cast<uint16_t>((lastWidth - snapW) / 2);
            detLeft = lr; detRight = lr; detTop = 0; detBottom = 0;
          }

          CLog::Log(LOGINFO, "DetectActiveArea: {}x{} → T={} B={} L={} R={} "
                    "(AR={}.{:03d} snap={}.{:03d}, {} samples)",
                    lastWidth, lastHeight, detTop, detBottom, detLeft, detRight,
                    arX1000 / 1000, arX1000 % 1000, bestAR / 1000, bestAR % 1000,
                    validSamples);
          if (spatialAccepted)
          {
            // Aspect snapping must not move a native boundary into picture.
            detTop = std::min(detTop, subtitleConsensus.top);
            detBottom = std::min(detBottom, subtitleConsensus.bottom);
            detLeft = std::min(detLeft, subtitleConsensus.left);
            detRight = std::min(detRight, subtitleConsensus.right);
          }
        }
        else
          detTop = detBottom = detLeft = detRight = 0;
      }
    }
  }

  // Known square-pixel crops bypass the worker before scanning. For unknown or
  // anamorphic geometry, retain the existing final native-coordinate safeguard.
  if (source->nativeDV &&
      (std::max(0, (source->width * 9 / 16 - source->height) / 2) > 20 ||
       std::max(0, (source->height * 16 / 9 - source->width) / 2) > 20))
    state.store(DV_DETECT_SKIP_NON16X9);
  else
    detect_publish(run, source, detTop, detBottom, detLeft, detRight, nativeHighConfidence);

cleanup:
  source->positionDeadline.Clear();
  source->metadataDeadline.Clear();
  if (source->timedOut.load())
  {
    state.store(DV_DETECT_TIMED_OUT);
    std::lock_guard<std::mutex> lock(s_detectSourceMutex);
    source->result.reset();
    source->subtitleResult.reset();
    source->retained.reset();
    source->retainedSubtitle.reset();
    CLog::Log(LOGWARNING, "DetectActiveArea: position deadline expired after {} seconds; scan abandoned",
              source->policy->seconds);
  }
  s_detectThrottleActive.store(false); /* disarm the mid-read guard */

  /* A read aborted because playback's buffer went critical (e.g. during open or
   * find-stream-info) lands here with state still RUNNING — classify as skipped
   * (device too slow), not a hard failure. */
  if (s_detectCacheStarved.load() && state.load() == DV_DETECT_RUNNING)
    state.store(DV_DETECT_SKIPPED);

  /* Any exit path that didn't set a specific state leaves RUNNING — fall
   * back to FAILED so the skin doesn't show a perpetual spinner. */
  if (state.load() == DV_DETECT_RUNNING)
    state.store(DV_DETECT_FAILED);

  detect_finish_scan_state(source, run);

  if (frame)
    av_frame_free(&frame);
  if (codecCtx)
    avcodec_free_context(&codecCtx);
  if (fmtCtx)
    avformat_close_input(&fmtCtx);
  if (avioCtx)
  {
    /* AVFMT_FLAG_CUSTOM_IO: ffmpeg never frees a caller-supplied pb, so this
     * is the sole owner.  Free via avioCtx->buffer, not avioBuf — ffmpeg may
     * have reallocated the buffer during probing. */
    av_freep(&avioCtx->buffer);
    avio_context_free(&avioCtx);
  }
  file.IoControl(XFILE::IOCTRL_READ_INTERRUPT, nullptr);
  file.Close(); // retire the callback while its stack context is still alive

}

void aml_dv_detect_set_file(const std::string& path)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  DETECTOR_PLAYBACK::Retire(s_detectSource->binding);
  s_detectSource->superseded->store(true);
  s_detectSource = std::make_shared<DetectSource>(path);
  s_detectStable.store(false);
  CServiceBroker::GetDataCacheCore().ClearVideoDoViFrameMetadata();
}

uint64_t aml_dv_detect_set_playback_file(const std::string& path, bool skip,
    std::shared_ptr<DETECTOR_PLAYBACK::Binding> binding)
{
  // The path has already been resolved/substituted by the playback request.
  // No media probe is needed to snapshot HTTP policy for this entire playback.
  const bool excluded = settings()->GetBool(CSettings::SETTING_SUBTITLES_EXCLUDEHTTPACTIVEAREA) &&
                        URIUtils::IsHTTP(path, true);
  const int seconds = std::clamp(settings()->GetInt(CSettings::SETTING_SUBTITLES_ACTIVEAREATIMEOUT), 1, 60);
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  DETECTOR_PLAYBACK::Retire(s_detectSource->binding);
  s_detectSource->superseded->store(true);
  s_detectSource = std::make_shared<DetectSource>(path);
  s_detectSource->policy = std::make_shared<DETECTOR_ADMISSION::PlaybackPolicy>(skip || excluded, seconds);
  s_detectSource->binding = std::move(binding);
  s_detectStable.store(false);
  CServiceBroker::GetDataCacheCore().ClearVideoDoViFrameMetadata();
  return s_detectSource->policy->id;
}

void aml_detector_end_playback(uint64_t playback)
{
  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
  if (playback == s_detectSource->policy->id)
  {
    s_detectSource->policy->ended = true;
    DETECTOR_PLAYBACK::Retire(s_detectSource->binding);
    s_detectSource->boundUsable = false;
    s_detectSource->result.reset();
    s_detectSource->subtitleResult.reset();
    s_detectSource->retained.reset();
    s_detectSource->retainedSubtitle.reset();
    s_detectStable = false;
    s_detectSource->superseded->store(true);
  }
}

static void detect_clear_injection_locked(bool nativeSource)
{
  // Module parameters can outlive a crashed Kodi process. A native source must
  // clear old injection even when this process never owned a published result.
  if (!s_detectInjected.exchange(false) && !nativeSource)
    return;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_top", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_bottom", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_left", 0);
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_detected_l5_right", 0);
  detect_apply_l5_override_locked(); // restore manual/auto padding or clear stale detected force
}

static void detect_clear_injection(bool nativeSource)
{
  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
  detect_clear_injection_locked(nativeSource);
}

static constexpr char VDIN_ACTIVE_AREA_PATH[] = "/sys/class/vdin/vdin1/active_area";
const char* aml_subtitle_active_area_decoder_status_path(int codec)
{
  switch (codec)
  {
    case AV_CODEC_ID_H264:
      return "/sys/module/amvdec_mh264/parameters/p3i_active_area_status";
    case AV_CODEC_ID_HEVC:
      return "/sys/module/amvdec_h265/parameters/p3i_active_area_status";
    default:
      return nullptr;
  }
}

bool aml_subtitle_active_area_enable_decoder_live(const std::shared_ptr<const void>& expectedSource,
                                                 unsigned int token, bool frameL5,
                                                 bool liveFELWithL5Scan)
{
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  if (!token || !expectedSource || expectedSource != s_detectSource->selection ||
      s_detectSource->superseded->load() || s_detectSource->binding ||
      !s_detectSource->allowProbe || s_detectSource->policy->skip || s_detectSource->policy->ended ||
      (!liveFELWithL5Scan && s_detectSource->policy->timedOut))
    return false;
  s_detectSource->decoderBorderToken = token;
  s_detectSource->hevcFrameL5 = frameL5;
  s_detectSource->liveFELWithL5Scan = liveFELWithL5Scan;
  if (!liveFELWithL5Scan)
  {
    s_detectSource->startupWait->store(false);
    s_detectSource->startupHeld->store(false);
    s_detectSource->startupAdmission->store(false);
  }
  return true;
}

static bool detect_can_use_vdin(const DetectSource& source)
{
  // The test kernel exposes 1:1 capture. A startup scan must still work while
  // playback is held, and native L5 needs the file-wide evidence contract.
  return source.usesAMLVideoPlane && !source.startupScan && source.width == 1920 && source.height == 1080 &&
         (!source.nativeDV || !aml_dv_detect_active_area_enabled()) &&
         access(VDIN_ACTIVE_AREA_PATH, R_OK) == 0;
}

static bool detect_vdin_full_frame(int width, int height)
{
  int x1, y1, x2, y2, top, left, bottom, right, mode, frameWidth, frameHeight;
  std::ifstream axis("/sys/class/video/axis");
  std::ifstream crop("/sys/class/video/crop");
  std::ifstream screenMode("/sys/class/video/screen_mode");
  std::ifstream frameWidthFile("/sys/class/video/frame_width");
  std::ifstream frameHeightFile("/sys/class/video/frame_height");
  return (axis >> x1 >> y1 >> x2 >> y2) && x1 == 0 && y1 == 0 && x2 == width - 1 &&
         y2 == height - 1 && (crop >> top >> left >> bottom >> right) &&
         top == 0 && left == 0 && bottom == 0 && right == 0 &&
         (screenMode >> mode) && mode == 1 && (frameWidthFile >> frameWidth) &&
         frameWidth == width && (frameHeightFile >> frameHeight) && frameHeight == height;
}

static void detect_from_vdin(const std::shared_ptr<DetectSource>& source,
                             const CAMLNativeWorker::Run& run)
{
  if (!detect_wait_for_startup_hold(run))
    return;

  AML_ACTIVE_AREA_VDIN::Consensus consensus;
  constexpr auto interval = std::chrono::milliseconds(250);
  constexpr auto timeout = std::chrono::seconds(3);
  auto deadline = std::chrono::steady_clock::now() + timeout;
  std::chrono::steady_clock::time_point confirmed{};
  while (!run.Cancelled() && std::chrono::steady_clock::now() < deadline &&
         settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) &&
         (!source->nativeDV || !aml_dv_detect_active_area_enabled()))
  {
    std::ifstream input(VDIN_ACTIVE_AREA_PATH);
    const auto sample = AML_ACTIVE_AREA_VDIN::Read(input, source->width, source->height);
    const bool fullFrame = input && detect_vdin_full_frame(source->width, source->height);
    const auto borders = consensus.Observe(fullFrame ? sample : std::nullopt);
    const auto now = std::chrono::steady_clock::now();
    {
      std::lock_guard<std::mutex> lock(s_detectSourceMutex);
      if (run.Cancelled() || source != s_detectSource || source->policy->Blocked())
        return;
      if (borders)
      {
        if (!source->liveResult)
          CLog::Log(LOGDEBUG, "DetectActiveArea: using live VDIN1 video bounds");
        source->liveResult = DetectResult{(*borders)[0], (*borders)[1], (*borders)[2], (*borders)[3]};
        confirmed = now;
      }
      else if (!fullFrame || now - confirmed >= std::chrono::seconds(1))
        source->liveResult.reset();
    }
    if (fullFrame && confirmed != std::chrono::steady_clock::time_point{})
      deadline = now + timeout;
    if (!run.WaitFor(interval))
      return;
  }

  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  source->liveResult.reset();
}

static bool detect_from_live_decoder(const std::shared_ptr<DetectSource>& source,
                             const CAMLNativeWorker::Run& run)
{
  using AML_ACTIVE_AREA_VDIN::Consensus;
  using AML_ACTIVE_AREA_VDIN::Source;
  const bool h264 = source->codecHint == AV_CODEC_ID_H264;
  const auto sampleSource = h264 ? Source::H264 : Source::HEVC;
  const char* statusPath = aml_subtitle_active_area_decoder_status_path(source->codecHint);
  if (!statusPath)
    return true;
  Consensus consensus{sampleSource};
  unsigned int epoch = 0;
  auto ownerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool supported = false;
  bool fallback = false;
  while (!run.Cancelled() &&
         (settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) ||
          (source->hevcFrameL5 && aml_dv_live_frame_l5_eligible(source->dvSession))) &&
         (!source->nativeDV || source->hevcFrameL5 || source->liveFELWithL5Scan ||
          !aml_dv_detect_active_area_enabled()))
  {
    std::ifstream input(statusPath);
    char status = 0;
    std::optional<AML_ACTIVE_AREA_VDIN::Sample> sample;
    bool epochChanged = false;
    for (std::string line; std::getline(input, line);)
    {
      std::istringstream row(line);
      unsigned int token = 0;
      if (!(row >> token >> status) || token != source->decoderBorderToken)
      {
        status = 0;
        continue;
      }
      if (h264)
      {
        unsigned int currentEpoch = 0;
        if (!(row >> currentEpoch) || !currentEpoch)
        {
          status = 0;
          break;
        }
        epochChanged = epoch != 0 && epoch != currentEpoch;
        epoch = currentEpoch;
      }
      if (status == 'Y' && (!h264 || (row >> std::ws).peek() != EOF))
      {
        sample = AML_ACTIVE_AREA_VDIN::Read(row, source->width, source->height, sampleSource);
        if (h264 && row.fail())
          status = 'N';
      }
      break;
    }
    if (epochChanged)
    {
      consensus.Reset();
      ownerDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    }
    const bool owned = status == 'P' || status == 'Y' || status == 'N';
    supported |= status == 'Y';
    // A supported L5 route stays per-picture. A later low-confidence or
    // unsupported picture cannot justify file-wide offsets for this stream.
    const bool deadlinePassed = std::chrono::steady_clock::now() >= ownerDeadline;
    const bool unavailable = status == 'N' || (!owned && deadlinePassed);
    if (unavailable && (!source->hevcFrameL5 || (!supported && deadlinePassed)))
    {
      fallback = true;
      break;
    }
    const auto borders = consensus.Observe(sample);
    auto& playback = CServiceBroker::GetDataCacheCore();
    const bool paused = playback.GetSpeed() == 0.0f && !playback.IsFrameAdvance();
    {
      std::lock_guard<std::mutex> lock(s_detectSourceMutex);
      if (run.Cancelled() || source != s_detectSource || source->superseded->load() ||
          source->LiveBordersBlocked())
        break;
      if (epochChanged)
        source->liveResult.reset();
      // Dark frames can withhold measurements without changing the framing.
      // Keep the last consensus until a new one replaces it, and hold the
      // current envelope while paused even if the decoder drains its queue.
      if (borders && (!paused || !source->liveResult))
        source->liveResult = DetectResult{(*borders)[0], (*borders)[1], (*borders)[2], (*borders)[3]};
    }
    if (!run.WaitFor(std::chrono::milliseconds(125)))
      break;
  }
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  source->liveResult.reset();
  return fallback;
}

void aml_dv_detect_active_area_start()
{
  s_liveFELWorker.Stop();
  s_detectWorker.Stop(); // cancel/join before shared scanner state is reused
  std::shared_ptr<DetectSource> source;
  std::shared_ptr<const void> completion;
  {
    std::lock_guard<std::mutex> lock(s_detectSourceMutex);
    source = s_detectSource;
    if (source->superseded->load())
      return; // only its replacement may resolve a restarting admission
    if (source->boundUsable)
    {
      detect_install_binding_locked(source);
      if (!detect_schedule_binding())
        detect_binding_failed_locked(source);
      return; // explicit results precede all automatic admission/cache/scan I/O
    }
    // Keep the admission-to-worker handoff atomic for the player's query.
    // The guard also releases synchronous skips and failed thread launches.
    completion = std::shared_ptr<const void>(nullptr, [source](const void*) {
      source->pending.store(false);
      if (source->startupWait->load())
        CLog::Log(LOGINFO, "DetectActiveArea: startup attempt ended positions={}/14 state={} "
                          "superseded={} restart_pending={}", source->completedPositions.load(),
                  source->scanState.load(), source->superseded->load(), source->startupAdmission->load());
    });
    source->pending.store(!source->codedCrop && !source->policy->Blocked());
    source->startupScan = source->startupWait->load();
    source->startupAdmission->store(false);
    source->result.reset();
    source->subtitleResult.reset();
    source->liveResult.reset();
    source->completedPositions.store(0);
  }
  if (s_detectWorker.Closed() || s_liveFELWorker.Closed())
    return;
  {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    if (source != s_detectSource || source->superseded->load())
      return;
    s_detectThrottleActive.store(false);
    s_detectCacheStarved.store(false);
    s_detectStable.store(false);
    source->scanState.store(DV_DETECT_FAILED);
    s_detectState.store(DV_DETECT_FAILED);
    detect_clear_injection_locked(source->nativeDV);
  }
  const auto publishState = [source](int state) {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    if (source != s_detectSource || source->superseded->load())
      return false;
    source->scanState.store(state);
    s_detectState.store(state);
    return true;
  };
  if (source->liveFELWithL5Scan && source->decoderBorderToken && !source->LiveBordersBlocked() &&
      settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA))
  {
    s_liveFELWorker.Start([source](const CAMLNativeWorker::Run& run) {
      CLog::Log(LOGINFO, "DetectActiveArea: using live FEL subtitle borders alongside the L5 file scan");
      if (detect_from_live_decoder(source, run) && !run.Cancelled())
        CLog::Log(LOGINFO, "DetectActiveArea: live FEL unavailable; using available file geometry");
    }, source->superseded);
  }
  if (source->policy->Blocked())
  {
    publishState(source->policy->timedOut ? DV_DETECT_TIMED_OUT : DV_DETECT_SKIPPED);
    return; // playback vetoes and terminal timeouts precede cache identity I/O
  }
  const bool nativeL5 = source->nativeDV && detect_native_result_enabled(source);
  const bool frameL5 = source->hevcFrameL5 && nativeL5;
  const bool decoderLive = source->decoderBorderToken && !source->liveFELWithL5Scan &&
      !source->startupScan &&
      (frameL5 || (settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) &&
                  !nativeL5));
  if (source->codedCrop && !decoderLive)
  {
    publishState(DV_DETECT_SKIP_NON16X9);
    return; // no worker, cache lookup, file reads or software decoding
  }
  const bool enabled = nativeL5 || settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA);
  if (!enabled || !source->allowProbe || source->superseded->load() ||
      source->width < 64 || source->height < 64 ||
      source->width > 65535 || source->height > 65535 || source->path.empty())
    return;
  const bool live = !decoderLive && !source->liveFELWithL5Scan && !nativeL5 &&
                    detect_can_use_vdin(*source);
  auto reservation = live || decoderLive ? std::shared_ptr<const void>{} : detect_reserve_scanner();
  if (!live && !decoderLive && !reservation)
  {
    publishState(DV_DETECT_SKIPPED);
    return;
  }
  // Known player padding is already represented by the renderer video rectangle.
  if (!publishState(decoderLive ? DV_DETECT_SKIPPED : DV_DETECT_RUNNING))
    return;
  const bool cacheEnabled = settings()->GetBool(CSettings::SETTING_SUBTITLES_CACHEACTIVEAREA);
  s_detectWorker.Start([source, cacheEnabled, completion, live, decoderLive, frameL5, publishState,
                        reservation = std::move(reservation)](const CAMLNativeWorker::Run& run) mutable {
    if (decoderLive)
    {
      const char* codec = source->codecHint == AV_CODEC_ID_H264 ? "H.264" : "HEVC";
      CLog::Log(LOGINFO, "DetectActiveArea: using live {} {} without file scanning", codec,
                frameL5 ? "frame L5" : "borders");
      if (!detect_from_live_decoder(source, run) || run.Cancelled() || source->policy->Blocked())
        return;
      const bool fallbackL5 = frameL5 && aml_dv_live_frame_l5_eligible(source->dvSession);
      if (!fallbackL5 && (!settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) ||
                         (source->nativeDV && !frameL5 && detect_native_result_enabled(source))))
        return;
      if (source->codedCrop)
      {
        publishState(DV_DETECT_SKIP_NON16X9);
        return;
      }
      reservation = detect_reserve_scanner();
      if (!reservation)
        return;
      {
        std::lock_guard<std::mutex> lock(s_detectSourceMutex);
        if (source != s_detectSource || source->superseded->load())
          return;
        source->liveResult.reset();
        source->subtitleOnly = !fallbackL5;
      }
      if (!publishState(DV_DETECT_RUNNING))
        return;
      CLog::Log(LOGINFO, "DetectActiveArea: live {} unavailable; using {} file scan", codec,
                fallbackL5 ? "L5 fallback" : "subtitle");
    }
    if (live)
    {
      detect_from_vdin(source, run);
      if (run.Cancelled() || source->policy->Blocked() ||
          (!settings()->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) &&
           !(source->nativeDV && aml_dv_detect_active_area_enabled())))
        return;
      reservation = detect_reserve_scanner();
      if (!reservation)
      {
        publishState(DV_DETECT_SKIPPED);
        return;
      }
    }
    ACTIVE_AREA_CACHE::Identity identity;
    identity.path = source->path;
    identity.streamIndex = source->streamIndex;
    identity.codec = source->codecHint;
    identity.width = source->width;
    identity.height = source->height;
    identity.nativeDV = source->nativeDV;
    const bool fillOnly = detect_native_fill_only(*source) && !source->subtitleOnly;
    const bool identified = cacheEnabled && ACTIVE_AREA_CACHE::ReadIdentity(identity);
    ACTIVE_AREA_CACHE::Record saved;
    if (identified && !run.Cancelled() && ACTIVE_AREA_CACHE::Load(identity, saved) &&
        (!source->subtitleOnly || saved.hasSubtitle) &&
        (!fillOnly || (saved.hasStrict && saved.highConfidence)))
    {
      source->uniqueStream = saved.uniqueStream;
      if (saved.hasSubtitle)
        detect_publish_subtitle(run, source,
            {saved.subtitle[0], saved.subtitle[1], saved.subtitle[2], saved.subtitle[3]});
      if (saved.hasStrict && !source->subtitleOnly)
        detect_publish(run, source, saved.strict[0], saved.strict[1],
                       saved.strict[2], saved.strict[3], saved.highConfidence);
      else
      {
        std::lock_guard<std::mutex> lock(s_detectSourceMutex);
        if (!run.Cancelled() && source == s_detectSource && !source->superseded->load())
        {
          source->scanState.store(saved.state);
          s_detectState.store(saved.state);
        }
      }
      CLog::Log(LOGDEBUG, "DetectActiveArea: reused saved stream {} geometry", source->streamIndex);
      return;
    }
    std::shared_ptr<const DetectResult> retained;
    std::shared_ptr<const DetectResult> retainedSubtitle;
    {
      std::lock_guard<std::mutex> lock(s_detectSourceMutex);
      if (source == s_detectSource && !source->superseded->load())
      {
        retained = source->retained;
        retainedSubtitle = source->retainedSubtitle;
      }
    }
    if (retainedSubtitle)
      detect_publish_subtitle(run, source, *retainedSubtitle);
    if (retained && !source->subtitleOnly && (!fillOnly || retained->highConfidence))
      detect_publish(run, source, retained->top, retained->bottom, retained->left, retained->right, retained->highConfidence);
    else if (retainedSubtitle && !fillOnly)
    {
      std::lock_guard<std::mutex> lock(s_detectSourceMutex);
      if (!run.Cancelled() && source == s_detectSource && !source->superseded->load())
      {
        source->scanState.store(DV_DETECT_SKIPPED);
        s_detectState.store(DV_DETECT_SKIPPED); // no conservative/native result
      }
    }
    else
    {
      // Pin before opening FFmpeg: its software decoder threads inherit this
      // mask rather than the video-output caller's performance-core affinity.
      if (!PERFORMANCE_CORES::ApplyDetectionCurrentThread())
      {
        std::lock_guard<std::mutex> lock(s_detectSourceMutex);
        if (!run.Cancelled() && source == s_detectSource && !source->superseded->load())
        {
          source->scanState.store(DV_DETECT_SKIPPED);
          s_detectState.store(DV_DETECT_SKIPPED);
        }
        CLog::Log(LOGERROR, "DetectActiveArea: skipping scan; CPU separation unavailable");
        return;
      }
      DetectActiveAreaFromFile(source, run);
    }
    if (identified && !source->subtitleOnly && !run.Cancelled() && !source->timedOut.load())
    {
      ACTIVE_AREA_CACHE::Record record;
      {
        std::lock_guard<std::mutex> lock(s_detectSourceMutex);
        if (source != s_detectSource || source->superseded->load())
          return;
        record.state = s_detectState.load();
        record.uniqueStream = source->uniqueStream.load();
        record.displayAspect = source->displayAspect;
        if (source->result)
        {
          record.hasStrict = true;
          record.highConfidence = source->result->highConfidence;
          record.strict = {source->result->top, source->result->bottom,
                           source->result->left, source->result->right};
        }
        if (source->subtitleResult)
        {
          record.hasSubtitle = true;
          record.subtitle = {source->subtitleResult->top, source->subtitleResult->bottom,
                             source->subtitleResult->left, source->subtitleResult->right};
        }
      }
      // Metadata is checked again before writing; changing files cannot seed reuse.
      if (!run.Cancelled() && settings()->GetBool(CSettings::SETTING_SUBTITLES_CACHEACTIVEAREA))
        ACTIVE_AREA_CACHE::Store(identity, record);
    }
  }, source->superseded);
}

void aml_dv_detect_active_area_stop()
{
  s_liveFELWorker.Stop();
  s_detectWorker.Stop();
  const bool nativeSource = aml_subtitle_native_dv();
  aml_subtitle_active_area_invalidate();
  s_detectStable.store(false);
  s_detectState.store(DV_DETECT_FAILED);
  detect_clear_injection(nativeSource);
}

namespace
{
enum class DetectorJobState { QUEUED, RUNNING, FINISHED };
struct DetectorJob
{
  std::shared_ptr<DetectSource> source;
  std::atomic<DetectorJobState> state{DetectorJobState::QUEUED};
  std::atomic<bool> cacheHit{false};
  std::atomic<bool> cancelled{false};
  std::atomic<bool> busy{false};
};
std::mutex s_detectorJobsMutex;
std::map<std::string, std::shared_ptr<DetectorJob>> s_detectorJobs;
std::shared_ptr<DetectorJob> s_runningDetectorJob;
uint64_t s_nextDetectorJob{0};
CAMLNativeWorker s_explicitDetectorWorker;

CVariant DetectorReply(const std::string& status)
{
  CVariant reply(CVariant::VariantTypeObject);
  reply["status"] = status;
  reply["version"] = 1;
  return reply;
}

void DetectorCoordinates(CVariant& output, const std::shared_ptr<const DetectResult>& value,
                         int width, int height, bool subtitle)
{
  output["valid"] = static_cast<bool>(value);
  if (!value)
    return;
  output["units"] = "source_pixels";
  output["width"] = width;
  output["height"] = height;
  output["confidence"] = subtitle ? "placement_only" :
      (value->highConfidence ? "invariant" : "conservative");
  output["offsets"]["top"] = value->top;
  output["offsets"]["bottom"] = value->bottom;
  output["offsets"]["left"] = value->left;
  output["offsets"]["right"] = value->right;
  output["rectangle"]["x1"] = value->left;
  output["rectangle"]["y1"] = value->top;
  output["rectangle"]["x2"] = width - value->right;
  output["rectangle"]["y2"] = height - value->bottom;
  output["rectangle"]["bounds"] = "exclusive_end";
}
} // namespace

CVariant aml_detector_start_job(const std::string& path, int streamIndex, bool allowHTTP)
{
  if (path.empty() || path.size() > 32768 || streamIndex < -1)
    return DetectorReply("invalid_input");
  if (!allowHTTP && settings()->GetBool(CSettings::SETTING_SUBTITLES_EXCLUDEHTTPACTIVEAREA) &&
      URIUtils::IsHTTP(path, true))
    return DetectorReply("http_excluded");
  const int seconds = std::clamp(settings()->GetInt(CSettings::SETTING_SUBTITLES_ACTIVEAREATIMEOUT), 1, 60);
  const bool cacheEnabled = settings()->GetBool(CSettings::SETTING_SUBTITLES_CACHEACTIVEAREA);
  std::lock_guard<std::mutex> lock(s_detectorJobsMutex);
  if (s_explicitDetectorWorker.Closed())
    return DetectorReply("shutdown");
  if (s_runningDetectorJob && s_runningDetectorJob->state != DetectorJobState::FINISHED)
    return DetectorReply("busy");
  // No source path or credentials are retained in public replies.
  auto job = std::make_shared<DetectorJob>();
  job->source = std::make_shared<DetectSource>(path, 0, 0, false, true,
      std::shared_ptr<const void>{}, streamIndex);
  job->source->standalone = true;
  job->source->policy = std::make_shared<DETECTOR_ADMISSION::PlaybackPolicy>(false, seconds);
  const auto id = std::to_string(++s_nextDetectorJob);
  while (s_detectorJobs.size() >= 16)
    s_detectorJobs.erase(s_detectorJobs.begin());
  s_detectorJobs.emplace(id, job);
  s_runningDetectorJob = job;
  try
  {
    if (!s_explicitDetectorWorker.Start([job, cacheEnabled](const CAMLNativeWorker::Run& run) {
      // The VFS/curl diagnostics can contain query credentials or raw headers.
      // Keep this explicit job's supplied input out of CLog, including identity
      // checks, FFmpeg callbacks and cleanup. Status remains available by ID.
      const CScopedLogSilence sensitiveInput;
      const auto& source = job->source;
      // Finish publication occurs only after owned I/O and cleanup return. A
      // requested cancel cannot release busy status while a backend is blocked.
      auto complete = std::shared_ptr<const void>(nullptr, [job, &run](const void*) {
        job->cancelled = run.Cancelled();
        job->state = DetectorJobState::FINISHED;
      });
      job->state = DetectorJobState::RUNNING;
      ACTIVE_AREA_CACHE::Identity identity;
      ACTIVE_AREA_CACHE::Record saved;
      if (cacheEnabled && ACTIVE_AREA_CACHE::Find(source->path, source->streamIndex, identity, saved))
      {
        if (run.Cancelled())
          return;
        std::lock_guard<std::mutex> guard(s_detectSourceMutex);
        source->scannedWidth = identity.width;
        source->scannedHeight = identity.height;
        source->scannedStream = identity.streamIndex;
        source->scannedCodec = identity.codec;
        source->uniqueStream = saved.uniqueStream;
        source->scannedAspect = saved.displayAspect;
        source->preCropped = saved.preCropped;
        if (saved.hasStrict)
          source->result = std::make_shared<const DetectResult>(DetectResult{
              saved.strict[0], saved.strict[1], saved.strict[2], saved.strict[3], saved.highConfidence});
        if (saved.hasSubtitle)
          source->subtitleResult = std::make_shared<const DetectResult>(DetectResult{
              saved.subtitle[0], saved.subtitle[1], saved.subtitle[2], saved.subtitle[3]});
        source->scanState = saved.state;
        job->cacheHit = true;
        return;
      }
      const auto reservation = detect_reserve_scanner();
      if (!reservation)
      {
        job->busy = true;
        return;
      }
      if (run.Cancelled())
        return;
      // Freeze content identity before the scan, then revalidate during Store.
      // Stream geometry is derived from this job's probe, never another player.
      identity.path = source->path;
      const bool identified = cacheEnabled && ACTIVE_AREA_CACHE::ReadContentIdentity(identity);
      if (!PERFORMANCE_CORES::ApplyDetectionCurrentThread())
      {
        source->scanState = DV_DETECT_SKIPPED;
        return;
      }
      s_detectThrottleActive = false;
      s_detectCacheStarved = false;
      DetectActiveAreaFromFile(source, run);
      if (!identified || run.Cancelled() || source->timedOut)
        return;
      identity.path = source->path;
      identity.streamIndex = source->scannedStream;
      identity.codec = source->scannedCodec;
      identity.width = source->scannedWidth;
      identity.height = source->scannedHeight;
      identity.nativeDV = false; // explicit jobs do not consult authored-player L5
      if (run.Cancelled())
        return;
      ACTIVE_AREA_CACHE::Record record;
      {
        std::lock_guard<std::mutex> guard(s_detectSourceMutex);
        record.state = source->scanState;
        record.uniqueStream = source->uniqueStream;
        record.displayAspect = source->scannedAspect;
        record.preCropped = source->preCropped;
        if (source->result)
        {
          record.hasStrict = true;
          record.highConfidence = source->result->highConfidence;
          record.strict = {source->result->top, source->result->bottom,
                           source->result->left, source->result->right};
        }
        if (source->subtitleResult)
        {
          record.hasSubtitle = true;
          record.subtitle = {source->subtitleResult->top, source->subtitleResult->bottom,
                             source->subtitleResult->left, source->subtitleResult->right};
        }
      }
      if (!run.Cancelled() && settings()->GetBool(CSettings::SETTING_SUBTITLES_CACHEACTIVEAREA))
        ACTIVE_AREA_CACHE::Store(identity, record);
    }, job->source->superseded))
    {
      job->source->scanState = DV_DETECT_FAILED;
      job->state = DetectorJobState::FINISHED;
      return DetectorReply("shutdown");
    }
  }
  catch (...)
  {
    job->source->scanState = DV_DETECT_FAILED;
    job->state = DetectorJobState::FINISHED;
    return DetectorReply("failed");
  }
  auto reply = DetectorReply("accepted");
  reply["requestid"] = id;
  return reply;
}

CVariant aml_detector_job_status(const std::string& id)
{
  std::shared_ptr<DetectorJob> job;
  {
    std::lock_guard<std::mutex> lock(s_detectorJobsMutex);
    const auto found = s_detectorJobs.find(id);
    if (found == s_detectorJobs.end())
      return DetectorReply("not_found");
    job = found->second;
  }
  auto reply = DetectorReply("queued");
  reply["requestid"] = id;
  // Observe completion before its published fields. Reading cacheHit first
  // could report completed + cachehit=false for a concurrently finishing hit.
  const auto jobState = job->state.load();
  reply["cachehit"] = job->cacheHit.load();
  const auto& source = job->source;
  reply["progress"]["completed"] = source->completedPositions.load();
  reply["progress"]["total"] = 14;
  if (jobState != DetectorJobState::FINISHED)
  {
    reply["status"] = source->superseded->load() ? "cancelling" :
        (jobState == DetectorJobState::RUNNING ? "running" : "queued");
    return reply;
  }
  if (job->cancelled)
  {
    reply["status"] = "cancelled";
    return reply;
  }
  if (job->busy)
  {
    reply["status"] = "busy";
    return reply;
  }
  if (source->timedOut)
  {
    reply["status"] = "timed_out";
    reply["phase"] = source->metadataTimedOut ? "metadata" : "positions";
    return reply;
  }
  std::lock_guard<std::mutex> lock(s_detectSourceMutex);
  const auto state = source->scanState.load();
  reply["status"] = source->result || source->subtitleResult || source->preCropped ? "completed" :
      (state == DV_DETECT_RUNNING || state == DV_DETECT_FAILED ? "failed" : "skipped");
  reply["outcome"] = state;
  reply["streamindex"] = source->scannedStream.load();
  reply["provenance"] = job->cacheHit ? "cached" : source->preCropped ? "pre_cropped" : "scanned";
  reply["sampled"] = source->completedPositions.load() > 0;
  reply["displayaspect"] = source->scannedAspect;
  DetectorCoordinates(reply["strict"], source->result, source->scannedWidth, source->scannedHeight, false);
  DetectorCoordinates(reply["subtitle"], source->subtitleResult, source->scannedWidth, source->scannedHeight, true);
  reply["geometry"]["valid"] = source->preCropped.load();
  if (source->preCropped)
  {
    const int width = source->scannedWidth, height = source->scannedHeight;
    DetectorCoordinates(reply["geometry"], std::make_shared<const DetectResult>(DetectResult{}),
                        width, height, false);
    reply["geometry"]["confidence"] = "geometry";
    reply["geometry"]["kind"] = "pre_cropped";
    // This is the existing auto-letterbox integer reference, not bars inside
    // the coded frame and not necessarily the actual output/display dimensions.
    const int refWidth = std::max(width, height * 16 / 9);
    const int refHeight = std::max(height, width * 9 / 16);
    reply["padding"]["units"] = "padding_reference_pixels";
    reply["padding"]["width"] = refWidth;
    reply["padding"]["height"] = refHeight;
    reply["padding"]["top"] = reply["padding"]["bottom"] = (refHeight - height) / 2;
    reply["padding"]["left"] = reply["padding"]["right"] = (refWidth - width) / 2;
  }
  return reply;
}

CVariant aml_detector_binding_status(const std::string& id)
{
  const auto binding = DETECTOR_PLAYBACK::Find(id);
  if (!binding)
    return DetectorReply("not_found");
  if (binding->state == DETECTOR_PLAYBACK::State::ACCEPTED && binding->playback == 0 &&
      binding.use_count() == 2)
    binding->state = DETECTOR_PLAYBACK::State::STALE; // failed/abandoned request lost its lease
  auto reply = DetectorReply(DETECTOR_PLAYBACK::Name(binding->state.load()));
  reply["bindingid"] = binding->id;
  reply["playbackid"] = std::to_string(binding->playback.load());
  reply["selectionid"] = std::to_string(binding->selection.load());
  reply["effects"]["subtitle"] = binding->subtitleAvailable.load();
  reply["effects"]["native_l5"] = binding->nativeAvailable.load();
  reply["effects"]["geometry"] = binding->geometryAvailable.load();
  return reply;
}

CVariant aml_detector_bind_job(const std::string& id, const std::string& path,
                               int streamIndex, bool sameVideo)
{
  if (path.empty() || path.size() > 32768 || streamIndex < -1)
    return DetectorReply("invalid_input");
  std::shared_ptr<DetectorJob> job;
  {
    std::lock_guard<std::mutex> guard(s_detectorJobsMutex);
    const auto found = s_detectorJobs.find(id);
    if (found == s_detectorJobs.end())
      return DetectorReply("not_found");
    job = found->second;
  }
  if (job->state != DetectorJobState::FINISHED)
    return DetectorReply("not_ready");
  if (job->cancelled || job->busy || job->source->timedOut)
    return DetectorReply("unusable_result");
  const auto& source = job->source;
  if ((!sameVideo && (path != source->path ||
       (streamIndex >= 0 && streamIndex != source->scannedStream))) ||
      (sameVideo && streamIndex < 0))
    return DetectorReply("association_required");
  auto value = std::make_shared<DETECTOR_PLAYBACK::Result>();
  {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    value->width = source->scannedWidth;
    value->height = source->scannedHeight;
    value->streamIndex = source->scannedStream;
    value->codec = source->scannedCodec;
    value->displayAspect = source->scannedAspect;
    value->preCropped = source->preCropped;
    if (source->result)
    {
      value->hasStrict = true;
      value->highConfidence = source->result->highConfidence;
      value->strict = {source->result->top, source->result->bottom,
                       source->result->left, source->result->right};
    }
    if (source->subtitleResult)
    {
      value->hasSubtitle = true;
      value->subtitle = {source->subtitleResult->top, source->subtitleResult->bottom,
                         source->subtitleResult->left, source->subtitleResult->right};
    }
  }
  if (!value->Valid())
    return DetectorReply("unusable_result");
  const auto binding = std::make_shared<DETECTOR_PLAYBACK::Binding>(value, path,
      streamIndex < 0 ? value->streamIndex : streamIndex);
  if (!DETECTOR_PLAYBACK::Register(binding))
    return DetectorReply("busy");
  auto reply = aml_detector_binding_status(binding->id);
  reply["property"] = DETECTOR_PLAYBACK::PROPERTY;
  return reply;
}

CVariant aml_detector_playback_status()
{
  std::lock_guard<std::mutex> guard(s_detectSourceMutex);
  const auto& source = s_detectSource;
  if (source->path.empty() || source->superseded->load() || source->policy->ended)
    return DetectorReply("inactive");
  auto reply = DetectorReply(source->width > 0 && source->allowProbe ? "ready" : "opening");
  reply["playbackid"] = std::to_string(source->policy->id);
  reply["selectionid"] = std::to_string(source->selectionId);
  reply["streamindex"] = source->streamIndex;
  reply["width"] = source->width;
  reply["height"] = source->height;
  if (source->binding)
    reply["bindingid"] = source->binding->id;
  return reply;
}

CVariant aml_detector_apply_binding(const std::string& id, const std::string& playback,
                                    const std::string& selection)
{
  const auto binding = DETECTOR_PLAYBACK::Find(id);
  if (!binding)
    return DetectorReply("not_found");
  if (s_bindingWorker.Closed())
    return DetectorReply("shutdown");
  {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    const auto previous = s_detectSource;
    if (previous->superseded->load() || previous->path.empty() || previous->policy->ended ||
        playback != std::to_string(previous->policy->id) ||
        selection != std::to_string(previous->selectionId))
      return DetectorReply("stale");
    if (previous->width <= 0 || previous->height <= 0 || !previous->allowProbe)
      return DetectorReply("not_ready");
    if (binding->state != DETECTOR_PLAYBACK::State::READY)
      return DetectorReply("already_used");
    if (binding->target != previous->path)
      return DetectorReply("incompatible");
    if (!DETECTOR_PLAYBACK::Consume(id, previous->path))
      return DetectorReply("already_used");
    const auto source = std::make_shared<DetectSource>(previous->path, previous->width,
        previous->height, previous->nativeDV, previous->allowProbe, previous->selection,
        previous->streamIndex, previous->codecHint, previous->displayAspect);
    source->policy = previous->policy;
    source->selectionId = previous->selectionId;
    source->binding = binding;
    if (!detect_install_binding_locked(source))
      return DetectorReply("incompatible");
    DETECTOR_PLAYBACK::Retire(previous->binding);
    previous->superseded->store(true);
    s_detectSource = source;
  }
  if (!detect_schedule_binding())
  {
    std::lock_guard<std::mutex> guard(s_detectSourceMutex);
    if (s_detectSource->binding == binding)
      detect_binding_failed_locked(s_detectSource);
  }
  // Application may finish before this response. Report its observed state.
  return aml_detector_binding_status(id);
}

CVariant aml_detector_release_binding(const std::string& id)
{
  return DetectorReply(DETECTOR_PLAYBACK::Release(id) ? "released" : "not_found");
}

CVariant aml_detector_cancel_job(const std::string& id)
{
  {
    std::lock_guard<std::mutex> lock(s_detectorJobsMutex);
    const auto found = s_detectorJobs.find(id);
    if (found == s_detectorJobs.end())
      return DetectorReply("not_found");
    if (found->second->state != DetectorJobState::FINISHED)
      found->second->source->superseded->store(true);
  }
  return aml_detector_job_status(id);
}

bool aml_detector_retire_jobs()
{
  return s_explicitDetectorWorker.Retire();
}


bool aml_dv_retire_background_work()
{
  // Poll both participants even while settings/codec owners are still draining.
  // No display fence or native acquisition may precede their cancellation.
  const bool watcher = s_autoLbWorker.Retire();
  const bool detector = s_detectWorker.Retire();
  const bool liveFEL = s_liveFELWorker.Retire();
  const bool jobs = aml_detector_retire_jobs();
  const bool bindings = s_bindingWorker.Retire();
  if (watcher && s_autoLbWorker.Failure())
    CLog::Log(LOGERROR, "AML: auto-letterbox worker failed before retirement");
  if (detector && s_detectWorker.Failure())
    CLog::Log(LOGERROR, "AML: active-area detector failed before retirement");
  if (liveFEL && s_liveFELWorker.Failure())
    CLog::Log(LOGERROR, "AML: live FEL subtitle detector failed before retirement");
  return watcher && detector && liveFEL && jobs && bindings;
}

enum DV_MODE aml_dv_mode()
{
  return static_cast<DV_MODE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE));
}

enum DV_TYPE aml_dv_type()
{
  return static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
}

unsigned int aml_vs10_by_setting(const std::string setting)
{
  return static_cast<unsigned int>(settings()->GetInt(setting));
}

void aml_dv_enable_fel() 
{
  CSysfsPath("/sys/class/amdolby_vision/debug", "enable_fel 1");  
}

void aml_hevc_nal_skip_policy(const int value) 
{
  CSysfsPath("/sys/module/amvdec_h265/parameters/nal_skip_policy", value);  
}

static std::atomic<bool> s_transferPqAtOpen{false};
static std::atomic<bool> s_dvCoreAtOpen{false};

bool aml_transfer_pq_at_open()
{
  return s_transferPqAtOpen;
}

bool aml_dv_core_at_open()
{
  return s_dvCoreAtOpen;
}

void aml_set_transfer_pq(StreamHdrType hdrType, unsigned int bitDepth) {

  // Configure GUI/OSD for HDR PQ when display is in HDR PQ mode
  bool hdr_display(CServiceBroker::GetWinSystem()->IsHDRDisplay() || aml_display_support_dv());
  bool dv_on(aml_dv_mode() != DV_MODE_OFF);
  bool hdr(false);

  if (hdr_display) // Only relevant with an hdr_display 
  {
    // TODO: any need to test display supports each hdr content (inc fallback) specifically?
    hdr = (hdrType != StreamHdrType::HDR_TYPE_NONE);

    // When VP is active, the DV compositor handles OSD tone mapping
    // via dolby_vision_graphic_max. Skip GLES PQ scaling for VP modes.
    // For VS10 (non-VP), enable PQ scaling so the HDR PQ slider works.
    if (dv_on) {
      unsigned int dv_vp = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR);
      unsigned int vs10_mode = aml_vs10_by_hdrtype(hdrType, bitDepth);
      hdr = (((vs10_mode == DOLBY_VISION_OUTPUT_MODE_BYPASS) && hdr) ||
              (vs10_mode <= DOLBY_VISION_OUTPUT_MODE_HDR10)) && (dv_vp == 0);
    }
  }

  CLog::Log(LOGINFO, "AMLUtils::{} - {}DV support, {}, HDR type is {}, transfer PQ is {}",
          __FUNCTION__,
          aml_support_dolby_vision() ? "" : "no ",
          dv_on ? "enabled" : "disabled",
          CStreamDetails::HdrTypeToString(hdrType),
          hdr ? "set" : "not set");

  s_transferPqAtOpen = hdr;
  // Called after aml_dv_open, so this is what that open left engaged.
  s_dvCoreAtOpen = aml_is_dv_enable();
  CServiceBroker::GetWinSystem()->GetGfxContext().SetTransferPQ(hdr);
}

bool aml_has_frac_rate_policy()
{
  static int has_frac_rate_policy = -1;

  if (has_frac_rate_policy == -1)
  {
    CSysfsPath amhdmitx0_frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    has_frac_rate_policy = static_cast<int>(amhdmitx0_frac_rate_policy.Exists());
  }

  return (has_frac_rate_policy == 1);
}

CAMLVideoMute& aml_video_mute_controller()
{
  // This process owns only the named Kodi slot. Legacy kernels have an
  // anonymous shared reference count, whose stale owners cannot be inferred.
  static const bool dedicated = [] {
    try
    {
      return CSysfsPath("/sys/class/amhdmitx/amhdmitx0/vid_mute_kodi").Exists();
    }
    catch (...)
    {
      CLog::Log(LOGERROR, "AMLUtils::video_mute - cannot probe dedicated slot");
      return false;
    }
  }();
  static CAMLVideoMute controller([](bool mute) {
    // A failed sysfs write must not unwind decoder/native admission or strand
    // ownership. This records a request, not physical VENC acknowledgement.
    try
    {
      CSysfsPath(dedicated ? "/sys/class/amhdmitx/amhdmitx0/vid_mute_kodi"
                          : "/sys/class/amhdmitx/amhdmitx0/vid_mute", mute ? 1 : 0);
      CLog::Log(LOGDEBUG, "AMLUtils::video_mute - {} video", mute ? "mute" : "unmute");
    }
    catch (...)
    {
      CLog::Log(LOGERROR, "AMLUtils::video_mute - request failed");
    }
  }, dedicated);
  return controller;
}

void aml_set_audio_passthrough(bool passthrough)
{
  CSysfsPath("/sys/class/audiodsp/digital_raw", (passthrough ? 2 : 0));
}

void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode)
{
  int fd;
  if ((fd = open("/dev/amvideo", O_RDWR)) >= 0)
  {
    if (ioctl(fd, AMSTREAM_IOC_SET_3D_TYPE, mode) != 0)
      CLog::Log(LOGERROR, "AMLUtils::{} - unable to set 3D video mode 0x%x", __FUNCTION__, mode);
    close(fd);

    CSysfsPath("/sys/module/amvideo/parameters/framepacking_support", framepacking_support ? 1 : 0);
    CSysfsPath("/sys/module/amvdec_h264mvc/parameters/view_mode", view_mode);
  }
}

void aml_probe_hdmi_audio()
{
  // Audio {format, channel, freq, cce}
  // {1, 7, 7f, 7}
  // {7, 5, 1e, 0}
  // {2, 5, 7, 0}
  // {11, 7, 7e, 1}
  // {10, 7, 6, 0}
  // {12, 7, 7e, 0}

  int fd = open("/sys/class/amhdmitx/amhdmitx0/edid", O_RDONLY);
  if (fd >= 0)
  {
    char valstr[1024] = {0};

    read(fd, valstr, sizeof(valstr) - 1);
    valstr[strlen(valstr)] = '\0';
    close(fd);

    std::vector<std::string> probe_str = StringUtils::Split(valstr, "\n");

    for (std::vector<std::string>::const_iterator i = probe_str.begin(); i != probe_str.end(); ++i)
    {
      if (i->find("Audio") == std::string::npos)
      {
        for (std::vector<std::string>::const_iterator j = i + 1; j != probe_str.end(); ++j)
        {
          if      (j->find("{1,")  != std::string::npos)
            printf(" PCM found {1,\n");
          else if (j->find("{2,")  != std::string::npos)
            printf(" AC3 found {2,\n");
          else if (j->find("{3,")  != std::string::npos)
            printf(" MPEG1 found {3,\n");
          else if (j->find("{4,")  != std::string::npos)
            printf(" MP3 found {4,\n");
          else if (j->find("{5,")  != std::string::npos)
            printf(" MPEG2 found {5,\n");
          else if (j->find("{6,")  != std::string::npos)
            printf(" AAC found {6,\n");
          else if (j->find("{7,")  != std::string::npos)
            printf(" DTS found {7,\n");
          else if (j->find("{8,")  != std::string::npos)
            printf(" ATRAC found {8,\n");
          else if (j->find("{9,")  != std::string::npos)
            printf(" One_Bit_Audio found {9,\n");
          else if (j->find("{10,") != std::string::npos)
            printf(" Dolby found {10,\n");
          else if (j->find("{11,") != std::string::npos)
            printf(" DTS_HD found {11,\n");
          else if (j->find("{12,") != std::string::npos)
            printf(" MAT found {12,\n");
          else if (j->find("{13,") != std::string::npos)
            printf(" ATRAC found {13,\n");
          else if (j->find("{14,") != std::string::npos)
            printf(" WMA found {14,\n");
          else
            break;
        }
        break;
      }
    }
  }
}

int aml_axis_value(AML_DISPLAY_AXIS_PARAM param)
{
  std::string axis;
  int value[8];

  CSysfsPath display_axis{"/sys/class/display/axis"};
  if (display_axis.Exists())
    axis = display_axis.Get<std::string>().value();

  sscanf(axis.c_str(), "%d %d %d %d %d %d %d %d", &value[0], &value[1], &value[2], &value[3], &value[4], &value[5], &value[6], &value[7]);

  return value[param];
}

bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res)
{
  if (!res)
    return false;

  res->iWidth = 0;
  res->iHeight= 0;

  if(!mode)
    return false;

  const bool nativeGui = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  std::string fromMode = mode;
  StringUtils::Trim(fromMode);
  // strips, for example, 720p* to 720p
  // the * indicate the 'native' mode of the display
  if (StringUtils::EndsWith(fromMode, "*"))
    fromMode.erase(fromMode.size() - 1);

  static constexpr std::pair<const char*, float> smpteModes[] = {
      {"4k2ksmpte", 24.0f},
      {"smpte24hz", 24.0f},
      {"smpte25hz", 25.0f},
      {"smpte30hz", 30.0f},
      {"smpte50hz", 50.0f},
      {"smpte60hz", 60.0f},
      {"smpte50hz420", 50.0f},
      {"smpte60hz420", 60.0f},
  };
  const auto smpte = std::find_if(std::begin(smpteModes), std::end(smpteModes),
                                  [&fromMode](const auto& timing) {
                                    return StringUtils::EqualsNoCase(fromMode, timing.first);
                                  });

  if (StringUtils::EqualsNoCase(fromMode, "panel"))
  {
    res->iWidth = aml_axis_value(AML_DISPLAY_AXIS_PARAM_WIDTH);
    res->iHeight= aml_axis_value(AML_DISPLAY_AXIS_PARAM_HEIGHT);
    res->iScreenWidth = aml_axis_value(AML_DISPLAY_AXIS_PARAM_WIDTH);
    res->iScreenHeight= aml_axis_value(AML_DISPLAY_AXIS_PARAM_HEIGHT);
    res->fRefreshRate = 60;
    res->dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
  }
  else if (smpte != std::end(smpteModes))
  {
    res->iWidth = nativeGui ? 4096 : 1920;
    res->iHeight= nativeGui ? 2160 : 1080;
    res->iScreenWidth = 4096;
    res->iScreenHeight= 2160;
    res->fRefreshRate = smpte->second;
    res->dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
  }
  else
  {
    int width = 0, height = 0, rrate = 60;
    char smode[2] = { 0 };

    if (sscanf(fromMode.c_str(), "%dx%dp%dhz", &width, &height, &rrate) == 3)
    {
      *smode = 'p';
    }
    else if (sscanf(fromMode.c_str(), "%d%1[ip]%dhz", &height, smode, &rrate) >= 2)
    {
      switch (height)
      {
        case 480:
        case 576:
          width = 720;
          break;
        case 720:
          width = 1280;
          break;
        case 1080:
          width = 1920;
          break;
        case 2160:
          width = 3840;
          break;
      }
    }
    else if (sscanf(fromMode.c_str(), "%dcvbs", &height) == 1)
    {
      width = 720;
      *smode = 'i';
      rrate = (height == 576) ? 50 : 60;
    }
    else if (sscanf(fromMode.c_str(), "4k2k%d", &rrate) == 1)
    {
      width = 3840;
      height = 2160;
      *smode = 'p';
    }
    else
    {
      return false;
    }

    res->iWidth = nativeGui ? width : std::min(width, 1920);
    res->iHeight= nativeGui ? height : std::min(height, 1080);
    res->iScreenWidth = width;
    res->iScreenHeight = height;
    res->dwFlags = (*smode == 'p') ? D3DPRESENTFLAG_PROGRESSIVE : D3DPRESENTFLAG_INTERLACED;

    switch (rrate)
    {
      case 23:
      case 29:
      case 59:
        res->fRefreshRate = (float)((rrate + 1)/1.001f);
        break;
      default:
        res->fRefreshRate = (float)rrate;
        break;
    }
  }

  res->bFullScreen   = true;
  res->iSubtitles    = (int)(0.965 * res->iHeight);
  // SD CEA modes carry non-square pixels. CEA-861 declares the full 720-wide
  // raster as exactly 4:3 or 16:9, so the ratio is the signalled display
  // aspect over the raster aspect:
  //   720x480  4:3 -> 8:9     720x480 16:9 -> 32:27
  //   720x576  4:3 -> 16:15   720x576 16:9 -> 64:45
  // Leaving these at 1.0 makes the renderer letterbox 16:9 content into ~400
  // lines, which the display then stretches back out. HD/UHD modes and the
  // VESA/DMT modes (640x480, 800x600, 1024x768, 1280x1024) are square-pixel
  // by definition and stay at 1.0.
  res->fPixelRatio = 1.0f;
  if (res->iScreenWidth == 720 && (res->iScreenHeight == 480 || res->iScreenHeight == 576))
  {
    // CVBS is analogue 4:3 and drives a composite TV, not the HDMI sink, so
    // its ratio must never be taken from the sink's EDID. A "_4x3" mode name
    // selects the 4:3 VIC explicitly. Everything else takes the 16:9 VIC the
    // driver maps plain SD mode names to (hdmi_tx_edid.c dispmode_vic_tab),
    // unless the sink reports itself as a non-widescreen display.
    const bool is4x3 = fromMode.find("cvbs") != std::string::npos ||
                       fromMode.find("_4x3") != std::string::npos ||
                       !aml_display_is_widescreen();
    res->fPixelRatio = (is4x3 ? (4.0f / 3.0f) : (16.0f / 9.0f)) *
                       res->iScreenHeight / res->iScreenWidth;
  }
  res->strId         = fromMode;
  res->strMode       = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res->iScreenWidth, res->iScreenHeight, res->fRefreshRate,
    res->dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");

  if (fromMode.find("FramePacking") != std::string::npos)
  {
    res->iBlanking = res->iScreenHeight == 1080 ? 45 : 30;
    res->dwFlags |= D3DPRESENTFLAG_MODE3DFP;
  }

  if (fromMode.find("TopBottom") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DTB;

  if (fromMode.find("SidebySide") != std::string::npos)
    res->dwFlags |= D3DPRESENTFLAG_MODE3DSBS;

  return res->iWidth > 0 && res->iHeight> 0;
}

bool aml_get_native_resolution(RESOLUTION_INFO *res)
{
  std::string mode;
  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (display_mode.Exists())
    mode = display_mode.Get<std::string>().value();
  bool result = aml_mode_to_resolution(mode.c_str(), res);

  if (aml_has_frac_rate_policy())
  {
    int fractional_rate = 0;
    CSysfsPath frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (frac_rate_policy.Exists())
      fractional_rate = frac_rate_policy.Get<int>().value();
    if (fractional_rate == 1)
      res->fRefreshRate /= 1.001f;
  }

  return result;
}

bool aml_set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  const int stereo_mode, bool force_mode_switch)
{
  aml_handle_display_stereo_mode(stereo_mode);
  if (!aml_set_display_resolution(res, framebuffer_name, force_mode_switch))
    return false;

  if (stereo_mode != RENDER_STEREO_MODE_OFF)
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/phy", 1);

  aml_handle_scale(res);

  return true;
}

bool aml_is_vesa_resolution(int width, int height)
{
  // hdmitx 4.9's dispmode_vic_tab maps these sizes to HDMIV_* even when
  // vesa_cap is empty. 2560x1080p50/60 use HDMI VICs, as do SMPTE modes.
  static constexpr std::pair<int, int> sizes[] = {
      {640, 480},   {800, 480},   {800, 600},   {852, 480},   {854, 480},
      {1024, 600},  {1024, 768},  {1152, 864},  {1280, 600},  {1280, 768},
      {1280, 800},  {1280, 960},  {1280, 1024}, {1360, 768},  {1366, 768},
      {1400, 1050}, {1440, 900},  {1440, 2560}, {1600, 900},  {1600, 1200},
      {1680, 1050}, {1920, 1200}, {2048, 1080}, {2160, 1200}, {2560, 1440},
      {2560, 1600}, {3440, 1440}, {2400, 1200}, {3840, 1080}};
  return std::find(std::begin(sizes), std::end(sizes), std::make_pair(width, height)) !=
         std::end(sizes);
}

bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions)
{
  resolutions.clear();
  std::set<std::string> seen;
  const bool fractional = aml_has_frac_rate_policy();
  auto append = [&](RESOLUTION_INFO res) {
    // The parser strips whitespace and the native-mode '*'. Keep distinct
    // mode IDs (including 3D variants) even when their dimensions coincide.
    if (!seen.insert(res.strId).second)
      return;
    resolutions.push_back(res);
    if (fractional && (res.fRefreshRate == 24 || res.fRefreshRate == 30 || res.fRefreshRate == 60))
    {
      res.fRefreshRate /= 1.001f;
      res.strMode = StringUtils::Format("{:d}x{:d} @ {:.2f}{} - Full Screen", res.iScreenWidth,
                                        res.iScreenHeight, res.fRefreshRate,
                                        res.dwFlags & D3DPRESENTFLAG_INTERLACED ? "i" : "");
      resolutions.push_back(res);
    }
  };

  std::vector<RESOLUTION_INFO> fallback;
  auto readModes = [&](CSysfsPath path, bool filterVesa = false) {
    if (!path.Exists())
      return;
    for (const auto& mode : StringUtils::Split(path.Get<std::string>().value_or(""), "\n"))
    {
      if (StringUtils::StartsWith(mode.c_str(), "4k2k") && aml_support_h264_4k2k() <= AML_NO_H264_4K2K)
        continue;
      RESOLUTION_INFO res;
      if (!aml_mode_to_resolution(mode.c_str(), &res))
        continue;
      if (filterVesa && aml_is_vesa_resolution(res.iScreenWidth, res.iScreenHeight))
        fallback.push_back(res);
      else
        append(res);
    }
  };

  CSysfsPath userCap{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap")};
  if (userCap.Exists())
    readModes(userCap);
  else
  {
    // disp_cap already includes VESA timings on some hdmitx kernels.
    const bool vesa = CSysfsPath{"/flash/vesa.enable"}.Exists();
    readModes(CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/disp_cap"}, !vesa);
    if (vesa || resolutions.empty())
      readModes(CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/vesa_cap"}, !vesa);
    readModes(CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/custom_mode"});
    readModes(CSysfsPath{CSpecialProtocol::TranslatePath("special://home/userdata/disp_add")});

    // A monitor with no usable HDMI timings still needs a desktop.
    if (resolutions.empty())
      for (const auto& res : fallback)
        append(res);
  }

  if (aml_display_support_3d())
  {
    CSysfsPath user3d{CSpecialProtocol::TranslatePath("special://home/userdata/disp_cap_3d")};
    if (user3d.Exists())
    {
      resolutions.clear();
      seen.clear();
      readModes(user3d);
    }
    else
      readModes(CSysfsPath{"/sys/class/amhdmitx/amhdmitx0/disp_cap_3d"});
  }
  return !resolutions.empty();
}

bool aml_display_mode_changing(const RESOLUTION_INFO &res)
{
  // Mirror aml_set_display_resolution()'s mode-string derivation so we can
  // tell up-front whether it would actually write to /sys/class/display/mode
  // (or flip frac_rate_policy). Used to skip the post-mode-switch reset
  // delay when the HDMI mode isn't really changing (e.g. DV pipeline
  // transitions on live-TV channel zaps with GUI already at the target rate).
  std::string mode = res.strId.c_str();
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  if (_mode.size() > 1)
    mode = _mode[0];

  CSysfsPath amhdmitx0_custom_mode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
  if (amhdmitx0_custom_mode.Exists())
  {
    std::string custom_mode = amhdmitx0_custom_mode.Get<std::string>().value();
    if (custom_mode == mode)
      mode = "custombuilt";
  }

  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (!display_mode.Exists())
    return true;

  std::string cur_mode = display_mode.Get<std::string>().value();
  if (cur_mode != mode)
    return true;

  if (aml_has_frac_rate_policy())
  {
    int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
    CSysfsPath frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (frac_rate_policy.Exists())
    {
      int cur_fractional_rate = frac_rate_policy.Get<int>().value();
      if (cur_fractional_rate != fractional_rate)
        return true;
    }
  }

  return false;
}

bool aml_set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name,
  bool force_mode_switch)
{
  std::string mode = res.strId.c_str();
  std::string cur_mode;
  std::string custom_mode;
  std::vector<std::string> _mode = StringUtils::Split(mode, ' ');
  std::string mode_options;

  if (_mode.size() > 1)
  {
    mode = _mode[0];
    unsigned int i = 1;
    while(i < (_mode.size() - 1))
    {
      if (i > 1)
        mode_options.append(" ");
      mode_options.append(_mode[i]);
      i++;
    }
    CLog::Log(LOGDEBUG, "{}: try to set mode: {} ({})", __FUNCTION__, mode.c_str(), mode_options.c_str());
  }
  else
    CLog::Log(LOGDEBUG, "{}: try to set mode: {}", __FUNCTION__, mode.c_str());

  CSysfsPath display_mode{"/sys/class/display/mode"};
  if (display_mode.Exists())
    cur_mode = display_mode.Get<std::string>().value();

  CSysfsPath amhdmitx0_custom_mode{"/sys/class/amhdmitx/amhdmitx0/custom_mode"};
  if (amhdmitx0_custom_mode.Exists())
    custom_mode = amhdmitx0_custom_mode.Get<std::string>().value();

  if (custom_mode == mode)
  {
    mode = "custombuilt";
  }

  if (aml_has_frac_rate_policy())
  {
    int cur_fractional_rate;
    int fractional_rate = (res.fRefreshRate == floor(res.fRefreshRate)) ? 0 : 1;
    CSysfsPath amhdmitx0_frac_rate_policy{"/sys/class/amhdmitx/amhdmitx0/frac_rate_policy"};
    if (amhdmitx0_frac_rate_policy.Exists())
      cur_fractional_rate = amhdmitx0_frac_rate_policy.Get<int>().value();

    if ((cur_fractional_rate != fractional_rate) || force_mode_switch)
    {
      cur_mode = "null";
      if (display_mode.Exists())
        display_mode.Set(cur_mode);
      if (amhdmitx0_frac_rate_policy.Exists())
        amhdmitx0_frac_rate_policy.Set(fractional_rate);
    }
  }

  if (cur_mode != mode)
  {
    if (display_mode.Exists())
      display_mode.Set(mode);
  }

  // Record last canonical mode actually written so aml_display_mode_round_trip
  // has a non-null value to recover to if a subsequent read lands on the
  // intermediate "null" window (line ~2949). Skip recording "null" itself —
  // that's the wedge state we want to recover FROM, not TO.
  if (mode != "null" && !mode.empty())
  {
    std::lock_guard<std::mutex> lk(s_lastDisplayModeMutex);
    s_lastDisplayMode = mode;
  }

  return aml_set_framebuffer_resolution(res, framebuffer_name);
}

// Kernel 4.9 OSD driver, non-hwc path: the OSD blend, the OSD scaler input
// and the DV core2 graphic size stay at their 1920x1080 boot values when the
// framebuffer grows to a native GUI size, so the TV shows a cropped or
// shrunken GUI. Its "fb display" hwc mode sizes all of them from the
// free_scale axes and passes the size on to the DV driver, so switch to it
// for a native GUI above 1080p and restore the boot values otherwise. The
// mode switch resets these, hence this runs on every resolution change.

// native GUI size currently set up by aml_handle_native_gui_osd, 0 when none
static int s_nativeGuiWidth = 0;
static int s_nativeGuiHeight = 0;

// While the GUI changes size the OSD is kept blanked (video stays visible)
// until GUI frames of the new size are on screen, see aml_native_gui_osd_present.
static std::atomic<bool> s_nativeGuiOsdHold{false};

static void aml_native_gui_osd_unblank(const std::string& fb0)
{
  if (!s_nativeGuiOsdHold)
    CSysfsPath(fb0 + "blank", 0);
}

static void aml_apply_native_gui_osd(const std::string& fb0, int width, int height)
{
  const std::string axis = StringUtils::Format("0 0 {} {}", width - 1, height - 1);
  CSysfsPath(fb0 + "free_scale", 0);
  CSysfsPath(fb0 + "free_scale_axis", axis);
  CSysfsPath(fb0 + "window_axis", axis);
  CSysfsPath(fb0 + "free_scale", 0x10001);
  CSysfsPath(fb0 + "osd_background_size",
             StringUtils::Format("{0} {1} {0} {1} 0 0 {0} {1}", width, height));
  CSysfsPath(fb0 + "fix_target_size", StringUtils::Format("{} {}", width, height));
  CSysfsPath(fb0 + "osd_display_fb", 1);
  CSysfsPath(fb0 + "osd_hwc_enable", 1);
  // the blend and DV sizes are only recomputed when the OSD is (re)enabled
  CSysfsPath(fb0 + "blank", 1);
  aml_native_gui_osd_unblank(fb0);
}

static const char* const s_nativeGuiOsdNodes[] = {"osd_background_size", "fix_target_size",
                                                   "osd_display_fb", "osd_hwc_enable"};
static constexpr size_t NATIVE_GUI_OSD_NODES = std::size(s_nativeGuiOsdNodes);

// The OSD keeps the native GUI setup when Kodi exits or is restarted
// (aml-hdmimonitor restarts it once a sink appears), so a later instance would
// read that setup as the boot values. The first instance of a boot to set up
// the native GUI records them here; /run is emptied at boot.
static const char* const BOOT_OSD_FILE = "/run/kodi/aml-native-gui-boot-osd";

static std::vector<std::string> aml_read_native_gui_osd(const std::string& fb0)
{
  std::vector<std::string> values;
  for (const char* node : s_nativeGuiOsdNodes)
  {
    CSysfsPath path{fb0 + node};
    std::string value = path.Exists() ? path.Get<std::string>().value_or("") : "";
    values.push_back(StringUtils::Trim(value));
  }
  return values;
}

static bool aml_native_gui_osd_complete(const std::vector<std::string>& values)
{
  return values.size() == NATIVE_GUI_OSD_NODES &&
         std::none_of(values.begin(), values.end(), [](const std::string& v) { return v.empty(); });
}

static std::vector<std::string> aml_load_boot_osd()
{
  std::vector<std::string> values;
  std::ifstream file(BOOT_OSD_FILE);
  for (std::string line; std::getline(file, line);)
    values.push_back(StringUtils::Trim(line));
  if (aml_native_gui_osd_complete(values))
    return values;
  if (file.is_open())
    CLog::Log(LOGWARNING, "AMLUtils::{}: {} is malformed, ignored", __FUNCTION__, BOOT_OSD_FILE);
  return {};
}

static void aml_save_boot_osd(const std::vector<std::string>& values)
{
  // written whole, then renamed: a reader never sees a partial file
  const std::string tmp = std::string(BOOT_OSD_FILE) + ".tmp";
  std::ofstream file(tmp, std::ios::trunc);
  for (const std::string& value : values)
    file << value << '\n';
  file.close();
  if (!file.fail() && std::rename(tmp.c_str(), BOOT_OSD_FILE) == 0)
    return;
  std::remove(tmp.c_str());
  CLog::Log(LOGWARNING,
            "AMLUtils::{}: could not write {}, a Kodi restart may take the native GUI "
            "setup for the boot values",
            __FUNCTION__, BOOT_OSD_FILE);
}

// A native GUI above 1080p gets the hwc OSD setup (aml_apply_native_gui_osd).
static bool aml_native_gui_osd_wanted(const RESOLUTION_INFO& res)
{
  return ((LINUX_VERSION_CODE >> 16) & 0xFF) < 5 && res.iWidth == res.iScreenWidth &&
         res.iWidth > 1920;
}

static void aml_handle_native_gui_osd(const RESOLUTION_INFO &res)
{
  if (((LINUX_VERSION_CODE >> 16) & 0xFF) >= 5)
    return;

  static std::vector<std::string> bootValues;
  // An earlier Kodi may have left the native GUI set up, so check once.
  static bool nativeSetUp = true;
  const std::string fb0 = "/sys/class/graphics/fb0/";
  const bool native4k = aml_native_gui_osd_wanted(res);

  if (!native4k)
  {
    if (!nativeSetUp)
      return;
    nativeSetUp = false;
    s_nativeGuiWidth = s_nativeGuiHeight = 0;
    // without a file no Kodi of this boot set the native GUI up
    if (bootValues.empty())
      bootValues = aml_load_boot_osd();
    if (bootValues.empty() || aml_read_native_gui_osd(fb0) == bootValues)
      return;
    for (size_t i = 0; i < NATIVE_GUI_OSD_NODES; i++)
      CSysfsPath(fb0 + s_nativeGuiOsdNodes[i], bootValues[i]);
    CSysfsPath(fb0 + "blank", 1);
    aml_native_gui_osd_unblank(fb0);
    CLog::Log(LOGDEBUG, "AMLUtils::{}: OSD back to its boot configuration", __FUNCTION__);
    return;
  }

  if (bootValues.empty())
    bootValues = aml_load_boot_osd();
  if (bootValues.empty())
  {
    // no Kodi of this boot set the native GUI up yet: these are the boot values
    std::vector<std::string> values = aml_read_native_gui_osd(fb0);
    // reject a partial read rather than restore garbage later
    if (!aml_native_gui_osd_complete(values))
    {
      CLog::Log(LOGWARNING, "AMLUtils::{}: OSD sysfs nodes missing, native GUI left as is", __FUNCTION__);
      return;
    }
    aml_save_boot_osd(values);
    bootValues = std::move(values);
  }

  aml_apply_native_gui_osd(fb0, res.iWidth, res.iHeight);
  nativeSetUp = true;
  s_nativeGuiWidth = res.iWidth;
  s_nativeGuiHeight = res.iHeight;

  CLog::Log(LOGDEBUG, "AMLUtils::{}: OSD set up for a native {}x{} GUI", __FUNCTION__,
            res.iWidth, res.iHeight);
}

// Kernel 4.9: a write to display/mode, even of the current mode, makes the OSD
// driver's logo freescaler (osd_logo.c) reset osd0 to the boot logo geometry
// (1920x1080 scaled to the output), which stretches a native GUI.
static void aml_reapply_native_gui_osd(const char* fn)
{
  if (s_nativeGuiWidth == 0)
    return;
  aml_apply_native_gui_osd("/sys/class/graphics/fb0/", s_nativeGuiWidth, s_nativeGuiHeight);
  CLog::Log(LOGDEBUG, "AMLUtils::{}: native {}x{} GUI OSD set up again after the mode write",
            fn, s_nativeGuiWidth, s_nativeGuiHeight);
}

void aml_handle_scale(const RESOLUTION_INFO &res)
{
  if (res.iScreenWidth > res.iWidth && res.iScreenHeight > res.iHeight)
    aml_enable_freeScale(res);
  else
  {
    aml_disable_freeScale();
    // Turning the scaler off leaves its axes as they were, e.g. a 1920x1080 GUI
    // scaled to a 3840x2160 window, and the OSD driver turns the scaler back on
    // with them (hwc mode). The kernel no longer resets osd0 on a mode change
    // once fb0 took it over from the boot logo, so set the axes to the GUI size
    // here: a 1:1 output then stays 1:1 whoever enables the scaler. The native
    // GUI setup writes them itself; in hwc mode each write updates the blend.
    if (res.iScreenWidth == res.iWidth && res.iScreenHeight == res.iHeight &&
        !aml_native_gui_osd_wanted(res))
    {
      const std::string axis = StringUtils::Format("0 0 {} {}", res.iWidth - 1, res.iHeight - 1);
      CSysfsPath("/sys/class/graphics/fb0/free_scale_axis", axis);
      CSysfsPath("/sys/class/graphics/fb0/window_axis", axis);
    }
  }

  aml_handle_native_gui_osd(res);
}

// On kernel 4.9, use a 1080p GUI in 4K modes above 30 Hz during playback to leave
// display bandwidth available for video. The playback override also covers
// film-rate output when playing higher-resolution AML video. GUI suspension
// changes the framebuffer and OSD scaling without changing the HDMI mode.
enum class NativeGuiVideo
{
  None,
  Fel,
  Above1080p,
};

static std::atomic<NativeGuiVideo> s_nativeGuiVideo{NativeGuiVideo::None};
static std::atomic<bool> s_nativeGuiSuspended{false}; // written on the main thread only
static bool s_nativeGuiVncViewers = false; // main thread only

void aml_native_gui_set_vnc_viewers(bool connected)
{
  s_nativeGuiVncViewers = connected;
}

struct NativeGuiCalibration
{
  size_t index;
  std::string strMode;
  OVERSCAN overscan;
  EdgeInsets guiInsets;
  int subtitles;
};
static std::vector<NativeGuiCalibration> s_nativeGuiCalibrations;

void aml_native_gui_set_video(bool above1080p, bool fel)
{
  NativeGuiVideo video = fel ? NativeGuiVideo::Fel : NativeGuiVideo::None;
  if (above1080p)
    video = NativeGuiVideo::Above1080p;
  s_nativeGuiVideo = video;
}

static bool aml_native_gui_suspend_wanted(RESOLUTION res, bool fromGraphicsPump = false)
{
  if (((LINUX_VERSION_CODE >> 16) & 0xFF) >= 5 || res < RES_DESKTOP)
    return false;

  const auto& display = CDisplaySettings::GetInstance();
  if (static_cast<size_t>(res) >= display.ResolutionInfoSize())
    return false;

  const auto& info = display.GetResolutionInfo(res);
  if (info.iScreenWidth <= 1920 || info.iScreenHeight <= 1080)
    return false;

  const auto settings = CServiceBroker::GetSettingsComponent();
  const auto guiSettings = settings->GetSettings();
  if (!guiSettings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING))
    return false;

  // Hardware frame packing dictates a different framebuffer height.
  if (s_nativeGuiVncViewers && CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode() !=
                                  RENDER_STEREO_MODE_HARDWAREBASED)
    return true;

  if (s_nativeGuiVideo.load() == NativeGuiVideo::Above1080p &&
      guiSettings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_GUI1080PFOR4K))
    return true;

  if (info.iScreenWidth < 3840 || info.iScreenHeight < 2160 || info.fRefreshRate <= 30.0f ||
      !settings->GetAdvancedSettings()->m_gui1080pForHighRefreshVideo)
    return false;

  const auto player = CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
  // Keep the current surface until fullscreen refresh matching selects the
  // output. A replacement can also be open before it reports HasVideo.
  if (fromGraphicsPump)
  {
    const auto& gfx = CServiceBroker::GetWinSystem()->GetGfxContext();
    if (gfx.IsFullScreenRoot() && player->IsStartingFullscreenVideo(gfx.IsFullScreenVideo()) &&
        player->IsPlayingOpenedVideo() &&
        guiSettings->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) !=
            ADJUST_REFRESHRATE_OFF)
      return s_nativeGuiSuspended;
  }

  return player->IsPlayingLocalVideo() || (s_nativeGuiSuspended && player->HasPendingVideoOpen());
}

bool aml_native_gui_needs_update(RESOLUTION res, bool fromGraphicsPump)
{
  return aml_native_gui_suspend_wanted(res, fromGraphicsPump) != s_nativeGuiSuspended;
}

static bool s_nativeGuiSuspendedBefore = false;
// the GUI size changed in the resolution list, the OSD is blanked only once the
// display transaction is admitted (aml_native_gui_commit)
static bool s_nativeGuiBlankPending = false;
static std::chrono::steady_clock::time_point s_nativeGuiOsdHoldStart;
static int s_nativeGuiOsdHoldSwaps = 0;

static void aml_native_gui_apply(bool suspend)
{
  if (!suspend && !s_nativeGuiSuspended)
    return;

  // idempotent: entries rebuilt by UpdateResolutions() meanwhile are resized too
  CDisplaySettings& displaySettings = CDisplaySettings::GetInstance();
  const bool nativeGui = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_COREELEC_AMLOGIC_DISABLEGUISCALING);
  if (suspend && !s_nativeGuiSuspended)
    s_nativeGuiCalibrations.clear();
  for (size_t i = RES_DESKTOP; i < displaySettings.ResolutionInfoSize(); i++)
  {
    RESOLUTION_INFO& info = displaySettings.GetResolutionInfo(i);
    if (info.iScreenWidth <= 1920 || info.iScreenHeight <= 1080)
      continue;
    const int width = suspend || !nativeGui ? 1920 : info.iScreenWidth;
    const int height = suspend || !nativeGui ? 1080 : info.iScreenHeight;
    if (info.iWidth == width && info.iHeight == height)
      continue;

    auto saved = std::find_if(s_nativeGuiCalibrations.begin(), s_nativeGuiCalibrations.end(),
                              [&](const NativeGuiCalibration& c)
                              { return c.index == i && c.strMode == info.strMode; });
    if (suspend)
    {
      if (saved == s_nativeGuiCalibrations.end() && info.iWidth == info.iScreenWidth)
        s_nativeGuiCalibrations.push_back({i, info.strMode, info.Overscan, info.guiInsets, info.iSubtitles});
    }
    else if (saved != s_nativeGuiCalibrations.end())
    {
      info.iWidth = width;
      info.iHeight = height;
      info.Overscan = saved->overscan;
      info.guiInsets = saved->guiInsets;
      info.iSubtitles = saved->subtitles;
      continue;
    }

    const float sx = static_cast<float>(width) / info.iWidth;
    const float sy = static_cast<float>(height) / info.iHeight;
    info.Overscan.left = std::lround(info.Overscan.left * sx);
    info.Overscan.right = std::lround(info.Overscan.right * sx);
    info.Overscan.top = std::lround(info.Overscan.top * sy);
    info.Overscan.bottom = std::lround(info.Overscan.bottom * sy);
    info.guiInsets = EdgeInsets(info.guiInsets.left * sx, info.guiInsets.top * sy,
                                info.guiInsets.right * sx, info.guiInsets.bottom * sy);
    info.iSubtitles = std::lround(info.iSubtitles * sy);
    info.iWidth = width;
    info.iHeight = height;
  }
  if (!suspend)
    s_nativeGuiCalibrations.clear();

  if (suspend != s_nativeGuiSuspended)
  {
    CLog::Log(LOGDEBUG, "AMLUtils::{}: requesting native GUI {}", __FUNCTION__,
              suspend ? "suspension" : "restoration");
    s_nativeGuiBlankPending = suspend != s_nativeGuiSuspendedBefore;
  }
  s_nativeGuiSuspended = suspend;
}

// Provisional: only the resolution list changes here, no device write. The
// framebuffer is touched once the display transaction is admitted.
void aml_native_gui_prepare(RESOLUTION res)
{
  s_nativeGuiSuspendedBefore = s_nativeGuiSuspended;
  s_nativeGuiBlankPending = false;
  aml_native_gui_apply(aml_native_gui_suspend_wanted(res));
}

void aml_native_gui_commit()
{
  if (!s_nativeGuiBlankPending)
    return;
  s_nativeGuiBlankPending = false;
  // hide the OSD while the window is recreated at the new size, otherwise the
  // old frame shows rescaled for a moment
  s_nativeGuiOsdHoldStart = std::chrono::steady_clock::now();
  s_nativeGuiOsdHoldSwaps = 0;
  s_nativeGuiOsdHold = true;
  CSysfsPath("/sys/class/graphics/fb0/blank", 1);
}

void aml_native_gui_prepare_failed()
{
  // the window was not recreated (display busy): the GUI size must follow the
  // window, and the caller retries with the state it still sees as needed
  if (s_nativeGuiSuspended == s_nativeGuiSuspendedBefore)
    return;
  const bool unblank = !s_nativeGuiBlankPending && s_nativeGuiOsdHold;
  CLog::Log(LOGINFO, "AMLUtils::{}: window not updated, GUI size change undone", __FUNCTION__);
  aml_native_gui_apply(s_nativeGuiSuspendedBefore);
  if (unblank)
  {
    s_nativeGuiOsdHold = false;
    aml_native_gui_osd_unblank("/sys/class/graphics/fb0/");
  }
  s_nativeGuiBlankPending = false;
}

bool aml_native_gui_size_changing()
{
  return s_nativeGuiSuspended != s_nativeGuiSuspendedBefore;
}

void aml_native_gui_osd_present(bool swapped)
{
  if (!s_nativeGuiOsdHold)
    return;
  // two GUI frames of the new size, or a 1 s fallback should the GUI not redraw
  if (swapped)
    s_nativeGuiOsdHoldSwaps++;
  if (s_nativeGuiOsdHoldSwaps < 2 &&
      std::chrono::steady_clock::now() - s_nativeGuiOsdHoldStart < std::chrono::seconds(1))
    return;
  s_nativeGuiOsdHold = false;
  CSysfsPath("/sys/class/graphics/fb0/blank", 0);
  CLog::Log(LOGDEBUG, "AMLUtils::{}: OSD shown again after the GUI size change ({} frames)",
            __FUNCTION__, s_nativeGuiOsdHoldSwaps);
}

void aml_native_gui_playback_stopped()
{
  // Decoder open/close owns the playback properties, including replacement playback.
  // EOF cleanup can still change the output mode after this callback. Request
  // a GUI sizing refresh without queuing the old playback resolution.
  if (s_nativeGuiSuspended)
    CServiceBroker::GetWinSystem()->GetGfxContext().RequestVideoResolutionRefresh();
}

void aml_handle_display_stereo_mode(const int stereo_mode)
{
  static int kernel_stereo_mode = -1;

  if (kernel_stereo_mode == -1)
  {
    CSysfsPath _kernel_stereo_mode{"/sys/class/amhdmitx/amhdmitx0/stereo_mode"};
    if (_kernel_stereo_mode.Exists())
      kernel_stereo_mode = _kernel_stereo_mode.Get<int>().value();
  }

  if (kernel_stereo_mode != stereo_mode)
  {
    std::string command = "3doff";
    switch (stereo_mode)
    {
      case RENDER_STEREO_MODE_SPLIT_VERTICAL:
        command = "3dlr";
        break;
      case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
        command = "3dtb";
        break;
      case RENDER_STEREO_MODE_HARDWAREBASED:
        command = "3dfp";
        break;
      default:
        // nothing - command is already initialised to "3doff"
        break;
    }

    CLog::Log(LOGDEBUG, "AMLUtils::{} setting new mode: {}", __FUNCTION__, command);
    CSysfsPath("/sys/class/amhdmitx/amhdmitx0/config", command);
    kernel_stereo_mode = stereo_mode;
  }
}

void aml_enable_freeScale(const RESOLUTION_INFO &res)
{
  char fsaxis_str[256] = {0};
  sprintf(fsaxis_str, "0 0 %d %d", res.iWidth-1, res.iHeight-1);
  char waxis_str[256] = {0};
  sprintf(waxis_str, "0 0 %d %d", res.iScreenWidth-1, res.iScreenHeight-1);

  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0);
  CSysfsPath("/sys/class/graphics/fb0/free_scale_axis", fsaxis_str);
  CSysfsPath("/sys/class/graphics/fb0/window_axis", waxis_str);
  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0x10001);
}

void aml_disable_freeScale()
{
  // turn off frame buffer freescale
  CSysfsPath("/sys/class/graphics/fb0/free_scale", 0);
  CSysfsPath("/sys/class/graphics/fb1/free_scale", 0);
}

bool aml_set_framebuffer_resolution(const RESOLUTION_INFO& res, const std::string& framebuffer_name)
{
  return aml_set_framebuffer_resolution(res.iWidth, res.iHeight, framebuffer_name);
}

bool aml_set_framebuffer_resolution(unsigned int width,
                                    unsigned int height,
                                    const std::string& framebuffer_name)
{
  const std::string framebuffer = "/dev/" + framebuffer_name;
  const int fd = open(framebuffer.c_str(), O_RDWR);
  if (fd < 0)
  {
    CLog::Log(LOGERROR, "AMLUtils: could not open framebuffer {}", framebuffer);
    return false;
  }

  fb_var_screeninfo info{};
  bool verified = ioctl(fd, FBIOGET_VSCREENINFO, &info) == 0;
  if (verified && (info.xres != width || info.yres != height))
  {
    info.xres = width;
    info.yres = height;
    info.xres_virtual = width;
    info.yres_virtual = height * 2;
    info.bits_per_pixel = 32;
    info.activate = FB_ACTIVATE_ALL;
    verified = ioctl(fd, FBIOPUT_VSCREENINFO, &info) == 0 &&
               ioctl(fd, FBIOGET_VSCREENINFO, &info) == 0;
  }
  close(fd);

  if (!verified)
  {
    CLog::Log(LOGERROR, "AMLUtils: could not verify framebuffer {} at {}x{}", framebuffer, width,
              height);
    return false;
  }
  if (info.xres != width || info.yres != height)
  {
    CLog::Log(LOGERROR, "AMLUtils: framebuffer {} requested {}x{} but reports {}x{}", framebuffer,
              width, height, info.xres, info.yres);
    return false;
  }

  CLog::Log(LOGDEBUG, "AMLUtils: framebuffer {} verified at {}x{}", framebuffer, width, height);
  return true;
}

bool aml_read_reg(const std::string &reg, uint32_t &reg_val)
{
  CSysfsPath paddr{"/sys/kernel/debug/aml_reg/paddr"};
  if (paddr.Exists())
  {
    paddr.Set(reg);
    std::string val = paddr.Get<std::string>().value();

    CRegExp regexp;
    regexp.RegComp("\\[0x(?<reg>.+)\\][\\s]+=[\\s]+(?<val>.+)");
    if (regexp.RegFind(val) == 0)
    {
      std::string match;
      if (regexp.GetNamedSubPattern("reg", match))
      {
        if (match == reg)
        {
          if (regexp.GetNamedSubPattern("val", match))
          {
            try
            {
              reg_val = std::stoul(match, 0, 16);
              return true;
            }
            catch (...) {}
          }
        }
      }
    }
  }
  return false;
}

bool aml_has_capability_ignore_alpha()
{
  // 4.9 seg faults on access to /sys/kernel/debug/aml_reg/paddr and since we are CE it's always AML
  return true;
}

bool aml_set_reg_ignore_alpha()
{
  if (aml_has_capability_ignore_alpha())
  {
    CSysfsPath fb0_debug{"/sys/class/graphics/fb0/debug"};
    if (fb0_debug.Exists())
    {
      fb0_debug.Set("write 0x1a2d 0x7fc0");
      return true;
    }
  }
  return false;
}

bool aml_unset_reg_ignore_alpha()
{
  if (aml_has_capability_ignore_alpha())
  {
    CSysfsPath fb0_debug{"/sys/class/graphics/fb0/debug"};
    if (fb0_debug.Exists())
    {
      fb0_debug.Set("write 0x1a2d 0x3fc0");
      return true;
    }
  }
  return false;
}

struct FpsData
{
  unsigned int input_fps;
  unsigned int output_fps;
  std::chrono::steady_clock::time_point timestamp;
};

struct FpsInfo
{
  double avg_input_fps;
  double avg_output_fps;
  double avg_drop_fps;
  bool measured{true};
};

struct FormattedFpsInfo
{
  std::string basic_info;
  std::string drop_info;
};

struct FpsCounters
{
  uint32_t frames{0};
  uint32_t ticks{0};
  uint32_t hz{0};
  uint32_t duration{0};
  uint64_t epoch{0};
};

struct FpsSnapshot
{
  std::mutex mutex;
  std::vector<FpsData> history;
  std::vector<FpsCounters> counters;
  FormattedFpsInfo formatted;
  std::chrono::steady_clock::time_point lastUpdate{};
  std::chrono::steady_clock::time_point lastDrop{};
  unsigned int lowestOutput{0};
  bool hasLowestOutput{false};
  int rotation{0};
  bool sampled{false};
};

FpsSnapshot& video_fps_snapshot()
{
  static FpsSnapshot snapshot;
  return snapshot;
}

void aml_video_fps_reset()
{
  auto& snapshot = video_fps_snapshot();
  std::lock_guard<std::mutex> lock(snapshot.mutex);
  snapshot.history.clear();
  snapshot.counters.clear();
  snapshot.formatted = {};
  snapshot.lastUpdate = {};
  snapshot.lastDrop = {};
  snapshot.lowestOutput = 0;
  snapshot.hasLowestOutput = false;
  snapshot.rotation = 0;
  snapshot.sampled = false;
}

// Optional passive counters supplement the legacy destructive integer fields.
// Reject an invalid extension instead of falling back to its possibly stale rate.
bool parse_fps_counters(const std::string& input, FpsCounters& counters)
{
  std::istringstream fields(input.substr(input.find(" sample")));
  auto field = [&fields](const char* name, uint64_t& value)
  {
    std::string token;
    if (!(fields >> token))
      return false;
    const std::string prefix = std::string(name) + ":0x";
    if (token.compare(0, prefix.size(), prefix) != 0)
      return false;
    const std::string digits = token.substr(prefix.size());
    if (digits.empty() || digits.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
      return false;
    std::istringstream number(digits);
    return (number >> std::hex >> value) && number.eof();
  };
  uint64_t version, frames, ticks, hz, duration, epoch;
  if (!field("sample", version) || !field("frames", frames) || !field("ticks", ticks) ||
      !field("hz", hz) || !field("duration", duration) || !field("epoch", epoch))
    return false;
  fields >> std::ws;
  if (!fields.eof() || version != 1 || frames > UINT32_MAX || ticks > UINT32_MAX || hz == 0 ||
      hz > 1000000 || duration == 0 || duration > UINT32_MAX || epoch == 0)
    return false;
  counters = {static_cast<uint32_t>(frames), static_cast<uint32_t>(ticks),
              static_cast<uint32_t>(hz), static_cast<uint32_t>(duration), epoch};
  return true;
}

FpsInfo measure_fps_counters(FpsSnapshot& snapshot, const FpsCounters& current)
{
  snapshot.history.clear();
  auto& history = snapshot.counters;
  if (!history.empty())
  {
    const auto& previous = history.back();
    const uint32_t elapsed = current.ticks - previous.ticks;
    const uint32_t frames = current.frames - previous.frames;
    // Modulo subtraction permits real u32 rollover. A backwards/reset counter,
    // ambiguous elapsed time or an inactive long gap needs a new baseline.
    if (current.epoch != previous.epoch || current.duration != previous.duration ||
        current.hz != previous.hz || elapsed > current.hz * 30 || frames >= 0x80000000U ||
        (elapsed == 0 && frames != 0))
      history.clear();
  }
  if (history.empty() || current.ticks != history.back().ticks)
    history.push_back(current);
  // Keep the observation at/before the one-second boundary, not a mean of
  // separately truncated/capped instantaneous rates. Sparse polls span longer.
  while (history.size() > 2 && current.ticks - history[1].ticks >= current.hz)
    history.erase(history.begin());
  const double input = 96000.0 / current.duration;
  const uint32_t elapsed = current.ticks - history.front().ticks;
  if (elapsed < current.hz)
  {
    snapshot.lowestOutput = 0;
    snapshot.hasLowestOutput = false;
    snapshot.formatted.drop_info.clear();
    return {input, 0.0, 0.0, false}; // output/deficit not yet measured
  }
  const uint32_t frames = current.frames - history.front().frames;
  const double output = std::min(input, static_cast<double>(frames) * current.hz / elapsed);
  return {input, output, std::max(0.0, input - output)};
}

FpsInfo gather_fps_data(FpsSnapshot& snapshot, std::chrono::steady_clock::time_point now)
{
  static const std::chrono::seconds HISTORY_DURATION(1);

  CSysfsPath fps_info{"/sys/class/video/fps_info"};
  if (fps_info.Exists())
  {

    std::string input = fps_info.Get<std::string>().value_or("");
    if (input.find(" sample") != std::string::npos)
    {
      FpsCounters counters;
      if (parse_fps_counters(input, counters))
        return measure_fps_counters(snapshot, counters);
    }
    else
    {
      // Older kernels provide only integer rates; their precision/read-state
      // limitations cannot be repaired by rounding or guessing a nominal rate.
      snapshot.counters.clear();
      unsigned int input_fps, output_fps;
      std::istringstream iss(input);

      if ((iss.ignore(std::numeric_limits<std::streamsize>::max(), ':') &&
           iss >> std::hex >> input_fps) &&
          (iss.ignore(std::numeric_limits<std::streamsize>::max(), ':') &&
           iss >> std::hex >> output_fps))
      {

        // Add new entry
        snapshot.history.push_back({input_fps, output_fps, now});

        // Remove old entries
        snapshot.history.erase(std::remove_if(snapshot.history.begin(), snapshot.history.end(),
                                              [&now](const FpsData& data) {
                                                return (now - data.timestamp) > HISTORY_DURATION;
                                              }),
                               snapshot.history.end());

        // Calculate averages
        double avg_input_fps = 0;
        double avg_output_fps = 0;
        double avg_drop_fps = 0;

        unsigned int valid_count = 0;

        for (const auto& data : snapshot.history)
        {
          avg_input_fps += data.input_fps;
          avg_output_fps += data.output_fps;
          valid_count++;
        }

        if (valid_count > 0)
        {
          avg_input_fps /= valid_count;
          avg_output_fps /= valid_count;
          avg_drop_fps = avg_input_fps - avg_output_fps;

          return {avg_input_fps, avg_output_fps, std::max(0.0, avg_drop_fps)};
        }
      }
    }
  }
  // A missing/malformed read is not evidence for retaining an old drop.
  snapshot.history.clear();
  snapshot.counters.clear();
  snapshot.lowestOutput = 0;
  snapshot.hasLowestOutput = false;
  snapshot.formatted.drop_info.clear();
  return {0, 0, 0};
}

FormattedFpsInfo format_fps_info()
{

  auto& snapshot = video_fps_snapshot();
  std::lock_guard<std::mutex> lock(snapshot.mutex);
  const auto now = std::chrono::steady_clock::now();
  const std::chrono::milliseconds UPDATE_INTERVAL(100);
  if (snapshot.sampled && now - snapshot.lastUpdate < UPDATE_INTERVAL)
    return snapshot.formatted;

  // Both labels share one on-demand observation, at most 10 Hz.
  const FpsInfo info = gather_fps_data(snapshot, now);

  // Round only the displayed fields; the deficit was measured before rounding.
  const auto inputFps = static_cast<unsigned int>(info.avg_input_fps + 0.5);
  const auto outputFps = static_cast<unsigned int>(info.avg_output_fps + 0.5);
  const auto deficitFps = static_cast<unsigned int>(info.avg_drop_fps + 0.5);
  // Format basic info
  const char rotation_chars[] = {'|', '/', '-', '\\'};

  std::ostringstream basic_info;
  basic_info << std::fixed << std::setprecision(0) << std::setfill('0') << std::setw(3) << inputFps
             << " - " << std::setw(3) << outputFps << " - " << std::setw(3) << deficitFps;

  if (snapshot.sampled)
    snapshot.rotation = (snapshot.rotation + 1) % 4;
  snapshot.lastUpdate = now;
  snapshot.sampled = true;

  basic_info << " " << rotation_chars[snapshot.rotation];

  // Format drop info
  const std::chrono::seconds HOLD_PERIOD(3);

  if (info.measured && outputFps < inputFps)
  {
    if (!snapshot.hasLowestOutput || outputFps < snapshot.lowestOutput)
    {
      snapshot.lowestOutput = outputFps;
      snapshot.hasLowestOutput = true;
      snapshot.lastDrop = now;
    }
    else if (now - snapshot.lastDrop >= HOLD_PERIOD)
    {
      snapshot.lowestOutput = outputFps;
      snapshot.hasLowestOutput = true;
      snapshot.lastDrop = now;
    }
    snapshot.formatted.drop_info = std::to_string(snapshot.lowestOutput);
  }
  else
  {
    if (snapshot.hasLowestOutput && now - snapshot.lastDrop >= HOLD_PERIOD)
    {
      snapshot.lowestOutput = 0;
      snapshot.hasLowestOutput = false;
      snapshot.formatted.drop_info = "";
    }
  }

  snapshot.formatted.basic_info = basic_info.str();
  return snapshot.formatted;
}

std::string aml_video_fps_info()
{
  return format_fps_info().basic_info;
}

std::string aml_video_fps_drop()
{
  return format_fps_info().drop_info;
}

unsigned int aml_dv_video_processor_mode()
{
  CSysfsPath dv_vp{"/sys/module/amdolby_vision/parameters/xbmc_dv_vp"};
  if (dv_vp.Exists())
    return dv_vp.Get<unsigned int>().value_or(0);
  return 0;
}

void aml_toogle_video_freerun_mode() 
{
  CSysfsPath freerun_mode{"/sys/class/video/freerun_mode"};
  if (freerun_mode.Exists()) {
    freerun_mode.Set(0);
    // Schedule back to 1 in 1 sec.
    CServiceBroker::GetJobManager()->Submit([freerun_mode]() mutable {
      usleep(1000 * 1000);
      freerun_mode.Set(1);
    });
  }
}

void aml_dv_hdr10plus_conversion (bool hdr10plus_conversion) {
  // Kernel-side CMv4.0 injection via xbmc_dv_hdr10plus_conv is no longer
  // needed: the RPU writer includes L3/L9/L11/L254 directly, matching
  // avdvplus R9 which also does not use this flag.
}

void aml_reset_audio_from_player_open()
{
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
  if (aml_get_cpufamily_id() == AML_G12B)
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(2);
  else
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(3);
}

void aml_reset_audio_from_player_pause()
{
  if (aml_get_cpufamily_id() == AML_G12B)
  {
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(1);
  }
}

void aml_reset_audio_from_window_home()
{
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(1);
}

void aml_reset_audio_from_play_from_beginning()
{
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
  if (aml_get_cpufamily_id() == AML_G12B)
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(2);
  else
    CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(3);
}

void aml_reset_audio_from_play_from_resume()
{
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSync(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetResetSeek(true);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetLastResetTime(0.0);
  CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->SetAlgoForReset(1);
}

// CD/CS (Color Depth/Color Space) management for DV/HDR10+ playback (avdvplus R6)
// Type 1: DV processing setup - force the player-led output's CS/CD
// Type 2: HDR10+ processing - limit color depth/space
// Both can be active in one playback. The first one saves the user's settings,
// and the player-led colour applies while both are active.
// output_mode: the DV output mode that type 1 chooses the colour for. BYPASS means
// the GUI, for a start while playback still counts as active. Type 2 does not use it.
void aml_kodi_set_cd_cs(int cd_cs_type, unsigned int output_mode)
{
  auto advSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();

  switch (cd_cs_type)
  {
    case 1: // DV video processor setup
    {
      enum DV_TYPE dv_type = static_cast<DV_TYPE>(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE));
      unsigned int dv_vp(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR));

      // Player-led outputs set their own colour format. DV-LL and HDR10 4:2:2
      // send 4:2:2 12-bit. HDR10 4:4:4 sends 4:4:4 12-bit when the display
      // lists it; the kernel sends 4:2:2 12-bit where 4:4:4 exceeds the HDMI
      // bandwidth, such as 2160p50/60. That 4:4:4 is for the HDR signal, so a
      // VS10 conversion to SDR keeps the user's settings there.
      const bool sdr_output = output_mode == DOLBY_VISION_OUTPUT_MODE_SDR10 ||
                              output_mode == DOLBY_VISION_OUTPUT_MODE_SDR8;
      const bool hdr10_444 = (dv_vp == 1) || ((dv_vp == 0) && (dv_type == DV_TYPE_PLAYER_LED_HDR));
      int force_cs = 0; // keep the user's settings
      if ((dv_vp == 2) || (dv_vp == 3) ||
          ((dv_vp == 0) && (dv_type == DV_TYPE_PLAYER_LED_HDR2)) ||
          ((dv_vp == 0) && (dv_type == DV_TYPE_PLAYER_LED_LLDV)))
        force_cs = 3; // 422
      else if (hdr10_444 && !sdr_output && aml_display_support_12bit(4))
        force_cs = 4; // 444

      // Only for playback: nothing restores the user's settings after a DV start
      // in the GUI, so Kodi would save the forced values as theirs. For the 4:2:2
      // outputs, the kernel flag below still applies there.
      const bool playback = output_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS && aml_dv_playback_active();
      if (force_cs != 0 && playback)
      {
        aml_override_cd_cs(force_cs);
        advSettings->SetForceCS(true);
        const RESOLUTION_INFO res_info = CDisplaySettings::GetInstance().GetResolutionInfo(CDisplaySettings::GetInstance().GetCurrentResolution());
        write_resolution_ini(res_info);
      }
      else if (hdr10_444 && sdr_output && advSettings->GetForceCS())
      {
        // A live switch from HDR10 to SDR ends the player-led colour.
        aml_restore_cd_cs(/*keep_hdr10plus_override=*/true);
        const RESOLUTION_INFO res_info = CDisplaySettings::GetInstance().GetResolutionInfo(CDisplaySettings::GetInstance().GetCurrentResolution());
        write_resolution_ini(res_info);
      }

      if (force_cs == 3)
      {
        // Enable kernel-side 422 forcing for lower frame rates, and always for the
        // GUI: the frame rate there is that of the last title.
        if (!playback || CServiceBroker::GetDataCacheCore().GetVideoFps() < 41.0f)
          aml_linux_force_422 = true;
      }
      else
      {
        aml_linux_force_422 = false;
      }

      // Set kernel parameter for 422 forcing
      CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", aml_linux_force_422);
      break;
    }

    case 2: // HDR10+ processing
    {
      StreamHdrType hdrType = CServiceBroker::GetDataCacheCore().GetVideoHdrType();

      if (hdrType == StreamHdrType::HDR_TYPE_HDR10PLUS && !advSettings->GetLimitCD())
      {
        if (advSettings->GetForceCS())
        {
          // The player-led override saved the values and owns the colour.
          advSettings->SetLimitCD(true);
          break;
        }

        // Limit color depth and force color space for HDR10+ compatibility
        aml_override_cd_cs(3); // 422
        advSettings->SetLimitCD(true);
        const RESOLUTION_INFO res_info = CDisplaySettings::GetInstance().GetResolutionInfo(CDisplaySettings::GetInstance().GetCurrentResolution());
        write_resolution_ini(res_info);
      }
      break;
    }

    default:
      break;
  }
}

void aml_kodi_reset_cd_cs()
{
  aml_restore_cd_cs(/*keep_hdr10plus_override=*/false);

  // Reset kernel-side 422 forcing
  aml_linux_force_422 = false;
  CSysfsPath("/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422", aml_linux_force_422);

  // DV_MODE_ON: IPT is the idle state, so restore it here when user toggled
  // VS10 HDR10 mapping to Bypass mid-playback.  (The Player.OnStop handler
  // would restore IPT asynchronously anyway; doing it synchronously avoids
  // a visible transient.)
  // DV_MODE_ON_DEMAND: idle state is Bypass -- the aml_dv_close() that
  // follows this reset already takes us there, so restoring to IPT here
  // would cause a pointless HDR10 -> IPT Tunnel -> Bypass cycle with a
  // 3s DV VSIF wait that never arrives (the screen corruption seen on
  // exit of HDR10 playback after DV content).
  if (CServiceBroker::GetDataCacheCore().GetVideoHdrType() == StreamHdrType::HDR_TYPE_HDR10 &&
      vs10_conversion_reset_hdr10 &&
      aml_dv_mode() == DV_MODE_ON)
  {
    // This is for the GUI, but playback still counts as active here.
    aml_dv_on(DOLBY_VISION_OUTPUT_MODE_IPT, /*force_hdmi=*/false,
              /*colour_mode=*/DOLBY_VISION_OUTPUT_MODE_BYPASS);
  }
  vs10_conversion_reset_hdr10 = false;
}
