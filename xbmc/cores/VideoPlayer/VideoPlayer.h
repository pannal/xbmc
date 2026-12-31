/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "DVDMessageQueue.h"
#include "DecoderFlushRecovery.h"
#include "Edl.h"
#include "FileItem.h"
#include "IVideoPlayer.h"
#include "PlayerNativeAction.h"
#include "VideoPlayerAudioID3.h"
#include "VideoPlayerRadioRDS.h"
#include "VideoPlayerSubtitle.h"
#include "VideoPlayerTeletext.h"
#include "cores/IPlayer.h"
#include "cores/MenuType.h"
#include "cores/VideoSettings.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "guilib/DispResource.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

class CGUIDialogProgressBarHandle;

struct SPlayerState
{
  SPlayerState() { Clear(); }
  void Clear()
  {
    timestamp = 0;
    time = 0;
    startTime = 0;
    timeMin = 0;
    timeMax = 0;
    time_offset = 0;
    dts = DVD_NOPTS_VALUE;
    player_state  = "";
    isInMenu = false;
    menuType = MenuType::NONE;
    chapter = 0;
    chapters.clear();
    canpause = false;
    canseek = false;
    cantempo = false;
    caching = false;
    cache_bytes = 0;
    cache_level = 0.0;
    cache_offset = 0.0;
    lastSeek = 0;
    streamsReady = false;
    discClockPending = false;
  }

  double timestamp;         // last time of update
  double lastSeek;          // time of last seek
  double time_offset;       // difference between time and pts

  double time;              // current playback time
  double timeMax;
  double timeMin;
  time_t startTime;
  double dts;               // last known dts

  std::string player_state; // full player state
  bool isInMenu;
  MenuType menuType;
  bool streamsReady;
  bool discClockPending;

  int chapter;              // current chapter
  std::vector<std::pair<std::string, int64_t>> chapters; // name and position for chapters

  bool canpause;            // pvr: can pause the current playing item
  bool canseek;             // pvr: can seek in the current playing item
  bool cantempo;
  bool caching;

  int64_t cache_bytes; // number of bytes current's cached
  double cache_level; // current cache level
  double cache_offset; // percentage of file ahead of current position
  double cache_time; // estimated playback time of current cached bytes
};

class CDVDInputStream;

class CDVDDemux;
class CDemuxStreamVideo;
class CDemuxStreamAudio;
class CStreamInfo;
class CDVDDemuxCC;
class CVideoPlayer;

#define DVDSTATE_NORMAL           0x00000001 // normal dvd state
#define DVDSTATE_STILL            0x00000002 // currently displaying a still frame
#define DVDSTATE_WAIT             0x00000003 // waiting for demuxer read error
#define DVDSTATE_SEEK             0x00000004 // we are finishing a seek request

class CCurrentStream
{
public:
  int64_t demuxerId; // demuxer's id of current playing stream
  int id;     // id of current playing stream
  int source;
  double dts;    // last dts from demuxer, used to find discontinuities
  double dur;    // last frame expected duration
  int dispTime; // display time from input stream
  CDVDStreamInfo hint;   // stream hints, used to notice stream changes
  void* stream; // pointer or integer, identifying stream playing. if it changes stream changed
  int changes; // remembered counter from stream to track codec changes
  bool inited;
  bool demuxDisabled; // disabled in the demuxer since it was opened
  bool deferredOpen; // selected while hidden, the stream player opens when shown
  bool replaying; // Demuxer re-reads what was already delivered, up to replayDts
  double replayDts; // last dts delivered before the re-read
  bool replayPasses; // a packet that can't be told apart went on during the replay
  bool dtsFromPts; // dts isn't a decode timestamp, the packet had none
  // pts and size of the last packets delivered since the last flush, a ring, to find replayed
  // packets the re-read can't order by dts
  struct RecentPacket
  {
    double pts;
    int size;
    int64_t position{-1};
  };
  std::array<RecentPacket, 64> recentPackets;
  size_t recentPacketsNext;
  bool evictedMissingPts;
  double recentPacketsEvictedPts; // highest pts overwritten in recentPackets
  RecentPacket lastPacket; // last packet delivered
  RecentPacket replayEnd; // lastPacket before the re-read, the replay ends with it
  size_t replayEndCount; // delivered packets with the pts and size of replayEnd still to come
  unsigned int packets;
  IDVDStreamPlayer::ESyncState syncState;
  double starttime;
  double cachetime;
  double cachetotal;
  const StreamType type;
  const int player;
  // stuff to handle starting after seek
  double startpts;
  double lastdts;

  enum
  {
    AV_SYNC_NONE,
    AV_SYNC_CHECK,
    AV_SYNC_CONT,
    AV_SYNC_FORCE
  } avsync;

  CCurrentStream(StreamType t, int i)
    : type(t)
    , player(i)
  {
    Clear();
  }

  void ResetReplayHistory()
  {
    replaying = false;
    replayDts = DVD_NOPTS_VALUE;
    replayPasses = false;
    dtsFromPts = false;
    // A negative size distinguishes unused slots from packets without a PTS.
    recentPackets.fill({DVD_NOPTS_VALUE, -1});
    evictedMissingPts = false;
    recentPacketsNext = 0;
    recentPacketsEvictedPts = DVD_NOPTS_VALUE;
    lastPacket = replayEnd = {DVD_NOPTS_VALUE, 0};
    replayEndCount = 0;
  }

  void Clear()
  {
    id = -1;
    demuxerId = -1;
    source = STREAM_SOURCE_NONE;
    dts = DVD_NOPTS_VALUE;
    dur = DVD_NOPTS_VALUE;
    hint.Clear();
    stream = NULL;
    changes = 0;
    inited = false;
    demuxDisabled = false;
    deferredOpen = false;
    ResetReplayHistory();
    packets = 0;
    syncState = IDVDStreamPlayer::SYNC_STARTING;
    starttime = DVD_NOPTS_VALUE;
    startpts = DVD_NOPTS_VALUE;
    lastdts = DVD_NOPTS_VALUE;
    avsync = AV_SYNC_FORCE;
  }

  double dts_end()
  {
    if(dts == DVD_NOPTS_VALUE)
      return DVD_NOPTS_VALUE;
    if(dur == DVD_NOPTS_VALUE)
      return dts;
    return dts + dur;
  }
};

//------------------------------------------------------------------------------
// selection streams
//------------------------------------------------------------------------------
struct SelectionStream
{
  SubtitleIdentity GetSubtitleIdentity() const;

  bool isFileSidecar{false};
  StreamType type = STREAM_NONE;
  int type_index = 0;
  std::string filename;
  std::string filename2;  // for vobsub subtitles, 2 files are necessary (idx/sub)
  std::string language;
  std::string name;
  StreamFlags flags = StreamFlags::FLAG_NONE;
  int source = 0;
  int id = 0;
  int64_t demuxerId = -1;
  std::string codec; // Codec name (name definition from ffmpeg)
  std::string codecDesc; // Codec description
  int channels = 0;
  std::string channelLayout;
  int samplerate = 0;
  int bitrate = 0;
  int width = 0;
  int height = 0;
  CRect SrcRect;
  CRect DestRect;
  CRect VideoRect;
  std::string stereo_mode;
  float aspect_ratio = 0.0f;
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_NONE;
};

class CSelectionStreams
{
public:
  CSelectionStreams() = default;

  int TypeIndexOf(StreamType type, int source, int64_t demuxerId, int id) const;
  int ResolveSubtitle(const SubtitleIdentity& identity) const;
  int CountTypeOfSource(StreamType type, StreamSource source) const;
  int CountType(StreamType type) const;
  SelectionStream& Get(StreamType type, int index);
  const SelectionStream& Get(StreamType type, int index) const;
  bool Get(StreamType type, StreamFlags flag, SelectionStream& out);
  void Clear(StreamType type, StreamSource source);
  int Source(StreamSource source, const std::string& filename);
  bool OrderDownloadedSubtitles(const std::vector<std::string>& files,
                                const SelectionStream& downloaded);
  void Update(SelectionStream& s);
  void Update(const std::shared_ptr<CDVDInputStream>& input, CDVDDemux* demuxer);
  void Update(const std::shared_ptr<CDVDInputStream>& input,
              CDVDDemux* demuxer,
              const std::string& filename2);

  std::vector<SelectionStream> Get(StreamType type);
  template<typename Compare> std::vector<SelectionStream> Get(StreamType type, Compare compare)
  {
    std::vector<SelectionStream> streams = Get(type);
    std::stable_sort(streams.begin(), streams.end(), compare);
    return streams;
  }

  std::vector<SelectionStream> m_Streams;

protected:
  void ReindexSubtitles();
  SelectionStream m_invalid;
};

//------------------------------------------------------------------------------
// main class
//------------------------------------------------------------------------------

struct CacheInfo
{
  double level; // current cache level
  double offset; // percentage of file ahead of current position
  double time; // estimated playback time of current cached bytes
  bool valid;
};

class CProcessInfo;
class CJobQueue;

class CVideoPlayer : public IPlayer, public CThread, public IVideoPlayer,
                     public IDispResource, public IRenderLoop, public IRenderMsg
{
private:  
  void SetAVChange(std::string from);
  
public:
  explicit CVideoPlayer(IPlayerCallback& callback);
  ~CVideoPlayer() override;
  bool OpenFile(const CFileItem& file, const CPlayerOptions &options) override;
  bool CloseFile(bool reopen = false) override;
  bool IsPlaying() const override;
  void Pause() override;
  bool HasVideo() const override;
  bool HasAudio() const override;
  bool HasRDS() const override;
  bool HasID3() const override;
  bool IsPassthrough() const override;
  bool CanSeek() const override;
  void Seek(bool bPlus, bool bLargeStep, bool bChapterOverride) override;
  bool SeekScene(bool bPlus = true) override;
  void SeekPercentage(float iPercent) override;
  float GetCachePercentage() const override;

  void SetDynamicRangeCompression(long drc) override;
  bool CanPause() const override;
  void SetAVDelay(float fValue = 0.0f) override;
  float GetAVDelay() override;
  bool IsInMenu() const override;

  /*!
   * \brief Get the supported menu type
   * \return The supported menu type
  */
  MenuType GetSupportedMenuType() const override;

  void SetSubTitleDelay(float fValue = 0.0f) override;
  float GetSubTitleDelay() override;
  int GetSubtitleCount() const override;
  int GetSubtitle() override;
  void GetSubtitleStreamInfo(int index, SubtitleStreamInfo& info) const override;
  void SetSubtitle(int iStream) override;
  bool GetSubtitleVisible() const override;
  void SetSubtitleVisible(bool bVisible) override;

  /*!
   * \brief Set the subtitle vertical position,
   * it depends on current screen resolution
   * \param value The subtitle position in pixels
   * \param save If true, the value will be saved to resolution info
   */
  void SetSubtitleVerticalPosition(const int value, bool save) override;

  void AddSubtitle(const std::string& strSubPath, const SubtitleDownload& download = {}) override;

  int GetAudioStreamCount() const override;
  int GetAudioStream() override;
  void SetAudioStream(int iStream) override;

  int GetVideoStream() const override;
  int GetVideoStreamCount() const override;
  void GetVideoStreamInfo(int streamId, VideoStreamInfo& info) const override;
  void SetVideoStream(int iStream) override;

  int GetPrograms(std::vector<ProgramInfo>& programs) override;
  void SetProgram(int progId) override;
  int GetProgramsCount() const override;

  std::shared_ptr<TextCacheStruct_t> GetTeletextCache() override;
  bool HasTeletextCache() const override;
  void LoadPage(int p, int sp, unsigned char* buffer) override;

  int GetChapterCount() const override;
  int GetChapter() const override;
  void GetChapterName(std::string& strChapterName, int chapterIdx = -1) const override;
  int64_t GetChapterPos(int chapterIdx = -1) const override;
  int  SeekChapter(int iChapter) override;

  void SeekTime(int64_t iTime) override;
  bool SeekTimeRelative(int64_t iTime) override;
  bool SeekTimeRelative(int64_t iTime,
                        std::optional<int64_t> origin,
                        std::optional<uint64_t> expectedIntent) override;
  void SetSpeed(float speed) override;
  void SetTempo(float tempo) override;
  bool SupportsTempo() const override;
  void FrameAdvance(int frames) override;
  bool OnAction(const CAction &action) override;

  void GetAudioStreamInfo(int index, AudioStreamInfo& info) const override;

  std::string GetPlayerState() override;
  bool SetPlayerState(const std::string& state) override;

  void FrameMove() override;
  void Render(bool clear, uint32_t alpha = 255, bool gui = true) override;
  bool FlushRenderer() override;
  bool FlushRendererForSkinReload(std::function<void()>& restore) override;
  void SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch) override;
  float GetRenderAspectRatio() const override;
  void TriggerUpdateResolution() override;
  void TriggerUpdateResolutionHdr(StreamHdrType hdrType) override;
  void UpdateAudioLatencyTweak(double audioLatency);
  bool IsRenderingVideo() const override;
  bool IsVideoPresentationIndependent() const override;
  bool Supports(EINTERLACEMETHOD method) const override;
  EINTERLACEMETHOD GetDeinterlacingMethodDefault() const override;
  bool Supports(ESCALINGMETHOD method) const override;
  bool Supports(ERENDERFEATURE feature) const override;

  unsigned int RenderCaptureAlloc() override;
  void RenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags) override;
  void RenderCaptureRelease(unsigned int captureId) override;
  bool RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size) override;

  // IDispResource interface
  void OnLostDisplay() override;
  void OnResetDisplay() override;

  bool IsCaching() const override;
  int GetCacheLevel() const override;

  int OnDiscNavResult(void* pData, int iMessage) override;
  void GetVideoResolution(unsigned int &width, unsigned int &height) override;

  CVideoSettings GetVideoSettings() const override;
  void SetVideoSettings(CVideoSettings& settings) override;

  void SetUpdateStreamDetails();

protected:
  friend class CSelectionStreams;

  void OnStartup() override;
  void OnExit() override;
  void Process() override;
  void VideoParamsChange() override;
  void GetDebugInfo(std::string &audio, std::string &video, std::string &general) override;
  void UpdateClockSync(bool enabled) override;
  void UpdateRenderInfo(CRenderInfo &info) override;
  void UpdateRenderBuffers(int queued, int discard, int free) override;
  void UpdateGuiRender(bool gui) override;
  void UpdateVideoRender(bool video) override;

  void CreatePlayers();
  void DestroyPlayers();

  void Prepare();
  bool OpenStream(CCurrentStream& current, int64_t demuxerId, int iStream, int source, bool reset = true);
  bool OpenAudioStream(CDVDStreamInfo& hint, bool reset = true);
  bool OpenVideoStream(CDVDStreamInfo& hint, bool reset = true);
  void SyncDisplayPause(IDVDStreamPlayer& player);
  bool OpenSubtitleStream(const CDVDStreamInfo& hint);
  bool OpenTeletextStream(CDVDStreamInfo& hint);
  bool OpenRadioRDSStream(CDVDStreamInfo& hint);
  bool OpenAudioID3Stream(CDVDStreamInfo& hint);

  /** \brief Switches forced subtitles to forced subtitles matching the language of the current audio track.
  *          If these are not available, subtitles are disabled.
  */
  void AdaptForcedSubtitles();
  bool CloseStream(CCurrentStream& current, bool bWaitForBuffers);

  bool CheckIsCurrent(const CCurrentStream& current, CDemuxStream* stream, DemuxPacket* pkg);
  bool IsReplayedPacket(CDemuxStream* stream, DemuxPacket* packet);
  void ProcessPacket(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessAudioData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessVideoData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessSubData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessTeletextData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessRadioRDSData(CDemuxStream* pStream, DemuxPacket* pPacket);
  void ProcessAudioID3Data(CDemuxStream* pStream, DemuxPacket* pPacket);

  int OrderDownloadedSubtitle(int index, const std::vector<std::string>& sidecars);
  int AddSubtitleFile(const std::string& filename,
                      const std::string& subfilename,
                      bool isFileSidecar);

  // Embedded text-subtitle seek-back recall: cache the selected text subtitle's
  // packets during playback and re-emit the event active at the target after a
  // seek (a cache miss falls back to a second demuxer on the same file). The
  // active subtitle is otherwise lost because its block sits before the seek's
  // keyframe landing. See docs/superpowers/specs/2026-06-20-embedded-sub-seekback-cache-design.md
  void CacheSubtitlePacket(DemuxPacket* pPacket);
  std::vector<DemuxPacket*> FindActiveSubtitlePackets(double pts);
  bool IsSubtitlePtsCovered(double pts) const;
  void ReinjectSubtitlePackets(const std::vector<DemuxPacket*>& packets);
  void FetchActiveSubtitleFromFile(double seekTimeMs, double targetPts, int streamId);
  void RecallSubtitlesAfterSeek(double startPts, double seekTimeMs);
  void ClearSubtitleSeekCache();

  /*!
   * \brief Propagate enable stream callbacks to demuxers.
   * \param current The current stream
   * \param isEnabled Set to true to enable the stream, otherwise false
   */
  void SetEnableStream(CCurrentStream& current, bool isEnabled);

  void SetSubtitleVisibleInternal(bool bVisible);
  bool ReopenSubtitleStream(int64_t demuxerId, int id, int source);
  /** \brief Opens the deferred subtitle, or the best remaining track if the deferred one fails. */
  bool OpenDeferredSubtitleStream();
  int ResolveSavedSubtitleIndex();
  bool RereadSubtitleData();
  void SeekForSubtitleData();
  // A re-read that can't tell replayed packets seeks instead; its flush ends the replay.
  // Only read while replaying, a re-read starts it at NONE.
  enum class SubtitleReplaySeek
  {
    NONE,
    QUEUED,
    SKIPPED, // the seek ended without a flush, the demuxer replays on
  };
  SubtitleReplaySeek m_subtitleReplaySeek{SubtitleReplaySeek::NONE};

  enum SubtitleChange
  {
    FLAG_STATUS_CHANGE = 0x0001,
    FLAG_STREAMINFO_CHANGE = 0x0002,
  };
  void NotifySubtitleUpdate(int flags);
  void NotifyAudioUpdate();
  void NotifyVideoUpdate();

  /**
   * one of the DVD_PLAYSPEED defines
   */
  void SetPlaySpeed(int iSpeed);

  enum ECacheState
  {
    CACHESTATE_DONE = 0,
    CACHESTATE_FULL,     // player is filling up the demux queue
    CACHESTATE_INIT,     // player is waiting for first packet of each stream
    CACHESTATE_PLAY,     // player is waiting for players to not be stalled
    CACHESTATE_FLUSH,    // temporary state player will choose startup between init or full
  };

  void SetCaching(ECacheState state);
  bool WaitForActiveAreaDetection();
  void FinishActiveAreaProgress();
  bool m_activeAreaVideoReady{false};
  std::chrono::steady_clock::time_point m_activeAreaWaitStart;
  std::atomic<uint64_t> m_detectorPlaybackId{0};
  CGUIDialogProgressBarHandle* m_activeAreaProgress{nullptr}; // dialog owns the handle

  double GetQueueTime();
  CacheInfo GetCachingTimes();

  void FlushBuffers(double pts, bool accurate, bool sync, std::function<void()> complete = {},
                    bool preserveSubtitleGeometry = false);
  struct PendingFlush
  {
    std::shared_ptr<CVideoFlushRequest> video;
    std::shared_ptr<CDVDMsgGeneralSynchronize> streams;
    std::function<void()> complete;
  };
  struct DeferredFlush
  {
    double pts;
    bool accurate;
    bool sync;
    std::function<void()> complete;
    bool preserveSubtitleGeometry;
  };
  std::optional<PendingFlush> m_pendingFlush;
  // A DVD navigation callback can flush inside the seek that will itself flush.
  // Retain that one enclosing operation, never an unbounded continuation queue.
  std::optional<DeferredFlush> m_deferredFlush;
  std::shared_ptr<CRenderLifecycle::Request> m_rendererRetirement;
  // An audio change still needs a synchronizing flush. A deliberate seek can supply it.
  bool m_audioRecoveryPending{false};
  bool ParentLifecyclePending() const
  {
    return m_pendingFlush || m_deferredFlush || m_rendererRetirement;
  }
  bool ContinueParentLifecycle();
  void CancelParentLifecycle();
  void CompleteFileReplacement();
  void SynchronizeStreams(bool allowRecovery);
  void FinishSeek(bool trickplay);
  // Returns false only when expectedIntent no longer matches the admitted seek intent.
  bool QueueTimeSeek(const CDVDMsgPlayerSeek::CMode& mode,
                     bool largeStep = false,
                     std::optional<uint64_t> expectedIntent = std::nullopt);
  void SeekTimeAbsolute(int64_t iTime, std::optional<uint64_t> expectedIntent);
  void QueueScanSeek(const CDVDMsgPlayerSeek::CMode& mode);
  void QueueChapterSeek(int chapter);
  void QueueRewindResync(bool backward);
  void ClearRejectedLargeSkip(const CDVDMsg* request);
  void ClearSeekTarget();
  bool m_waitingForVideoFlush{false};

  CVideoSeekQueueState GetVideoSeekQueueState();
  std::optional<double> GetVideoRecoveryStartupPosition() const;
  std::chrono::milliseconds GetVideoRecoveryPosition() const;
  CVideoRecoveryGate::Conditions GetVideoRecoveryConditions(uint64_t generation);
  void HandleMessages();
  void QueueAudioRecoverySeek();
  void HandlePlaySpeed();
  void CheckCacheReadStall();
  bool IsInMenuInternal() const;
  void SynchronizeDemuxer();
  void CheckAutoSceneSkip();
  bool CheckContinuity(CCurrentStream& current, DemuxPacket* pPacket);
  bool CheckSceneSkip(const CCurrentStream& current);
  bool CheckPlayerInit(CCurrentStream& current);
  void UpdateCorrection(DemuxPacket* pkt, double correction);
  void UpdateTimestamps(CCurrentStream& current, DemuxPacket* pPacket);
  IDVDStreamPlayer* GetStreamPlayer(unsigned int player);
  void SendPlayerMessage(std::shared_ptr<CDVDMsg> pMsg, unsigned int target);

  bool ReadPacket(DemuxPacket*& packet, CDemuxStream*& stream);
  bool IsValidStream(const CCurrentStream& stream);
  bool IsBetterStream(const CCurrentStream& current, CDemuxStream* stream);
  void CheckBetterStream(CCurrentStream& current, CDemuxStream* stream);
  void CheckStreamChanges(CCurrentStream& current, CDemuxStream* stream);

  bool OpenInputStream();
  void ConfigureQueueReadAhead();
  bool OpenDemuxStream();
  void CloseDemuxer();
  void OpenDefaultStreams(bool reset = true);

  void UpdatePlayState(double timeout);
  void GetGeneralInfo(std::string& strVideoInfo);
  int64_t GetUpdatedTime();
  int64_t GetTime();
  float GetPercentage();

  void UpdateContent();
  void UpdateContentState();

  void UpdateFileItemStreamDetails(CFileItem& item);
  int GetPreviousChapter();

  bool m_players_created;

  CFileItem m_item;
  CPlayerOptions m_playerOptions;
  bool m_bAbortRequest;
  bool m_error;
  bool m_bCloseRequest;
  enum class CloseStage { NONE, INITIAL_RENDERER, THREAD, FINAL_RENDERER, COMPLETE };
  CloseStage m_closeStage{CloseStage::NONE};
  std::shared_ptr<CRenderLifecycle::Request> m_closeReceipt;

  ECacheState  m_caching;
  XbmcThreads::EndTime<> m_cachingTimer;

  std::shared_ptr<CProcessInfo> m_processInfo;

  CCurrentStream m_CurrentAudio;
  CCurrentStream m_CurrentVideo;
  CPlayerNativeAction<StreamHdrType> m_vs10Action;
  void QueueVS10Action(int action);
  void ContinueVS10Action();
  CCurrentStream m_CurrentSubtitle;
  CCurrentStream m_CurrentTeletext;
  CCurrentStream m_CurrentRadioRDS;
  CCurrentStream m_CurrentAudioID3;

  CSelectionStreams m_SelectionStreams;
  std::vector<ProgramInfo> m_programs;

  struct SContent
  {
    mutable CCriticalSection m_section;
    CSelectionStreams m_selectionStreams;
    std::vector<ProgramInfo> m_programs;
    int m_videoIndex{-1};
    int m_audioIndex{-1};
    int m_subtitleIndex{-1};
  } m_content;

  int m_playSpeed;
  int m_streamPlayerSpeed;
  int m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
  struct SSpeedState
  {
    double lastpts{0.0}; // holds last display pts during ff/rw operations
    int64_t lasttime{0};
    double lastseekpts{0.0};
    double lastabstime{0.0};

    void Reset(double pts)
    {
      *this = {};
      if (pts != DVD_NOPTS_VALUE)
      {
        lastseekpts = pts;
      }
    }
  } m_SpeedState;

  double m_offset_pts;
  // Corrected seek timeline; later continuity corrections normalize new packets
  // into this domain and must not move the floor beneath queued decoded frames.
  int m_playlistAnchor{-1}; // last direct playlist read time paired with a corrected packet
  double m_videoPrerollTarget{DVD_NOPTS_VALUE};
  double m_demuxSeekBasePts{DVD_NOPTS_VALUE};

  // Last chapter requested via SeekChapter(). Chapter seeks land on the
  // keyframe before the chapter mark, so the clock-derived m_State.chapter
  // stays one behind until playback crosses the mark; stepping from it would
  // re-seek the same chapter on every rapid press. Backward/mixed requests
  // also step from this intent while the clock still shows the old chapter.
  // 0 = none pending; cleared by time seeks or when playback catches up.
  std::atomic<int> m_chapterSeekTarget{0};

  // Latest large time skip, protected by m_StateSection. Use its destination
  // until the player publishes the resynchronized playback position.
  std::shared_ptr<CDVDMsgPlayerSeek> m_pendingLargeSkip;
  // GUI intent is independent of the playback clock until stream resynchronization.
  std::shared_ptr<CDVDMsgPlayerSeek> m_pendingSeek;
  // Direction of a return-from-FF/RW resync deferred behind a queued user seek.
  std::optional<bool> m_rewindResync;

  CDVDMessageQueue m_messenger;
  std::unique_ptr<CJobQueue> m_outboundEvents;

  IDVDStreamPlayerVideo *m_VideoPlayerVideo;
  IDVDStreamPlayerAudio *m_VideoPlayerAudio;
  CVideoPlayerSubtitle *m_VideoPlayerSubtitle;
  CDVDTeletextData *m_VideoPlayerTeletext;
  CDVDRadioRDSData *m_VideoPlayerRadioRDS;
  std::unique_ptr<CVideoPlayerAudioID3> m_VideoPlayerAudioID3;

  CDVDClock m_clock;
  CDVDOverlayContainer m_overlayContainer;

  std::shared_ptr<CDVDInputStream> m_pInputStream;
  std::unique_ptr<CDVDDemux> m_pDemuxer;
  std::shared_ptr<CDVDDemux> m_pSubtitleDemuxer;
  std::unordered_map<int64_t, std::shared_ptr<CDVDDemux>> m_subtitleDemuxerMap;
  // {source, demuxerId, id} of text tracks that failed to open when shown
  std::set<std::tuple<int, int64_t, int>> m_failedDeferredSubtitles;
  std::unique_ptr<CDVDDemuxCC> m_pCCDemuxer;

  // Seek-back recall for the selected embedded text subtitle. Packets are keyed
  // by pts (corrected/clock timeline) so re-reads after a seek dedupe. Coverage
  // is the set of contiguous pts ranges actually demuxed (a fresh run begins
  // after each seek), so a real dialogue gap is distinguished from never-read
  // territory; the latter falls back to m_pSubtitleCatchupDemuxer.
  std::map<double, DemuxPacket*> m_subtitleSeekCache;
  std::vector<std::pair<double, double>> m_subtitleSeekCovered;
  // pts of events re-emitted by the last seek-recall. The demuxer re-reads from
  // the keyframe and would deliver these again (on a non-accurate/keyframe seek
  // CheckPlayerInit does not drop them), so the matching demuxed packet is
  // suppressed once to avoid a doubled overlay.
  std::vector<double> m_subtitleReinjectedPts;
  bool m_subtitleSeekNewRun{true};
  int m_subtitleSeekCurRun{-1};
  int m_subtitleSeekCacheStreamId{-1};
  int64_t m_subtitleSeekCacheDemuxerId{-1};
  size_t m_subtitleSeekCacheBytes{0};
  // The cache + reinject (fast path) is always on (free, zero extra I/O). This
  // gates only the cache-miss fallback that reads from a second demuxer, since
  // that competes for I/O and can disturb playback on slow storage; opt-in
  // (default off).
  bool m_subtitleSeekRecallFromFile{false};
  std::shared_ptr<CDVDInputStream> m_pSubtitleCatchupInput;
  std::shared_ptr<CDVDDemux> m_pSubtitleCatchupDemuxer;

  CRenderManager m_renderManager;

  struct SDVDInfo
  {
    void Clear()
    {
      state                =  DVDSTATE_NORMAL;
      iSelectedSPUStream   = -1;
      iSelectedAudioStream = -1;
      iSelectedVideoStream = -1;
      iDVDStillTime = std::chrono::milliseconds::zero();
      iDVDStillStartTime = {};
      syncClock = false;
    }

    int state;                // current dvdstate
    bool syncClock;
    std::chrono::milliseconds
        iDVDStillTime; // total time in ticks we should display the still before continuing
    std::chrono::time_point<std::chrono::steady_clock>
        iDVDStillStartTime; // time in ticks when we started the still
    int iSelectedSPUStream;   // mpeg stream id, or -1 if disabled
    int iSelectedAudioStream; // mpeg stream id, or -1 if disabled
    int iSelectedVideoStream; // mpeg stream id or angle, -1 if disabled
  } m_dvd;

  SPlayerState m_State;
  mutable CCriticalSection m_StateSection;
  XbmcThreads::EndTime<> m_syncTimer;

  std::chrono::steady_clock::time_point m_brokenFileStallStart;
  int64_t m_brokenFileStallBytes = -1;
  bool m_brokenFileNotified = false;
  bool m_brokenFileStallStarveLogged = false;

  uint64_t m_videoRecoveryGeneration{0};
  CVideoRecoveryGate m_videoRecoveryGate;
  // Set when the demuxer hits end of input (VIDEO_DRAIN), cleared by a flush or new video data.
  bool m_videoRecoveryEndOfStream{false};
  // A codec reopen on the same demuxer stream keeps the recovery cooldown and budget.
  bool m_videoRecoverySameStream{false};
  // Stable sync-flush target: raw demux PTS and display milliseconds before read-ahead.
  double m_videoRecoveryStartPts{DVD_NOPTS_VALUE};
  double m_videoRecoveryStartTime{DVD_NOPTS_VALUE};

  // Display callbacks can run entirely between two HandlePlaySpeed samples.
  // Only the player thread owns the watchdog's observations and timer.
  std::atomic<unsigned int> m_displayResetGeneration{0};
  unsigned int m_videoWedgeDisplayGeneration{0};
  unsigned int m_videoWedgePackets{0};
  double m_videoWedgePts = DVD_NOPTS_VALUE;
  std::chrono::steady_clock::time_point m_videoWedgeStart;

  // HandlePlaySpeed: bounded wait for a real start PTS before anchoring the
  // master clock after a (re)sync, so a transient all-NOPTS start (e.g. a
  // spurious post-seek VC_EOF on Amlogic) does not pin the clock to 0. Reset on flush.
  std::chrono::steady_clock::time_point m_syncStartPtsWait{};

  CEdl m_Edl;
  bool m_SkipCommercials;

  std::atomic<bool> m_HasVideo{false};
  bool m_HasAudio;

  bool m_UpdateStreamDetails;

  // Serialize pause messages with the state they announce. The player loop
  // also reads the flag independently of queue publication.
  std::mutex m_displayPauseMutex;
  std::atomic<bool> m_displayLost;

  void UpdateMenuDomainQueueDepth(bool segmentOpen);
  void DrainStreamsAtBoundary();
  bool HoldBoundaryForVideoStart();
  bool m_bdTimedStill{false};
  std::atomic_bool m_bdjPopupPaused{false};
  void SetBdjPopupPause(bool pause);
  bool m_bdAudioReuse{false};
  bool m_bdVideoReuse{false};
  double m_messageQueueTimeSize{0.0};
  bool m_menuDomainLowLatency{false};
  bool m_inputTimeBound{false};
  bool m_boundaryStartWait{false};
  XbmcThreads::EndTime<> m_boundaryStartTimer;
  bool m_menuDomainClampPending{false};
  bool m_menuDomainSegment{false};
  bool m_menuDomainFillPending{false};
  double m_menuDomainRampCap{0.0};
  std::chrono::steady_clock::time_point m_menuDomainRampLast{};
  std::chrono::steady_clock::time_point m_menuDomainEvalLast{};
  std::chrono::steady_clock::time_point m_menuDomainStarveStart{};
};
