/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "ApplicationPlayer.h"

#include "FileItem.h"
#include "ServiceBroker.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationVolumeHandling.h"
#include "cores/DataCacheCore.h"
#include "cores/IPlayer.h"
#include "cores/VideoPlayer/VideoPlayer.h"
#include "cores/playercorefactory/PlayerCoreFactory.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "threads/Event.h"

#include <algorithm>
#include <cmath>
#include <mutex>

using namespace std::chrono_literals;

std::shared_ptr<const IPlayer> CApplicationPlayer::GetInternal() const
{
  std::unique_lock<CCriticalSection> lock(m_playerLock);
  return m_pPlayer;
}

std::shared_ptr<IPlayer> CApplicationPlayer::GetInternal()
{
  std::unique_lock<CCriticalSection> lock(m_playerLock);
  return m_pPlayer;
}

std::shared_ptr<IPlayer> CApplicationPlayer::GetControllable()
{
  // The user stopped a closing player: a control would resume, pause or seek the
  // stopped item, and a remote renderer would play the item again.
  std::unique_lock<CCriticalSection> lock(m_playerLock);
  if (!m_pPlayer || m_pPlayer == m_closingPlayer)
    return nullptr;
  // A control that took the player before a close (also on another thread:
  // JSON-RPC, Python) can reach the player after the close. The close completes
  // after the control, so the control changes no shared state of a newer
  // playback (the data cache, the pause notification).
  const auto thread = std::this_thread::get_id();
  ++m_controls[thread];
  return std::shared_ptr<IPlayer>(m_pPlayer.get(), [this, player = m_pPlayer, thread](IPlayer*) {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    if (--m_controls[thread] == 0)
      m_controls.erase(thread);
  });
}

bool CApplicationPlayer::ClosePlayer(bool shutdown, std::shared_ptr<CEvent> completion)
{
  m_shutdown = m_shutdown || shutdown;
  Supersede(Supersession::STOP);
  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    m_nextItem.pItem.reset();
  }
  ResetPlayer(std::move(completion));
  return !GetInternal();
}

void CApplicationPlayer::ResetPlayer(std::shared_ptr<CEvent> completion)
{
  m_seekHandler.Reset();
  if (!m_closingPlayer)
  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    m_closingPlayer = m_pPlayer;
    m_closeAcknowledged = false;
  }
  // Attach the reply before close/destruction can reenter with another player.
  if (completion)
  {
    if (m_closingPlayer)
      m_closeCompletionEvents.emplace_back(std::move(completion));
    else
      m_retiredCloseCompletionEvents.emplace_back(std::move(completion));
  }
  ContinueClose();
}

void CApplicationPlayer::ContinueClose()
{
  auto original = m_closingPlayer;
  if (!original)
    return;
  if (!m_closeAcknowledged)
    m_closeAcknowledged = original->CloseFile();
  if (!m_closeAcknowledged || m_waitForPlaybackStop)
    return;

  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    // A control on another thread that took the player before the close still
    // runs: the main thread does not wait, and the next frame completes the
    // close. A control on this thread is below this frame: a modal dialog of the
    // player (the Game OSD of a pause) runs the frames until the close completes.
    const auto thread = std::this_thread::get_id();
    if (std::any_of(m_controls.begin(), m_controls.end(),
                    [thread](const auto& control) { return control.first != thread; }))
      return;
    if (m_pPlayer == original)
      m_pPlayer.reset();
    m_closingPlayer.reset();
  }
  // Move replies before destruction, which can reenter and start another close.
  auto completions = std::move(m_closeCompletionEvents);
  m_closeCompletionEvents.clear();
  // Finish the original outside the application lock before replying. New open
  // intents and repeated Stops cannot redirect this completion to another player.
  original.reset();
  for (auto& completion : completions)
    m_retiredCloseCompletionEvents.emplace_back(std::move(completion));
}

void CApplicationPlayer::CompleteCloseCompletions()
{
  auto completions = std::move(m_retiredCloseCompletionEvents);
  m_retiredCloseCompletionEvents.clear();
  for (const auto& completion : completions)
    completion->Set();
}

bool CApplicationPlayer::PreparePlaybackCleanup()
{
  if (HasPendingOpen())
    return false;
  if (IsPlaying())
    return true; // Existing nonterminal audio/video cleanup policy stays in Application.
  if (m_cleanupGeneration == m_openGeneration && !m_cleanupPending)
    return false;

  const auto generation = m_openGeneration;
  if (!m_cleanupPending)
  {
    m_cleanupGeneration = generation;
    m_cleanupPending = true;
    ResetPlayer();
  }
  // Pending retirement is driven by FrameMove, once per main continuation.

  if (generation != m_openGeneration || HasPendingOpen() || HasPlayer())
    return false;
  // Consume before GUI effects, which may reenter playback or dispatch messages.
  m_cleanupPending = false;
  return true;
}

bool CApplicationPlayer::PlaybackCleanupCompleted() const
{
  return m_cleanupGeneration == m_openGeneration && !m_cleanupPending && !HasPlayer();
}

void CApplicationPlayer::OnPlaybackStopped()
{
  // Main consumed STOPPED/ENDED or explicitly discarded it for a newer open.
  m_waitForPlaybackStop = false;
}

void CApplicationPlayer::CreatePlayer(const CPlayerCoreFactory &factory, const std::string &player, IPlayerCallback& callback)
{
  std::unique_lock<CCriticalSection> lock(m_playerLock);
  if (!m_pPlayer)
  {
    CDataCacheCore::GetInstance().Reset();
    m_pPlayer = factory.CreatePlayer(player, callback);
  }
}

std::string CApplicationPlayer::GetCurrentPlayer() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    return player->m_name;
  }
  return "";
}

bool CApplicationPlayer::OpenFile(const CFileItem& item, const CPlayerOptions& options,
                                  const CPlayerCoreFactory &factory,
                                  const std::string &playerName, IPlayerCallback& callback,
                                  uint64_t intent)
{
  if (m_shutdown)
    return false;
  m_seekHandler.Reset();
  // A queued open keeps the intent of the request; a later open is newer.
  m_lastAcceptedIntent = std::max(m_lastAcceptedIntent, intent);
  // Every new intent, including a failed or deferred open, supersedes terminal
  // cleanup of the previous player. Main still owns its close continuation.
  ++m_openGeneration;
  m_cleanupPending = false;
  Supersede(Supersession::OPEN);
  const std::string newPlayer = playerName.empty() ? factory.GetDefaultPlayer(item) : playerName;
  auto player = GetInternal();
  // Only VideoPlayer opens the next item in the playing player. A remote player
  // (UPnP) opens synchronously and processes messages during the open, so a
  // newer item replaces the player: the close of the old player delivers every
  // notification of the old item before the newer open, and a newer open
  // during the open of a remote player never runs in the same player.
  const bool replace = player &&
      (m_closingPlayer || !player->IsPlaying() || item.IsDiscImage() || item.IsDVDFile() ||
       player->m_name != newPlayer || player->m_type != "video");
  if (replace)
  {
    // One owned latest intent. Closing the original is never cancelled by a
    // replacement; only the item to open after its retirement may change.
    {
      std::unique_lock<CCriticalSection> lock(m_playerLock);
      m_nextItem.pItem = std::make_shared<CFileItem>(item);
      m_nextItem.options = options;
      m_nextItem.playerName = newPlayer;
      m_nextItem.callback = &callback;
      m_nextItem.intent = intent;
    }
    ResetPlayer();
    return true; // Accepted for the normal main-frame continuation.
  }

  if (!player)
  {
    CreatePlayer(factory, newPlayer, callback);
    player = GetInternal();
    if (!player)
      return false;
  }

  bool ret = player->OpenFile(item, options);
  // A backend that processes messages during the open (UPnP) can run a stop,
  // which retired the player, or a newer open, which owns the state.
  if (OpenSuperseded(intent))
    return false;
  m_waitForPlaybackStop = ret;
  m_openedVideo = ret && item.IsVideo();
  m_waitingForRenderer = m_openedVideo && player->m_type == "video";
  m_waitingForFullscreen = m_waitingForRenderer && options.fullscreen;
  // Only a request newer than the request of this playback supersedes the
  // notification of the playback, also a request that is still in progress.
  m_supersededBy = Supersession::NONE;
  m_supersededAt = intent;

  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    m_nextItem.pItem.reset();
  }

  // reset caching timers
  m_audioStreamUpdate.SetExpired();
  m_videoStreamUpdate.SetExpired();
  m_subtitleStreamUpdate.SetExpired();

  // The opened player plays at the volume of the application, also the player of
  // a newer item that waited for the close of the old player (OpenNext).
  if (ret)
  {
    const auto appVolume =
        CServiceBroker::GetAppComponents().GetComponent<CApplicationVolumeHandling>();
    player->SetVolume(appVolume->GetVolumeRatio());
    player->SetMute(appVolume->IsMuted());
  }

  return ret;
}

uint64_t CApplicationPlayer::BeginOpen()
{
  m_openIntents.push_back(++m_intentSequence);
  return m_intentSequence;
}

void CApplicationPlayer::EndOpen(uint64_t intent)
{
  m_openIntents.erase(std::remove(m_openIntents.begin(), m_openIntents.end(), intent),
                      m_openIntents.end());
}

bool CApplicationPlayer::IsPlayingOpenedVideo() const
{
  return m_openedVideo && !m_closingPlayer && IsPlaying();
}

void CApplicationPlayer::Supersede(Supersession supersession)
{
  // Only a notification that has not arrived yet can be superseded. Without
  // one, no state outlives this intent.
  m_supersededBy = m_waitForPlaybackStop ? supersession : Supersession::NONE;
  m_supersededAt = ++m_intentSequence;
}

bool CApplicationPlayer::OpenRequested() const
{
  // An open that has not reached the player supersedes older intents only.
  return m_supersededBy == Supersession::OPEN ||
         (!m_openIntents.empty() && m_openIntents.back() > m_supersededAt);
}

bool CApplicationPlayer::StopRequested() const
{
  return m_supersededBy == Supersession::STOP &&
         (m_openIntents.empty() || m_openIntents.back() < m_supersededAt);
}

bool CApplicationPlayer::HasPendingOpen() const
{
  return m_nextItem.pItem != nullptr;
}

bool CApplicationPlayer::HasPendingVideoOpen() const
{
  return m_nextItem.pItem && m_nextItem.pItem->IsVideo();
}

void CApplicationPlayer::OpenNext(const CPlayerCoreFactory &factory)
{
  if (m_closingPlayer || m_waitForPlaybackStop || m_shutdown || !m_nextItem.pItem)
    return;
  // Move the full payload before OpenFile can replace it or reset the queue.
  auto next = [this] {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    auto taken = std::move(m_nextItem);
    m_nextItem = {};
    return taken;
  }();
  OpenFile(*next.pItem, next.options, factory, next.playerName, *next.callback, next.intent);
}

bool CApplicationPlayer::HasPlayer() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return player != nullptr;
}

int CApplicationPlayer::GetChapter() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetChapter();
  else
    return -1;
}

int CApplicationPlayer::GetChapterCount() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetChapterCount();
  else
    return 0;
}

void CApplicationPlayer::GetChapterName(std::string& strChapterName, int chapterIdx) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetChapterName(strChapterName, chapterIdx);
}

int64_t CApplicationPlayer::GetChapterPos(int chapterIdx) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetChapterPos(chapterIdx);

  return -1;
}

bool CApplicationPlayer::HasAudio() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->HasAudio());
}

bool CApplicationPlayer::HasVideo() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->HasVideo());
}

bool CApplicationPlayer::HasGame() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->HasGame());
}

PLAYLIST::Id CApplicationPlayer::GetPreferredPlaylist() const
{
  if (IsPlayingVideo())
    return PLAYLIST::TYPE_VIDEO;

  if (IsPlayingAudio())
    return PLAYLIST::TYPE_MUSIC;

  return PLAYLIST::TYPE_NONE;
}

bool CApplicationPlayer::HasRDS() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->HasRDS());
}

bool CApplicationPlayer::IsPaused() const
{
  return (GetPlaySpeed() == 0);
}

bool CApplicationPlayer::IsPlaying() const
{
  std::shared_ptr<const IPlayer> player;
  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    // A newer open that waits for the close of the old player continues the
    // playback, like an open in progress. A stopped player that closes is not
    // playing: after a stop, the user and the playlist see no playback.
    if (m_nextItem.pItem)
      return true;
    if (m_pPlayer == m_closingPlayer)
      return false;
    player = m_pPlayer;
  }
  return player && player->IsPlaying();
}

bool CApplicationPlayer::IsPausedPlayback() const
{
  return (IsPlaying() && (GetPlaySpeed() == 0));
}

bool CApplicationPlayer::IsPlayingAudio() const
{
  return (IsPlaying() && !HasVideo() && HasAudio());
}

bool CApplicationPlayer::IsPlayingVideo() const
{
  return (IsPlaying() && HasVideo());
}

bool CApplicationPlayer::IsPlayingLocalVideo() const
{
  std::shared_ptr<const IPlayer> player;
  {
    std::unique_lock<CCriticalSection> lock(m_playerLock);
    if (m_pPlayer == m_closingPlayer)
      return false;
    player = m_pPlayer;
  }
  return player && player->m_type == "video" && player->IsPlaying() && player->HasVideo();
}

bool CApplicationPlayer::IsPlayingGame() const
{
  return (IsPlaying() && HasGame());
}

bool CApplicationPlayer::IsPlayingRDS() const
{
  return (IsPlaying() && HasRDS());
}

void CApplicationPlayer::Pause()
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
  {
    player->Pause();
  }
}

void CApplicationPlayer::SetMute(bool bOnOff)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SetMute(bOnOff);
}

void CApplicationPlayer::SetVolume(float volume)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SetVolume(volume);
}

void CApplicationPlayer::Seek(bool bPlus, bool bLargeStep, bool bChapterOverride)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->Seek(bPlus, bLargeStep, bChapterOverride);
}

void CApplicationPlayer::SeekPercentage(float fPercent)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SeekPercentage(fPercent);
}

bool CApplicationPlayer::IsPassthrough() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->IsPassthrough());
}

bool CApplicationPlayer::CanSeek() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->CanSeek());
}

bool CApplicationPlayer::SeekScene(bool bPlus)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  return (player && player->SeekScene(bPlus));
}

bool CApplicationPlayer::SeekWaitingItem(int64_t time, bool relative)
{
  // A newer item that waits for the close of the old player opens at the time
  // of the seek, like a new request for the time: the players read the start
  // time (VideoPlayer, UPnP) or the start offset of the item (PAPlayer). A
  // relative seek from a start in percent needs the length of the item, the
  // start offset of a cue sheet track is the start of the track, and the saved
  // player state of a disc holds the position, which a start time of 0 does not
  // replace: these seeks drop, like the other seeks, which need the opened item.
  std::unique_lock<CCriticalSection> lock(m_playerLock);
  if (!m_nextItem.pItem)
    return false;
  CPlayerOptions& options = m_nextItem.options;
  CFileItem& item = *m_nextItem.pItem;
  if ((relative && options.startpercent > 0.0) || item.HasProperty("item_start") ||
      !options.state.empty())
    return true;
  options.starttime = std::max(0.0, (relative ? options.starttime : 0.0) + time / 1000.0);
  options.startpercent = 0.0;
  item.SetStartOffset(std::llround(options.starttime * 1000.0));
  return true;
}

void CApplicationPlayer::SeekTime(int64_t iTime)
{
  if (SeekWaitingItem(iTime, false))
    return;
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SeekTime(iTime);
}

void CApplicationPlayer::SeekTimeRelative(int64_t iTime)
{
  if (SeekWaitingItem(iTime, true))
    return;
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
  {
    // use relative seeking if implemented by player
    if (!player->SeekTimeRelative(iTime))
    {
      int64_t abstime = GetTime() + iTime;
      player->SeekTime(abstime);
    }
  }
}

void CApplicationPlayer::SeekTimeRelative(int64_t iTime,
                                          std::optional<int64_t> origin,
                                          std::optional<uint64_t> expectedIntent)
{
  if (!origin && !expectedIntent)
  {
    SeekTimeRelative(iTime);
    return;
  }
  if (origin ? SeekWaitingItem(*origin + iTime, false) : SeekWaitingItem(iTime, true))
    return;
  if (auto player = GetControllable())
  {
    if (player->SeekTimeRelative(iTime, origin, expectedIntent))
      return;
    if (origin)
      player->SeekTime(*origin + iTime);
    else if (!player->SeekTimeRelative(iTime))
      player->SeekTime(GetTime() + iTime);
  }
}

int64_t CApplicationPlayer::GetTime() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CDataCacheCore::GetInstance().GetPlayTime();
  else
    return 0;
}

int64_t CApplicationPlayer::GetMinTime() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CDataCacheCore::GetInstance().GetMinTime();
  else
    return 0;
}

int64_t CApplicationPlayer::GetMaxTime() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CDataCacheCore::GetInstance().GetMaxTime();
  else
    return 0;
}

time_t CApplicationPlayer::GetStartTime() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CDataCacheCore::GetInstance().GetStartTime();
  else
    return 0;
}

int64_t CApplicationPlayer::GetTotalTime() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    int64_t total = CDataCacheCore::GetInstance().GetMaxTime() - CDataCacheCore::GetInstance().GetMinTime();
    return total;
  }
  else
    return 0;
}

bool CApplicationPlayer::IsCaching() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->IsCaching());
}

bool CApplicationPlayer::IsInMenu() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->IsInMenu());
}

MenuType CApplicationPlayer::GetSupportedMenuType() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (!player)
  {
    return MenuType::NONE;
  }
  return player->GetSupportedMenuType();
}

int CApplicationPlayer::GetCacheLevel() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetCacheLevel();
  else
    return 0;
}

int CApplicationPlayer::GetSubtitleCount() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetSubtitleCount();
  else
    return 0;
}

int CApplicationPlayer::GetAudioStream()
{
  if (!m_audioStreamUpdate.IsTimePast())
    return m_iAudioStream;

  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    m_iAudioStream = player->GetAudioStream();
    m_audioStreamUpdate.Set(1000ms);
    return m_iAudioStream;
  }
  else
    return 0;
}

int CApplicationPlayer::GetSubtitle()
{
  if (!m_subtitleStreamUpdate.IsTimePast())
    return m_iSubtitleStream;

  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    m_iSubtitleStream = player->GetSubtitle();
    m_subtitleStreamUpdate.Set(1000ms);
    return m_iSubtitleStream;
  }
  else
    return 0;
}

bool CApplicationPlayer::GetSubtitleVisible() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  return player && player->GetSubtitleVisible();
}

bool CApplicationPlayer::CanPause() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  return (player && player->CanPause());
}

bool CApplicationPlayer::HasTeletextCache() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->HasTeletextCache();
  else
    return false;
}

std::shared_ptr<TextCacheStruct_t> CApplicationPlayer::GetTeletextCache()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    return player->GetTeletextCache();
  else
    return {};
}

float CApplicationPlayer::GetPercentage() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    float fPercent = CDataCacheCore::GetInstance().GetPlayPercentage();
    return std::max(0.0f, std::min(fPercent, 100.0f));
  }
  else
    return 0.0;
}

float CApplicationPlayer::GetCachePercentage() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetCachePercentage();
  else
    return 0.0;
}

void CApplicationPlayer::SetSpeed(float speed)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SetSpeed(speed);
}

void CApplicationPlayer::SetTempo(float tempo)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->SetTempo(tempo);
}

void CApplicationPlayer::FrameAdvance(int frames)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    player->FrameAdvance(frames);
}

std::string CApplicationPlayer::GetPlayerState()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    return player->GetPlayerState();
  else
    return "";
}

bool CApplicationPlayer::QueueNextFile(const CFileItem &file)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  return (player && player->QueueNextFile(file));
}

bool CApplicationPlayer::SetPlayerState(const std::string& state)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  return (player && player->SetPlayerState(state));
}

void CApplicationPlayer::OnNothingToQueueNotify()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->OnNothingToQueueNotify();
}

void CApplicationPlayer::GetVideoStreamInfo(int streamId, VideoStreamInfo& info) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetVideoStreamInfo(streamId, info);
}

void CApplicationPlayer::GetAudioStreamInfo(int index, AudioStreamInfo& info) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetAudioStreamInfo(index, info);
}

int CApplicationPlayer::GetPrograms(std::vector<ProgramInfo> &programs)
{
  int ret = 0;
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    ret = player->GetPrograms(programs);
  return ret;
}

void CApplicationPlayer::SetProgram(int progId)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetProgram(progId);
}

int CApplicationPlayer::GetProgramsCount() const
{
  int ret = 0;
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    ret = player->GetProgramsCount();
  return ret;
}

bool CApplicationPlayer::OnAction(const CAction &action)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  return (player && player->OnAction(action));
}

int CApplicationPlayer::GetAudioStreamCount() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetAudioStreamCount();
  else
    return 0;
}

int CApplicationPlayer::GetVideoStream()
{
  if (!m_videoStreamUpdate.IsTimePast())
    return m_iVideoStream;

  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    m_iVideoStream = player->GetVideoStream();
    m_videoStreamUpdate.Set(1000ms);
    return m_iVideoStream;
  }
  else
    return 0;
}

int CApplicationPlayer::GetVideoStreamCount() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetVideoStreamCount();
  else
    return 0;
}

void CApplicationPlayer::SetAudioStream(int iStream)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    player->SetAudioStream(iStream);
    m_iAudioStream = iStream;
    m_audioStreamUpdate.Set(1000ms);
  }
}

void CApplicationPlayer::GetSubtitleStreamInfo(int index, SubtitleStreamInfo& info) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetSubtitleStreamInfo(index, info);
}

void CApplicationPlayer::SetSubtitle(int iStream)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    player->SetSubtitle(iStream);
    m_iSubtitleStream = iStream;
    m_subtitleStreamUpdate.Set(1000ms);
  }
}

void CApplicationPlayer::SetSubtitleVisible(bool bVisible)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    player->SetSubtitleVisible(bVisible);
  }
}

void CApplicationPlayer::SetSubtitleVerticalPosition(int value, bool save)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    player->SetSubtitleVerticalPosition(value, save);
  }
}

void CApplicationPlayer::SetTime(int64_t time)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    return player->SetTime(time);
}

void CApplicationPlayer::SetTotalTime(int64_t time)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetTotalTime(time);
}

void CApplicationPlayer::SetVideoStream(int iStream)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    player->SetVideoStream(iStream);
    m_iVideoStream = iStream;
    m_videoStreamUpdate.Set(1000ms);
  }
}

void CApplicationPlayer::AddSubtitle(const std::string& strSubPath,
                                     const SubtitleDownload& download)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->AddSubtitle(strSubPath, download);
}

void CApplicationPlayer::SetSubTitleDelay(float fValue)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetSubTitleDelay(fValue);
}

void CApplicationPlayer::SetAVDelay(float fValue)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetAVDelay(fValue);
}

void CApplicationPlayer::SetDynamicRangeCompression(long drc)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetDynamicRangeCompression(drc);
}

void CApplicationPlayer::LoadPage(int p, int sp, unsigned char* buffer)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->LoadPage(p, sp, buffer);
}

void CApplicationPlayer::GetAudioCapabilities(std::vector<int>& audioCaps) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetAudioCapabilities(audioCaps);
}

void CApplicationPlayer::GetSubtitleCapabilities(std::vector<int>& subCaps) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    player->GetSubtitleCapabilities(subCaps);
}

int  CApplicationPlayer::SeekChapter(int iChapter)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (player)
    return player->SeekChapter(iChapter);
  else
    return 0;
}

void CApplicationPlayer::SetPlaySpeed(float speed)
{
  std::shared_ptr<IPlayer> player = GetControllable();
  if (!player)
    return;

  if (!IsPlayingAudio() && !IsPlayingVideo())
    return ;

  // the player that the reset took: a newer player after a close keeps its speed
  player->SetSpeed(speed);
}

float CApplicationPlayer::GetPlaySpeed() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    return CDataCacheCore::GetInstance().GetSpeed();
  }
  else
    return 0;
}

float CApplicationPlayer::GetPlayTempo() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    return CDataCacheCore::GetInstance().GetTempo();
  }
  else
    return 0;
}

bool CApplicationPlayer::SupportsTempo() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->SupportsTempo();
  else
    return false;
}

void CApplicationPlayer::FrameMove()
{
  ContinueClose();
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    // Later playlist items inherit the current window without requesting
    // fullscreen. Give their renderer the first choice of output mode too.
    if (m_waitingForRenderer && !m_waitingForFullscreen && player->IsRenderingVideo())
      m_waitingForRenderer = false;
    if (CDataCacheCore::GetInstance().IsPlayerStateChanged())
      // CApplicationMessenger would be overhead because we are already in gui thread
      CServiceBroker::GetGUI()->GetWindowManager().SendMessage(GUI_MSG_NOTIFY_ALL, 0, 0, GUI_MSG_STATE_CHANGED);
  }
}

void CApplicationPlayer::Render(bool clear, uint32_t alpha, bool gui)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->Render(clear, alpha, gui);
}

bool CApplicationPlayer::FlushRenderer()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  return !player || player->FlushRenderer();
}

bool CApplicationPlayer::IsSkinReloadCurrent(const SkinReloadState& state) const
{
  auto original = state.player.lock();
  return original && original == GetInternal() && state.generation == m_openGeneration &&
         !m_closingPlayer && !m_shutdown && !HasPendingOpen() && original->IsPlaying() &&
         original->HasVideo();
}

bool CApplicationPlayer::BeginSkinReload(SkinReloadState& state)
{
  if (state.begun || state.completed)
    return false;
  state.begun = true;
  state.player = GetInternal();
  state.generation = m_openGeneration;
  if (!IsSkinReloadCurrent(state))
    return false;

  auto original = state.player.lock();
  state.resumePlayback = !IsPausedPlayback();
  if (state.resumePlayback)
    original->Pause();

  if (!IsSkinReloadCurrent(state) ||
      !original->FlushRendererForSkinReload(state.restorePresentation) ||
      !IsSkinReloadCurrent(state))
  {
    FinishSkinReload(state, false);
    return false;
  }
  return true;
}

void CApplicationPlayer::FinishSkinReload(SkinReloadState& state, bool skinLoaded)
{
  if (state.completed)
    return;
  state.completed = true;
  auto restore = std::move(state.restorePresentation);
  auto original = state.player.lock();
  if (!IsSkinReloadCurrent(state))
    return;

  try
  {
    if (skinLoaded && restore)
      restore();
  }
  catch (...)
  {
    if (IsSkinReloadCurrent(state) && state.resumePlayback)
      original->Pause();
    throw;
  }
  // Either callback can reenter playback management. Never pause a replacement.
  if (IsSkinReloadCurrent(state) && state.resumePlayback)
    original->Pause();
}

void CApplicationPlayer::SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->SetRenderViewMode(mode, zoom, par, shift, stretch);
}

float CApplicationPlayer::GetRenderAspectRatio() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetRenderAspectRatio();
  else
    return 1.0;
}

void CApplicationPlayer::TriggerUpdateResolution()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->TriggerUpdateResolution();
}

void CApplicationPlayer::TriggerUpdateResolutionHdr(StreamHdrType hdrType)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->TriggerUpdateResolutionHdr(hdrType);
}

bool CApplicationPlayer::IsRenderingVideo() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->IsRenderingVideo();
  else
    return false;
}

bool CApplicationPlayer::IsVideoPresentationIndependent() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  return player && player->IsVideoPresentationIndependent();
}

bool CApplicationPlayer::IsRenderingGuiLayer() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CServiceBroker::GetDataCacheCore().GetGuiRender();
  else
    return false;
}

bool CApplicationPlayer::IsRenderingVideoLayer() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return CServiceBroker::GetDataCacheCore().GetVideoRender();
  else
    return false;
}

bool CApplicationPlayer::Supports(EINTERLACEMETHOD method) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->Supports(method);
  else
    return false;
}

EINTERLACEMETHOD CApplicationPlayer::GetDeinterlacingMethodDefault() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->GetDeinterlacingMethodDefault();
  else
    return EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
}

bool CApplicationPlayer::Supports(ESCALINGMETHOD method) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->Supports(method);
  else
    return false;
}

bool CApplicationPlayer::Supports(ERENDERFEATURE feature) const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->Supports(feature);
  else
    return false;
}

unsigned int CApplicationPlayer::RenderCaptureAlloc()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    return player->RenderCaptureAlloc();
  else
    return 0;
}

void CApplicationPlayer::RenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->RenderCapture(captureId, width, height, flags);
}

void CApplicationPlayer::RenderCaptureRelease(unsigned int captureId)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    player->RenderCaptureRelease(captureId);
}

bool CApplicationPlayer::RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
    return player->RenderCaptureGetPixels(captureId, millis, buffer, size);
  else
    return false;
}

bool CApplicationPlayer::IsExternalPlaying() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    if (player->IsPlaying() && player->m_type == "external")
      return true;
  }
  return false;
}

bool CApplicationPlayer::IsRemotePlaying() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    if (player->IsPlaying() && player->m_type == "remote")
      return true;
  }
  return false;
}

std::string CApplicationPlayer::GetName() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    return player->m_name;
  }
  return {};
}

CVideoSettings CApplicationPlayer::GetVideoSettings() const
{
  std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
  {
    return player->GetVideoSettings();
  }
  return CVideoSettings();
}

void CApplicationPlayer::SetVideoSettings(CVideoSettings& settings)
{
  std::shared_ptr<IPlayer> player = GetInternal();
  if (player)
  {
    return player->SetVideoSettings(settings);
  }
}

CSeekHandler& CApplicationPlayer::GetSeekHandler()
{
  return m_seekHandler;
}

const CSeekHandler& CApplicationPlayer::GetSeekHandler() const
{
  return m_seekHandler;
}

void CApplicationPlayer::SetUpdateStreamDetails()
{
  std::shared_ptr<IPlayer> player = GetInternal();
  CVideoPlayer* vp = dynamic_cast<CVideoPlayer*>(player.get());
  if (vp)
    vp->SetUpdateStreamDetails();
}

bool CApplicationPlayer::HasGameAgent() const
{
  const std::shared_ptr<const IPlayer> player = GetInternal();
  if (player)
    return player->HasGameAgent();

  return false;
}

int CApplicationPlayer::GetSubtitleDelay() const
{
  // converts subtitle delay to a percentage
  const auto& advSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  const auto delay = this->GetVideoSettings().m_SubtitleDelay;
  const auto range = advSettings->m_videoSubsDelayRange;
  return static_cast<int>(0.5f + (delay + range) / (2.f * range) * 100.0f);
}

int CApplicationPlayer::GetAudioDelay() const
{
  // converts audio delay to a percentage
  const auto& advSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  const auto delay = this->GetVideoSettings().m_AudioDelay;
  const auto range = advSettings->m_videoAudioDelayRange;
  return static_cast<int>(0.5f + (delay + range) / (2.f * range) * 100.0f);
}
