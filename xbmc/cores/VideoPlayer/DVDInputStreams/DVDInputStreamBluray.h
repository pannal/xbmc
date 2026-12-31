/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "BlurayStateSerializer.h"
#include "DVDInputStream.h"

#include <atomic>
#include <chrono>
#include <list>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

class CDVDOverlay;

extern "C"
{
#include <libbluray/bluray.h>
#include <libbluray/bluray-version.h>
#include <libbluray/keys.h>
#include <libbluray/overlay.h>
#include <libbluray/player_settings.h>
#include "DVDInputStreamFile.h"
}

#define MAX_PLAYLIST_ID 99999
#define MAX_CLIP_ID 99999
#define BD_EVENT_MENU_OVERLAY -1
#define BD_EVENT_MENU_ERROR   -2
#define BD_EVENT_ENC_ERROR    -3
// The retained composition again, at the time of the newest one queued.
#define BD_EVENT_MENU_OVERLAY_REPOST -4

#define HDMV_PID_VIDEO            0x1011
#define HDMV_PID_VIDEO_EL         0x1015
#define HDMV_PID_SECONDARY_VIDEO_FIRST 0x1b00
#define HDMV_PID_SECONDARY_VIDEO_LAST  0x1b1f
#define HDMV_PID_SECONDARY_AUDIO_FIRST 0x1a00
#define HDMV_PID_SECONDARY_AUDIO_LAST  0x1a1f
#define HDMV_PID_AUDIO_FIRST      0x1100
#define HDMV_PID_AUDIO_LAST       0x111f
#define HDMV_PID_PG_FIRST         0x1200
#define HDMV_PID_PG_LAST          0x121f
#define HDMV_PID_PG_HDR_FIRST     0x12a0
#define HDMV_PID_PG_HDR_LAST      0x12bf
#define HDMV_PID_IG_FIRST         0x1400
#define HDMV_PID_IG_LAST          0x141f

class CDVDOverlayImage;
class IVideoPlayer;
class CDVDDemux;
class CBlurayDiscSession;

class CDVDInputStreamBluray
  : public CDVDInputStream
  , public CDVDInputStream::IDisplayTime
  , public CDVDInputStream::IChapter
  , public CDVDInputStream::IPosTime
  , public CDVDInputStream::IMenus
  , public CDVDInputStream::IExtentionStream
{
public:
  CDVDInputStreamBluray() = delete;
  CDVDInputStreamBluray(IVideoPlayer* player, const CFileItem& fileitem);
  ~CDVDInputStreamBluray() override;
  bool Open() override;
  void Close() override;
  int Read(uint8_t* buf, int buf_size) override;
  int ReadBlocks(uint8_t* buf, int lba, int num_blocks);
  int64_t Seek(int64_t offset, int whence) override;
  void Abort() override;
  bool IsEOF() override;
  int64_t GetLength() override;
  int GetBlockSize() override { return 6144; }
  ENextStream NextStream() override;


  /* IMenus */
  void ActivateButton() override { UserInput(BD_VK_ENTER); }
  void SelectButton(int iButton) override
  {
    if(iButton < 10)
      UserInput((bd_vk_key_e)(BD_VK_0 + iButton));
  }
  int  GetCurrentButton() override { return 0; }
  int  GetTotalButtons() override { return 0; }
  void OnUp() override  { UserInput(BD_VK_UP); }
  void OnDown() override  { UserInput(BD_VK_DOWN); }
  void OnLeft() override { UserInput(BD_VK_LEFT); }
  void OnRight() override { UserInput(BD_VK_RIGHT); }

  /*! \brief Open the Menu
  * \return true if the menu is successfully opened, false otherwise
  */
  bool OnMenu(MenuCall call) override;
  bool OnColorKey(int key) override;
  void OnBack() override
  {
    if(IsInMenu())
      OnMenu(MenuCall::Auto);
  }
  void OnNext() override {}
  void OnPrevious() override {}

  /*!
   * \brief Get the supported menu type
   * \return The supported menu type
  */
  MenuType GetSupportedMenuType() override;

  bool IsInMenu() override;
  bool HasBdjStillMenu() const;
  bool IsBdjFeaturePopup() const;
  bool PollPausedPopup();
  void ResumePopupPlayback();
  bool ConsumeTerminalMenuStill();
  bool IsMenuDomainSegment() const;
  bool IsReadInDataPhase() const
  {
    const EHoldState hold = m_hold.load();
    return hold == HOLD_NONE || hold == HOLD_DATA;
  }
  bool OnMouseMove(const CPoint &point) override  { return MouseMove(point); }
  bool OnMouseClick(const CPoint &point) override { return MouseClick(point); }
  void SkipStill() override;
  bool ConsumeDiscontinuityFlush() override;
  bool IsTimeSearchAllowed() const override
  {
    return !(m_navmode && (m_uoMask.load() & BLURAY_UO_TIME_SEARCH_MASK));
  }
  bool GetSeamTimeOffsets(int& generation,
                          double& current,
                          double& previous,
                          bool& lowClipClock) override
  {
    std::scoped_lock lock(m_clipTableMutex, m_seamOffsetMutex);
    // Only the lower half of the 33-bit clock rules out a natural rollover
    // even for packets immediately outside the authored play interval.
    lowClipClock = !m_bMVCPlayback && m_titleInfo && m_clip && m_clip->in_time < m_clip->out_time &&
                   m_clip->out_time < (uint64_t{1} << 32);
    generation = m_seamGeneration;
    current = m_seamTimeOffset;
    previous = m_seamTimeOffsetPrev;
    // Seams exist only in navigation mode; playlist playback keeps the
    // demuxer's timestamps untouched.
    return m_navmode;
  }
  bool GetState(std::string& xmlstate) override;
  bool SetState(const std::string& xmlstate) override;
  bool CanSeek() override;


  void UserInput(bd_vk_key_e vk);
  bool MouseMove(const CPoint& point) const;
  bool MouseClick(const CPoint& point) const;

  int GetChapter() override;
  int GetChapterCount() override;
  void GetChapterName(std::string& name, int ch = -1) override {}
  int64_t GetChapterPos(int ch) override;
  bool SeekChapter(int ch) override;
  bool SeekChapterWithResult(int ch, CDVDInputStream::IChapter::SeekResult& result) override;

  CDVDInputStream::IDisplayTime* GetIDisplayTime() override { return this; }
  bool UsePlayerDisplayClock() const override;
  int GetTotalTime() override;
  int GetTime() override;

  CDVDInputStream::IPosTime* GetIPosTime() override { return this; }
  bool PosTime(int ms) override;
  int64_t GetSeekTimestamp90kHz(int ms) const override;

  void GetStreamInfo(int pid, std::string& language) const;

  int Get3dSubtitlePlane(uint16_t pid) const;
  bool SetActiveAudioStream(int pid);
  bool SetActiveSubtitleStream(int pid);

  void OverlayCallback(const BD_OVERLAY * const);
#ifdef HAVE_LIBBLURAY_BDJ
  void OverlayCallbackARGB(const struct bd_argb_overlay_s * const);
#endif

  BLURAY_TITLE_INFO* GetTitleFromState(const std::string& xmlstate);
  BLURAY_TITLE_INFO* GetTitleLongest() const;
  BLURAY_TITLE_INFO* GetTitleFile(const std::string& name) const;

  void ProcessEvent();
  void RequestMenuOverlayRepost() { m_repostMenuOverlay = true; }
  bool ConsumeVideoCompatBoundary()
  {
    const bool compat = m_videoCompatBoundary;
    m_videoCompatBoundary = false;
    return compat;
  }
  bool ConsumeNaturalChainBoundary() { return m_naturalChainBoundary.exchange(false); }
  bool HasNaturalChainBoundary() const { return m_naturalChainBoundary; }
  bool IsNaturalChainBoundaryInFlight() const
  {
    return !m_bMVCPlayback && (m_naturalChainBoundary || m_crossPlaylistPending || m_atTitleEnd);
  }
  CDVDDemux* GetExtentionDemux() override { return m_pMVCDemux; };
  bool HasExtention() override { return m_bMVCPlayback; }
  bool AreEyesFlipped() override { return m_bFlipEyes; }
  void DisableExtention() override;
  bool OpenNextStream() override;

protected:
  struct SPlane;

  void OverlayFlush(int64_t pts);
  void DeliverParkedOverlayIfDue();
  void DeliverMenuComposition(std::shared_ptr<CDVDOverlay> composition, int64_t pts);
  void OverlayClose(bool deferrable = false, int closingPlane = -1);
  bool TogglePopup(bool closing);
  void ResetBdjPopup();
  void EndBdjMenuStill();
  static void OverlayClear(SPlane& plane, int x, int y, int w, int h);
  static void OverlayInit (SPlane& plane, int w, int h);
  bool ProcessItem(int playitem);
  void FreePrevTitleInfo();
  void StashBoundaryClip(bool titleOnly = false);
  bool RestoreTitleOnlyStash();
  void RestoreTitleOnlyStashForEvent();
  void UpdateSeamTimeOffset(uint64_t previousOut, uint64_t nextIn);
  void ResetSeamTimeOffset(const char* reason);
  static bool AreClipVideoStreamsCompatible(const BLURAY_CLIP_INFO* a, const BLURAY_CLIP_INFO* b);
  static bool AreClipPgStreamsEqual(const BLURAY_CLIP_INFO* a, const BLURAY_CLIP_INFO* b);

  bool OpenMVCDemux(int playItem);
  bool CloseMVCDemux();
  void SeekMVCDemux(int64_t time);

  IVideoPlayer* m_player = nullptr;
  BLURAY* m_bd = nullptr;
  mutable std::mutex m_clipTableMutex;
  uint64_t m_titleGeneration{0};
  BLURAY_TITLE_INFO* m_titleInfo = nullptr;
  uint32_t m_playlist = MAX_PLAYLIST_ID + 1;
  BLURAY_CLIP_INFO* m_clip = nullptr;
  uint32_t m_angle = 0;
  std::atomic<uint32_t> m_titleNumber{0xfffffffe};
  std::atomic_bool m_atTitleEnd{false};
  bool m_wrapSeekExempt = false;
  std::atomic_bool m_crossPlaylistPending{false};
  bool m_videoCompatBoundary = false;
  std::atomic_bool m_naturalChainBoundary{false};
  bool m_seamlessPlayItem = false;
  BLURAY_TITLE_INFO* m_prevTitleInfo = nullptr;
  const BLURAY_CLIP_INFO* m_prevClip = nullptr;
  uint32_t m_prevPlaylist = MAX_PLAYLIST_ID + 1;
  bool m_prevWasMVC = false;
  bool m_prevFlipEyes = false;
  // The stash was made for a title change alone; the playlist may play on.
  bool m_prevTitleOnly = false;
  // Clip that was playing when a title-only stash was restored in the current
  // reopen; a playlist change in the same queue re-stashes the table with it.
  int m_restoredBoundaryClip = -1;
  std::atomic_bool m_menu{false};
  std::atomic_bool m_isInMainMenu{false};
  std::atomic_bool m_currentTitleIsBdj{false};
  std::atomic_bool m_discontinuityFlush{false};
  std::atomic_bool m_hasOverlay{false};
  std::atomic_bool m_hasMenuOverlay{false};
  std::atomic_bool m_popupAvailable{false};
  std::atomic_bool m_overlayCloseDeferred{false};
  std::atomic_bool m_repostMenuOverlay{false};
  std::atomic_bool m_navmode{false};
  // The current playlist's video is PQ (HDR10 or Dolby Vision); its HDMV
  // menu graphics then follow the same BT.2020 PQ policy as its PGS.
  std::atomic_bool m_pqAuthoredGraphics{false};
  // subtitles.discmenuhdr, read once at Open (DiscMenuHdrMode()).
  int m_discMenuHdrMode = 0;
  std::atomic_bool m_aborted{false};
  std::mutex m_seamOffsetMutex;
  int m_seamGeneration = 0;
  double m_seamTimeOffset = 0.0;
  double m_seamTimeOffsetPrev = 0.0;
  std::atomic<uint32_t> m_uoMask{0};
  bool m_bdStillActive = false;
  // Only the navigation thread tracks a prompt inherited from BD-J First Play.
  enum class ResumeMenu { None, Inherited, Playlist, Seek, Prompt };
  ResumeMenu m_resumeMenu{};
  bool m_stillDrainPending = false;
  // aml_dv_set_disc_hold() taken at Open, released at Close.
  bool m_dvDiscHold = false;
  bool m_topMenuIsBdj = false;
  uint32_t m_menuRestorePlaylist{MAX_PLAYLIST_ID + 1};
  bool TitleCarriesAlwaysOnMenuComposition() const;
  bool PlaylistWithinMenuDurationBound() const;
  mutable std::atomic<int> m_lastMenuDomainLogged{-1};
  std::atomic<int> m_dispTimeBeforeRead{0};
  int                 m_nTitles = -1;
  std::string         m_root;

  // MVC related members
  CDVDDemux*          m_pMVCDemux = nullptr;
  CDVDInputStream    *m_pMVCInput = nullptr;
  std::atomic_bool m_bMVCPlayback{false};
  int                 m_nMVCSubPathIndex = 0;
  BLURAY_CLIP_INFO*   m_nMVCClip = nullptr;
  std::atomic_bool m_bFlipEyes{false};
  bool                m_bMVCDisabled = false;
  uint64_t            m_clipStartTime = 0;
  std::chrono::steady_clock::time_point m_endOfTitleSpinStart{};
  std::queue<int>     m_clipQueue;

  typedef std::shared_ptr<CDVDOverlayImage> SOverlay;
  typedef std::list<SOverlay> SOverlays;

  struct SPlane
  {
    SOverlays o;
    int w = 0;
    int h = 0;
    bool argb = false;
    // Images preceding the first popup draw, including any surviving cutouts.
    size_t prePopupImages = 0;
  };

  mutable CCriticalSection m_overlayLock;
  bool m_bdjMenuOpening{false};
  std::chrono::steady_clock::time_point m_bdjPopupUntil{};
  // One page replacement after Select. A blank plane never owns input.
  std::chrono::steady_clock::time_point m_bdjRedrawUntil{};
  std::atomic_bool m_bdjPopupVisible{false};
  std::atomic_bool m_bdjPlaylistStopped{false};
  std::atomic_bool m_bdjMenuStill{false};
  SPlane m_planes[2];
  std::shared_ptr<CDVDOverlay> m_pendingOverlayGroup;
  int64_t m_pendingOverlayPts = -1; // libbluray pts of m_pendingOverlayGroup
  static constexpr int64_t REPOST_PTS = -2; // OverlayFlush: repost of the retained composition
  std::atomic<std::thread::id> m_readingThread{};
  enum EHoldState
  {
    HOLD_NONE = 0,
    HOLD_HELD,
    HOLD_DATA,
    HOLD_STILL,
    HOLD_ERROR,
    HOLD_EXIT
  };
  std::atomic<EHoldState> m_hold{HOLD_NONE};
  BD_EVENT m_event;
  BD_EVENT m_pausedBoundary{};
  BD_EVENT m_lastReadEvent{};
#ifdef HAVE_LIBBLURAY_BDJ
  struct bd_argb_buffer_s m_argb;
#endif

  private:
    uint64_t m_diagnosticOpen{0};
    bool OpenStream(CFileItem &item);
    void SetupPlayerSettings() const;
    void ApplyUHDCapabilities() const;
    void ReplaceTitleInfo(BLURAY_TITLE_INFO* incoming);
    void UpdateLibblurayDebugMask();
    void UpdateGraphicsRegime();
    bool TagGraphicsAsPq() const;
    int DiscMenuHdrMode() const;
    bool IsClipCodecCompatible(const BLURAY_CLIP_INFO* a, const BLURAY_CLIP_INFO* b) const;
    // Atomically published so Abort can cancel an input still opening/waiting.
    std::shared_ptr<CBlurayDiscSession> m_session;

    /*! Bluray state serializer handler */
    CBlurayStateSerializer m_blurayStateSerializer;

};
