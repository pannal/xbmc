/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <cstdint>
#include <optional>

#include "SeekHandler.h"
#include "application/IApplicationComponent.h"
#include "cores/IPlayer.h"
#include "cores/MenuType.h"
#include "playlists/PlayListTypes.h"
#include "threads/CriticalSection.h"
#include "threads/SystemClock.h"

#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class CAction;
class CEvent;
class CPlayerCoreFactory;
class CPlayerOptions;
class CStreamDetails;

struct AudioStreamInfo;
struct VideoStreamInfo;
struct SubtitleStreamInfo;
struct TextCacheStruct_t;

class CApplicationPlayer : public IApplicationComponent
{
public:
  CApplicationPlayer() = default;

  // player management
  // An off-main synchronous Stop reply follows retirement of the original player.
  bool ClosePlayer(bool shutdown = false, std::shared_ptr<CEvent> completion = {});
  void OnPlaybackStopped();
  void ResetPlayer(std::shared_ptr<CEvent> completion = {});
  // Main releases retired Stop replies after cleanup or its replacement intent.
  void CompleteCloseCompletions();
  // Main-owned terminal cleanup follows the retained player's final retirement.
  bool PreparePlaybackCleanup();
  bool PlaybackCleanupCompleted() const;
  bool PlaybackCleanupPending() const { return m_cleanupPending; }
  // Main registers an open before resolution or dialogs, which can process the
  // end or stop notification of the current player.
  uint64_t BeginOpen();
  void EndOpen(uint64_t intent);
  bool IsOpening() const { return !m_openIntents.empty(); }
  // A stop cancels the opens that began before the stop and did not reach the
  // player yet.
  void CancelOpens() { m_opensCancelledAt = ++m_intentSequence; }
  // A stop, or a newer open that reached OpenFile, supersedes every older open
  // still in progress, whatever started the older open. A newer open that fails
  // before OpenFile does not. One request owns one intent.
  bool OpenSuperseded(uint64_t intent) const
  {
    return intent < m_opensCancelledAt || intent < m_lastAcceptedIntent;
  }
  // Intents are registered in increasing order. An older resolver still on
  // the stack cannot hold up cleanup of a playback that superseded it.
  bool HasCurrentOpen() const { return IsOpening() && m_openIntents.back() >= m_lastAcceptedIntent; }
  // The player plays the video item of the last open. The player can report the
  // video stream later.
  bool IsPlayingOpenedVideo() const;
  // Main thread only. HasVideo can precede the first fullscreen resolution selection.
  bool IsStartingFullscreenVideo(bool fullscreen) const
  {
    return m_waitingForFullscreen || (fullscreen && m_waitingForRenderer);
  }
  void FullscreenRequestHandled() { m_waitingForFullscreen = false; }
  // Every open that reaches OpenFile advances the generation
  uint64_t GetOpenGeneration() const { return m_openGeneration; }
  // The newest intent before the end or stop notification of the player: a
  // newer open, also during its resolution, or an explicit stop. The
  // notification can still report the end. An intent without an outstanding
  // notification clears the state.
  bool OpenRequested() const;
  bool StopRequested() const;
  std::string GetCurrentPlayer() const;
  float GetPlaySpeed() const;
  float GetPlayTempo() const;
  bool HasPlayer() const;
  bool OpenFile(const CFileItem& item, const CPlayerOptions& options,
                const CPlayerCoreFactory &factory,
                const std::string &playerName, IPlayerCallback& callback,
                uint64_t intent);
  void OpenNext(const CPlayerCoreFactory &factory);
  // Main-thread observations of the accepted deferred replacement.
  bool HasPendingOpen() const;
  bool HasPendingVideoOpen() const;
  void SetPlaySpeed(float speed);
  void SetTempo(float tempo);
  void FrameAdvance(int frames);

  void FrameMove();
  void Render(bool clear, uint32_t alpha = 255, bool gui = true);
  bool FlushRenderer();
  struct SkinReloadState
  {
    SkinReloadState() = default;
    SkinReloadState(const SkinReloadState&) = delete;
    SkinReloadState& operator=(const SkinReloadState&) = delete;
    std::weak_ptr<IPlayer> player;
    uint64_t generation{0};
    bool resumePlayback{false};
    bool begun{false};
    bool completed{false};
    std::function<void()> restorePresentation;
  };
  bool BeginSkinReload(SkinReloadState& state);
  bool IsSkinReloadCurrent(const SkinReloadState& state) const;
  void FinishSkinReload(SkinReloadState& state, bool skinLoaded);
  void SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch);
  float GetRenderAspectRatio() const;
  void TriggerUpdateResolution();
  void TriggerUpdateResolutionHdr(StreamHdrType hdrType);
  bool IsRenderingVideo() const;
  bool IsVideoPresentationIndependent() const;
  bool IsRenderingGuiLayer() const;
  bool IsRenderingVideoLayer() const;
  bool Supports(EINTERLACEMETHOD method) const;
  EINTERLACEMETHOD GetDeinterlacingMethodDefault() const;
  bool Supports(ESCALINGMETHOD method) const;
  bool Supports(ERENDERFEATURE feature) const;
  unsigned int RenderCaptureAlloc();
  void RenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags = 0);
  void RenderCaptureRelease(unsigned int captureId);
  bool RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size);
  bool IsExternalPlaying() const;
  bool IsRemotePlaying() const;

  /*!
   * \brief Get the name of the player in use
   * \return the player name if a player is active, otherwise it returns an empty string
   */
  std::string GetName() const;

  // proxy calls
  void AddSubtitle(const std::string& strSubPath, const SubtitleDownload& download = {});
  bool CanPause() const;
  bool CanSeek() const;
  int GetAudioDelay() const;
  void GetAudioCapabilities(std::vector<int>& audioCaps) const;
  int GetAudioStream();
  int GetAudioStreamCount() const;
  void GetAudioStreamInfo(int index, AudioStreamInfo& info) const;
  int GetCacheLevel() const;
  float GetCachePercentage() const;
  int GetChapterCount() const;
  int GetChapter() const;
  void GetChapterName(std::string& strChapterName, int chapterIdx = -1) const;
  int64_t GetChapterPos(int chapterIdx = -1) const;
  float GetPercentage() const;
  std::string GetPlayerState();
  PLAYLIST::Id GetPreferredPlaylist() const;
  int GetSubtitleDelay() const;
  int GetSubtitle();
  void GetSubtitleCapabilities(std::vector<int>& subCaps) const;
  int GetSubtitleCount() const;
  void GetSubtitleStreamInfo(int index, SubtitleStreamInfo& info) const;
  bool GetSubtitleVisible() const;
  bool HasTeletextCache() const;
  std::shared_ptr<TextCacheStruct_t> GetTeletextCache();
  int64_t GetTime() const;
  int64_t GetMinTime() const;
  int64_t GetMaxTime() const;
  time_t GetStartTime() const;
  int64_t GetTotalTime() const;
  int GetVideoStream();
  int GetVideoStreamCount() const;
  void GetVideoStreamInfo(int streamId, VideoStreamInfo& info) const;
  int GetPrograms(std::vector<ProgramInfo>& programs);
  void SetProgram(int progId);
  int GetProgramsCount() const;
  bool HasAudio() const;

  /*!
   * \brief Get the supported menu type
   * \return The supported menu type
  */
  MenuType GetSupportedMenuType() const;

  bool HasVideo() const;
  bool HasGame() const;
  bool HasRDS() const;
  bool IsCaching() const;
  bool IsInMenu() const;
  bool IsPaused() const;
  bool IsPausedPlayback() const;
  bool IsPassthrough() const;
  bool IsPlaying() const;
  bool IsPlayingAudio() const;
  bool IsPlayingVideo() const;
  bool IsPlayingLocalVideo() const;
  bool IsPlayingGame() const;
  bool IsPlayingRDS() const;
  void LoadPage(int p, int sp, unsigned char* buffer);
  bool OnAction(const CAction &action);
  void OnNothingToQueueNotify();
  void Pause();
  bool QueueNextFile(const CFileItem &file);
  void Seek(bool bPlus = true, bool bLargeStep = false, bool bChapterOverride = false);
  int SeekChapter(int iChapter);
  void SeekPercentage(float fPercent = 0);
  bool SeekScene(bool bPlus = true);
  void SeekTime(int64_t iTime = 0);
  void SeekTimeRelative(int64_t iTime = 0);
  void SeekTimeRelative(int64_t iTime,
                        std::optional<int64_t> origin,
                        std::optional<uint64_t> expectedIntent);
  void SetAudioStream(int iStream);
  void SetAVDelay(float fValue = 0.0f);
  void SetDynamicRangeCompression(long drc);
  void SetMute(bool bOnOff);
  bool SetPlayerState(const std::string& state);
  void SetSubtitle(int iStream);
  void SetSubTitleDelay(float fValue = 0.0f);
  void SetSubtitleVisible(bool bVisible);

  /*!
   * \brief Set the subtitle vertical position,
   * it depends on current screen resolution
   * \param value The subtitle position in pixels
   * \param save If true, the value will be saved to resolution info
   */
  void SetSubtitleVerticalPosition(const int value, bool save);

  void SetTime(int64_t time);
  void SetTotalTime(int64_t time);
  void SetVideoStream(int iStream);
  void SetVolume(float volume);
  void SetSpeed(float speed);
  bool SupportsTempo() const;

  CVideoSettings GetVideoSettings() const;
  void SetVideoSettings(CVideoSettings& settings);

  CSeekHandler& GetSeekHandler();
  const CSeekHandler& GetSeekHandler() const;

  void SetUpdateStreamDetails();

  /*!
   * \copydoc IPlayer::HasGameAgent
   */
  bool HasGameAgent() const;

private:
  std::shared_ptr<const IPlayer> GetInternal() const;
  std::shared_ptr<IPlayer> GetInternal();
  std::shared_ptr<IPlayer> GetControllable();
  // Sets the start of a newer item that waits for the close; false without one
  bool SeekWaitingItem(int64_t time, bool relative);
  void CreatePlayer(const CPlayerCoreFactory &factory, const std::string &player, IPlayerCallback& callback);
  void ContinueClose();

  std::shared_ptr<IPlayer> m_pPlayer;
  std::shared_ptr<IPlayer> m_closingPlayer;
  // The controls that took the player (GetControllable) and still run, per thread,
  // under m_playerLock
  std::map<std::thread::id, int> m_controls;
  std::vector<std::shared_ptr<CEvent>> m_closeCompletionEvents;
  std::vector<std::shared_ptr<CEvent>> m_retiredCloseCompletionEvents;
  bool m_closeAcknowledged{false};
  bool m_waitForPlaybackStop{false};
  bool m_shutdown{false};
  enum class Supersession
  {
    NONE,
    OPEN,
    STOP,
  };
  void Supersede(Supersession supersession);
  Supersession m_supersededBy{Supersession::NONE};
  uint64_t m_supersededAt{0};
  uint64_t m_intentSequence{0};
  uint64_t m_opensCancelledAt{0};
  uint64_t m_lastAcceptedIntent{0};
  std::vector<uint64_t> m_openIntents;
  bool m_openedVideo{false};
  bool m_waitingForFullscreen{false};
  bool m_waitingForRenderer{false};
  uint64_t m_openGeneration{0};
  std::optional<uint64_t> m_cleanupGeneration;
  bool m_cleanupPending{false};
  mutable CCriticalSection m_playerLock;
  CSeekHandler m_seekHandler;

  // cache player state
  XbmcThreads::EndTime<> m_audioStreamUpdate;
  int m_iAudioStream;
  XbmcThreads::EndTime<> m_videoStreamUpdate;
  int m_iVideoStream;
  XbmcThreads::EndTime<> m_subtitleStreamUpdate;
  int m_iSubtitleStream;

  struct SNextItem
  {
    std::shared_ptr<CFileItem> pItem;
    CPlayerOptions options = {};
    std::string playerName;
    IPlayerCallback *callback = nullptr;
    uint64_t intent = 0;
  } m_nextItem;
};
