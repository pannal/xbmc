/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDInputStreamBluray.h"

#include "BlurayDiscSession.h"

#include "DVDCodecs/Overlay/DVDOverlay.h"
#include "DVDCodecs/Overlay/DVDOverlayImage.h"
#include "DVDDemuxers/DemuxMVC.h"
#include "DVDInputStreamFile.h"
#include "IVideoPlayer.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "LangInfo.h"
#include "ServiceBroker.h"
#include "URL.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/BlurayCallback.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "guilib/LocalizeStrings.h"
#include "settings/AdvancedSettings.h"
#include "settings/DiscSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLUtils.h"
#include "utils/Geometry.h"
#include "utils/LangCodeExpander.h"
#include "utils/StringUtils.h"
#include "utils/ScopeGuard.h"
#include "utils/URIUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"
#include "video/VideoInfoTag.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>

#include "utils/PlaybackDiagnostics.h"

#include <libbluray/bluray.h>
#include <libbluray/filesystem.h>
#include <libbluray/log_control.h>
#include <libbluray/mpls_data.h>

namespace
{
constexpr int64_t END_OF_TITLE_SPIN_TIMEOUT_MS = 5000;
// END_OF_TITLE and NONE may alternate indefinitely. Only real navigation/data
// progress or an explicit libbluray user-wait state restarts this deadline.
bool EndOfTitleReadStalled(uint32_t event,
                           int result,
                           bool waiting,
                           bool navigationProgress,
                           std::chrono::steady_clock::time_point now,
                           std::chrono::steady_clock::time_point& since)
{
  if (result > 0 || waiting || navigationProgress || event == BD_EVENT_IDLE ||
      event == BD_EVENT_STILL_TIME || event == BD_EVENT_STILL)
  {
    since = {};
    return false;
  }
  if (event == BD_EVENT_END_OF_TITLE && since == std::chrono::steady_clock::time_point{})
    since = now;
  return since != std::chrono::steady_clock::time_point{} &&
         now - since >= std::chrono::milliseconds(END_OF_TITLE_SPIN_TIMEOUT_MS);
}

// The display's 3D capability as a Blu-ray 3D disc should see it. Some discs
// refuse a display that answers no: Frozen 3D parks its title on playlist 90
// (one PlayItem, one frame, infinite still) with no path forward. "Simulate
// 3D display" lets them take their normal route; only the base view is
// presented, so the film plays in 2D. 3D output (the MVC demux and output
// mode) still follows aml_display_support_3d(), so a 3D display whose
// capability an AVR or scaler strips from EDID also gets the route, in 2D.
bool EffectiveDisplaySupports3D()
{
  if (aml_display_support_3d())
    return true;
  const auto settings = CServiceBroker::GetSettingsComponent();
  if (settings && settings->GetSettings() &&
      settings->GetSettings()->GetBool(CSettings::SETTING_BLURAY_SIMULATE3DDISPLAY))
  {
    CLog::Log(LOGINFO, "CDVDInputStreamBluray: \"Simulate 3D display\" is on - reporting 3D "
                       "display capability the connected display does not report");
    return true;
  }
  return false;
}
} // namespace

#define LIBBLURAY_BYTESEEK 0
#define EMPTY_QUEUE(x) { while(!x.empty()) x.pop(); }

using namespace XFILE;

using namespace std::chrono_literals;

static int read_blocks(void* handle, void* buf, int lba, int num_blocks)
{
  auto session = static_cast<CBlurayDiscSession*>(handle);
  if (!session)
    return -1;
  return session->ReadBlocks(static_cast<uint8_t*>(buf), lba, num_blocks);
}

static void bluray_overlay_cb(void *this_gen, const BD_OVERLAY * ov)
{
  static_cast<CBlurayDiscSession*>(this_gen)->Overlay(ov);
}

#ifdef HAVE_LIBBLURAY_BDJ
void  bluray_overlay_argb_cb(void *this_gen, const struct bd_argb_overlay_s * const ov)
{
  static_cast<CBlurayDiscSession*>(this_gen)->OverlayARGB(ov);
}
#endif

CDVDInputStreamBluray::CDVDInputStreamBluray(IVideoPlayer* player, const CFileItem& fileitem) :
  CDVDInputStream(DVDSTREAM_TYPE_BLURAY, fileitem), m_player(player)
{
  m_content = "video/x-mpegts";
  memset(&m_event, 0, sizeof(m_event));
#ifdef HAVE_LIBBLURAY_BDJ
  memset(&m_argb,  0, sizeof(m_argb));
#endif
}

CDVDInputStreamBluray::~CDVDInputStreamBluray()
{
  Close();
}

void CDVDInputStreamBluray::Abort()
{
  m_aborted = true;
  m_hold = HOLD_EXIT;
  if (const auto session = std::atomic_load(&m_session))
    session->Cancel();
}

bool CDVDInputStreamBluray::IsEOF()
{
  return false;
}

BLURAY_TITLE_INFO* CDVDInputStreamBluray::GetTitleFromState(const std::string& xmlstate)
{
  BlurayState blurayState;
  if (!m_blurayStateSerializer.XMLToBlurayState(blurayState, xmlstate))
  {
    CLog::LogF(LOGWARNING, "Failed to deserialize Bluray state");
    return nullptr;
  }
  return bd_get_playlist_info(m_bd, blurayState.playlistId, 0);
}

BLURAY_TITLE_INFO* CDVDInputStreamBluray::GetTitleLongest() const
{
  int titles = bd_get_titles(m_bd, TITLES_RELEVANT, 0);

  BLURAY_TITLE_INFO* s = nullptr;
  for (int i = 0; i < titles; i++)
  {
    BLURAY_TITLE_INFO* t = bd_get_title_info(m_bd, i, 0);
    if (!t)
    {
      CLog::Log(LOGDEBUG, "get_main_title - unable to get title {}", i);
      continue;
    }
    if (!s || s->duration < t->duration)
      std::swap(s, t);

    if (t)
      bd_free_title_info(t);
  }
  return s;
}

BLURAY_TITLE_INFO* CDVDInputStreamBluray::GetTitleFile(const std::string& filename) const
{
  unsigned int playlist;
  if(sscanf(filename.c_str(), "%05u.mpls", &playlist) != 1)
  {
    CLog::Log(LOGERROR, "get_playlist_title - unsupported playlist file selected {}",
              CURL::GetRedacted(filename));
    return nullptr;
  }

  return bd_get_playlist_info(m_bd, playlist, 0);
}

bool CDVDInputStreamBluray::Open()
{
  if (std::atomic_load(&m_session))
    Close();
  m_diagnosticOpen = PLAYBACK_DIAGNOSTICS::NextId();
  CLog::Log(LOGINFO, "p3i-transition t_us={} disc={} open=begin",
            PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticOpen);
  m_aborted = false;
  // One mode for the whole disc session: graphics already delivered keep the
  // tag they were given, so a change mid-disc applies from the next playback.
  m_discMenuHdrMode = DiscMenuHdrMode();

  if(m_player == nullptr)
    return false;

  const auto session = std::make_shared<CBlurayDiscSession>(this, m_diagnosticOpen);
  std::atomic_store(&m_session, session);
  if (m_aborted)
    session->Cancel();
  KODI::UTILS::CScopeGuard<CDVDInputStreamBluray*, nullptr, void(CDVDInputStreamBluray*)>
      failedOpen([](CDVDInputStreamBluray* input) { input->Close(); }, this);

  std::string strPath(m_item.GetDynPath());
  std::string filename;
  std::string root;

  bool openStream = false;
  bool openDisc = false;
  bool resumable = true;

  // The item was selected via the simple menu
  if (URIUtils::IsProtocol(strPath, "bluray"))
  {
    CURL url(strPath);
    root = url.GetHostName();
    filename = URIUtils::GetFileName(url.GetFileName());

    // Check whether disc is AACS protected
    CURL url2(root);
    CFileItem item(url2, false);
    if (url2.IsProtocol("udf"))
      item.SetPath(url2.GetHostName());
    openDisc = item.IsProtectedBlurayDisc();

    // check for a menu call for an image file
    if (StringUtils::EqualsNoCase(filename, "menu"))
    {
      resumable = false;

      if (item.IsDiscImage())
      {
        if (!OpenStream(item))
          return false;

        openStream = true;
      }
    }
  }
  else if (m_item.IsDiscImage())
  {
    CURL url2("udf://");

    url2.SetHostName(m_item.GetPath());
    root = url2.Get();

    if (!OpenStream(m_item))
      return false;

    openStream = true;
  }
  else if (m_item.IsProtectedBlurayDisc())
  {
    openDisc = true;
  }
  else
  {
    strPath = URIUtils::GetDirectory(strPath);
    URIUtils::RemoveSlashAtEnd(strPath);

    if(URIUtils::GetFileName(strPath) == "PLAYLIST")
    {
      strPath = URIUtils::GetDirectory(strPath);
      URIUtils::RemoveSlashAtEnd(strPath);
    }

    if(URIUtils::GetFileName(strPath) == "BDMV")
    {
      strPath = URIUtils::GetDirectory(strPath);
      URIUtils::RemoveSlashAtEnd(strPath);
    }
    root = strPath;
    filename = URIUtils::GetFileName(m_item.GetDynPath());
  }

  // root should not have trailing slash
  URIUtils::RemoveSlashAtEnd(root);

  bd_set_debug_handler(CBlurayCallback::bluray_logger);
  UpdateLibblurayDebugMask();

  m_bd = session->OpenNative();

  if (!m_bd)
  {
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to initialize libbluray");
    return false;
  }

  SetupPlayerSettings();

  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - opening {}", CURL::GetRedacted(root));

  if (openStream)
  {
    if (!bd_open_stream(m_bd, session.get(), read_blocks))
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to open {} in stream mode",
                CURL::GetRedacted(root));
      return false;
    }
  }
  else if (openDisc)
  {
    // This special case is required for opening original AACS protected Blu-ray discs. Otherwise
    // things like Bus Encryption might not be handled properly and playback will fail.
    session->root = root;
    if (!bd_open_disc(m_bd, root.c_str(), nullptr))
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to open {} in disc mode",
                CURL::GetRedacted(root));
      return false;
    }
  }
  else
  {
    session->root = root;
    if (!bd_open_files(m_bd, &session->root, CBlurayCallback::dir_open, CBlurayCallback::file_open))
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to open {} in files mode",
                CURL::GetRedacted(root));
      return false;
    }
  }

  if (m_aborted)
    return false;
  bd_get_event(m_bd, nullptr);

  m_root = root;
  const BLURAY_DISC_INFO *disc_info = bd_get_disc_info(m_bd);

  if (!disc_info)
  {
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - bd_get_disc_info() failed");
    return false;
  }

  ApplyUHDCapabilities();

  // A 3D disc gets no 3D PSR setup from libbluray here: psr_init_3D() runs
  // unforced and register.c refuses it once profile 6 (0x0310) is declared,
  // so PSR21/23 stay 0 even on a 3D display, and BD-J derives a UHD persona
  // from PSR31 that pre-UHD 3D Xlets do not understand. Declare what
  // psr_init_3D would have, but keep PSR21/PSR23 on the (effective) display
  // rather than asserting 3D unconditionally. UHD discs are untouched.
  if (disc_info->content_exist_3D)
  {
    const bool display3d = EffectiveDisplaySupports3D();
    const uint32_t displayCap =
        display3d ? (BLURAY_DCAP_1080p_720p_3D | BLURAY_DCAP_720p_50Hz_3D |
                     BLURAY_DCAP_NO_3D_CLASSES_REQUIRED | BLURAY_DCAP_INTERLACED_3D)
                  : 0;
    CLog::Log(LOGINFO,
              "CDVDInputStreamBluray: 3D disc - declaring player profile 5 v2.4, "
              "PSR21 {}, PSR23 0x{:08x} (display 3D: {})",
              display3d ? "PREFER_3D" : "PREFER_2D", displayCap, display3d);
    bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_PLAYER_PROFILE,
                          BLURAY_PLAYER_PROFILE_5_v2_4);
    bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_OUTPUT_PREFER,
                          display3d ? BLURAY_OUTPUT_PREFER_3D : BLURAY_OUTPUT_PREFER_2D);
    bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_DISPLAY_CAP, displayCap);
  }

  if (disc_info->bluray_detected)
  {
#if (BLURAY_VERSION > BLURAY_VERSION_CODE(1,0,0))
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - Disc name           : {}",
              disc_info->disc_name ? disc_info->disc_name : "");
#endif
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - First Play supported: {}",
              disc_info->first_play_supported);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - Top menu supported  : {}",
              disc_info->top_menu_supported);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - HDMV titles         : {}",
              disc_info->num_hdmv_titles);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - BD-J titles         : {}",
              disc_info->num_bdj_titles);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - BD-J handled        : {}",
              disc_info->bdj_handled);
    m_topMenuIsBdj =
        disc_info->top_menu ? disc_info->top_menu->bdj != 0 : disc_info->bdj_detected != 0;
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - UNSUPPORTED titles  : {}",
              disc_info->num_unsupported_titles);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - AACS detected       : {}",
              disc_info->aacs_detected);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - libaacs detected    : {}",
              disc_info->libaacs_detected);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - AACS handled        : {}",
              disc_info->aacs_handled);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - BD+ detected        : {}",
              disc_info->bdplus_detected);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - libbdplus detected  : {}",
              disc_info->libbdplus_detected);
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - BD+ handled         : {}",
              disc_info->bdplus_handled);
#if (BLURAY_VERSION >= BLURAY_VERSION_CODE(1,0,0))
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - no menus (libmmbd, or profile 6 bdj)  : {}",
              disc_info->no_menu_support);
#endif
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Open - 3D content exist    : {}", disc_info->content_exist_3D);
  }
  else
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - BluRay not detected");

  if (disc_info->aacs_detected && !disc_info->aacs_handled)
  {
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - Media stream scrambled/encrypted with AACS");
    m_player->OnDiscNavResult(nullptr, BD_EVENT_ENC_ERROR);
    return false;
  }

  if (disc_info->bdplus_detected && !disc_info->bdplus_handled)
  {
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - Media stream scrambled/encrypted with BD+");
    m_player->OnDiscNavResult(nullptr, BD_EVENT_ENC_ERROR);
    return false;
  }

  m_nTitles = bd_get_titles(m_bd, TITLES_RELEVANT, 0);
  int mode = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_DISC_PLAYBACK);

  if (URIUtils::HasExtension(filename, ".mpls"))
  {
    m_navmode = false;
    ReplaceTitleInfo(GetTitleFile(filename));
  }
  else if (mode == BD_PLAYBACK_MAIN_TITLE)
  {
    m_navmode = false;
    ReplaceTitleInfo(GetTitleLongest());
  }
  else if (resumable && m_item.GetStartOffset() == STARTOFFSET_RESUME && m_item.IsResumable())
  {
    m_navmode = false;
    ReplaceTitleInfo(GetTitleFromState(m_item.GetVideoInfoTag()->GetResumePoint().playerState));
  }
  else
  {
    m_navmode = true;
    if (!disc_info->first_play_supported)
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - Can't play disc in HDMV navigation mode - First Play title not supported");
      m_navmode = false;
    }

    if (m_navmode && disc_info->num_unsupported_titles > 0) {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - Unsupported titles found - Some titles can't be played in navigation mode");
    }

    if(!m_navmode)
      ReplaceTitleInfo(GetTitleLongest());
  }

  if (m_navmode)
  {

    bd_register_overlay_proc (m_bd, session.get(), bluray_overlay_cb);
#ifdef HAVE_LIBBLURAY_BDJ
    bd_register_argb_overlay_proc (m_bd, session.get(), bluray_overlay_argb_cb, nullptr);
#endif

    CLog::Log(LOGINFO, "p3i-transition t_us={} disc={} navigation=begin bdj_detected={} bdj_handled={}",
              PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticOpen,
              disc_info->bdj_detected, disc_info->bdj_handled);
    const int playResult = bd_play(m_bd);
    CLog::Log(LOGINFO, "p3i-transition t_us={} disc={} navigation=returned result={}",
              PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticOpen, playResult);
    if (m_aborted)
      return false;
    if(playResult <= 0)
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed play disk {}",
                CURL::GetRedacted(strPath));
      return false;
    }
    m_hold = HOLD_DATA;
  }
  else
  {
    uint32_t playlist;
    {
      std::lock_guard lock(m_clipTableMutex);
      if (!m_titleInfo)
      {
        CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to get title info");
        return false;
      }
      playlist = m_titleInfo->playlist;
    }

    if (!bd_select_playlist(m_bd, playlist))
    {
      CLog::Log(LOGERROR, "CDVDInputStreamBluray::Open - failed to select playlist {}", playlist);
      return false;
    }
  }

  if (m_aborted)
    return false;

  // Keep DV output up across this disc's segment swaps (DV mode on demand).
  aml_dv_set_disc_hold(true);
  m_dvDiscHold = true;

  // Process any events that occurred during opening
  while (bd_get_event(m_bd, &m_event))
    ProcessEvent();

  OpenNextStream();
  if (m_aborted)
    return false;
  CLog::Log(LOGINFO, "p3i-transition t_us={} disc={} open=returned navigation={}",
            PLAYBACK_DIAGNOSTICS::NowUs(), m_diagnosticOpen, m_navmode);
  failedOpen.release();
  return true;
}

// close file and reset everything
// Retire the logical input now; its independent context owns native teardown.
void CDVDInputStreamBluray::Close()
{
  m_aborted = true;
  m_hold = HOLD_EXIT;
  auto session = std::atomic_exchange(&m_session, std::shared_ptr<CBlurayDiscSession>{});
  if (session)
  {
    session->Cancel();
    session->DetachOwner();
  }
  m_navmode = false;
  CloseMVCDemux();
  if (session)
    OverlayClose();
  m_bd = nullptr; // Non-owning alias; the retired context still owns BLURAY.
  ReplaceTitleInfo(nullptr);
  FreePrevTitleInfo();
  m_crossPlaylistPending = false;
  m_videoCompatBoundary = false;
  m_naturalChainBoundary = false;
  m_currentTitleIsBdj = false;
  m_resumeMenu = {};
  m_bdjMenuStill = false;
  m_pausedBoundary = {};
  m_endOfTitleSpinStart = {};
  m_atTitleEnd = false;
  m_bdStillActive = false;
  m_stillDrainPending = false;
  if (m_dvDiscHold)
  {
    m_dvDiscHold = false;
    aml_dv_set_disc_hold(false);
  }
  CBlurayDiscSession::Retire(std::move(session));
}

void CDVDInputStreamBluray::ReplaceTitleInfo(BLURAY_TITLE_INFO* incoming)
{
  BLURAY_TITLE_INFO* outgoing = nullptr;
  {
    std::lock_guard lock(m_clipTableMutex);
    outgoing = m_titleInfo;
    // A table restored from a title-only stash during this reopen is still the
    // boundary's outgoing side: keep it as the stash, with the clip that was
    // playing, so NextStream() can compare it with the incoming playlist.
    if (outgoing && m_restoredBoundaryClip >= 0 && !m_prevTitleInfo &&
        static_cast<uint32_t>(m_restoredBoundaryClip) < outgoing->clip_count)
    {
      m_prevTitleInfo = outgoing;
      m_prevClip = outgoing->clips + m_restoredBoundaryClip;
      outgoing = nullptr;
    }
    m_titleInfo = incoming;
    m_prevTitleOnly = false;
    m_clip = nullptr;
    m_nMVCClip = nullptr;
    ++m_titleGeneration;
    EMPTY_QUEUE(m_clipQueue);
  }

  if (outgoing)
    bd_free_title_info(outgoing);

  // Keep the last regime across title gaps; overlays drawn between playlists
  // belong to the disc that is still playing.
  if (incoming)
    UpdateGraphicsRegime();
}

bool CDVDInputStreamBluray::TagGraphicsAsPq() const
{
  // One switch for PQ bitmap graphics: the PGS HDR conversion setting also
  // governs HDMV menu graphics, and its brightness/saturation/tonemap/mode
  // settings apply to both through the shared PQ->SDR overlay shader.
  return m_pqAuthoredGraphics &&
         CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
             CSettings::SETTING_SUBTITLES_PGSHDRTOSDR);
}

// subtitles.discmenuhdr: which menu graphics of a PQ playlist may take the
// disc menu composite's raw route (0 HDMV and BD-J, 1 HDMV only, 2 none).
// Graphics that do not keep their existing paths below.
int CDVDInputStreamBluray::DiscMenuHdrMode() const
{
  return CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
      CSettings::SETTING_SUBTITLES_DISCMENUHDR);
}

void CDVDInputStreamBluray::UpdateGraphicsRegime()
{
  bool pq = false;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_titleInfo && m_titleInfo->clip_count > 0)
    {
      const BLURAY_CLIP_INFO& clip = m_titleInfo->clips[0];
      for (uint8_t i = 0; i < clip.video_stream_count; ++i)
      {
        const uint8_t range = clip.video_streams[i].dynamic_range_type;
        if (range == BLURAY_DYNAMIC_RANGE_HDR10 || range == BLURAY_DYNAMIC_RANGE_DOLBY_VISION)
        {
          pq = true;
          break;
        }
      }
    }
  }

  if (m_pqAuthoredGraphics.exchange(pq) != pq)
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - playlist graphics regime: {}",
              pq ? "BT.2020 PQ" : "SDR");
}

bool CDVDInputStreamBluray::RestoreTitleOnlyStash()
{
  // A title change stashes the clip table in case a new playlist follows.
  // A BD-J title can change while its playlist plays on (PSR6 unchanged, no
  // BD_EVENT_PLAYLIST), and then nothing reinstalls the table: every later
  // play item became a no_titleInfo teardown. Any playlist change, stop or
  // angle reload replaces the table and ends the title-only stash; a seek
  // stays inside the current playlist.
  std::lock_guard lock(m_clipTableMutex);
  if (!m_prevTitleOnly || m_titleInfo || !m_prevTitleInfo || !m_prevClip ||
      m_playlist != m_prevPlaylist || m_bMVCPlayback || m_prevWasMVC)
    return false;
  const ptrdiff_t clip = m_prevClip - m_prevTitleInfo->clips;
  if (clip < 0 || static_cast<uint32_t>(clip) >= m_prevTitleInfo->clip_count)
    return false;
  m_titleInfo = m_prevTitleInfo;
  m_clip = m_titleInfo->clips + clip;
  m_prevTitleInfo = nullptr;
  m_prevClip = nullptr;
  m_prevTitleOnly = false;
  m_restoredBoundaryClip = static_cast<int>(clip);
  ++m_titleGeneration;
  CLog::Log(LOGDEBUG,
            "CDVDInputStreamBluray - title changed without a new playlist, keeping playlist {} "
            "title info",
            m_playlist);
  return true;
}

void CDVDInputStreamBluray::RestoreTitleOnlyStashForEvent()
{
  // Queued events after a title change are processed in order (NextStream()).
  // Put a title-only stash back before the first one that reads the clip
  // table, so a queued play item or stream selection lands on it rather than
  // on an empty table. A different playlist, a stop or a new angle replaces
  // the table in its own case and keeps the stash for NextStream()'s
  // boundary check.
  switch (m_event.event)
  {
    case BD_EVENT_PLAYITEM:
    case BD_EVENT_AUDIO_STREAM:
    case BD_EVENT_PG_TEXTST_STREAM:
      RestoreTitleOnlyStash();
      break;
    case BD_EVENT_PLAYLIST:
      if (m_event.param == m_playlist)
        RestoreTitleOnlyStash();
      break;
    case BD_EVENT_ANGLE:
      if (m_event.param == m_angle)
        RestoreTitleOnlyStash();
      break;
    default:
      break;
  }
}

void CDVDInputStreamBluray::UpdateLibblurayDebugMask()
{
  // With debug logging on, also trace libbluray's navigation, the HDMV VM
  // (movie objects and button commands) and BD-J: without them a debug log
  // cannot show why a disc branched (which PSRs it read, what its Xlet did),
  // and a parked BD-J title looks the same as a dead one. Off otherwise, so
  // libbluray does not format trace lines only for Kodi to drop them.
  // Re-evaluated on title changes so toggling debug logging takes effect
  // without reopening the disc.
  uint32_t debugMask = DBG_CRIT;
  if (CServiceBroker::GetLogging().IsLogLevelLogged(LOGDEBUG))
    debugMask |= DBG_BLURAY | DBG_NAV | DBG_HDMV | DBG_BDJ;
  bd_set_debug_mask(debugMask);
}

void CDVDInputStreamBluray::FreePrevTitleInfo()
{
  BLURAY_TITLE_INFO* outgoing;
  {
    std::lock_guard lock(m_clipTableMutex);
    outgoing = m_prevTitleInfo;
    m_prevTitleInfo = nullptr;
    m_prevClip = nullptr;
    m_prevTitleOnly = false;
    m_restoredBoundaryClip = -1;
  }
  if (outgoing)
    bd_free_title_info(outgoing);
}

void CDVDInputStreamBluray::StashBoundaryClip(bool titleOnly)
{
  BLURAY_TITLE_INFO* outgoing;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (!m_titleInfo || !m_clip)
      return;
    outgoing = m_prevTitleInfo;
    m_prevTitleInfo = m_titleInfo;
    m_prevClip = m_clip;
    m_prevPlaylist = m_playlist;
    m_prevWasMVC = m_bMVCPlayback;
    m_prevFlipEyes = m_bFlipEyes;
    m_prevTitleOnly = titleOnly;
    m_titleInfo = nullptr;
    m_clip = nullptr;
    m_nMVCClip = nullptr;
    ++m_titleGeneration;
    EMPTY_QUEUE(m_clipQueue);
  }
  if (outgoing)
    bd_free_title_info(outgoing);
}

void CDVDInputStreamBluray::UpdateSeamTimeOffset(uint64_t previousOut, uint64_t nextIn)
{
  const double step = (static_cast<double>(previousOut) - static_cast<double>(nextIn)) / 90000.0;
  std::lock_guard<std::mutex> lock(m_seamOffsetMutex);
  if (previousOut == nextIn)
    return;

  m_seamTimeOffsetPrev = m_seamTimeOffset;
  m_seamTimeOffset += step;
  m_seamGeneration++;
  CLog::Log(LOGDEBUG,
            "CDVDInputStreamBluray - seam offset step {:.3f}s applied, offset now {:.3f}s gen {}",
            step, m_seamTimeOffset, m_seamGeneration);
}

void CDVDInputStreamBluray::ResetSeamTimeOffset(const char* reason)
{
  std::lock_guard<std::mutex> lock(m_seamOffsetMutex);
  if (m_seamGeneration == 0 && m_seamTimeOffset == 0.0)
    return;

  m_seamTimeOffsetPrev = 0.0;
  m_seamTimeOffset = 0.0;
  m_seamGeneration++;
  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - seam offset reset ({}), gen {}", reason,
            m_seamGeneration);
}

bool CDVDInputStreamBluray::AreClipVideoStreamsCompatible(const BLURAY_CLIP_INFO* a,
                                                          const BLURAY_CLIP_INFO* b)
{
  if (!a || !b)
    return false;
  if (a->video_stream_count < 1 || a->video_stream_count != b->video_stream_count)
    return false;
  if (a->dv_stream_count != b->dv_stream_count || !a->video_streams || !b->video_streams ||
      (a->dv_stream_count && (!a->dv_streams || !b->dv_streams)) || a->ext_video_stream_count ||
      b->ext_video_stream_count)
    return false;
  for (uint8_t i = 0; i < a->video_stream_count; ++i)
  {
    if (a->video_streams[i].pid != b->video_streams[i].pid ||
        a->video_streams[i].coding_type != b->video_streams[i].coding_type ||
        a->video_streams[i].format != b->video_streams[i].format ||
        a->video_streams[i].rate != b->video_streams[i].rate ||
        a->video_streams[i].aspect != b->video_streams[i].aspect ||
        a->video_streams[i].color_space != b->video_streams[i].color_space ||
        a->video_streams[i].cr_flag != b->video_streams[i].cr_flag ||
        a->video_streams[i].dynamic_range_type != b->video_streams[i].dynamic_range_type ||
        a->video_streams[i].hdr_plus_flag != b->video_streams[i].hdr_plus_flag)
      return false;
  }
  for (uint8_t i = 0; i < a->dv_stream_count; ++i)
  {
    if (a->dv_streams[i].pid != b->dv_streams[i].pid)
      return false;
  }
  return true;
}

bool CDVDInputStreamBluray::AreClipPgStreamsEqual(const BLURAY_CLIP_INFO* a,
                                                  const BLURAY_CLIP_INFO* b)
{
  if (!a || !b)
    return false;
  if (a->pg_stream_count != b->pg_stream_count ||
      (a->pg_stream_count && (!a->pg_streams || !b->pg_streams)))
    return false;
  for (uint8_t i = 0; i < a->pg_stream_count; ++i)
  {
    if (a->pg_streams[i].pid != b->pg_streams[i].pid ||
        a->pg_streams[i].coding_type != b->pg_streams[i].coding_type ||
        a->pg_streams[i].char_code != b->pg_streams[i].char_code)
      return false;
  }
  return true;
}

bool CDVDInputStreamBluray::IsClipCodecCompatible(const BLURAY_CLIP_INFO* a,
                                                  const BLURAY_CLIP_INFO* b) const
{
  if (!AreClipVideoStreamsCompatible(a, b) || !AreClipPgStreamsEqual(a, b))
    return false;
  if (a->audio_stream_count != b->audio_stream_count ||
      (a->audio_stream_count && (!a->audio_streams || !b->audio_streams)))
    return false;
  for (uint8_t i = 0; i < a->audio_stream_count; ++i)
  {
    if (a->audio_streams[i].pid != b->audio_streams[i].pid ||
        a->audio_streams[i].coding_type != b->audio_streams[i].coding_type ||
        a->audio_streams[i].format != b->audio_streams[i].format ||
        a->audio_streams[i].rate != b->audio_streams[i].rate)
      return false;
  }
  return true;
}

void CDVDInputStreamBluray::ProcessEvent() {

  RestoreTitleOnlyStashForEvent();

  int pid = -1, ret;
  switch (m_event.event) {

   /* errors */

  case BD_EVENT_ERROR:
    switch (m_event.param)
    {
    case BD_ERROR_HDMV:
    case BD_ERROR_BDJ:
      m_player->OnDiscNavResult(nullptr, BD_EVENT_MENU_ERROR);
      break;
    default:
      break;
    }
    CLog::Log(LOGERROR, "BD_EVENT_ERROR: Fatal error. Playback can't be continued.");
    m_hold = HOLD_ERROR;
    break;

  case BD_EVENT_READ_ERROR:
    CLog::Log(LOGERROR, "CDVDInputStreamBluray - BD_EVENT_READ_ERROR");
    break;

  case BD_EVENT_ENCRYPTED:
    CLog::Log(LOGERROR, "BD_EVENT_ENCRYPTED");
    switch (m_event.param)
    {
    case BD_ERROR_AACS:
      CLog::Log(LOGERROR, "BD_ERROR_AACS");
      break;
    case BD_ERROR_BDPLUS:
      CLog::Log(LOGERROR, "BD_ERROR_BDPLUS");
      break;
    default:
      break;
    }
    m_hold = HOLD_ERROR;
    m_player->OnDiscNavResult(nullptr, BD_EVENT_ENC_ERROR);
    break;

  /* playback control */

  case BD_EVENT_SEEK:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_SEEK");
    if (m_resumeMenu == ResumeMenu::Playlist && !m_bdjPlaylistStopped)
      m_resumeMenu = ResumeMenu::Seek;
    {
      std::lock_guard lock(m_overlayLock);
      m_bdjRedrawUntil = {};
    }
    ResetSeamTimeOffset("seek");

    //m_player->OnDVDNavResult(nullptr, 1);
    //bd_read_skip_still(m_bd);
    //m_hold = HOLD_HELD;
    break;

  case BD_EVENT_STILL_TIME:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_STILL_TIME {}", m_event.param);
    m_resumeMenu = {};
    pid = m_event.param;
    m_bdjMenuStill = pid == 0 && m_currentTitleIsBdj;
    if (m_bdjMenuStill)
      CLog::Log(LOGDEBUG, "Blu-ray: BD-J indefinite still on playlist {}, menu={}, overlay={}",
                m_playlist, static_cast<bool>(m_menu), static_cast<bool>(m_hasMenuOverlay));
    if (m_hold != HOLD_STILL)
      m_stillDrainPending = pid == 0;
    m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_STILL_TIME);
    m_hold = HOLD_STILL;
    break;

  case BD_EVENT_STILL:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_STILL {}", m_event.param);

    pid = m_event.param;

    if (pid == 1)
    {
      if (m_resumeMenu == ResumeMenu::Seek)
        m_resumeMenu = ResumeMenu::Prompt;
      m_bdStillActive = true;
      m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_STILL);
    }
    // STILL_TIME can arrive without STILL 1. Forward the matching end
    // even then. The player ignores it unless it is waiting for a still.
    else if (pid == 0)
    {
      // First Play can leave its Java plane open over the resumed feature.
      // Keep Select routed to the prompt until Java actually resumes playback.
      if (m_resumeMenu == ResumeMenu::Prompt && m_bdStillActive && !m_bdjPopupVisible &&
          !(m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK))
        m_menu = false;
      m_resumeMenu = {};
      m_bdjMenuStill = false;
      m_bdStillActive = false;
      m_stillDrainPending = false;
      m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_STILL);
    }
    break;

  case BD_EVENT_DISCONTINUITY:
    if (m_seamlessPlayItem)
    {
      m_seamlessPlayItem = false;
      CLog::Log(
          LOGDEBUG,
          "CDVDInputStreamBluray - BD_EVENT_DISCONTINUITY suppressed after seamless playitem");
      m_hold = HOLD_NONE;
      break;
    }
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_DISCONTINUITY");
    m_player->OnDiscNavResult(&m_event.param, BD_EVENT_DISCONTINUITY);
    m_hold = HOLD_NONE;
    break;

    /* playback position */

  case BD_EVENT_ANGLE:
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_ANGLE {}", m_event.param);
    bool angleReannounce;
    {
      std::lock_guard lock(m_clipTableMutex);
      angleReannounce = m_event.param == m_angle && m_titleInfo;
    }
    m_angle = m_event.param;

    if (!angleReannounce && m_playlist <= MAX_PLAYLIST_ID)
    {
      ReplaceTitleInfo(bd_get_playlist_info(m_bd, m_playlist, m_angle));
    }
    break;
  }

  case BD_EVENT_END_OF_TITLE:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_END_OF_TITLE {}", m_event.param);
    break;

  case BD_EVENT_TITLE:
  {

    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_TITLE {}", m_event.param);
    UpdateLibblurayDebugMask();

    const BLURAY_DISC_INFO* disc_info = bd_get_disc_info(m_bd);
    if (!disc_info)
    {
      m_hold = HOLD_ERROR;
      break;
    }

    ApplyUHDCapabilities();

    if (m_titleNumber != m_event.param)
    {
      m_resumeMenu = {};
      if (m_titleNumber == BLURAY_TITLE_FIRST_PLAY && m_currentTitleIsBdj && m_menu &&
          m_event.param != BLURAY_TITLE_TOP_MENU)
        m_resumeMenu = ResumeMenu::Inherited;
      EndBdjMenuStill();
      std::lock_guard lock(m_overlayLock);
      m_bdjMenuOpening = false;
      ResetBdjPopup();
      // Java can keep its graphics plane open when leaving the top menu.
      // Neither its MENU event nor a queued restoration belongs to the film.
      if (m_currentTitleIsBdj && m_isInMainMenu)
      {
        m_menu = false;
        m_menuRestorePlaylist = MAX_PLAYLIST_ID + 1;
      }
    }
    m_isInMainMenu = false;

    const BLURAY_TITLE* title = nullptr;
    if (m_event.param == BLURAY_TITLE_TOP_MENU)
    {
      title = disc_info->top_menu;
      m_isInMainMenu = true;
    }
    else if (m_event.param == BLURAY_TITLE_FIRST_PLAY)
      title = disc_info->first_play;
    else if (disc_info->titles && m_event.param <= disc_info->num_titles)
      title = disc_info->titles[m_event.param];
    else
      title = nullptr;

    m_currentTitleIsBdj = title && title->bdj != 0;
    if (!m_currentTitleIsBdj)
      m_resumeMenu = {};
    m_titleNumber = m_event.param;
    break;
  }
  case BD_EVENT_PLAYLIST:
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_PLAYLIST {}", m_event.param);
    if (m_resumeMenu == ResumeMenu::Inherited)
      m_resumeMenu = ResumeMenu::Playlist;
    else if (m_playlist != m_event.param)
      m_resumeMenu = {};
    if (m_menuRestorePlaylist <= MAX_PLAYLIST_ID)
    {
      if (m_event.param == m_menuRestorePlaylist && !m_menu)
      {
        m_menu = true;
        CLog::Log(LOGDEBUG, "BD_EVENT_PLAYLIST {} menu playlist restarted, restoring menu state",
                  m_event.param);
      }
      m_menuRestorePlaylist = MAX_PLAYLIST_ID + 1;
    }

    if (m_event.param != m_playlist)
    {
      EndBdjMenuStill();
      std::lock_guard lock(m_overlayLock);
      // Java's INIT and first paint can run during the intro drain while
      // STOP and PLAYLIST are queued ahead of MENU 1. This parked plane
      // belongs to the incoming top menu. Keep the normal delivery fence.
      if (m_overlayCloseDeferred && m_bdjMenuOpening && m_pendingOverlayGroup &&
          m_pendingOverlayPts == -1 && m_hasMenuOverlay && m_planes[BD_OVERLAY_IG].argb &&
          m_planes[BD_OVERLAY_PG].o.empty())
      {
        CLog::Log(LOGDEBUG, "Blu-ray: retaining first BD-J menu page across playlists {} to {}",
                  m_playlist, m_event.param);
        m_bdjMenuOpening = false;
        ResetBdjPopup();
      }
      else if (m_overlayCloseDeferred)
        OverlayClose();
      else
        ResetBdjPopup();
    }
    m_bdjPlaylistStopped = false;

    bool playlistReannounce;
    {
      std::lock_guard lock(m_clipTableMutex);
      playlistReannounce = m_event.param == m_playlist && m_titleInfo;
    }
    if (playlistReannounce)
    {
      CLog::Log(LOGDEBUG,
                "CDVDInputStreamBluray - BD_EVENT_PLAYLIST {} re-announced, keeping title info",
                m_event.param);
      break;
    }
    if (!m_crossPlaylistPending)
      ResetSeamTimeOffset("playlist");
    m_playlist = m_event.param;
    ProcessItem(m_playlist);
    break;
  }

  case BD_EVENT_PLAYITEM:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_PLAYITEM {}", m_event.param);

    {
      std::lock_guard lock(m_clipTableMutex);
      m_clip = (m_titleInfo && m_event.param < m_titleInfo->clip_count)
                   ? &m_titleInfo->clips[m_event.param]
                   : nullptr;
    }
    uint64_t clip_start, clip_in, bytepos;
    ret = bd_get_clip_infos(m_bd, m_event.param, &clip_start, &clip_in, &bytepos, nullptr);
    if (ret)
      m_clipStartTime = clip_start / 90;
    break;

  case BD_EVENT_CHAPTER:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_CHAPTER {}", m_event.param);
    break;

    /* stream selection */

  case BD_EVENT_AUDIO_STREAM:
    pid = -1;
    {
      std::lock_guard lock(m_clipTableMutex);
      if (m_titleInfo && m_clip &&
          static_cast<uint32_t>(m_clip->audio_stream_count) > (m_event.param - 1))
        pid = m_clip->audio_streams[m_event.param - 1].pid;
    }
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_AUDIO_STREAM {} {}", m_event.param, pid);
    m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_AUDIO_STREAM);
    break;

  case BD_EVENT_PG_TEXTST:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_PG_TEXTST {}", m_event.param);
    pid = m_event.param;
    m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_PG_TEXTST);
    break;

  case BD_EVENT_PG_TEXTST_STREAM:
    pid = -1;
    {
      std::lock_guard lock(m_clipTableMutex);
      if (m_titleInfo && m_clip &&
          static_cast<uint32_t>(m_clip->pg_stream_count) > (m_event.param - 1))
        pid = m_clip->pg_streams[m_event.param - 1].pid;
    }
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_PG_TEXTST_STREAM {}, {}", m_event.param,
              pid);
    m_player->OnDiscNavResult(static_cast<void*>(&pid), BD_EVENT_PG_TEXTST_STREAM);
    break;

  case BD_EVENT_MENU:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_MENU {}", m_event.param);
    m_resumeMenu = {};
    {
      std::lock_guard lock(m_overlayLock);
      if (!m_event.param && m_overlayCloseDeferred && m_pendingOverlayGroup &&
          m_planes[BD_OVERLAY_IG].argb)
        OverlayClose();
      m_bdjMenuOpening = false;
      m_menu = (m_event.param != 0);
      ResetBdjPopup();
    }
    m_menuRestorePlaylist = MAX_PLAYLIST_ID + 1;
    if (!m_menu)
    {
      m_bdjMenuStill = false;
      m_isInMainMenu = false;
    }
    m_player->OnDiscNavResult(&m_event.param, BD_EVENT_MENU);
    break;

  case BD_EVENT_IDLE:
    KODI::TIME::Sleep(100ms);
    break;

  case BD_EVENT_SOUND_EFFECT:
    // Optional menu sound effects are not part of the navigation port.
    break;

  case BD_EVENT_IG_STREAM:
  case BD_EVENT_SECONDARY_AUDIO:
  case BD_EVENT_SECONDARY_AUDIO_STREAM:
  case BD_EVENT_SECONDARY_VIDEO:
  case BD_EVENT_SECONDARY_VIDEO_SIZE:
  case BD_EVENT_SECONDARY_VIDEO_STREAM:
  case BD_EVENT_PLAYMARK:
  case BD_EVENT_KEY_INTEREST_TABLE:
  case BD_EVENT_PIP_PG_TEXTST:
  case BD_EVENT_PIP_PG_TEXTST_STREAM:
    break;

  case BD_EVENT_POPUP:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_POPUP {}", m_event.param);
    m_popupAvailable = (m_event.param != 0);
    break;

  case BD_EVENT_STEREOSCOPIC_STATUS:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_STEREOSCOPIC_STATUS {}", m_event.param);
    break;

  case BD_EVENT_UO_MASK_CHANGED:
    m_uoMask = m_event.param;
    CLog::Log(LOGDEBUG,
              "CDVDInputStreamBluray - BD_EVENT_UO_MASK_CHANGED 0x{:x} (menu_call={} "
              "time_search={} chapter_search={})",
              m_event.param, (m_event.param & BLURAY_UO_MENU_CALL) != 0,
              (m_event.param & BLURAY_UO_TIME_SEARCH_MASK) != 0,
              (m_event.param & BLURAY_UO_CHAPTER_SEARCH) != 0);
    break;

  case BD_EVENT_PLAYLIST_STOP:
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - BD_EVENT_PLAYLIST_STOP: flush buffers");
    // A seek can stop and restart the same playlist between a popup key
    // and Java's first draw. Suspend input until the playlist is known.
    m_bdjPlaylistStopped = true;
    m_bdjMenuStill = false;
    m_menuRestorePlaylist = (m_menu && m_hasMenuOverlay) ? m_playlist : MAX_PLAYLIST_ID + 1;
    // First Play can restart the feature before seeking to the saved position.
    // Keep the inherited menu only for that pending same-playlist restoration.
    // A different playlist clears it in BD_EVENT_PLAYLIST.
    if (m_resumeMenu != ResumeMenu::Playlist || m_bdStillActive ||
        m_menuRestorePlaylist > MAX_PLAYLIST_ID)
      m_resumeMenu = {};
    m_menu = false;
    ReplaceTitleInfo(nullptr);
    {
      std::lock_guard lock(m_overlayLock);
      m_bdjRedrawUntil = {};
      if (m_hasMenuOverlay || m_bdjPopupVisible ||
          std::chrono::steady_clock::now() < m_bdjPopupUntil)
        m_overlayCloseDeferred = true;
      else
        OverlayClose();
    }
    m_player->OnDiscNavResult(nullptr, BD_EVENT_PLAYLIST_STOP);
    break;
  case BD_EVENT_NONE:
    break;

  default:
    CLog::Log(LOGWARNING, "unhandled libbluray event {} [param {}]", m_event.event, m_event.param);
    break;
  }

  /* event has been consumed */
  m_event.event = BD_EVENT_NONE;

  if (m_bMVCPlayback)
  {
    bool queued = false;
    {
      std::lock_guard lock(m_clipTableMutex);
      if (m_clip && m_titleInfo && m_clip >= m_titleInfo->clips &&
          m_clip < m_titleInfo->clips + m_titleInfo->clip_count && m_nMVCClip != m_clip &&
          (m_clipQueue.empty() || m_clip != m_titleInfo->clips + m_clipQueue.front()))
      {
        m_clipQueue.push(m_clip - m_titleInfo->clips);
        queued = true;
      }
    }

    if (queued && m_pMVCDemux == nullptr)
      OpenNextStream();
  }
}

void CDVDInputStreamBluray::DisableExtention()
{
  CloseMVCDemux();
  m_bMVCDisabled = true;
  m_bMVCPlayback = false;
}

int CDVDInputStreamBluray::Read(uint8_t* buf, int buf_size)
{
  if (m_aborted || !m_bd || !buf || buf_size <= 0)
    return -1;
  int result = 0;
  struct InReadGuard
  {
    explicit InReadGuard(std::atomic<std::thread::id>& flag) : m_flag(flag)
    {
      m_flag.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }
    ~InReadGuard() { m_flag.store(std::thread::id(), std::memory_order_relaxed); }
    std::atomic<std::thread::id>& m_flag;
  };
  const InReadGuard inReadGuard(m_readingThread);
  if (m_repostMenuOverlay.load(std::memory_order_relaxed))
  {
    m_repostMenuOverlay = false;
    if (m_menu && m_hasOverlay)
    {
      CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Read - reposting retained menu overlay "
                          "composition after stream reopen");
      // The same composition: it keeps the time of the one already queued.
      OverlayFlush(REPOST_PTS);
    }
  }
  DeliverParkedOverlayIfDue();
  m_dispTimeBeforeRead = static_cast<int>((bd_tell_time(m_bd) / 90));

  if(m_navmode)
  {
    do {

      DeliverParkedOverlayIfDue();

      if (m_hold == HOLD_HELD)
         return 0;

      if (m_aborted || m_hold == HOLD_ERROR || m_hold == HOLD_EXIT)
        return -1;

      if (m_pausedBoundary.event != BD_EVENT_NONE)
      {
        m_event = std::exchange(m_pausedBoundary, BD_EVENT{});
        result = 0;
      }
      else
        result = bd_read_ext(m_bd, buf, buf_size, &m_event);
      if (m_aborted)
        return -1;
      m_lastReadEvent = m_event;

      if(result < 0)
      {
        m_hold = HOLD_ERROR;
        return result;
      }

      if (m_event.event == BD_EVENT_END_OF_TITLE && result == 0)
        m_atTitleEnd = true;
      bool navigationProgress =
          (m_event.event == BD_EVENT_TITLE && m_event.param != m_titleNumber) ||
          (m_event.event == BD_EVENT_PLAYLIST && m_event.param != m_playlist) ||
          (m_event.event == BD_EVENT_ANGLE && m_event.param != m_angle) ||
          (m_event.event == BD_EVENT_SEEK && !m_wrapSeekExempt);
      if (m_event.event == BD_EVENT_PLAYITEM)
      {
        std::lock_guard lock(m_clipTableMutex);
        navigationProgress = m_titleInfo && m_event.param < m_titleInfo->clip_count &&
                             m_clip != &m_titleInfo->clips[m_event.param];
      }
      const bool waitingForInput = m_bdStillActive || m_hold == HOLD_STILL;
      const bool retryingEnd = m_endOfTitleSpinStart != std::chrono::steady_clock::time_point{};
      if (EndOfTitleReadStalled(m_event.event, result, waitingForInput, navigationProgress,
                                std::chrono::steady_clock::now(), m_endOfTitleSpinStart))
      {
        CLog::Log(LOGWARNING, "Blu-ray navigation made no progress after end of title for {}ms",
                  END_OF_TITLE_SPIN_TIMEOUT_MS);
        m_hold = HOLD_ERROR;
        return -1;
      }

      // libbluray notifies Java on the first read after END_OF_TITLE. Only
      // pace subsequent empty polls, outside its lock, while Java switches playlists.
      if (retryingEnd && result == 0 && !waitingForInput && m_currentTitleIsBdj &&
          (m_event.event == BD_EVENT_END_OF_TITLE || m_event.event == BD_EVENT_NONE))
        KODI::TIME::Sleep(5ms);

      /* Check for holding events */
      switch(m_event.event) {
        case BD_EVENT_SEEK:
          if (m_wrapSeekExempt)
          {
            m_wrapSeekExempt = false;
            m_event.event = BD_EVENT_NONE;
            CLog::Log(LOGDEBUG, "BD_EVENT_SEEK consumed by same-playlist loop-wrap continuation");
            break;
          }
          if (m_hold != HOLD_DATA)
          {
            m_hold = HOLD_HELD;
            return result;
          }
          break;

        case BD_EVENT_TITLE:
          if (m_atTitleEnd)
            break;
          if (m_hold != HOLD_DATA)
          {
            StashBoundaryClip(true);
            m_hold = HOLD_HELD;
            return result;
          }
          break;

        case BD_EVENT_ANGLE:
          if (m_atTitleEnd && m_event.param == m_angle)
            break;
          if (m_hold != HOLD_DATA)
          {
            m_hold = HOLD_HELD;
            return result;
          }
          break;

        case BD_EVENT_PLAYLIST:
        {
          bool hasClip;
          bool hasVideo;
          {
            std::lock_guard lock(m_clipTableMutex);
            hasClip = m_titleInfo && m_clip;
            hasVideo = hasClip && m_clip->video_stream_count >= 1;
          }
          if (!m_bMVCPlayback && m_atTitleEnd && m_event.param == m_playlist && hasClip)
          {
            CLog::Log(
                LOGDEBUG,
                "BD_EVENT_PLAYLIST {} same-playlist loop wrap at title end, seamless continuation",
                m_event.param);
            m_wrapSeekExempt = true;
            ProcessEvent();
            m_event.event = BD_EVENT_NONE;
            break;
          }
          if (m_hold != HOLD_DATA)
          {
            if (!m_bMVCPlayback && m_atTitleEnd && m_event.param != m_playlist && hasVideo)
            {
              CLog::Log(LOGDEBUG, "BD_EVENT_PLAYLIST {} cross-playlist candidate from playlist {}",
                        m_event.param, m_playlist);
              StashBoundaryClip();
              m_crossPlaylistPending = true;
              ProcessEvent();
              m_event.event = BD_EVENT_NONE;
              break;
            }
            StashBoundaryClip();
            m_hold = HOLD_HELD;
            return result;
          }
          break;
        }

        case BD_EVENT_PLAYITEM:
          if(m_hold != HOLD_DATA)
          {
            std::unique_lock clipLock(m_clipTableMutex);
            const bool pending = m_crossPlaylistPending;
            m_crossPlaylistPending = false;
            const BLURAY_CLIP_INFO* cur = pending ? m_prevClip : m_clip;
            const char* tdReason = nullptr;
            const BLURAY_CLIP_INFO* nextClip =
                (m_titleInfo && m_event.param < m_titleInfo->clip_count)
                    ? &m_titleInfo->clips[m_event.param]
                    : nullptr;
            if (!m_bMVCPlayback && !pending && cur && nextClip == cur)
            {
              CLog::Log(LOGDEBUG, "BD_EVENT_PLAYITEM {} same-clip re-entry, seamless continuation",
                        m_event.param);
              const uint64_t previousOut = cur->out_time;
              const uint64_t nextIn = nextClip->in_time;
              clipLock.unlock();
              // Duplicate PLAYITEM notifications are not loop boundaries. Consume
              // the end marker once so repeated notifications cannot add it twice.
              if (m_atTitleEnd.exchange(false))
              {
                UpdateSeamTimeOffset(previousOut, nextIn);
                m_seamlessPlayItem = true;
              }
              ProcessEvent();
              m_event.event = BD_EVENT_NONE;
              break;
            }
            if (m_bMVCPlayback || (pending && m_prevWasMVC))
              tdReason = "mvc_reopen";
            else if (!m_titleInfo)
              tdReason = "no_titleInfo";
            else if (!cur)
              tdReason = pending ? "xpl_no_prev_clip" : "no_current_clip";
            else if (!nextClip)
              tdReason = "clip_oob";
            // Two clips without audio (intros, logos) continue like any other
            // compatible pair; only a change in whether audio exists tears down.
            else if (!pending && cur->audio_stream_count < 1 && nextClip->audio_stream_count >= 1)
              tdReason = "current_no_audio";
            else if (!pending && cur->video_stream_count < 1)
              tdReason = "current_no_video";
            else if (!pending && nextClip->audio_stream_count < 1 && cur->audio_stream_count >= 1)
              tdReason = "next_no_audio";
            else if (!pending && nextClip->video_stream_count < 1)
              tdReason = "next_no_video";
            else if (pending && !AreClipVideoStreamsCompatible(cur, nextClip))
              tdReason = "xpl_video_changed";
            else if (pending && cur->audio_stream_count != nextClip->audio_stream_count)
              tdReason = "xpl_audio_set_changed";
            else if (pending && !AreClipPgStreamsEqual(cur, nextClip))
              tdReason = "xpl_pg_changed";
            else if (pending && m_prevWasMVC != m_bMVCPlayback)
              tdReason = "xpl_mvc_changed";
            else if (pending && m_bMVCPlayback && m_prevFlipEyes != m_bFlipEyes)
              tdReason = "xpl_mvc_eyes_changed";
            else if (!IsClipCodecCompatible(cur, nextClip))
              tdReason = "codec_changed";
            if (tdReason == nullptr)
            {
              CLog::Log(LOGDEBUG,
                        "BD_EVENT_PLAYITEM {} {} continuation (videoPid=0x{:x} videoType=0x{:x}, "
                        "audioPid=0x{:x} audioType=0x{:x})",
                        m_event.param, pending ? "cross-playlist seamless" : "seamless",
                        cur->video_streams[0].pid, cur->video_streams[0].coding_type,
                        cur->audio_stream_count ? cur->audio_streams[0].pid : 0,
                        cur->audio_stream_count ? cur->audio_streams[0].coding_type : 0);
              const uint64_t previousOut = cur->out_time;
              const uint64_t nextIn = nextClip->in_time;
              clipLock.unlock();
              UpdateSeamTimeOffset(previousOut, nextIn);
              m_atTitleEnd = false;
              m_seamlessPlayItem = true;
              ProcessEvent();
              m_event.event = BD_EVENT_NONE;
              if (pending)
              {
                m_wrapSeekExempt = true;
                FreePrevTitleInfo();
              }
              break;
            }
            // A natural boundary between video clips drains the old clip even when
            // one side has no audio (a silent intro before a menu); an interactive
            // menu keeps the immediate teardown.
            const bool contentChain = cur && nextClip && cur->video_stream_count >= 1 &&
                                      nextClip->video_stream_count >= 1 && !m_menu;
            if (cur && nextClip && !m_bMVCPlayback && !(pending && m_prevWasMVC))
              m_videoCompatBoundary = AreClipVideoStreamsCompatible(cur, nextClip);
            clipLock.unlock();
            if (pending)
              FreePrevTitleInfo();
            CLog::Log(LOGDEBUG, "BD_EVENT_PLAYITEM {} teardown: {}{}", m_event.param, tdReason,
                      m_videoCompatBoundary ? " (video-compatible boundary)" : "");
            m_seamlessPlayItem = false;
            m_naturalChainBoundary = contentChain && !m_bMVCPlayback && !(pending && m_prevWasMVC);
            m_hold = HOLD_HELD;
            return result;
          }
          break;

        case BD_EVENT_STILL_TIME:
          if(m_hold == HOLD_STILL)
            m_event.event = 0; /* Consume duplicate still event */
          else
            m_hold = HOLD_HELD;
          return result;

        default:
          break;
      }

      if(result > 0)
      {
        m_hold = HOLD_NONE;
        m_stillDrainPending = false;
        m_atTitleEnd = false;
        m_wrapSeekExempt = false;
        m_videoCompatBoundary = false;
        m_naturalChainBoundary = false;
        if (m_crossPlaylistPending)
        {
          CLog::Log(LOGWARNING,
                    "CDVDInputStreamBluray::Read - data before BD_EVENT_PLAYITEM resolved a "
                    "cross-playlist candidate, dropping it");
          m_crossPlaylistPending = false;
          FreePrevTitleInfo();
        }
      }

      ProcessEvent();

    } while(result == 0);

  }
  else
  {
    result = bd_read(m_bd, buf, buf_size);
    while (bd_get_event(m_bd, &m_event))
      ProcessEvent();
  }
  return result;
}

int CDVDInputStreamBluray::ReadBlocks(uint8_t* buf, int lba, int num_blocks)
{
  if (m_aborted)
    return -1;
  const auto session = std::atomic_load(&m_session);
  return session ? session->ReadBlocks(buf, lba, num_blocks) : -1;
}

static uint8_t  clamp(double v)
{
  return (v) > 255.0 ? 255 : ((v) < 0.0 ? 0 : static_cast<uint32_t>((v + 0.5)));
}

// libbluray: palette Y, Cr and Cb use the colour matrix of the associated
// video stream (overlay.h). PQ-tagged graphics sit on BT.2020 video, so they
// are converted with the same BT.2020 NCL coefficients as PGS (ffmpeg-003).
static uint32_t build_rgba(const BD_PG_PALETTE_ENTRY &e, bool bt2020)
{
  if (bt2020)
  {
    const double y = 255.0 / 219.0 * (e.Y - 16);
    const double cb = 255.0 / 224.0 * (e.Cb - 128);
    const double cr = 255.0 / 224.0 * (e.Cr - 128);
    return static_cast<uint32_t>(e.T) << PIXEL_ASHIFT
         | static_cast<uint32_t>(clamp(y + 1.4746 * cr)) << PIXEL_RSHIFT
         | static_cast<uint32_t>(clamp(y - 0.16455 * cb - 0.57135 * cr)) << PIXEL_GSHIFT
         | static_cast<uint32_t>(clamp(y + 1.8814 * cb)) << PIXEL_BSHIFT;
  }

  double r = 1.164 * (e.Y - 16)                        + 1.596 * (e.Cr - 128);
  double g = 1.164 * (e.Y - 16) - 0.391 * (e.Cb - 128) - 0.813 * (e.Cr - 128);
  double b = 1.164 * (e.Y - 16) + 2.018 * (e.Cb - 128);
  return static_cast<uint32_t>(e.T)      << PIXEL_ASHIFT
       | static_cast<uint32_t>(clamp(r)) << PIXEL_RSHIFT
       | static_cast<uint32_t>(clamp(g)) << PIXEL_GSHIFT
       | static_cast<uint32_t>(clamp(b)) << PIXEL_BSHIFT;
}

void CDVDInputStreamBluray::OverlayClose(bool deferrable, int closingPlane)
{
#if(BD_OVERLAY_INTERFACE_VERSION >= 2)
  std::lock_guard lock(m_overlayLock);
  if (deferrable && m_atTitleEnd && m_hasMenuOverlay && IsInMenu())
  {
    m_overlayCloseDeferred = true;

    return;
  }
  m_overlayCloseDeferred = false;
  m_pendingOverlayGroup.reset();
  if (closingPlane < 0 || closingPlane == BD_OVERLAY_IG)
  {
    m_bdjMenuOpening = false;
    ResetBdjPopup();
  }

  if (closingPlane >= 0 && closingPlane < 2)
  {
    OverlayInit(m_planes[closingPlane], 0, 0);
    OverlayFlush(-1);
    return;
  }
  // Player-side close (playlist stop/change, stream close): drop what is drawn
  // but keep each plane's geometry. libbluray sends INIT only when its own
  // overlay is (re)opened, so a BD-J menu that outlives a playlist keeps
  // drawing into the plane it already initialised; zeroing it here made
  // every later draw fail the bounds check (M3GAN 2.0: no menu buttons).
  for (SPlane& plane : m_planes)
    plane.o.clear();
  auto group = std::make_shared<CDVDOverlayGroup>();
  group->bForced = true;
  group->iPTSStartTime = DVD_NOPTS_VALUE;
  group->SetDiscMenuOverlay(true);
  std::shared_ptr<CDVDOverlay> composition = group;
  m_player->OnDiscNavResult(static_cast<void*>(&composition), BD_EVENT_MENU_OVERLAY);
  m_hasOverlay = false;
  m_hasMenuOverlay = false;
#endif
}

void CDVDInputStreamBluray::OverlayInit(SPlane& plane, int w, int h)
{
#if(BD_OVERLAY_INTERFACE_VERSION >= 2)
  plane.o.clear();
  plane.w = w;
  plane.h = h;
  plane.argb = false;
  plane.prePopupImages = 0;
#endif
}

void CDVDInputStreamBluray::OverlayClear(SPlane& plane, int x, int y, int w, int h)
{
#if(BD_OVERLAY_INTERFACE_VERSION >= 2)
  CRectInt ovr(x
          , y
          , x + w
          , y + h);

  /* fixup existing overlays */
  size_t index = 0;
  const size_t prePopupImages = plane.prePopupImages;
  for (auto it = plane.o.begin(); it != plane.o.end(); ++index)
  {
    CRectInt old((*it)->x
            , (*it)->y
            , (*it)->x + (*it)->width
            , (*it)->y + (*it)->height);

    std::vector<CRectInt> rem = old.SubtractRect(ovr);

    /* if no overlap we are done */
    if(rem.size() == 1 && !(rem[0] != old))
    {
      ++it;
      continue;
    }

    SOverlays add;
    for (auto itr = rem.begin(); itr != rem.end(); ++itr)
    {
      auto overlay =
          std::make_shared<CDVDOverlayImage>(*(*it), itr->x1, itr->y1, itr->Width(), itr->Height());
      add.push_back(overlay);
    }

    // Cutouts replace the original image in place. Keep the boundary
    // between retained feature graphics and new popup artwork intact.
    if (index < prePopupImages)
      plane.prePopupImages = plane.prePopupImages - 1 + add.size();
    it = plane.o.erase(it);
    plane.o.insert(it, add.begin(), add.end());
  }
#endif
}

void CDVDInputStreamBluray::DeliverParkedOverlayIfDue()
{
  const bool idle = m_lastReadEvent.event == BD_EVENT_IDLE;
  const bool eventsDrained = m_lastReadEvent.event == BD_EVENT_NONE || idle;
  if (!eventsDrained && m_hold != HOLD_STILL)
    return;

  std::lock_guard lock(m_overlayLock);
  if (!m_pendingOverlayGroup)
    return;

  // IDLE 0 means the Java app has no playlist playing. It can wait for
  // input forever. IDLE 1 is prefetch, with the new video still to come.
  const bool idleMenu = m_planes[BD_OVERLAY_IG].argb && idle && m_lastReadEvent.param == 0 &&
                        !m_crossPlaylistPending && !m_naturalChainBoundary;
  if (IsNaturalChainBoundaryInFlight() && m_hold != HOLD_STILL && !idleMenu)
    return;

  std::shared_ptr<CDVDOverlay> pending;
  pending.swap(m_pendingOverlayGroup);
  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::Read - delivering parked menu overlay composition");
  DeliverMenuComposition(pending, m_pendingOverlayPts);
}

void CDVDInputStreamBluray::DeliverMenuComposition(std::shared_ptr<CDVDOverlay> composition,
                                                   int64_t pts)
{
  // libbluray times HDMV menu pages on the 90 kHz clock of the clip they
  // belong to. The demuxer keeps Blu-ray timestamps and adds the seam offset
  // current when that clip's bytes are read. Timed flushes come from the
  // reading thread and are delivered here once the events read with them are
  // handled, so the offset is the one for the clip they belong to, also when
  // a preloaded menu is flushed as the next playlist starts.
  //
  // A page is timed only on the clock of the clip being read. A pts outside
  // that clip (a sub-path clock, a page parked across a seam) is shown at once.
  composition->iPTSStartTime = DVD_NOPTS_VALUE;
  if (pts == REPOST_PTS)
  {
    m_player->OnDiscNavResult(static_cast<void*>(&composition), BD_EVENT_MENU_OVERLAY_REPOST);
    return;
  }
  bool onClip = false;
  if (pts >= 0)
  {
    std::lock_guard lock(m_clipTableMutex);
    onClip = m_titleInfo && m_clip && static_cast<uint64_t>(pts) >= m_clip->in_time &&
             static_cast<uint64_t>(pts) < m_clip->out_time;
  }
  if (onClip)
  {
    double offset = 0.0;
    {
      std::lock_guard<std::mutex> seamLock(m_seamOffsetMutex);
      // SSIF (MVC) packets do not get the seam offset.
      if (m_navmode && !m_bMVCPlayback)
        offset = m_seamTimeOffset;
    }
    composition->iPTSStartTime = (static_cast<double>(pts) / 90000.0 + offset) * DVD_TIME_BASE;
    CLog::Log(LOGDEBUG,
              "CDVDInputStreamBluray - menu composition due {:.3f} (clip {:.3f}, seam {:.3f})",
              composition->iPTSStartTime / DVD_TIME_BASE, pts / 90000.0, offset);
  }
  m_player->OnDiscNavResult(static_cast<void*>(&composition), BD_EVENT_MENU_OVERLAY);
}

void CDVDInputStreamBluray::OverlayFlush(int64_t pts)
{
#if(BD_OVERLAY_INTERFACE_VERSION >= 2)
  std::lock_guard lock(m_overlayLock);
  auto group = std::make_shared<CDVDOverlayGroup>();
  group->bForced       = true;
  group->iPTSStopTime  = 0;
  group->SetDiscMenuOverlay(true);
  group->SetOverlayContainerFlushable(false);

  size_t subOverlayCount = 0;
  size_t menuOverlayCount = 0;
  for (size_t i = 0; i < sizeof(m_planes) / sizeof(m_planes[0]); ++i)
  {
    SPlane& plane = m_planes[i];
    for (auto it = plane.o.begin(); it != plane.o.end(); ++it)
    {
      group->m_overlays.push_back(*it);
    }
    subOverlayCount += plane.o.size();
    if (i == BD_OVERLAY_IG)
      menuOverlayCount = plane.o.size();
  }
  m_hasMenuOverlay = menuOverlayCount > 0;
  if (menuOverlayCount > 0)
    m_overlayCloseDeferred = false;

  // BD-J draws from a Java thread, without a PTS. The next playlist's
  // highlight can arrive while the player is still showing the intro.
  // Keep the newest full composition until the incoming read, even after
  // the player has consumed the boundary flag to drain the outgoing clip.
  const bool ahead = m_planes[BD_OVERLAY_IG].argb && m_hold != HOLD_STILL &&
                     IsNaturalChainBoundaryInFlight();
  if (ahead || m_readingThread.load(std::memory_order_relaxed) == std::this_thread::get_id())
  {
    // A repost of a page still parked keeps that page's time.
    if (pts != REPOST_PTS || !m_pendingOverlayGroup)
      m_pendingOverlayPts = pts;
    m_pendingOverlayGroup = group;
    CLog::Log(LOGDEBUG, "OverlayFlush parked, boundaryInFlight={}",
              IsNaturalChainBoundaryInFlight());
  }
  else
  {
    m_pendingOverlayGroup.reset();
    DeliverMenuComposition(group, pts);
  }
  m_hasOverlay = subOverlayCount != 0;
#endif
}

void CDVDInputStreamBluray::OverlayCallback(const BD_OVERLAY * const ov)
{
#if(BD_OVERLAY_INTERFACE_VERSION >= 2)
  std::lock_guard lock(m_overlayLock);
  if(ov == nullptr || ov->cmd == BD_OVERLAY_CLOSE)
  {
    if (!ov || ov->plane <= 1)
      OverlayClose(ov && ov->plane == BD_OVERLAY_IG, ov ? ov->plane : -1);
    return;
  }

  if (ov->plane > 1)
  {
    CLog::Log(LOGWARNING, "CDVDInputStreamBluray - Ignoring overlay with multiple planes");
    return;
  }

  SPlane& plane(m_planes[ov->plane]);
  if (ov->cmd == BD_OVERLAY_DRAW && !ov->palette_update_flag &&
      (ov->w == 0 || ov->h == 0 || ov->x > plane.w || ov->y > plane.h || ov->w > plane.w - ov->x ||
       ov->h > plane.h - ov->y))
  {
    CLog::Log(LOGWARNING, "Blu-ray: invalid overlay rectangle");
    return;
  }

  if (ov->cmd == BD_OVERLAY_CLEAR)
  {
    if (ov->plane == BD_OVERLAY_IG)
      ResetBdjPopup();
    plane.o.clear();
    return;
  }

  if (ov->cmd == BD_OVERLAY_INIT)
  {
    OverlayInit(plane, ov->w, ov->h);
    return;
  }

  if (ov->cmd == BD_OVERLAY_HIDE)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - overlay HIDE plane {}", ov->plane);
    if (ov->plane == BD_OVERLAY_IG)
      ResetBdjPopup();
    plane.o.clear();
    // libbluray sends HIDE without a time (pts 0).
    OverlayFlush(-1);
    return;
  }

  if (ov->cmd == BD_OVERLAY_DRAW && ov->palette_update_flag)
  {
    if (ov->palette)
    {
      std::vector<uint32_t> pal[2];
      for (SOverlay& o : plane.o)
      {
        if (o->palette.empty())
          continue;
        // Keep each image's palette on the matrix its PQ tag was drawn with.
        std::vector<uint32_t>& p = pal[o->m_isHdrPq ? 1 : 0];
        if (p.empty())
        {
          p.resize(256);
          for (unsigned i = 0; i < 256; i++)
            p[i] = build_rgba(ov->palette[i], o->m_isHdrPq);
        }
        SOverlay copy = std::make_shared<CDVDOverlayImage>(*o, o->x, o->y, o->width, o->height);
        copy->palette = p;
        if (copy->m_isPqMenuGraphics)
        {
          std::vector<uint32_t>& p2020 = pal[1];
          if (p2020.empty())
          {
            p2020.resize(256);
            for (unsigned i = 0; i < 256; i++)
              p2020[i] = build_rgba(ov->palette[i], true);
          }
          copy->pqMenuPalette = p2020;
          copy->m_menuVisible = copy->HasVisiblePixels();
        }
        o = copy;
      }
      CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - palette-only update plane {} ({} overlays)",
                ov->plane, plane.o.size());
    }
    return;
  }

  if (ov->cmd == BD_OVERLAY_WIPE)
    OverlayClear(plane, ov->x, ov->y, ov->w, ov->h);

  /* uncompress and draw bitmap */
  if (ov->img && ov->cmd == BD_OVERLAY_DRAW)
  {
    if (!ov->palette)
    {
      CLog::Log(LOGWARNING, "Blu-ray: indexed overlay has no palette");
      return;
    }
    auto overlay = std::make_shared<CDVDOverlayImage>();
    overlay->SetDiscMenuOverlay(ov->plane == BD_OVERLAY_IG);
    // Only HDMV menu graphics (IG) are tagged; PG stays on its own path.
    const bool pq = ov->plane == BD_OVERLAY_IG && TagGraphicsAsPq();
    // IG of a PQ playlist can also take the disc menu composite's raw route.
    const bool pqMenu =
        ov->plane == BD_OVERLAY_IG && m_pqAuthoredGraphics && m_discMenuHdrMode != 2;

    if (ov->palette)
    {
      overlay->palette.resize(256);

      for(unsigned i = 0; i < 256; i++)
        overlay->palette[i] = build_rgba(ov->palette[i], pq);

      if (pqMenu)
      {
        overlay->pqMenuPalette.resize(256);
        for (unsigned i = 0; i < 256; i++)
          overlay->pqMenuPalette[i] = build_rgba(ov->palette[i], true);
      }
    }
    else
      overlay->palette.clear();

    const BD_PG_RLE_ELEM *rlep = ov->img;
    const size_t bytes = static_cast<size_t>(ov->w) * ov->h;
    if (bytes > static_cast<size_t>(std::numeric_limits<int>::max()))
      return;
    overlay->pixels.resize(bytes);

    size_t lastEol = 0;
    for (size_t i = 0; i < bytes; ++rlep)
    {
      if (rlep->len == 0)
      {
        if (rlep->color != 0 || i == lastEol || i % ov->w != 0)
        {
          CLog::Log(LOGWARNING, "Blu-ray: invalid overlay RLE line marker");
          return;
        }
        lastEol = i;
        continue;
      }
      if (rlep->len > bytes - i || rlep->color > 255)
      {
        CLog::Log(LOGWARNING, "Blu-ray: invalid overlay RLE run");
        return;
      }
      memset(overlay->pixels.data() + i, rlep->color, rlep->len);
      i += rlep->len;
    }

    overlay->linesize = ov->w;
    overlay->x = ov->x;
    overlay->y = ov->y;
    overlay->height = ov->h;
    overlay->width = ov->w;
    overlay->source_height = plane.h;
    overlay->source_width = plane.w;
    overlay->m_isHdrPq = pq;
    overlay->m_isPqMenuGraphics = pqMenu;
    overlay->m_menuVisible = pqMenu && overlay->HasVisiblePixels();

    OverlayClear(plane, ov->x, ov->y, ov->w, ov->h);
    plane.o.push_back(overlay);
  }

  if (ov->cmd == BD_OVERLAY_FLUSH)
    OverlayFlush(ov->pts);
#endif
}

#ifdef HAVE_LIBBLURAY_BDJ
void CDVDInputStreamBluray::OverlayCallbackARGB(const struct bd_argb_overlay_s * const ov)
{
  std::lock_guard lock(m_overlayLock);
  if(ov == nullptr || ov->cmd == BD_ARGB_OVERLAY_CLOSE)
  {
    if (!ov || ov->plane <= 1)
      OverlayClose(false, ov ? ov->plane : -1);
    return;
  }

  if (ov->plane > 1)
  {
    CLog::Log(LOGWARNING, "CDVDInputStreamBluray - Ignoring overlay with multiple planes");
    return;
  }

  SPlane& plane(m_planes[ov->plane]);
  if (ov->cmd == BD_ARGB_OVERLAY_DRAW &&
      (ov->w == 0 || ov->h == 0 || ov->x > plane.w || ov->y > plane.h || ov->w > plane.w - ov->x ||
       ov->h > plane.h - ov->y))
  {
    CLog::Log(LOGWARNING, "Blu-ray: invalid overlay rectangle");
    return;
  }

  if (ov->cmd == BD_ARGB_OVERLAY_INIT)
  {
    if (ov->plane == BD_OVERLAY_IG)
    {
      m_bdjMenuOpening = m_currentTitleIsBdj && m_isInMainMenu && !m_menu;
      // INIT replaces the interactive plane. A previously parked group
      // containing the old plane cannot serve as this menu's first flush.
      if (!plane.o.empty())
        m_pendingOverlayGroup.reset();
      ResetBdjPopup();
    }
    OverlayInit(plane, ov->w, ov->h);
    plane.argb = true;
    return;
  }

  if (ov->cmd == BD_ARGB_OVERLAY_DRAW &&
      (ov->stride < ov->w ||
       static_cast<size_t>(ov->stride) > std::numeric_limits<size_t>::max() / 4 / ov->h ||
       static_cast<size_t>(ov->w) * ov->h > std::numeric_limits<int>::max() / 4))
    return;

  /* uncompress and draw bitmap */
  if (ov->argb && ov->cmd == BD_ARGB_OVERLAY_DRAW)
  {
    auto overlay = std::make_shared<CDVDOverlayImage>();
    overlay->SetDiscMenuOverlay(true);

    overlay->palette.clear();
    // The source may point inside a larger canvas. Only the dirty rectangle
    // is readable on its last row; copying stride * height would overread it.
    const size_t rowBytes = static_cast<size_t>(ov->w) * sizeof(uint32_t);
    overlay->pixels.resize(rowBytes * ov->h);
    for (size_t row = 0; row < ov->h; ++row)
      memcpy(overlay->pixels.data() + row * rowBytes, ov->argb + row * ov->stride, rowBytes);

    overlay->linesize = static_cast<int>(rowBytes);
    overlay->x = ov->x;
    overlay->y = ov->y;
    overlay->height = ov->h;
    overlay->width = ov->w;
    overlay->source_height = plane.h;
    overlay->source_width = plane.w;
    // BD-J graphics stay untagged: an Xlet may request SDR or HDR graphics
    // (HGraphicsConfigurationTemplateUHD) and libbluray does not report the
    // choice, so HDR video alone does not prove a BD-J image is PQ-authored.
    // On a PQ playlist they can take the disc menu composite's raw route: UHD
    // discs author their BD-J artwork as BT.2020 PQ (pannal/CoreELEC#120).
    // Nothing reports SDR BD-J artwork, so the user can keep BD-J off it.
    overlay->m_isPqMenuGraphics = m_pqAuthoredGraphics && m_discMenuHdrMode == 0;
    overlay->m_menuVisible = overlay->m_isPqMenuGraphics && overlay->HasVisiblePixels();

    OverlayClear(plane, ov->x, ov->y, ov->w, ov->h);
    using Clock = std::chrono::steady_clock;
    if (ov->plane == BD_OVERLAY_IG && (m_bdjPopupVisible || m_bdjPopupUntil != Clock::time_point{} ||
                                       m_bdjRedrawUntil != Clock::time_point{}))
    {
      // libbluray passes one dirty rectangle per Java update. Only a
      // newly painted pixel can open the popup. A partial clear must
      // leave navigation active if another part of the menu remains.
      const auto visible = [](const SOverlay& image)
      {
        return image->m_isPqMenuGraphics ? image->m_menuVisible : image->HasVisiblePixels();
      };
      if (m_bdjPopupVisible)
      {
        if (!visible(overlay))
        {
          auto first = plane.o.begin();
          std::advance(first, plane.prePopupImages);
          if (std::none_of(first, plane.o.end(), visible))
          {
            // Java can flush a transparent frame between pages without
            // closing the plane. Release the keys immediately. Only Select
            // can authorize one fresh page, with no extension on more clears.
            const auto now = Clock::now();
            CLog::Log(LOGDEBUG, "Blu-ray: BD-J popup cleared at {},{} {}x{}, awaiting page={}",
                      ov->x, ov->y, ov->w, ov->h, now < m_bdjRedrawUntil);
            if (now < m_bdjRedrawUntil)
            {
              m_bdjPopupVisible = false;
              m_bdjRedrawUntil = std::min(m_bdjRedrawUntil, now + std::chrono::milliseconds(750));
              plane.prePopupImages = plane.o.size();
            }
            else
              ResetBdjPopup();
          }
        }
      }
      else if (Clock::now() >= std::max(m_bdjPopupUntil, m_bdjRedrawUntil))
      {
        CLog::Log(LOGDEBUG, "Blu-ray: BD-J popup paint after deadline at {},{} {}x{}, redraw={}",
                  ov->x, ov->y, ov->w, ov->h, m_bdjRedrawUntil != Clock::time_point{});
        ResetBdjPopup();
      }
      else if (visible(overlay))
      {
        CLog::Log(LOGDEBUG,
                  "Blu-ray: routing input to BD-J popup on retained menu plane at {},{} {}x{}, redraw={}",
                  ov->x, ov->y, ov->w, ov->h, m_bdjRedrawUntil != Clock::time_point{});
        m_bdjPopupVisible = true;
        m_bdjPopupUntil = {};
        m_bdjRedrawUntil = {};
      }
    }
    plane.o.push_back(overlay);
  }

  if(ov->cmd == BD_ARGB_OVERLAY_FLUSH)
    OverlayFlush(ov->pts);
}
#endif


int CDVDInputStreamBluray::GetTotalTime()
{
  std::lock_guard lock(m_clipTableMutex);
  if(m_titleInfo)
    return static_cast<int>(m_titleInfo->duration / 90);
  else
    return 0;
}

int CDVDInputStreamBluray::GetTime()
{
  return m_dispTimeBeforeRead;
}

bool CDVDInputStreamBluray::UsePlayerDisplayClock() const
{
  if (m_navmode || m_bMVCPlayback)
    return false;
  std::lock_guard lock(m_clipTableMutex);
  return m_titleInfo && m_titleInfo->clips && m_titleInfo->clip_count > 1;
}

int64_t CDVDInputStreamBluray::GetSeekTimestamp90kHz(int ms) const
{
  if (ms < 0 || !UsePlayerDisplayClock())
    return -1;

  // The reader can already be in the next playitem. Resolve the requested
  // title position against the destination clip, never the reader's clock.
  const uint64_t target = static_cast<uint64_t>(ms) * 90;
  std::lock_guard lock(m_clipTableMutex);
  if (!m_titleInfo || !m_titleInfo->clips || target >= m_titleInfo->duration)
    return -1;
  for (uint32_t i = 0; i < m_titleInfo->clip_count; ++i)
  {
    const auto& clip = m_titleInfo->clips[i];
    if (target < clip.start_time || clip.out_time <= clip.in_time)
      continue;
    const uint64_t relative = target - clip.start_time;
    if (relative < clip.out_time - clip.in_time &&
        clip.out_time <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
      return static_cast<int64_t>(clip.in_time + relative);
  }
  return -1;
}

bool CDVDInputStreamBluray::PosTime(int ms)
{
  if (m_navmode && (m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK))
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::PosTime - time search masked by disc UO");
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning, "Blu-ray",
                                          g_localizeStrings.Get(69241));
    return false;
  }

  m_seamlessPlayItem = false;
  if (!m_bd || ms < 0 || bd_seek_time(m_bd, static_cast<uint64_t>(ms) * 90) < 0)
    return false;

  if (const auto session = std::atomic_load(&m_session))
    session->ResetAccessPattern();

  {
    std::lock_guard lock(m_clipTableMutex);
    EMPTY_QUEUE(m_clipQueue);
  }
  while (bd_get_event(m_bd, &m_event))
    ProcessEvent();

  if (m_bMVCPlayback)
  {
    OpenNextStream();
    SeekMVCDemux(ms - m_clipStartTime);
  }
  return true;
}

int CDVDInputStreamBluray::GetChapterCount()
{
  std::lock_guard lock(m_clipTableMutex);
  if(m_titleInfo)
    return static_cast<int>(m_titleInfo->chapter_count);
  else
    return 0;
}

int CDVDInputStreamBluray::GetChapter()
{
  if (!m_bd || GetChapterCount() == 0)
    return 0;
  return static_cast<int>(bd_get_current_chapter(m_bd) + 1);
}

bool CDVDInputStreamBluray::SeekChapter(int ch)
{
  m_seamlessPlayItem = false;
  if (!m_bd || ch <= 0 || ch > GetChapterCount() ||
      (m_navmode && (m_uoMask.load() & BLURAY_UO_CHAPTER_SEARCH)) ||
      bd_seek_chapter(m_bd, ch - 1) < 0)
    return false;

  if (const auto session = std::atomic_load(&m_session))
    session->ResetAccessPattern();

  {
    std::lock_guard lock(m_clipTableMutex);
    EMPTY_QUEUE(m_clipQueue);
  }
  while (bd_get_event(m_bd, &m_event))
    ProcessEvent();

  if (m_bMVCPlayback)
  {
    OpenNextStream();
    SeekMVCDemux(GetChapterPos(ch) * 1000 - m_clipStartTime);
  }
  return true;
}

bool CDVDInputStreamBluray::SeekChapterWithResult(
    int ch, CDVDInputStream::IChapter::SeekResult& result)
{
  result = {};
  const bool navigation = m_navmode;
  if (!navigation && !UsePlayerDisplayClock())
    return CDVDInputStream::IChapter::SeekChapterWithResult(ch, result);

  result.domain = CDVDInputStream::IChapter::SeekResult::Domain::UNAVAILABLE;
  const auto session = std::atomic_load(&m_session);
  auto* const native = m_bd;
  if (!session || !native || m_aborted)
    return false;

  int64_t timestamp;
  int64_t titleTimestamp;
  uint64_t generation;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (!m_titleInfo || !m_titleInfo->chapters || !m_titleInfo->clips || ch <= 0 ||
        static_cast<uint32_t>(ch) > m_titleInfo->chapter_count)
      return false;
    const auto& chapter = m_titleInfo->chapters[ch - 1];
    if (chapter.clip_ref >= m_titleInfo->clip_count)
      return false;
    const auto& clip = m_titleInfo->clips[chapter.clip_ref];
    if (chapter.start < clip.start_time || clip.out_time < clip.in_time)
      return false;
    const uint64_t relative = chapter.start - clip.start_time;
    const auto maximum = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (chapter.start > maximum || relative > clip.out_time - clip.in_time ||
        clip.in_time > maximum ||
        relative > maximum - clip.in_time)
      return false;
    // The library may land at an earlier access unit. Keep the authored mark,
    // using its own clip's origin rather than current read position or UI time.
    timestamp = static_cast<int64_t>(clip.in_time + relative);
    titleTimestamp = static_cast<int64_t>(chapter.start);
    generation = m_titleGeneration;
  }

  if (!SeekChapter(ch))
    return false;

  // Event draining can replace title/angle metadata or retire this source.
  // Navigation was accepted, so preserve the caller's flush, but never attach
  // the old target to the replacement (or borrow its chapter-position fallback).
  std::lock_guard lock(m_clipTableMutex);
  if (!m_aborted && m_bd == native && m_navmode == navigation && m_titleGeneration == generation &&
      std::atomic_load(&m_session) == session)
  {
    result.domain = CDVDInputStream::IChapter::SeekResult::Domain::SOURCE_90KHZ;
    result.timestamp = timestamp;
    result.titleTimestamp = titleTimestamp;
  }
  return true;
}

int64_t CDVDInputStreamBluray::GetChapterPos(int ch)
{
  if (ch == -1 || ch > GetChapterCount())
    ch = GetChapter();
  std::lock_guard lock(m_clipTableMutex);
  if (!m_titleInfo || !m_titleInfo->chapters || ch <= 0 ||
      static_cast<uint32_t>(ch) > m_titleInfo->chapter_count)
    return 0;
  return m_titleInfo->chapters[ch - 1].start / 90000;
}

int64_t CDVDInputStreamBluray::Seek(int64_t offset, int whence)
{
#if LIBBLURAY_BYTESEEK
  if(whence == SEEK_POSSIBLE)
    return 1;
  else if(whence == SEEK_CUR)
  {
    if(offset == 0)
      return bd_tell(m_bd);
    else
      offset += bd_tell(m_bd);
  }
  else if(whence == SEEK_END)
    offset += bd_get_title_size(m_bd);
  else if(whence != SEEK_SET)
    return -1;

  int64_t pos = bd_seek(m_bd, offset);
  if(pos < 0)
  {
    CLog::Log(LOGERROR, "CDVDInputStreamBluray::Seek - seek to {}, failed with {}", offset, pos);
    return -1;
  }

  if(pos != offset)
    CLog::Log(LOGWARNING, "CDVDInputStreamBluray::Seek - seek to {}, ended at {}", offset, pos);

  return offset;
#else
  if(whence == SEEK_POSSIBLE)
    return 0;
  return -1;
#endif
}

int64_t CDVDInputStreamBluray::GetLength()
{
  return static_cast<int64_t>(bd_get_title_size(m_bd));
}

static bool find_stream(int pid, BLURAY_STREAM_INFO *info, int count, std::string &language)
{
  int i=0;
  for(;i<count;i++,info++)
  {
    if(info->pid == static_cast<uint16_t>(pid))
      break;
  }
  if(i==count)
    return false;
  language = reinterpret_cast<char*>(info->lang);
  return true;
}

void CDVDInputStreamBluray::GetStreamInfo(int pid, std::string& language) const
{
  std::lock_guard lock(m_clipTableMutex);
  if(!m_titleInfo || !m_clip)
    return;

  if (pid == HDMV_PID_VIDEO || pid == HDMV_PID_VIDEO_EL)
    find_stream(pid, m_clip->video_streams, m_clip->video_stream_count, language);
  else if (HDMV_PID_AUDIO_FIRST <= pid && pid <= HDMV_PID_AUDIO_LAST)
    find_stream(pid, m_clip->audio_streams, m_clip->audio_stream_count, language);
  else if (HDMV_PID_PG_FIRST <= pid && pid <= HDMV_PID_PG_LAST)
    find_stream(pid, m_clip->pg_streams, m_clip->pg_stream_count, language);
  else if (HDMV_PID_PG_HDR_FIRST <= pid && pid <= HDMV_PID_PG_HDR_LAST)
    find_stream(pid, m_clip->pg_streams, m_clip->pg_stream_count, language);
  else if (HDMV_PID_IG_FIRST <= pid && pid <= HDMV_PID_IG_LAST)
    find_stream(pid, m_clip->ig_streams, m_clip->ig_stream_count, language);
  else
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::GetStreamInfo - unhandled pid {}", pid);
}

bool CDVDInputStreamBluray::ConsumeTerminalMenuStill()
{
  if (!std::exchange(m_stillDrainPending, false) || m_hold != HOLD_STILL ||
      !m_currentTitleIsBdj || !IsInMenu() || m_bMVCPlayback)
    return false;

  // Never end the decoder input between playitems that may continue
  // seamlessly. An infinite wait on the final item ends this playlist.
  std::lock_guard lock(m_clipTableMutex);
  return m_titleInfo && m_titleInfo->clip_count && m_clip &&
         m_clip == &m_titleInfo->clips[m_titleInfo->clip_count - 1] &&
         m_clip->still_mode == BLURAY_STILL_INFINITE;
}

CDVDInputStream::ENextStream CDVDInputStreamBluray::NextStream()
{
  if(!m_navmode || m_hold == HOLD_EXIT || m_hold == HOLD_ERROR)
    return NEXTSTREAM_NONE;

  /* process any current event */
  ProcessEvent();

  /* process all queued up events */
  while(bd_get_event(m_bd, &m_event))
    ProcessEvent();

  if (m_hold == HOLD_STILL)
  {
    DeliverParkedOverlayIfDue();
    return NEXTSTREAM_RETRY;
  }

  m_crossPlaylistPending = false;
  RestoreTitleOnlyStash();
  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_prevClip && m_clip && m_playlist != m_prevPlaylist && !m_bMVCPlayback && !m_prevWasMVC)
    {
      m_videoCompatBoundary = AreClipVideoStreamsCompatible(m_prevClip, m_clip);
      CLog::Log(
          LOGDEBUG,
          "CDVDInputStreamBluray::NextStream - boundary playlist {} to {} video-compatible: {}",
          m_prevPlaylist, m_playlist, m_videoCompatBoundary);
    }
  }
  FreePrevTitleInfo();

  m_hold = HOLD_DATA;
  m_discontinuityFlush = true;
  return NEXTSTREAM_OPEN;
}

bool CDVDInputStreamBluray::IsBdjFeaturePopup() const
{
  if (!m_navmode || !m_currentTitleIsBdj || m_isInMainMenu || m_bdjPlaylistStopped ||
      m_atTitleEnd || !IsReadInDataPhase())
    return false;

  // Java rate events can arrive between clearing a page and drawing its
  // replacement. Keep the feature clock through that gap. IsInMenu still
  // requires visible popup artwork before routing any keys.
  std::lock_guard lock(m_overlayLock);
  return m_bdjPopupVisible || std::chrono::steady_clock::now() < m_bdjRedrawUntil;
}

void CDVDInputStreamBluray::ResumePopupPlayback()
{
  if (m_bd && !m_aborted && m_currentTitleIsBdj)
  {
    m_bdStillActive = false;
    bd_set_rate(m_bd, BLURAY_RATE_NORMAL);
  }
}

bool CDVDInputStreamBluray::PollPausedPopup()
{
  // Java answers keys asynchronously. With full decoder queues there
  // may be no further reads to deliver its rate change.
  if (!m_bd || m_aborted || !IsReadInDataPhase() || m_pausedBoundary.event != BD_EVENT_NONE)
    return false;
  BD_EVENT next{};
  if (!bd_get_event(m_bd, &next))
    return IsBdjFeaturePopup();

  switch (next.event)
  {
    case BD_EVENT_ERROR:
    case BD_EVENT_READ_ERROR:
    case BD_EVENT_ENCRYPTED:
    case BD_EVENT_SEEK:
    case BD_EVENT_TITLE:
    case BD_EVENT_ANGLE:
    case BD_EVENT_PLAYLIST:
    case BD_EVENT_PLAYITEM:
    case BD_EVENT_PLAYLIST_STOP:
    case BD_EVENT_END_OF_TITLE:
    case BD_EVENT_DISCONTINUITY:
    case BD_EVENT_STILL_TIME:
      // Let Read apply its normal seek, hold and seamless boundary rules.
      m_pausedBoundary = next;
      return false;
    default:
      m_event = next;
      ProcessEvent();
      return true;
  }
}

void CDVDInputStreamBluray::UserInput(bd_vk_key_e vk)
{
  if(m_bd == nullptr || !m_navmode)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::UserInput - key {} skipped (bd={} navmode={})",
              static_cast<int>(vk), m_bd != nullptr, m_navmode.load());
    return;
  }

  // Enter may replace the whole popup with a submenu. Java can already
  // clear and redraw on another thread before bd_user_input returns.
  using Clock = std::chrono::steady_clock;
  bool selecting = false;
  const bool pauseOwnsQueue = m_bdStillActive && IsBdjFeaturePopup();
  if (m_bdjPopupVisible)
  {
    std::lock_guard lock(m_overlayLock);
    selecting = vk == BD_VK_ENTER && m_bdjPopupVisible && IsBdjFeaturePopup();
    if (selecting)
    {
      m_bdjRedrawUntil = Clock::now() + std::chrono::seconds(2);
      CLog::Log(LOGDEBUG, "Blu-ray: BD-J popup Select on playlist {}, title {}", m_playlist,
                static_cast<uint32_t>(m_titleNumber));
    }
    else if (m_bdjPopupVisible)
      m_bdjRedrawUntil = {};
  }
  int ret = bd_user_input(m_bd, -1, vk);
  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::UserInput - key {} → bd_user_input ret={}",
            static_cast<int>(vk), ret);
  if (ret < 0)
  {
    if (selecting)
    {
      std::lock_guard lock(m_overlayLock);
      // Discard a replacement that raced a rejected key. Leave the
      // original page alone if it was never cleared.
      if (!m_bdjPopupVisible || m_bdjRedrawUntil == Clock::time_point{})
        ResetBdjPopup();
      else
        m_bdjRedrawUntil = {};
    }
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::UserInput - user input failed");
  }
  else if (m_pausedBoundary.event == BD_EVENT_NONE && !pauseOwnsQueue)
  {
    // PollPausedPopup owns the queue even if the key just dismissed
    // the popup. Any pending boundary must still go through Read.
    while (bd_get_event(m_bd, &m_event))
      ProcessEvent();
  }
}

bool CDVDInputStreamBluray::MouseMove(const CPoint& point) const
{
  if (m_bd == nullptr || !m_navmode)
    return false;

  // Disable mouse selection for BD-J menus, since it's not implemented in libbluray as of version 1.0.2
  if (m_currentTitleIsBdj)
    return false;

  if (bd_mouse_select(m_bd, -1, static_cast<uint16_t>(point.x), static_cast<uint16_t>(point.y)) < 0)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::MouseMove - mouse select failed");
    return false;
  }

  return true;
}

bool CDVDInputStreamBluray::MouseClick(const CPoint& point) const
{
  if (m_bd == nullptr || !m_navmode)
    return false;

  // Disable mouse selection for BD-J menus, since it's not implemented in libbluray as of version 1.0.2
  if (m_currentTitleIsBdj)
    return false;

  if (bd_mouse_select(m_bd, -1, static_cast<uint16_t>(point.x), static_cast<uint16_t>(point.y)) < 0)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::MouseClick - mouse select failed");
    return false;
  }

  if (bd_user_input(m_bd, -1, BD_VK_MOUSE_ACTIVATE) >= 0)
    return true;

  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::MouseClick - mouse click (user input) failed");
  return false;
}

bool CDVDInputStreamBluray::OnColorKey(int key)
{
  if (m_bd == nullptr || !m_navmode)
    return false;

  bd_vk_key_e vk;
  switch (key)
  {
    case 0:
      vk = BD_VK_RED;
      break;
    case 1:
      vk = BD_VK_GREEN;
      break;
    case 2:
      vk = BD_VL_YELLOW;
      break;
    case 3:
      vk = BD_VK_BLUE;
      break;
    default:
      return false;
  }
  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnColorKey - key {}", key);
  return bd_user_input(m_bd, -1, vk) >= 0;
}

void CDVDInputStreamBluray::ResetBdjPopup()
{
  std::lock_guard lock(m_overlayLock);
  m_bdjPopupVisible = false;
  m_bdjPopupUntil = {};
  m_bdjRedrawUntil = {};
  m_planes[BD_OVERLAY_IG].prePopupImages = 0;
}

bool CDVDInputStreamBluray::TogglePopup(bool closing)
{
  // MENU is sent on plane initialization, not on popup visibility changes.
  // Arm before calling Java, which can draw before bd_user_input returns.
  // Bound the wait so an ignored key cannot claim unrelated graphics later.
  const bool opening = !closing && m_currentTitleIsBdj && !m_isInMainMenu && !m_menu;
  {
    std::lock_guard lock(m_overlayLock);
    m_bdjRedrawUntil = {};
    if (opening)
    {
      SPlane& plane = m_planes[BD_OVERLAY_IG];
      plane.prePopupImages = plane.o.size();
      m_bdjPopupUntil = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    }
  }
  const bool accepted = bd_user_input(m_bd, -1, BD_VK_POPUP) >= 0;
  if (opening || closing)
    CLog::Log(LOGDEBUG, "Blu-ray: BD-J popup toggle closing={}, accepted={}", closing, accepted);
  // Dispatch alone doesn't mean Java dismissed the popup. Its clear or
  // close callback releases input, including when Enter dismissed it.
  if (opening && !accepted)
    ResetBdjPopup();
  return accepted;
}

bool CDVDInputStreamBluray::OnMenu(MenuCall call)
{
  if(m_bd == nullptr || !m_navmode)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnMenu - navigation mode not enabled");
    return false;
  }

  auto uoBlocked = [this]() -> bool
  {
    if (!(m_uoMask.load() & BLURAY_UO_MENU_CALL))
      return false;
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnMenu - menu call masked by disc UO");
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning, "Blu-ray",
                                          g_localizeStrings.Get(69240));
    return true;
  };

  const bool bdjMenuAllowed =
      !m_topMenuIsBdj || CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
                             CSettings::SETTING_DISC_ALLOW_BDJ_TOP_MENU);
  const bool closing = m_bdjPopupVisible;
  const auto popupMask = closing ? BLURAY_UO_POPUP_OFF_MASK : BLURAY_UO_POPUP_ON_MASK;
  const bool popupUoMasked = (m_uoMask.load() & popupMask) != 0;
  // Back on a visible popup must never fall through to the top menu.
  if (closing && call == MenuCall::Auto)
    call = MenuCall::Popup;

  auto popupBlockedUo = [this]()
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnMenu - popup masked by disc UO");
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning, "Blu-ray",
                                          g_localizeStrings.Get(69240));
  };

  auto tryTop = [this]() -> bool
  {
    if (bd_user_input(m_bd, -1, BD_VK_ROOT_MENU) >= 0)
      return true;
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnMenu - root key failed, trying bd_menu_call");
    return bd_menu_call(m_bd, -1) > 0;
  };

  auto blockedBdjMenu = [this]()
  {
    CLog::Log(LOGDEBUG,
              "CDVDInputStreamBluray::OnMenu - BD-J disc menu blocked by disc.allowbdjtopmenu");
    CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning, "Blu-ray",
                                          g_localizeStrings.Get(69244));
  };

  switch (call)
  {
    case MenuCall::Popup:
      if (!bdjMenuAllowed)
      {
        blockedBdjMenu();
        return false;
      }
      if (popupUoMasked)
      {
        popupBlockedUo();
        return false;
      }
      return TogglePopup(closing);
    case MenuCall::Top:
      if (uoBlocked())
        return false;
      if (!bdjMenuAllowed)
      {
        blockedBdjMenu();
        return false;
      }
      return tryTop();
    case MenuCall::Auto:
    default:
      if (bdjMenuAllowed && !popupUoMasked && TogglePopup(false))
        return true;
      CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OnMenu - popup unavailable, trying root");
      if (uoBlocked())
        return false;
      if (!bdjMenuAllowed)
      {
        blockedBdjMenu();
        return false;
      }
      return tryTop();
  }
}

void CDVDInputStreamBluray::EndBdjMenuStill()
{
  // A new title or playlist can replace a wait without STILL 0 or STOP.
  if (m_bdjMenuStill.exchange(false))
  {
    m_stillDrainPending = false;
    m_bdStillActive = false;
    int off = 0;
    m_player->OnDiscNavResult(&off, BD_EVENT_STILL);
  }
}

bool CDVDInputStreamBluray::HasBdjStillMenu() const
{
  // A resume prompt can run on a separate title after the top menu's
  // MENU flag has been discarded. Only check for artwork on input. This
  // does not change menu timing, seek policy or decoder drain eligibility.
  if (!m_navmode || !m_currentTitleIsBdj || !m_bdjMenuStill || m_hold != HOLD_STILL ||
      m_bdjPlaylistStopped || !m_hasMenuOverlay)
    return false;

  std::lock_guard lock(m_overlayLock);
  const SPlane& plane = m_planes[BD_OVERLAY_IG];
  return plane.argb && std::any_of(plane.o.begin(), plane.o.end(), [](const SOverlay& image)
  {
    return image->m_isPqMenuGraphics ? image->m_menuVisible : image->HasVisiblePixels();
  });
}

bool CDVDInputStreamBluray::IsInMenu()
{
  if (!m_navmode)
    return false;
  if (m_menu)
    return true;

  // A BD-J top menu or requested popup can reuse the Java plane after
  // PLAYLIST_STOP cleared m_menu, even with time search allowed.
  const bool popup = m_bdjPopupVisible && !m_bdjPlaylistStopped;
  return m_hasMenuOverlay && ((m_currentTitleIsBdj && (m_isInMainMenu || popup)) ||
                              (m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK));
}

namespace
{
constexpr uint64_t MENU_DOMAIN_MAX_PLAYLIST_DURATION = 600ULL * 90000ULL;
}

bool CDVDInputStreamBluray::PlaylistWithinMenuDurationBound() const
{
  std::lock_guard lock(m_clipTableMutex);
  return m_titleInfo && m_titleInfo->duration <= MENU_DOMAIN_MAX_PLAYLIST_DURATION;
}

bool CDVDInputStreamBluray::TitleCarriesAlwaysOnMenuComposition() const
{
  std::lock_guard lock(m_clipTableMutex);
  if (!m_titleInfo)
    return false;
  if (m_titleInfo->duration > MENU_DOMAIN_MAX_PLAYLIST_DURATION && !m_hasMenuOverlay)
    return false;
  for (uint32_t i = 0; i < m_titleInfo->clip_count; ++i)
  {
    if (m_titleInfo->clips[i].ig_stream_count > 0)
      return true;
  }
  return false;
}

bool CDVDInputStreamBluray::IsMenuDomainSegment() const
{
  bool result;
  const char* reason;
  if (!m_navmode)
  {
    result = false;
    reason = "no_navmode";
  }
  else if (m_menu)
  {
    result = true;
    reason = "menu_flag";
  }
  else if (m_hasMenuOverlay && (m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK) != 0)
  {
    result = true;
    reason = "menu_graphics";
  }
  else if (m_popupAvailable)
  {
    result = false;
    reason = "popup_ig_over_content";
  }
  else if (TitleCarriesAlwaysOnMenuComposition())
  {
    result = true;
    reason = "stn_ig";
  }
  else if (const uint32_t titleNumber = m_titleNumber.load();
           (titleNumber == BLURAY_TITLE_TOP_MENU || titleNumber == BLURAY_TITLE_FIRST_PLAY) &&
           PlaylistWithinMenuDurationBound())
  {
    result = true;
    reason = "menu_title";
  }
  else
  {
    result = false;
    reason = "no_match";
  }
  const int now = result ? 1 : 0;
  if (m_lastMenuDomainLogged.exchange(now) != now)
    CLog::Log(LOGDEBUG, "IsMenuDomainSegment -> {} via {}", result, reason);
  return result;
}

bool CDVDInputStreamBluray::ConsumeDiscontinuityFlush()
{
  return m_discontinuityFlush.exchange(false);
}

void CDVDInputStreamBluray::SkipStill()
{
  if(m_bd == nullptr || !m_navmode)
    return;

  if ( m_hold == HOLD_STILL)
  {
    m_hold = HOLD_HELD;
    bd_read_skip_still(m_bd);

    /* process all queued up events */
    while (bd_get_event(m_bd, &m_event))
      ProcessEvent();
  }
}

bool CDVDInputStreamBluray::CanSeek()
{
  if (m_navmode && (m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK))
    return false;
  return !IsInMenu() || !m_isInMainMenu;
}

MenuType CDVDInputStreamBluray::GetSupportedMenuType()
{
  if (m_navmode)
  {
    return MenuType::NATIVE;
  }
  return MenuType::NONE;
}

bool CDVDInputStreamBluray::ProcessItem(int playitem)
{
  ReplaceTitleInfo(bd_get_playlist_info(m_bd, playitem, m_angle));

  if (!m_bMVCDisabled)
  {
    m_bMVCPlayback = false;
    m_nMVCSubPathIndex = 0;
    bool hasTitleInfo;
    uint8_t mvcBaseViewRFlag = 0;
    {
      std::lock_guard lock(m_clipTableMutex);
      hasTitleInfo = m_titleInfo != nullptr;
      if (m_titleInfo)
        mvcBaseViewRFlag = m_titleInfo->mvc_base_view_r_flag;
    }
    if (!hasTitleInfo)
    {
      CLog::Log(LOGWARNING, "CDVDInputStreamBluray::ProcessItem - no title info for playlist {}",
                playitem);
      CloseMVCDemux();
      return false;
    }

    MPLS_PL * mpls = bd_get_title_mpls(m_bd);
    if (mpls)
    {
      for (int i = 0; i < mpls->ext_sub_count; i++)
      {
        if (mpls->ext_sub_path[i].type == 8
          && mpls->ext_sub_path[i].sub_playitem_count == mpls->list_count)
        {
          CLog::Log(LOGDEBUG, "CDVDInputStreamBluray - Enabling BD3D MVC demuxing");
          CLog::Log(LOGDEBUG, "MVC_Base_view_R_flag: {}", mvcBaseViewRFlag);
          m_bMVCPlayback = true;
          m_nMVCSubPathIndex = i;
          m_bFlipEyes = mvcBaseViewRFlag != 0;
          break;
        }
      }
    }
  }
  CloseMVCDemux();
  return true;
}

int CDVDInputStreamBluray::Get3dSubtitlePlane(uint16_t pid) const
{
  if (!m_bMVCDisabled)
  {
    MPLS_PL *mpls = bd_get_title_mpls(m_bd);
    if (mpls)
    {
      for (int i = 0; i < mpls->list_count; i++)
      {
        for (int s = 0; s < mpls->play_item[i].stn.num_pg; s++)
        {
          if (mpls->play_item[i].stn.pg[s].pid == pid && mpls->play_item[i].stn.pg[s].ss_offset_sequence_id != 0xff)
            return mpls->play_item[i].stn.pg[s].ss_offset_sequence_id;
        }
      }
    }
  }

  return 0;
}

bool CDVDInputStreamBluray::OpenNextStream()
{
  int clip = 0;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_clipQueue.empty())
      return false;

    clip = m_clipQueue.front();
    m_clipQueue.pop();
  }

  auto pMVCDemux = dynamic_cast<CDemuxMVC*>(m_pMVCDemux);
  if (!pMVCDemux) {
    // either it's not a CDemuxMVC or it's 2D playback
    CloseMVCDemux();
    return OpenMVCDemux(clip);
  }

  // save start time for the next clip
  int64_t start_time = pMVCDemux->GetStartTime();

  CloseMVCDemux();

  bool res = OpenMVCDemux(clip);
  if (res) {
    auto nextDemux = dynamic_cast<CDemuxMVC*>(m_pMVCDemux);
    if (nextDemux) {
      // set start time for next clip
      auto menu = dynamic_cast<CDVDInputStream::IMenus*>(this);
      nextDemux->SetStartTime(start_time, menu->GetSupportedMenuType());
    }
  }

  return res;
}

bool CDVDInputStreamBluray::OpenMVCDemux(int playItem)
{
  uint64_t titleGeneration;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (!m_titleInfo || playItem < 0 || static_cast<uint32_t>(playItem) >= m_titleInfo->clip_count)
      return false;
    titleGeneration = m_titleGeneration;
  }
  MPLS_PL *pl = bd_get_title_mpls(m_bd);
  if (!pl)
    return false;

  if (m_nMVCSubPathIndex < 0 || m_nMVCSubPathIndex >= pl->ext_sub_count)
  {
    CLog::Log(
        LOGWARNING,
        "CDVDInputStreamBluray::OpenMVCDemux - subpath index {} out of range ({} ext subpaths)",
        m_nMVCSubPathIndex, pl->ext_sub_count);
    return false;
  }

  const int subItems = static_cast<int>(pl->ext_sub_path[m_nMVCSubPathIndex].sub_playitem_count);
  if (playItem < 0 || playItem >= subItems)
  {
    CLog::Log(
        LOGWARNING,
        "CDVDInputStreamBluray::OpenMVCDemux - playitem {} out of range (subpath {} has {} sub "
        "playitems)",
        playItem, m_nMVCSubPathIndex, subItems);
    return false;
  }

  std::string strFileName;
  strFileName.append(m_root);
  strFileName.append("/BDMV/STREAM/");
  strFileName.append(pl->ext_sub_path[m_nMVCSubPathIndex].sub_play_item[playItem].clip->clip_id);
  strFileName.append(".m2ts");

  CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::OpenMVCDemuxer(): Opening MVC extension stream at {}", strFileName);

  CFileItem fileitem(CURL(strFileName), false);
  m_pMVCInput = new CDVDInputStreamFile(fileitem, 0);

  // Try to open the MVC stream
  if (!m_pMVCInput->Open())
  {
    CloseMVCDemux();
    m_bMVCPlayback = false;
    return false;
  }

  if (m_pMVCDemux)
    delete m_pMVCDemux;

  auto pMVCDemux = new CDemuxMVC;
  m_pMVCDemux = pMVCDemux;

  if (!pMVCDemux->Open(m_pMVCInput))
  {
    CloseMVCDemux();
    m_bMVCPlayback = false;
    return false;
  }

  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_titleInfo && titleGeneration == m_titleGeneration &&
        static_cast<uint32_t>(playItem) < m_titleInfo->clip_count)
      m_nMVCClip = m_titleInfo->clips + playItem;
    else
      CLog::Log(LOGWARNING,
                "CDVDInputStreamBluray::OpenMVCDemux - clip table changed during open, "
                "playitem {} not tracked (clips={})",
                playItem, m_titleInfo ? m_titleInfo->clip_count : 0u);
  }
  return true;
}

bool CDVDInputStreamBluray::CloseMVCDemux()
{
  if (m_pMVCDemux)
  {
    delete m_pMVCDemux;
    m_pMVCDemux = nullptr;
  }

  delete m_pMVCInput;
  m_pMVCInput = nullptr;
  {
    std::lock_guard lock(m_clipTableMutex);
    m_nMVCClip = nullptr;
  }
  return true;
}

void CDVDInputStreamBluray::SeekMVCDemux(int64_t time)
{
  if (m_bMVCPlayback && m_pMVCDemux)
    m_pMVCDemux->SeekTime(time, time < GetTime());
}

void CDVDInputStreamBluray::SetupPlayerSettings() const
{
  int region = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_BLURAY_PLAYERREGION);
  if ( region != BLURAY_REGION_A
    && region != BLURAY_REGION_B
    && region != BLURAY_REGION_C)
  {
    CLog::Log(LOGWARNING, "CDVDInputStreamBluray::Open - Blu-ray region must be set in setting, assuming region A");
    region = BLURAY_REGION_A;
  }
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_REGION_CODE, static_cast<uint32_t>(region));
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_PARENTAL, 99);
  // PSR24 is the player's 3D capability; the display's is PSR23 and the
  // output preference PSR21 (set in Open for 3D discs). The base view of a 3D
  // title decodes and presents as 2D, so a 2D display does not make the
  // player 3D-incapable. 0xffffffff is libbluray's "every 3D mode".
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_3D_CAP, 0xffffffff);
#if (BLURAY_VERSION >= BLURAY_VERSION_CODE(1, 0, 2))
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_PLAYER_PROFILE, BLURAY_PLAYER_PROFILE_6_v3_1);
  ApplyUHDCapabilities();
#else
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_PLAYER_PROFILE, BLURAY_PLAYER_PROFILE_5_v2_4);
#endif

  std::string langCode;
  g_LangCodeExpander.ConvertToISO6392T(g_langInfo.GetDVDAudioLanguage(), langCode);
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_SETTING_AUDIO_LANG, langCode.c_str());

  g_LangCodeExpander.ConvertToISO6392T(g_langInfo.GetDVDSubtitleLanguage(), langCode);
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_SETTING_PG_LANG, langCode.c_str());

  g_LangCodeExpander.ConvertToISO6392T(g_langInfo.GetDVDMenuLanguage(), langCode);
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_SETTING_MENU_LANG, langCode.c_str());

  g_LangCodeExpander.ConvertToISO6391(g_langInfo.GetRegionLocale(), langCode);
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_SETTING_COUNTRY_CODE, langCode.c_str());

#ifdef HAVE_LIBBLURAY_BDJ
  std::string cacheDir = CSpecialProtocol::TranslatePath("special://userdata/cache/bluray/cache");
  std::string persistentDir = CSpecialProtocol::TranslatePath("special://userdata/cache/bluray/persistent");
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_PERSISTENT_ROOT, persistentDir.c_str());
  bd_set_player_setting_str(m_bd, BLURAY_PLAYER_CACHE_ROOT, cacheDir.c_str());
#endif
}

void CDVDInputStreamBluray::ApplyUHDCapabilities() const
{
#if (BLURAY_VERSION >= BLURAY_VERSION_CODE(1, 0, 2))
  const bool dvChain = (aml_dv_mode() != DV_MODE_OFF) && aml_display_support_dv();
  uint32_t uhdCap = 0x01;
  uint32_t uhdDisplayCap = aml_display_support_hdr_pq() ? 0x02 : 0;
  if (dvChain)
    uhdCap |= 0x02;
  if (aml_display_support_hdr_hlg())
    uhdCap |= 0x04;
  if (aml_display_support_hdr10plus())
    uhdCap |= 0x20;
  // PSR26 bit 0 is the display's UHD resolution, beside bit 1's HDR10.
  // Universal's BD-J framework (M3GAN 2.0) tests both and plays its "UHD not
  // available" playlist without them; Superman shows its 4K warning.
  const CDisplaySettings& displaySettings = CDisplaySettings::GetInstance();
  for (size_t i = RES_DESKTOP; i < displaySettings.ResolutionInfoSize(); ++i)
  {
    if (displaySettings.GetResolutionInfo(i).iScreenHeight >= 2160)
    {
      uhdDisplayCap |= 0x01;
      break;
    }
  }
  if (aml_display_support_dv())
    uhdDisplayCap |= 0x04;
  if (aml_display_support_hdr_hlg())
    uhdDisplayCap |= 0x08;
  if (aml_display_support_hdr10plus())
    uhdDisplayCap |= 0x10;
  uint32_t hdrPreference;
  if (dvChain)
    hdrPreference = 0x02;
  else if (aml_display_support_hdr10plus())
    hdrPreference = 0x20;
  else
    hdrPreference = 0x01;
  CLog::Log(LOGINFO,
            "CDVDInputStreamBluray: UHD capability PSRs: UHD_CAP 0x{:02x} UHD_DISPLAY_CAP 0x{:02x} "
            "HDR_PREFERENCE 0x{:02x}",
            uhdCap, uhdDisplayCap, hdrPreference);
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_UHD_CAP, uhdCap);
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_UHD_DISPLAY_CAP, uhdDisplayCap);
  bd_set_player_setting(m_bd, BLURAY_PLAYER_SETTING_HDR_PREFERENCE, hdrPreference);
#endif
}

bool CDVDInputStreamBluray::OpenStream(CFileItem &item)
{
  const auto session = std::atomic_load(&m_session);
  const auto settings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  CBlurayIsoCache::Config config;
  config.enabled = settings->m_blurayIsoCacheEnabled;
  config.pageSize = settings->m_blurayIsoCachePageSize;
  config.maxBytes = settings->m_blurayIsoCacheMaxBytes;
  config.forwardPrefetchPages = settings->m_blurayIsoCacheForwardPrefetchPages;
  if (!session || !session->OpenStream(item, config))
  {
    CLog::Log(LOGERROR, "Error opening image file {}", CURL::GetRedacted(item.GetPath()));
    return false;
  }

  return true;
}

bool CDVDInputStreamBluray::GetState(std::string& xmlstate)
{
  std::lock_guard lock(m_clipTableMutex);
  if (!m_bd || !m_titleInfo)
  {
    return false;
  }

  BlurayState blurayState;
  blurayState.playlistId = m_titleInfo->playlist;

  if (!m_blurayStateSerializer.BlurayStateToXML(xmlstate, blurayState))
  {
    CLog::LogF(LOGWARNING, "Failed to serialize Bluray state");
    return false;
  }

  return true;
}

bool CDVDInputStreamBluray::SetState(const std::string& xmlstate)
{
  if (!m_bd)
    return false;

  BlurayState blurayState;
  if (!m_blurayStateSerializer.XMLToBlurayState(blurayState, xmlstate))
  {
    CLog::LogF(LOGWARNING, "Failed to deserialize Bluray state");
    return false;
  }

  ReplaceTitleInfo(bd_get_playlist_info(m_bd, blurayState.playlistId, 0));
  uint32_t playlist = 0;
  uint32_t idx = 0;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (!m_titleInfo)
      return false;

    playlist = m_titleInfo->playlist;
    idx = m_titleInfo->idx;
  }

  if (!bd_select_playlist(m_bd, playlist))
  {
    CLog::Log(LOGERROR, "failed to select playlist {}", idx);
    return false;
  }

  return true;
}

static int find_stream_number(int pid, BLURAY_STREAM_INFO* info, int count)
{
  for (int i = 0; i < count; i++, info++)
  {
    if (info->pid == static_cast<uint16_t>(pid))
      return i + 1;
  }
  return -1;
}

bool CDVDInputStreamBluray::SetActiveAudioStream(int pid)
{
  if (!m_bd || !m_navmode)
    return false;
  int streamNumber = -1;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_clip)
      streamNumber = find_stream_number(pid, m_clip->audio_streams, m_clip->audio_stream_count);
  }
  if (streamNumber < 0)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::SetActiveAudioStream - pid {} not found", pid);
    return false;
  }

  // Keep libbluray's on-disc menu system (HDMV/BD-J) in sync with the audio
  // stream selected through Kodi's UI/hotkeys, as documented for
  // bd_select_stream(). Without this, the elementary stream libbluray
  // multiplexes into the output - in particular for sub-path audio - is not
  // updated, and the previously selected track keeps playing.
  bd_select_stream(m_bd, BLURAY_AUDIO_STREAM, static_cast<uint32_t>(streamNumber), 1);
  return true;
}

bool CDVDInputStreamBluray::SetActiveSubtitleStream(int pid)
{
  if (!m_bd || !m_navmode)
    return false;
  int streamNumber = -1;
  {
    std::lock_guard lock(m_clipTableMutex);
    if (m_clip)
      streamNumber = find_stream_number(pid, m_clip->pg_streams, m_clip->pg_stream_count);
  }
  if (streamNumber < 0)
  {
    CLog::Log(LOGDEBUG, "CDVDInputStreamBluray::SetActiveSubtitleStream - pid {} not found", pid);
    return false;
  }

  // See SetActiveAudioStream() - the same applies to PG/TextST subtitle
  // streams, which for many discs are carried in a sub-path and therefore
  // only get spliced into the output once libbluray is told to select them.
  bd_select_stream(m_bd, BLURAY_PG_TEXTST_STREAM, static_cast<uint32_t>(streamNumber), 1);
  return true;
}
