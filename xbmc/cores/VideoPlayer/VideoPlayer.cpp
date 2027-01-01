/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayer.h"

#include "DVDCodecs/DVDCodecUtils.h"
#include "DVDDemuxers/DVDDemux.h"
#include "DVDDemuxers/DVDDemuxCC.h"
#include "DVDDemuxers/DVDDemuxFFmpeg.h"
#include "DVDDemuxers/DVDDemuxUtils.h"
#include "DVDDemuxers/DVDDemuxVobsub.h"
#include "DVDDemuxers/DVDFactoryDemuxer.h"
#include "DVDInputStreams/DVDFactoryInputStream.h"
#include "DVDInputStreams/DVDInputStream.h"
#if defined(HAVE_LIBBLURAY)
#include "DVDInputStreams/DVDInputStreamBluray.h"
#endif
#include "DVDInputStreams/DVDInputStreamNavigator.h"
#include "DVDInputStreams/InputStreamAddon.h"
#include "DVDInputStreams/InputStreamPVRBase.h"
#include "DVDMessage.h"
#include "FileItem.h"
#include "GUIUserMessages.h"
#include "LangInfo.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "URL.h"
#include "utils/AMLUtils.h"
#include "Util.h"
#include "VideoPlayerAudio.h"
#include "VideoPlayerRadioRDS.h"
#include "VideoPlayerVideo.h"
#include "StartupRestartSeek.h"
#include "application/Application.h"
#include "cores/DataCacheCore.h"
#include "cores/AudioEngine/Utils/AEStartupPrime.h"
#include "cores/EdlEdit.h"
#include "cores/FFmpeg.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/File.h"
#include "dialogs/GUIDialogExtendedProgressBar.h"
#include "guilib/GUIComponent.h"
#include "guilib/GUIWindowManager.h"
#include "guilib/LocalizeStrings.h"
#include "guilib/StereoscopicsManager.h"
#include "input/actions/Action.h"
#include "input/actions/ActionIDs.h"
#include "interfaces/AnnouncementManager.h"
#include "messaging/ApplicationMessenger.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SingleLock.h"
#include "utils/AMLUtils.h"
#include "utils/PM4KStartup.h"
#include "utils/DetectorAdmission.h"
#include "utils/FontUtils.h"
#include "utils/JobManager.h"
#include "utils/LangCodeExpander.h"
#include "utils/MathUtils.h"
#include "utils/ScopeGuard.h"
#include "utils/StreamDetails.h"
#include "utils/StreamUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/Variant.h"
#include "utils/log.h"
#include "video/Bookmark.h"
#include "video/VideoInfoTag.h"
#include "windowing/WinSystem.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <utility>

using namespace std::chrono_literals;

namespace
{
// Startup handoff re-prime bookkeeping, kept file-local so the experiment needs no
// header change. A display modeset shortly after the startup hold was armed reopens
// the HDMI sink and discards the prime, so the hold is armed again on display reset.
// The window opens at the first hold of a file and is not renewed by re-arms, so a
// display that keeps resetting cannot restart playback indefinitely.
constexpr auto STARTUP_REPRIME_WINDOW = std::chrono::seconds(6);
constexpr int STARTUP_RESTART_MAX = 2;
std::mutex g_startupReprimeMutex;
const void* g_startupReprimeOwner = nullptr;
bool g_startupReprimePending = false;
// Player-thread facts captured when the hold is armed; the display callbacks run on
// another thread and must not read player state.
bool g_startupReprimeCanRestart = false;
// The sink reopen also discards the native audio already queued behind the prime, so
// playback restarts from the held startup position instead of re-priming in place.
int64_t g_startupRestartTime = -1;
// Per-file restart window, reset only when a file is opened.
const void* g_startupWindowOwner = nullptr;
std::chrono::steady_clock::time_point g_startupWindowStart;
int g_startupRestarts = 0;
// The restart seek message itself: only that seek, once executed, re-runs startup.
CStartupRestartSeek g_startupRestart;
// Player thread only: set across the restart seek's FlushBuffers call, or carried
// with that flush while it is deferred behind a pending lifecycle.
const void* g_startupRestartFlush = nullptr;
const void* g_startupRestartDeferred = nullptr;
// Display reset with a restart keeps the clock paused until the player thread handles
// the next seek or flush, so frames from the old position are not shown first. A new
// display loss takes the pause over, so a late release cannot resume a newer hold.
const void* g_startupRestartClockHeld = nullptr;

void ReleaseStartupRestartClock(const void* owner, CDVDClock& clock)
{
  // The unpause stays under the mutex so it cannot interleave with a newer hold.
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  if (g_startupRestartClockHeld != owner)
    return;
  g_startupRestartClockHeld = nullptr;
  clock.Pause(false);
}

// With the startup prime on, keep the buffering screen up instead of a frozen
// first picture until the startup handoff decides; an armed hold then keeps it
// up until audio and video start together.
void HoldStartupPresentation(CDVDClock& clock)
{
  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME))
    clock.HoldStartupPresentation(10.0);
}

void ClearStartupReprime(const void* owner)
{
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  if (g_startupReprimeOwner == owner)
  {
    g_startupReprimeOwner = nullptr;
    g_startupReprimePending = false;
    g_startupRestartTime = -1;
  }
  // A display reset that read the cleared state must not queue a restart afterwards.
  g_startupRestart.Invalidate(owner);
}

void ResetStartupWindow(const void* owner)
{
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  if (g_startupReprimeOwner == owner)
  {
    g_startupReprimeOwner = nullptr;
    g_startupReprimePending = false;
    g_startupRestartTime = -1;
  }
  g_startupWindowOwner = owner;
  g_startupWindowStart = {};
  g_startupRestarts = 0;
  g_startupRestart.Reset(owner);
  if (g_startupRestartFlush == owner)
    g_startupRestartFlush = nullptr;
  if (g_startupRestartDeferred == owner)
    g_startupRestartDeferred = nullptr;
}

CStartupRestartSeek::Take TakeStartupRestartMsg(const void* msg)
{
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  return g_startupRestart.TakeMsg(msg);
}

void CancelStartupRestartSeek(const void* owner)
{
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  g_startupRestart.OnFlush(owner);
}

// Requires g_startupReprimeMutex. The queued restart is excluded by message identity under
// the queue lock, so a restart the player has already popped is not subtracted.
CVideoSeekQueueState SeekQueueStateLocked(const void* owner, CDVDMessageQueue& messenger)
{
  CVideoSeekQueueState state;
  state.userTimeSeeks = messenger.GetUserTimeSeekCount(g_startupRestart.Excluded(owner));
  state.userChapterSeeks = messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK_CHAPTER);
  return state;
}
} // namespace

//------------------------------------------------------------------------------
// selection streams
//------------------------------------------------------------------------------

#define PREDICATE_RETURN(lh, rh) \
  do { \
    if((lh) != (rh)) \
      return (lh) > (rh); \
  } while(0)

static const std::string& GetPreferredSubtitleLanguage(const std::string& setting)
{
  // Only "User interface language" requests the UI fallback. Original and
  // forced-only still use the preferred or playing audio language.
  return g_langInfo.GetSubtitleLanguage(StringUtils::EqualsNoCase(setting, "default"));
}

class PredicateSubtitleFilter
{
private:
  // Played audio language,
  // may differ from the language setting if the movie does not provide it the desired language
  std::string m_playedAudioLang;
  std::string m_subLang;
  bool m_isPrefOriginal;
  bool m_isPrefForced;
  bool m_isPrefHearingImp;
  bool m_isSubNone;
  int m_subStream;

public:
  /*
   * \brief The class' operator() decides if the given (subtitle) SelectionStream can match user settings, so relevant.
   *        If the subtitle is relevant "false" is returned.
   */
  explicit PredicateSubtitleFilter(const std::string& lang, int subStream)
    : m_playedAudioLang(lang), m_subStream(subStream)
  {
    auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    const std::string subLangSetting =
        settings->GetString(CSettings::SETTING_LOCALE_SUBTITLELANGUAGE);

    m_isSubNone = StringUtils::EqualsNoCase(subLangSetting, "none");
    m_isPrefOriginal = StringUtils::EqualsNoCase(subLangSetting, "original");
    m_isPrefForced = StringUtils::EqualsNoCase(subLangSetting, "forced_only");
    m_isPrefHearingImp = settings->GetBool(CSettings::SETTING_ACCESSIBILITY_SUBHEARING);

    m_subLang = GetPreferredSubtitleLanguage(subLangSetting);
    if (m_subLang.empty()) // No language set (due to none, original, forced_only settings)
    {
      m_subLang = g_langInfo.GetAudioLanguage(false);
      if (m_subLang.empty()) // No language set (due to default, original, mediadefault settings)
        m_subLang = m_playedAudioLang;
    }

    // Dont allow "forced" setting to be combined with "impaired" setting
    if (m_isPrefHearingImp && m_isPrefForced)
      m_isPrefForced = false;
  };

  bool operator()(const SelectionStream& ss) const
  {
    if (ss.type_index == m_subStream)
      return false;

    if (m_isSubNone)
      return true;

    const bool isExternal = STREAM_SOURCE_MASK(ss.source) == STREAM_SOURCE_DEMUX_SUB ||
                            STREAM_SOURCE_MASK(ss.source) == STREAM_SOURCE_TEXT;
    const bool isCC = STREAM_SOURCE_MASK(ss.source) == STREAM_SOURCE_VIDEOMUX;

    // External subtitles with unknown language always allow it
    if (isExternal && (ss.language.empty() || ss.language == "und"))
    {
      return false;
    }

    const bool isSameSubLang = g_LangCodeExpander.CompareISO639Codes(ss.language, m_subLang);

    if (m_isPrefHearingImp)
    {
      const int checkFlags = FLAG_ORIGINAL | FLAG_HEARING_IMPAIRED;
      if ((ss.flags & checkFlags) == checkFlags)
        return false;

      // to consider CC streams may not have the language code
      if ((ss.flags & StreamFlags::FLAG_HEARING_IMPAIRED) &&
          (isSameSubLang || (isCC && (ss.language.empty() || ss.language == "und"))))
      {
        return false;
      }
      // fallback to regular subtitles
      if (isSameSubLang && (ss.flags & FLAG_FORCED) == 0)
        return false;

      return true;
    }

    // Forced tracks remain eligible in the requested language, including when
    // regular subtitles are disabled. A default flag must not bypass that language.
    if (ss.flags & FLAG_FORCED)
      return !isSameSubLang;

    if (m_isPrefOriginal)
    {
      // Preserve container-authored defaults, even for a translated subtitle.
      if (ss.flags & (FLAG_ORIGINAL | FLAG_DEFAULT))
        return false;

      // Do not enable unflagged embedded tracks just because the audio matches.
      // External subtitles and CC retain their language-based fallback below.
      if (!isExternal && !isCC)
        return true;
    }
    else if (m_isPrefForced)
    {
      return true;
    }

    // Regular external/CC subtitles and explicit subtitle-language preferences.
    if ((isSameSubLang || (isCC && (ss.language.empty() || ss.language == "und"))) &&
        (ss.flags & FLAG_FORCED) == 0 && (ss.flags & FLAG_HEARING_IMPAIRED) == 0)
    {
      return false;
    }

    return true;
  }
};

class PredicateAudioFilter
{
private:
  int currentAudioStream;
  bool preferStereo;
public:
  explicit PredicateAudioFilter(int audioStream, bool preferStereo)
    : currentAudioStream(audioStream)
    , preferStereo(preferStereo)
  {
  };
  bool operator()(const SelectionStream& lh, const SelectionStream& rh)
  {
    PREDICATE_RETURN(lh.type_index == currentAudioStream
                     , rh.type_index == currentAudioStream);

    const std::shared_ptr<CSettings> settings = CServiceBroker::GetSettingsComponent()->GetSettings();

    if (!StringUtils::EqualsNoCase(settings->GetString(CSettings::SETTING_LOCALE_AUDIOLANGUAGE), "mediadefault"))
    {
      if (!StringUtils::EqualsNoCase(settings->GetString(CSettings::SETTING_LOCALE_AUDIOLANGUAGE), "original"))
      {
        std::string audio_language = g_langInfo.GetAudioLanguage(true);
        PREDICATE_RETURN(g_LangCodeExpander.CompareISO639Codes(audio_language, lh.language)
          , g_LangCodeExpander.CompareISO639Codes(audio_language, rh.language));
      }
      else
      {
        PREDICATE_RETURN(lh.flags & StreamFlags::FLAG_ORIGINAL,
          rh.flags & StreamFlags::FLAG_ORIGINAL);
      }

      bool hearingimp = settings->GetBool(CSettings::SETTING_ACCESSIBILITY_AUDIOHEARING);
      PREDICATE_RETURN(!hearingimp ? !(lh.flags & StreamFlags::FLAG_HEARING_IMPAIRED) : lh.flags & StreamFlags::FLAG_HEARING_IMPAIRED
                       , !hearingimp ? !(rh.flags & StreamFlags::FLAG_HEARING_IMPAIRED) : rh.flags & StreamFlags::FLAG_HEARING_IMPAIRED);

      bool visualimp = settings->GetBool(CSettings::SETTING_ACCESSIBILITY_AUDIOVISUAL);
      PREDICATE_RETURN(!visualimp ? !(lh.flags & StreamFlags::FLAG_VISUAL_IMPAIRED) : lh.flags & StreamFlags::FLAG_VISUAL_IMPAIRED
                       , !visualimp ? !(rh.flags & StreamFlags::FLAG_VISUAL_IMPAIRED) : rh.flags & StreamFlags::FLAG_VISUAL_IMPAIRED);
    }

    if (settings->GetBool(CSettings::SETTING_VIDEOPLAYER_PREFERDEFAULTFLAG))
    {
      PREDICATE_RETURN(lh.flags & StreamFlags::FLAG_DEFAULT,
                       rh.flags & StreamFlags::FLAG_DEFAULT);
    }

    if (preferStereo)
      PREDICATE_RETURN(lh.channels == 2,
                       rh.channels == 2);
    else
      PREDICATE_RETURN(lh.channels,
                       rh.channels);

    PREDICATE_RETURN(StreamUtils::GetCodecPriority(lh.codec),
                     StreamUtils::GetCodecPriority(rh.codec));

    PREDICATE_RETURN(lh.flags & StreamFlags::FLAG_DEFAULT,
                     rh.flags & StreamFlags::FLAG_DEFAULT);
    return false;
  };
};

/*
 * \brief The class' operator() decides if the given (subtitle) SelectionStream lh is 'better than'
 *        the given (subtitle) SelectionStream rh.
 *        If lh is 'better than' rh the return value is true, false otherwise.
 *        The priority sequence is exactly as shown by the code sequence of the operator() method.
 *
 *        "Original" preserves container-default selection. Other language preferences
 *        use the default flag to choose between matching tracks. After saved and
 *        external-track preferences, the selected language can prefer forced
 *        subtitles while still allowing regular tracks as a fallback.
 */
class PredicateSubtitlePriority
{
private:
  std::string m_playedAudioLang;
  std::string m_subLang;
  bool m_isPrefOriginal;
  bool m_isPrefForced;
  bool m_isPrefHearingImp;
  bool m_preferForced;
  PredicateSubtitleFilter m_filter;
  int m_subStream;

public:
  explicit PredicateSubtitlePriority(const std::string& lang, int stream, bool subtitlesOn)
    : m_playedAudioLang(lang), m_filter(lang, stream), m_subStream(stream)
  {
    auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
    const std::string subLangSetting =
        settings->GetString(CSettings::SETTING_LOCALE_SUBTITLELANGUAGE);

    m_isPrefOriginal = StringUtils::EqualsNoCase(subLangSetting, "original");
    m_isPrefForced = StringUtils::EqualsNoCase(subLangSetting, "forced_only");
    m_isPrefHearingImp = settings->GetBool(CSettings::SETTING_ACCESSIBILITY_SUBHEARING);

    m_subLang = GetPreferredSubtitleLanguage(subLangSetting);
    // Apply the opt-in to a named language or the UI language before audio fallback.
    // Keep forced_only separate because it also excludes regular tracks.
    const bool preferForcedInLanguage =
        !m_subLang.empty() && settings->GetBool(CSettings::SETTING_VIDEOPLAYER_PREFERFORCEDSUBTITLES);
    m_preferForced = !m_isPrefHearingImp &&
                     (m_isPrefOriginal || m_isPrefForced || !subtitlesOn || preferForcedInLanguage);
    if (m_subLang.empty())
    {
      m_subLang = g_langInfo.GetAudioLanguage(false);
      if (m_subLang.empty()) // No language set (due to default, original, mediadefault settings)
        m_subLang = m_playedAudioLang;
    }

    // Dont allow "forced" setting to be combined with "impaired" setting
    if (m_isPrefHearingImp && m_isPrefForced)
      m_isPrefForced = false;
  };

  // \brief Check if a stream can match the user settings
  bool relevant(const SelectionStream& ss) const { return !m_filter(ss); }

  bool operator()(const SelectionStream& lh, const SelectionStream& rh) const
  {
    PREDICATE_RETURN(lh.type_index == m_subStream, rh.type_index == m_subStream);

    // An ineligible track must not hide a usable internal/default/forced subtitle.
    PREDICATE_RETURN(relevant(lh), relevant(rh));

    const bool isLexternal = STREAM_SOURCE_MASK(lh.source) == STREAM_SOURCE_DEMUX_SUB ||
                             STREAM_SOURCE_MASK(lh.source) == STREAM_SOURCE_TEXT;
    const bool isRexternal = STREAM_SOURCE_MASK(rh.source) == STREAM_SOURCE_DEMUX_SUB ||
                             STREAM_SOURCE_MASK(rh.source) == STREAM_SOURCE_TEXT;

    // Prefer external subtitles among equally relevant tracks.
    PREDICATE_RETURN(isLexternal, isRexternal);

    const bool isLSameSubLang = g_LangCodeExpander.CompareISO639Codes(lh.language, m_subLang);
    const bool isRSameSubLang = g_LangCodeExpander.CompareISO639Codes(rh.language, m_subLang);

    // "is included" is used to not consider forced and impaired
    const bool isLincluded =
        (lh.flags & FLAG_FORCED) == 0 && (lh.flags & FLAG_HEARING_IMPAIRED) == 0;
    const bool isRincluded =
        (rh.flags & FLAG_FORCED) == 0 && (rh.flags & FLAG_HEARING_IMPAIRED) == 0;

    if (m_isPrefHearingImp)
    {
      if (m_isPrefOriginal)
      {
        int checkFlags = FLAG_ORIGINAL | FLAG_HEARING_IMPAIRED | FLAG_DEFAULT;
        PREDICATE_RETURN((lh.flags & checkFlags) == checkFlags,
                         (rh.flags & checkFlags) == checkFlags);

        checkFlags = FLAG_ORIGINAL | FLAG_HEARING_IMPAIRED;
        PREDICATE_RETURN((lh.flags & checkFlags) == checkFlags,
                         (rh.flags & checkFlags) == checkFlags);
      }

      int checkFlags = FLAG_HEARING_IMPAIRED | FLAG_DEFAULT;
      PREDICATE_RETURN((lh.flags & checkFlags) == checkFlags && isLSameSubLang,
                       (rh.flags & checkFlags) == checkFlags && isRSameSubLang);

      checkFlags = FLAG_HEARING_IMPAIRED;
      PREDICATE_RETURN((lh.flags & checkFlags) == checkFlags && isLSameSubLang,
                       (rh.flags & checkFlags) == checkFlags && isRSameSubLang);
    }

    if (m_preferForced)
    {
      const int checkFlags = FLAG_FORCED | FLAG_DEFAULT;
      PREDICATE_RETURN((lh.flags & checkFlags) == checkFlags && isLSameSubLang,
                       (rh.flags & checkFlags) == checkFlags && isRSameSubLang);
      PREDICATE_RETURN((lh.flags & FLAG_FORCED) && isLSameSubLang,
                       (rh.flags & FLAG_FORCED) && isRSameSubLang);
    }

    if (m_isPrefOriginal)
    {
      // Container defaults may describe translations or SDH tracks. Keep them
      // ahead of unflagged/original-only tracks, after accessibility preferences.
      const bool isLDefault = (lh.flags & FLAG_DEFAULT) && !(lh.flags & FLAG_FORCED);
      const bool isRDefault = (rh.flags & FLAG_DEFAULT) && !(rh.flags & FLAG_FORCED);
      PREDICATE_RETURN(isLDefault && isLSameSubLang, isRDefault && isRSameSubLang);
      PREDICATE_RETURN(isLDefault, isRDefault);

      // try find original (default) in audio language
      const int checkFlags = FLAG_ORIGINAL | FLAG_DEFAULT;
      PREDICATE_RETURN(isLincluded && (lh.flags & checkFlags) == checkFlags && isLSameSubLang,
                       isRincluded && (rh.flags & checkFlags) == checkFlags && isRSameSubLang);

      // try find original in audio language
      PREDICATE_RETURN(isLincluded && (lh.flags & FLAG_ORIGINAL) && isLSameSubLang,
                       isRincluded && (rh.flags & FLAG_ORIGINAL) && isRSameSubLang);

      // try find original (default) with any language
      PREDICATE_RETURN(isLincluded && (lh.flags & checkFlags) == checkFlags,
                       isRincluded && (rh.flags & checkFlags) == checkFlags);

      // try find original with any language
      PREDICATE_RETURN(isLincluded && (lh.flags & FLAG_ORIGINAL),
                       isRincluded && (rh.flags & FLAG_ORIGINAL));
    }

    // try find regular (default)
    PREDICATE_RETURN(isLincluded && lh.flags & FLAG_DEFAULT && isLSameSubLang,
                     isRincluded && rh.flags & FLAG_DEFAULT && isRSameSubLang);
    // try find regular
    PREDICATE_RETURN(isLincluded && isLSameSubLang, isRincluded && isRSameSubLang);

    // if all previous conditions do not match, allow fallback to "unknown" language
    if (!m_isPrefForced)
    {
      PREDICATE_RETURN(isLincluded && (lh.language.empty() || lh.language == "und"),
                       isRincluded && (rh.language.empty() || rh.language == "und"));
    }

    return false;
  }
};

class PredicateVideoFilter
{
private:
  int currentVideoStream;
public:
  explicit PredicateVideoFilter(int videoStream) : currentVideoStream(videoStream)
  {
  };
  bool operator()(const SelectionStream& lh, const SelectionStream& rh)
  {
    PREDICATE_RETURN(lh.type_index == currentVideoStream,
                     rh.type_index == currentVideoStream);

    PREDICATE_RETURN(lh.flags & StreamFlags::FLAG_DEFAULT,
                     rh.flags & StreamFlags::FLAG_DEFAULT);
    return false;
  }
};

void CSelectionStreams::Clear(StreamType type, StreamSource source)
{
  auto new_end = std::remove_if(m_Streams.begin(), m_Streams.end(),
                                [type, source](const SelectionStream &stream)
                                {
                                  return (type == STREAM_NONE || stream.type == type) &&
                                  (source == 0 || stream.source == source);
                                });
  m_Streams.erase(new_end, m_Streams.end());
  if (type == STREAM_NONE || type == STREAM_SUBTITLE)
    ReindexSubtitles();
}

void CSelectionStreams::ReindexSubtitles()
{
  int index = 0;
  for (auto& stream : m_Streams)
  {
    if (stream.type == STREAM_SUBTITLE)
      stream.type_index = index++;
  }
}

SelectionStream& CSelectionStreams::Get(StreamType type, int index)
{
  return const_cast<SelectionStream&>(std::as_const(*this).Get(type, index));
}

const SelectionStream& CSelectionStreams::Get(StreamType type, int index) const
{
  int count = -1;
  for (size_t i = 0; i < m_Streams.size(); ++i)
  {
    if (m_Streams[i].type != type)
      continue;
    count++;
    if (count == index)
      return m_Streams[i];
  }
  return m_invalid;
}

std::vector<SelectionStream> CSelectionStreams::Get(StreamType type)
{
  std::vector<SelectionStream> streams;
  std::copy_if(m_Streams.begin(), m_Streams.end(), std::back_inserter(streams),
               [type](const SelectionStream &stream)
               {
                 return stream.type == type;
               });
  return streams;
}

bool CSelectionStreams::Get(StreamType type, StreamFlags flag, SelectionStream& out)
{
  for(size_t i=0;i<m_Streams.size();i++)
  {
    if(m_Streams[i].type != type)
      continue;
    if((m_Streams[i].flags & flag) != flag)
      continue;
    out = m_Streams[i];
    return true;
  }
  return false;
}

int CSelectionStreams::TypeIndexOf(StreamType type, int source, int64_t demuxerId, int id) const
{
  if (id < 0)
    return -1;

  auto it = std::find_if(m_Streams.begin(), m_Streams.end(),
    [&](const SelectionStream& stream) {return stream.type == type
    && stream.source == source && stream.id == id
    && stream.demuxerId == demuxerId;});

  if (it != m_Streams.end())
    return it->type_index;
  else
    return -1;
}

int CSelectionStreams::Source(StreamSource source, const std::string& filename)
{
  int index = source - 1;
  for (size_t i=0; i<m_Streams.size(); i++)
  {
    SelectionStream &s = m_Streams[i];
    if (STREAM_SOURCE_MASK(s.source) != source)
      continue;
    // if it already exists, return same
    if (s.filename == filename)
      return s.source;
    if (index < s.source)
      index = s.source;
  }
  // return next index
  return index + 1;
}

SubtitleIdentity SelectionStream::GetSubtitleIdentity() const
{
  const auto kind = STREAM_SOURCE_MASK(source);
  const bool external = kind == STREAM_SOURCE_TEXT || kind == STREAM_SOURCE_DEMUX_SUB;
  SubtitleIdentity identity{external, {}, {}};
  // Runtime addon attachments have no rediscoverable file on the next open.
  if (external && !isFileSidecar)
    return identity;

  if (!external)
    identity.forced = (flags & StreamFlags::FLAG_FORCED) != 0;

  // Stream registration already converts subtitle languages to ISO 639-2/B.
  if (!StringUtils::EqualsNoCase(language, "und"))
    identity.language = language;

  if (external && filename.find_first_of("?#|") == std::string::npos &&
      (!URIUtils::IsURL(filename) || URIUtils::IsSmb(filename) || URIUtils::IsNfs(filename) ||
       URIUtils::IsProtocol(filename, "file")))
    identity.filename = URIUtils::GetFileName(filename);
  return identity;
}

int CSelectionStreams::ResolveSubtitle(const SubtitleIdentity& identity) const
{
  int exactIndex = -1, exactMatches = 0;
  int languageIndex = -1, languageMatches = 0;
  for (const auto& stream : m_Streams)
  {
    if (stream.type != STREAM_SUBTITLE)
      continue;
    const auto candidate = stream.GetSubtitleIdentity();
    if (candidate.external != identity.external ||
        (identity.forced.has_value() && candidate.forced != identity.forced) ||
        !StringUtils::EqualsNoCase(candidate.language, identity.language))
      continue;

    if (!identity.language.empty())
    {
      languageIndex = stream.type_index;
      ++languageMatches;
    }
    if (!identity.filename.empty() && candidate.filename == identity.filename)
    {
      exactIndex = stream.type_index;
      ++exactMatches;
    }
  }
  if (exactMatches == 1)
    return exactIndex;
  return languageMatches == 1 ? languageIndex : -1;
}

bool CSelectionStreams::OrderDownloadedSubtitles(const std::vector<std::string>& files,
                                                 const SelectionStream& downloaded)
{
  if (std::find(files.begin(), files.end(), downloaded.filename) == files.end())
    return false;

  // Re-downloading VobSub or PGS opens a new demuxer for the same file.
  if (STREAM_SOURCE_MASK(downloaded.source) == STREAM_SOURCE_DEMUX_SUB)
  {
    m_Streams.erase(std::remove_if(m_Streams.begin(), m_Streams.end(),
                                   [&](const auto& stream)
                                   {
                                     return stream.type == STREAM_SUBTITLE &&
                                            stream.source == downloaded.source &&
                                            stream.demuxerId != downloaded.demuxerId;
                                   }),
                    m_Streams.end());
  }

  // Match startup registration: scanned sidecars in discovery order, then embedded tracks.
  auto next = m_Streams.begin();
  for (const auto& path : files)
  {
    next = std::stable_partition(
        next, m_Streams.end(),
        [&](const SelectionStream& stream)
        {
          const auto source = STREAM_SOURCE_MASK(stream.source);
          return stream.type == STREAM_SUBTITLE && stream.filename == path &&
                 (source == STREAM_SOURCE_TEXT || source == STREAM_SOURCE_DEMUX_SUB);
        });
  }
  ReindexSubtitles();
  return true;
}

void CSelectionStreams::Update(SelectionStream& s)
{
  int index = TypeIndexOf(s.type, s.source, s.demuxerId, s.id);
  if(index >= 0)
  {
    SelectionStream& o = Get(s.type, index);
    s.type_index = o.type_index;
    s.isFileSidecar = s.isFileSidecar || o.isFileSidecar;
    o = s;
  }
  else
  {
    s.type_index = CountType(s.type);
    m_Streams.push_back(s);
  }
}

void CSelectionStreams::Update(const std::shared_ptr<CDVDInputStream>& input,
                               CDVDDemux* demuxer,
                               const std::string& filename2)
{
  if(input && input->IsStreamType(DVDSTREAM_TYPE_DVD))
  {
    std::shared_ptr<CDVDInputStreamNavigator> nav = std::static_pointer_cast<CDVDInputStreamNavigator>(input);
    std::string filename = nav->GetFileName();
    int source = Source(STREAM_SOURCE_NAV, filename);

    std::vector<CDemuxStream*> demuxStreams;
    if (demuxer)
      demuxStreams = demuxer->GetStreams();

    int count;
    count = nav->GetAudioStreamCount();
    for(int i=0;i<count;i++)
    {
      const auto stream =
          std::find_if(demuxStreams.begin(), demuxStreams.end(),
                       [i](const auto& stream)
                       { return stream->type == STREAM_AUDIO && stream->dvdNavId == i; });
      CDemuxStreamAudio* aStream =
          (stream != demuxStreams.end()) ? static_cast<CDemuxStreamAudio*>(*stream) : nullptr;

      SelectionStream s;
      s.source   = source;
      s.type     = STREAM_AUDIO;
      s.id       = i;
      s.flags    = StreamFlags::FLAG_NONE;
      s.filename = filename;

      AudioStreamInfo info = nav->GetAudioStreamInfo(i);
      s.name     = info.name;
      s.codec    = info.codecName;
      // additional/more reliable info from ffmpeg than IFO nav data
      if (aStream)
      {
        s.codecDesc = aStream->GetStreamType();
        s.channels = aStream->iChannels;
        s.channelLayout = StreamUtils::GetAudioLayoutName(aStream->iChannelLayout);
        s.samplerate = aStream->iSampleRate;
        s.bitrate = aStream->iBitRate;
      }
      else
      {
        s.codecDesc = info.codecDesc;
        s.channels = info.channels;
        s.channelLayout = info.channelLayout;
        s.samplerate = info.samplerate;
      }
      s.language = g_LangCodeExpander.ConvertToISO6392B(info.language);
      s.flags = info.flags;
      Update(s);
    }

    count = nav->GetSubTitleStreamCount();
    for(int i=0;i<count;i++)
    {
      SelectionStream s;
      s.source   = source;
      s.type     = STREAM_SUBTITLE;
      s.id       = i;
      s.filename = filename;
      s.channels = 0;

      SubtitleStreamInfo info = nav->GetSubtitleStreamInfo(i);
      s.name     = info.name;
      s.flags = info.flags;
      s.language = g_LangCodeExpander.ConvertToISO6392B(info.language);
      Update(s);
    }

    VideoStreamInfo info = nav->GetVideoStreamInfo();
    for (int i = 1; i <= info.angles; i++)
    {
      SelectionStream s;
      s.source = source;
      s.type = STREAM_VIDEO;
      s.id = i;
      s.flags = StreamFlags::FLAG_NONE;
      s.filename = filename;
      s.channels = 0;
      s.aspect_ratio = info.videoAspectRatio;
      s.width = info.width;
      s.height = info.height;
      s.codec = info.codecName;
      s.name = StringUtils::Format("{} {}", g_localizeStrings.Get(38032), i);
      Update(s);
    }
  }
  else if(demuxer)
  {
    std::string filename = demuxer->GetFileName();
    int source;
    if(input) /* hack to know this is sub decoder */
      source = Source(STREAM_SOURCE_DEMUX, filename);
    else if (!filename2.empty())
      source = Source(STREAM_SOURCE_DEMUX_SUB, filename);
    else
      source = Source(STREAM_SOURCE_VIDEOMUX, filename);

    for (auto stream : demuxer->GetStreams())
    {
      /* skip streams with no type */
      if (stream->type == STREAM_NONE)
        continue;
      /* make sure stream is marked with right source */
      stream->source = source;

      SelectionStream s;
      s.source   = source;
      s.type     = stream->type;
      s.id       = stream->uniqueId;
      s.demuxerId = stream->demuxerId;
      s.language = g_LangCodeExpander.ConvertToISO6392B(stream->language);
      s.flags    = stream->flags;
      s.filename = demuxer->GetFileName();
      s.filename2 = filename2;
      s.name = stream->GetStreamName();
      s.codec    = demuxer->GetStreamCodecName(stream->demuxerId, stream->uniqueId);
      s.channels = 0; // Default to 0. Overwrite if STREAM_AUDIO below.
      if(stream->type == STREAM_VIDEO)
      {
        CDemuxStreamVideo* vstream = static_cast<CDemuxStreamVideo*>(stream);
        s.width = vstream->iWidth;
        s.height = vstream->iHeight;
        s.aspect_ratio = vstream->fAspect;
        s.stereo_mode = vstream->stereo_mode;
        s.bitrate = vstream->iBitRate;
        s.hdrType = vstream->hdr_type;
      }
      if(stream->type == STREAM_AUDIO)
      {
        auto* audio = static_cast<CDemuxStreamAudio*>(stream);
        s.codecDesc = audio->GetStreamType();
        s.channels = audio->iChannels;
        s.channelLayout = StreamUtils::GetAudioLayoutName(audio->iChannelLayout);
        s.samplerate = audio->iSampleRate;
        s.bitrate = audio->iBitRate;
      }
      Update(s);
    }
  }
  CServiceBroker::GetDataCacheCore().SignalAudioInfoChange();
  CServiceBroker::GetDataCacheCore().SignalVideoInfoChange();
  CServiceBroker::GetDataCacheCore().SignalSubtitleInfoChange();
}

void CSelectionStreams::Update(const std::shared_ptr<CDVDInputStream>& input, CDVDDemux* demuxer)
{
  Update(input, demuxer, "");
}

int CSelectionStreams::CountTypeOfSource(StreamType type, StreamSource source) const
{
  return std::count_if(m_Streams.begin(), m_Streams.end(),
    [&](const SelectionStream& stream) {return (stream.type == type) && (stream.source == source);});
}

int CSelectionStreams::CountType(StreamType type) const
{
  return std::count_if(m_Streams.begin(), m_Streams.end(),
                       [&](const SelectionStream& stream) { return stream.type == type; });
}

//------------------------------------------------------------------------------
// main class
//------------------------------------------------------------------------------

void CVideoPlayer::SetAVChange(std::string from)
{
  CLog::Log(LOGINFO, "VideoPlayer::SetAVChange true [{}]", from);
  if (CServiceBroker::GetDataCacheCore().GetAVChange()) return; // already set, do not allow set again until done.

  CServiceBroker::GetDataCacheCore().SetAVChange(true);
  CServiceBroker::GetDataCacheCore().SetAVChangeExtended(true);

  unsigned int timeout(CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_guiAVChangeFlagTimeout);

  // Schedule set to false after the configured timeout in advanced settings - user can dial-in as preferred.
  CServiceBroker::GetJobManager()->Submit([this, from, timeout]() {
      usleep(timeout * 1000 * 1000);
      CServiceBroker::GetDataCacheCore().SetAVChange(false);
      CLog::Log(LOGINFO, "VideoPlayer::SetAVChange false [{}] after [{}] seconds", from, timeout);
      usleep(2 * 1000 * 1000);
      CServiceBroker::GetDataCacheCore().SetAVChangeExtended(false);
  });
}

void CVideoPlayer::CreatePlayers()
{
  if (m_players_created)
    return;

  m_VideoPlayerVideo = new CVideoPlayerVideo(&m_clock, &m_overlayContainer, m_messenger, m_renderManager, *m_processInfo, m_messageQueueTimeSize);
  m_VideoPlayerAudio = new CVideoPlayerAudio(&m_clock, m_messenger, m_renderManager, *m_processInfo, m_messageQueueTimeSize);
  m_VideoPlayerSubtitle = new CVideoPlayerSubtitle(&m_overlayContainer, *m_processInfo);
  m_VideoPlayerTeletext = new CDVDTeletextData(*m_processInfo);
  m_VideoPlayerRadioRDS = new CDVDRadioRDSData(*m_processInfo);
  m_VideoPlayerAudioID3 = std::make_unique<CVideoPlayerAudioID3>(*m_processInfo);
  m_players_created = true;
}

void CVideoPlayer::DestroyPlayers()
{
  if (!m_players_created)
    return;

  delete m_VideoPlayerVideo;
  delete m_VideoPlayerAudio;
  delete m_VideoPlayerSubtitle;
  delete m_VideoPlayerTeletext;
  delete m_VideoPlayerRadioRDS;
  m_VideoPlayerAudioID3.reset();

  m_players_created = false;
}

CVideoPlayer::CVideoPlayer(IPlayerCallback& callback)
  : IPlayer(callback),
    CThread("VideoPlayer"),
    m_CurrentAudio(STREAM_AUDIO, VideoPlayer_AUDIO),
    m_CurrentVideo(STREAM_VIDEO, VideoPlayer_VIDEO),
    m_CurrentSubtitle(STREAM_SUBTITLE, VideoPlayer_SUBTITLE),
    m_CurrentTeletext(STREAM_TELETEXT, VideoPlayer_TELETEXT),
    m_CurrentRadioRDS(STREAM_RADIO_RDS, VideoPlayer_RDS),
    m_CurrentAudioID3(STREAM_AUDIO_ID3, VideoPlayer_ID3),
    m_messenger("player"),
    m_outboundEvents(std::make_unique<CJobQueue>(false, 1, CJob::PRIORITY_NORMAL)),
    m_pInputStream(nullptr),
    m_pDemuxer(nullptr),
    m_pSubtitleDemuxer(nullptr),
    m_pCCDemuxer(nullptr),
    m_renderManager(m_clock, this)
{
  m_players_created = false;

  m_dvd.Clear();
  m_State.Clear();

  m_bAbortRequest = false;
  m_offset_pts = 0.0;
  m_demuxSeekBasePts = DVD_NOPTS_VALUE;
  m_playlistAnchor = -1;
  m_playSpeed = DVD_PLAYSPEED_NORMAL;
  m_streamPlayerSpeed = DVD_PLAYSPEED_NORMAL;
  m_caching = CACHESTATE_DONE;
  m_HasVideo = false;
  m_HasAudio = false;
  m_UpdateStreamDetails = false;
  
  m_messageQueueTimeSize = 16;

  m_SkipCommercials = true;

  m_processInfo.reset(CProcessInfo::CreateInstance());
  m_renderManager.SetProcessInfoLifetime(m_processInfo);
  // if we have a gui, register the cache
  m_processInfo->SetDataCache(&CServiceBroker::GetDataCacheCore());
  m_processInfo->SetSpeed(1.0);
  m_processInfo->SetTempo(1.0);
  m_processInfo->SetFrameAdvance(false);

#if defined(HAS_LIBAMCODEC)
  // Explicit local opt-in. No file probes on the player workers.
  if (PLAYBACK_DIAGNOSTICS::Enabled() &&
      XFILE::CFile::Exists("special://temp/p3i-sync-trace", false))
    m_clock.EnableSyncTrace();
#endif
  CreatePlayers();

  m_displayLost = false;
  m_error = false;
  m_bCloseRequest = false;
  CServiceBroker::GetWinSystem()->Register(this);
}

namespace
{
// Batch only after the renderer, decoder and audio stream have retired.
void LogSyncTrace(const PLAYBACK_DIAGNOSTICS::SyncTrace& trace, uint64_t id)
{
  const auto dump = [id](const char* kind, const auto& history, auto format)
  {
    std::string rows;
    const auto flush = [&]
    {
      if (!rows.empty())
        CLog::Log(LOGDEBUG, "p3i-sync-{} render={} rows={}", kind, id, rows);
      rows.clear();
    };
    history.Visit([&](const auto& sample)
    {
      rows += format(sample);
      if (rows.size() >= 2048)
        flush();
    });
    flush();
  };
  dump("v", trace.video, [](const auto& v)
  {
    return StringUtils::Format("{},{},{},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},"
                               "{:.2f},{},{},{},{};",
                               v.atUs, v.clockSerial, v.epoch, v.clock, v.latency, v.period, v.head,
                               v.before, v.after, v.lateness, v.selected, v.depth, v.samples,
                               v.skipped, static_cast<int>(v.advanced));
  });
  dump("a", trace.audio, [](const auto& a)
  {
    return StringUtils::Format("{},{:.3f},{:.3f},{:.3f},{};", a.atUs, a.ptsMs, a.delayMs,
                               a.rawErrorMs, a.state);
  });
  CLog::Log(LOGDEBUG, "p3i-sync-end render={} video={} audio={} lost_video={} lost_audio={}",
            id, trace.video.Count(), trace.audio.Count(), trace.video.Lost(), trace.audio.Lost());
}
} // namespace

CVideoPlayer::~CVideoPlayer()
{
  CServiceBroker::GetWinSystem()->Unregister(this);

  // A timeout is still owned by this player. Keep it alive until its main
  // renderer retirement and decode join have actually completed.
  while (!CloseFile())
    CThread::Sleep(10ms);
  FinishActiveAreaProgress();
  DestroyPlayers();
  if (const auto* trace = m_clock.GetSyncTrace(); trace && PLAYBACK_DIAGNOSTICS::Enabled())
    LogSyncTrace(*trace, m_renderManager.DiagnosticId());

  while (m_outboundEvents->IsProcessing())
  {
    CThread::Sleep(10ms);
  }
}

bool CVideoPlayer::OpenFile(const CFileItem& file, const CPlayerOptions &options)
{
  CLog::Log(LOGINFO, "VideoPlayer::OpenFile: {}", CURL::GetRedacted(file.GetPath()));

  if (m_closeStage != CloseStage::NONE && m_closeStage != CloseStage::COMPLETE)
    return false;
  CLog::Log(LOGINFO, "p3i-transition t_us={} player={} open={} running={} prior_close={}",
            PLAYBACK_DIAGNOSTICS::NowUs(), m_renderManager.DiagnosticId(),
            PLAYBACK_DIAGNOSTICS::NextId(), IsRunning(), static_cast<int>(m_closeStage));
  m_closeStage = CloseStage::NONE;
  m_vs10Action.Invalidate();
  // Network opens spend several hundred ms before the audio stream is known; start the
  // passthrough prime now so the receiver can lock during that time. Local opens are fast
  // enough that the regular prime is not delayed; an empty key only clears the last one.
  if (IAE* ae = CServiceBroker::GetActiveAE())
  {
    std::string codec;
    int channels = 0;
    if (file.HasVideoInfoTag())
    {
      codec = file.GetVideoInfoTag()->m_streamDetails.GetAudioCodec();
      channels = file.GetVideoInfoTag()->m_streamDetails.GetAudioChannels();
    }
    m_earlyPrimeGen = ae->EarlyPrime(
        URIUtils::IsRemote(file.GetDynPath()) ? file.GetDynPath() : std::string(), codec,
        channels);
  }

  if (IsRunning())
  {
    CDVDMsgOpenFile::FileParams params;
    params.m_item = file;
    params.m_options = options;
    params.m_item.SetMimeTypeForInternetFile();
    m_messenger.Put(std::make_shared<CDVDMsgOpenFile>(params), 1);
    aml_subtitle_active_area_invalidate();

    return true;
  }

  m_item = file;
  m_playerOptions = options;
  m_startupSyncPending = true;
  m_clock.CancelStartupHold();
  ClearStartupReprime(this);
  ReleaseStartupRestartClock(this, m_clock);
  ResetStartupWindow(this);
  HoldStartupPresentation(m_clock);
  m_processInfo->SetFullscreen(options.fullscreen);
  FinishActiveAreaProgress();
  m_detectorPlaybackId = aml_dv_detect_set_playback_file(file.GetDynPath(),
      file.GetProperty(DETECTOR_ADMISSION::ITEM_SKIP).asBoolean(), file.GetDetectorBinding());
  m_activeAreaWaitStart = {};

  m_processInfo->SetPlayTimes(0,0,0,0);
  m_bAbortRequest = false;
  m_error = false;
  m_bCloseRequest = false;
  m_brokenFileNotified = false;
  m_brokenFileStallStart = {};
  m_brokenFileStallBytes = -1;
  m_brokenFileStallStarveLogged = false;
  if (!m_renderManager.PreInit())
  {
    // No player thread will run OnExit to release the early prime.
    if (IAE* ae = CServiceBroker::GetActiveAE())
      ae->CancelEarlyPrime(m_earlyPrimeGen);
    return false;
  }

  Create();
  m_messenger.Init();

  m_callback.OnPlayBackStarted(m_item);

  return true;
}

bool CVideoPlayer::CloseFile(bool reopen)
{
  m_vs10Action.Invalidate();
  if (m_closeStage == CloseStage::COMPLETE)
    return true;

  CSingleExit graphics(CServiceBroker::GetWinSystem()->GetGfxContext());
  if (m_closeStage == CloseStage::NONE)
  {
    ClearSeekTarget();
    aml_detector_end_playback(m_detectorPlaybackId);
    m_bAbortRequest = true;
    m_bCloseRequest = true;
    if (m_pDemuxer)
      m_pDemuxer->Abort();
    if (m_pSubtitleDemuxer)
      m_pSubtitleDemuxer->Abort();
    if (m_pInputStream)
      m_pInputStream->Abort();
    m_closeStage = CloseStage::INITIAL_RENDERER;
    CLog::Log(LOGINFO, "p3i-transition t_us={} player={} close=begin",
              PLAYBACK_DIAGNOSTICS::NowUs(), m_renderManager.DiagnosticId());
  }

  m_renderManager.ProcessLifecycleRequests();
  if (m_closeStage == CloseStage::INITIAL_RENDERER ||
      m_closeStage == CloseStage::FINAL_RENDERER)
  {
    if (!m_closeReceipt)
      m_closeReceipt = m_renderManager.RequestUnInit();
    // Queue pressure can defer submission. Never replace an admitted request,
    // nor treat failure/cancellation as permission to destroy its owner.
    if (!m_closeReceipt || !m_closeReceipt->Wait(0ms))
      return false;
    CLog::Log(LOGINFO, "p3i-transition t_us={} player={} close_stage={} renderer_session={} request={} acknowledged",
              PLAYBACK_DIAGNOSTICS::NowUs(), m_renderManager.DiagnosticId(),
              static_cast<int>(m_closeStage), m_closeReceipt->session, m_closeReceipt->serial);
    m_closeReceipt.reset();
    if (m_closeStage == CloseStage::INITIAL_RENDERER)
    {
      StopThread(false);
      m_closeStage = CloseStage::THREAD;
    }
    else
    {
      m_Edl.Clear();
      CServiceBroker::GetDataCacheCore().Reset();
      m_processInfo->SetDataCache(&CServiceBroker::GetDataCacheCore());
      m_HasVideo = false;
      m_HasAudio = false;
      m_closeStage = CloseStage::COMPLETE;
      CLog::Log(LOGINFO, "p3i-transition t_us={} player={} close=complete",
                PLAYBACK_DIAGNOSTICS::NowUs(), m_renderManager.DiagnosticId());
      return true;
    }
  }

  if (m_closeStage == CloseStage::THREAD)
  {
    // IsRunning observes the thread-exit future, including OnExit. Returning
    // lets the main frame pump service the exact renderer/decoder obligations.
    if (IsRunning() || m_outboundEvents->IsProcessing())
      return false;
    StopThread(true); // Already exited; reclaim the thread handle once.
    m_closeStage = CloseStage::FINAL_RENDERER;
  }
  return false;
}

bool CVideoPlayer::IsPlaying() const
{
  return !m_bStop;
}

void CVideoPlayer::OnStartup()
{
  m_videoPrerollTarget = DVD_NOPTS_VALUE;
  m_CurrentVideo.Clear();
  m_CurrentAudio.Clear();
  m_CurrentSubtitle.Clear();
  m_CurrentTeletext.Clear();
  m_CurrentRadioRDS.Clear();
  m_CurrentAudioID3.Clear();

  UTILS::FONT::ClearTemporaryFonts();
}

void CVideoPlayer::ConfigureQueueReadAhead()
{
  // Disc navigation follows the demux position. Reading minutes ahead can
  // advance the disc VM to the next playlist before the intro finishes.
  const bool disc = m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) ||
                    m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD);

  // Adaptive quality changes queue behind the old representation's packets.
  // Check the opened demuxer, including automatically selected add-ons.
  // SABR is a streaming protocol. InputStream Adaptive also opens local files.
  bool adaptive = false;
  if (auto* addon = dynamic_cast<CInputStreamAddon*>(m_pInputStream.get());
      addon && addon->GetIDemux())
  {
    const auto id = addon->ID();
    adaptive = id == "inputstream.sabr" ||
               (id == "inputstream.adaptive" && URIUtils::IsInternetStream(addon->GetURL()));
  }

  m_inputTimeBound = disc || adaptive;
  m_VideoPlayerAudio->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
  m_VideoPlayerVideo->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
  const char* policy = "data bound";
  if (disc)
    policy = "time and data bound (disc)";
  else if (adaptive)
    policy = "time and data bound (adaptive)";
  CLog::Log(LOGDEBUG, "CVideoPlayer::OpenInputStream - queue read-ahead {:.0f}s, {}",
            m_messageQueueTimeSize, policy);
}

bool CVideoPlayer::OpenInputStream()
{
  if (m_pInputStream.use_count() > 1)
    throw std::runtime_error("m_pInputStream reference count is greater than 1");
  m_pInputStream.reset();
  m_bdAudioReuse = false;
  m_bdVideoReuse = false;
  m_bdTimedStill = false;
  m_bdjPopupPaused = false;
  m_overlayContainer.SetMenuStill(false);
  UpdateMenuDomainQueueDepth(false);

  m_subtitleSeekRecallFromFile = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_COREELEC_SUBTITLES_RECALL_FROM_FILE);

  CLog::Log(LOGINFO, "Creating InputStream");

  m_pInputStream = CDVDFactoryInputStream::CreateInputStream(this, m_item, true);
  if (m_pInputStream == nullptr)
  {
    CLog::Log(LOGERROR, "CVideoPlayer::OpenInputStream - unable to create input stream for [{}]",
              CURL::GetRedacted(m_item.GetPath()));
    return false;
  }

  if (!m_pInputStream->Open())
  {
    CLog::Log(LOGERROR, "CVideoPlayer::OpenInputStream - error opening [{}]",
              CURL::GetRedacted(m_item.GetPath()));
    return false;
  }

  if (auto hlsInput = CDVDFactoryInputStream::ReopenIfRedirectedToHls(m_pInputStream))
  {
    m_pInputStream = hlsInput;
    if (m_bAbortRequest || !m_pInputStream->Open())
    {
      CLog::Log(LOGERROR, "CVideoPlayer::OpenInputStream - error opening HLS input for [{}]",
                CURL::GetRedacted(m_item.GetPath()));
      return false;
    }
  }

  m_boundaryStartWait = false;
  ConfigureQueueReadAhead();

  // find any available external subtitles for non dvd files
  if (!m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD) &&
      !m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER))
  {
    // find any available external subtitles
    std::vector<std::string> filenames;

    if (!URIUtils::IsUPnP(m_item.GetPath()) &&
        !m_item.GetProperty("no-ext-subs-scan").asBoolean(false))
      CUtil::ScanForExternalSubtitles(m_item.GetDynPath(), filenames);

    const size_t scannedFiles = filenames.size();

    // load any subtitles from file item
    std::string key("subtitle:1");
    for (unsigned s = 1; m_item.HasProperty(key); key = StringUtils::Format("subtitle:{}", ++s))
      filenames.push_back(m_item.GetProperty(key).asString());

    for (unsigned int i=0;i<filenames.size();i++)
    {
      // if vobsub subtitle:
      if (URIUtils::HasExtension(filenames[i], ".idx"))
      {
        std::string strSubFile;
        if (CUtil::FindVobSubPair( filenames, filenames[i], strSubFile))
          AddSubtitleFile(filenames[i], strSubFile, i < scannedFiles);
      }
      else
      {
        if (!CUtil::IsVobSub(filenames, filenames[i] ))
        {
          AddSubtitleFile(filenames[i], {}, i < scannedFiles);
        }
      }
    } // end loop over all subtitle files
  }

  m_clock.Reset();
  m_dvd.Clear();

  return true;
}

bool CVideoPlayer::OpenDemuxStream()
{
  CloseDemuxer();

  CLog::Log(LOGINFO, "Creating Demuxer");

  int attempts = 10;
  while (!m_bStop && attempts-- > 0)
  {
    m_pDemuxer.reset(CDVDFactoryDemuxer::CreateDemuxer(m_pInputStream));
    if(!m_pDemuxer && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER))
    {
      continue;
    }
    else if(!m_pDemuxer && m_pInputStream->NextStream() != CDVDInputStream::NEXTSTREAM_NONE)
    {
      CLog::Log(LOGDEBUG, "{} - New stream available from input, retry open", __FUNCTION__);
      continue;
    }
    break;
  }

  if (!m_pDemuxer)
  {
    CLog::Log(LOGERROR, "{} - Error creating demuxer", __FUNCTION__);
    return false;
  }

  m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX);
  m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_NAV);
  m_SelectionStreams.Update(m_pInputStream, m_pDemuxer.get());
  m_pDemuxer->GetPrograms(m_programs);
  UpdateContent();
  m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
  m_processInfo->SetStateRealtime(false);

  int64_t len = m_pInputStream->GetLength();
  int64_t tim = m_pDemuxer->GetStreamLength();
  if (len > 0 && tim > 0)
    m_pInputStream->SetReadRate(static_cast<uint32_t>(len * 1000 / tim));

  m_offset_pts = 0;

  return true;
}

void CVideoPlayer::CloseDemuxer()
{
  m_CurrentAudio.stream = nullptr;
  m_CurrentVideo.stream = nullptr;
  m_CurrentSubtitle.stream = nullptr;
  m_CurrentTeletext.stream = nullptr;
  m_CurrentRadioRDS.stream = nullptr;
  m_CurrentAudioID3.stream = nullptr;
  m_pDemuxer.reset();
  m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX);

  CServiceBroker::GetDataCacheCore().SignalAudioInfoChange();
  CServiceBroker::GetDataCacheCore().SignalVideoInfoChange();
  CServiceBroker::GetDataCacheCore().SignalSubtitleInfoChange();
}

void CVideoPlayer::OpenDefaultStreams(bool reset)
{
  // if input stream dictate, we will open later
  // unless we are loading a bluray playlist directly in which case set now
  const bool noBlurayMenu{m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) &&
                          m_State.menuType == MenuType::NONE};
  if (!noBlurayMenu && (m_dvd.iSelectedAudioStream >= 0 || m_dvd.iSelectedSPUStream >= 0))
    return;

  bool valid;

  // open video stream
  valid   = false;

  // If the demuxer has a preferred video stream (e.g. multi-stream DV), use it
  // to override both cached selection and container default flags.
  int videoStreamPref = m_processInfo->GetVideoSettings().m_VideoStream;
  int preferredVideoId = m_pDemuxer ? m_pDemuxer->GetPreferredVideoStream() : -1;
  if (preferredVideoId >= 0)
  {
    for (const auto& s : m_SelectionStreams.Get(STREAM_VIDEO))
    {
      if (s.id == preferredVideoId)
      {
        videoStreamPref = s.type_index;
        break;
      }
    }
  }
  PredicateVideoFilter vf(videoStreamPref);
  for (const auto &stream : m_SelectionStreams.Get(STREAM_VIDEO, vf))
  {
    if (OpenStream(m_CurrentVideo, stream.demuxerId, stream.id, stream.source, reset))
    {
      valid = true;
      break;
    }
  }
  if (!valid)
  {
    m_bdVideoReuse = false;
    CloseStream(m_CurrentVideo, true);
    m_processInfo->ResetVideoCodecInfo();
  }

  // open audio stream
  valid = false;
  if (!m_playerOptions.videoOnly)
  {
    PredicateAudioFilter af(m_processInfo->GetVideoSettings().m_AudioStream, m_playerOptions.preferStereo);
    for (const auto &stream : m_SelectionStreams.Get(STREAM_AUDIO, af))
    {
      if(OpenStream(m_CurrentAudio, stream.demuxerId, stream.id, stream.source, reset))
      {
        valid = true;
        break;
      }
    }
  }

  if(!valid)
  {
    CloseStream(m_CurrentAudio, true);
    m_processInfo->ResetAudioCodecInfo();
    if (IAE* ae = CServiceBroker::GetActiveAE())
      ae->CancelEarlyPrime(m_earlyPrimeGen);
  }

  // enable  or disable subtitles
  const auto settings = m_processInfo->GetVideoSettings();
  bool visible = settings.m_SubtitleOn;

  // open subtitle stream
  SelectionStream as = m_SelectionStreams.Get(STREAM_AUDIO, GetAudioStream());
  int savedIndex = settings.m_SubtitleStream;
  if (settings.m_subtitleIdentity)
  {
    // A demux stream change can reopen defaults within the same playback. Keep an
    // explicitly opened track (including a temporary addon attachment) while it exists.
    const int liveIndex = m_SelectionStreams.TypeIndexOf(
        STREAM_SUBTITLE, m_CurrentSubtitle.source, m_CurrentSubtitle.demuxerId, m_CurrentSubtitle.id);
    if (savedIndex >= 0 && liveIndex >= 0 &&
        m_SelectionStreams.Get(STREAM_SUBTITLE, liveIndex).GetSubtitleIdentity() ==
            *settings.m_subtitleIdentity)
      savedIndex = liveIndex;
    else
      savedIndex = m_SelectionStreams.ResolveSubtitle(*settings.m_subtitleIdentity);
  }
  PredicateSubtitlePriority psp(as.language, savedIndex, visible);
  valid = false;
  // We need to close CC subtitles to avoid conflicts with external sub stream
  if (m_CurrentSubtitle.source == STREAM_SOURCE_VIDEOMUX)
    CloseStream(m_CurrentSubtitle, false);

  for (const auto &stream : m_SelectionStreams.Get(STREAM_SUBTITLE, psp))
  {
    if (OpenStream(m_CurrentSubtitle, stream.demuxerId, stream.id, stream.source))
    {
      valid = true;
      if(!psp.relevant(stream))
        visible = false;
      else if(stream.flags & StreamFlags::FLAG_FORCED)
        visible = true;
      break;
    }
  }
  if(!valid)
    CloseStream(m_CurrentSubtitle, false);

  // only set subtitle visibility if state not stored by dvd navigator, because navigator will restore it (if visible)
  if (!std::dynamic_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream) ||
      m_playerOptions.state.empty())
  {
    // SetEnableStream only if not visible, when visible OpenStream already implied that stream is enabled
    if (valid && !visible)
      SetEnableStream(m_CurrentSubtitle, false);

    SetSubtitleVisibleInternal(visible);
  }

  // open teletext stream
  valid   = false;
  for (const auto &stream : m_SelectionStreams.Get(STREAM_TELETEXT))
  {
    if (OpenStream(m_CurrentTeletext, stream.demuxerId, stream.id, stream.source))
    {
      valid = true;
      break;
    }
  }
  if(!valid)
    CloseStream(m_CurrentTeletext, false);

  // open RDS stream
  valid   = false;
  for (const auto &stream : m_SelectionStreams.Get(STREAM_RADIO_RDS))
  {
    if (OpenStream(m_CurrentRadioRDS, stream.demuxerId, stream.id, stream.source))
    {
      valid = true;
      break;
    }
  }
  if(!valid)
    CloseStream(m_CurrentRadioRDS, false);

  // open ID3 stream
  valid = false;
  for (const auto& stream : m_SelectionStreams.Get(STREAM_AUDIO_ID3))
  {
    if (OpenStream(m_CurrentAudioID3, stream.demuxerId, stream.id, stream.source))
    {
      valid = true;
      break;
    }
  }
  if (!valid)
    CloseStream(m_CurrentAudioID3, false);

  // disable demux streams
  if (m_item.IsRemote() && m_pDemuxer)
  {
    for (auto &stream : m_SelectionStreams.m_Streams)
    {
      if (STREAM_SOURCE_MASK(stream.source) == STREAM_SOURCE_DEMUX)
      {
        if (stream.id != m_CurrentVideo.id && stream.id != m_CurrentAudio.id &&
            stream.id != m_CurrentSubtitle.id && stream.id != m_CurrentTeletext.id &&
            stream.id != m_CurrentRadioRDS.id && stream.id != m_CurrentAudioID3.id)
        {
          m_pDemuxer->EnableStream(stream.demuxerId, stream.id, false);
        }
      }
    }
  }

  if (noBlurayMenu)
    SynchronizeDemuxer();
}

bool CVideoPlayer::ReadPacket(DemuxPacket*& packet, CDemuxStream*& stream)
{

  // check if we should read from subtitle demuxer
  if (m_pSubtitleDemuxer && m_VideoPlayerSubtitle->AcceptsData())
  {
    packet = m_pSubtitleDemuxer->Read();

    if(packet)
    {
      UpdateCorrection(packet, m_offset_pts);
      if(packet->iStreamId < 0)
        return true;

      stream = m_pSubtitleDemuxer->GetStream(packet->demuxerId, packet->iStreamId);
      if (!stream)
      {
        CLog::Log(LOGERROR, "{} - Error demux packet doesn't belong to a valid stream",
                  __FUNCTION__);
        return false;
      }
      if (stream->source == STREAM_SOURCE_NONE)
      {
        m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX_SUB);
        m_SelectionStreams.Update(NULL, m_pSubtitleDemuxer.get());
        UpdateContent();
      }
      return true;
    }
  }

  // read a data frame from stream.
  if (m_pDemuxer)
  {
    // The callback belongs only to this foreground read. In particular, it
    // must not survive into demux probing, seeking or a replacement input.
    const auto input = m_pInputStream;
    KODI::UTILS::CScopeGuard<CDVDInputStream*, nullptr, void(CDVDInputStream*)> readWaitGuard(
        [](CDVDInputStream* stream) { stream->SetReadWaitCallback({}); }, input.get());
    if (input)
      input->SetReadWaitCallback([this] { CheckCacheReadStall(); });
    packet = m_pDemuxer->Read();
  }

  if (packet)
  {
    // stream changed, update and open defaults
    if (packet->iStreamId == DMX_SPECIALID_STREAMCHANGE)
    {
      m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX);
      m_SelectionStreams.Update(m_pInputStream, m_pDemuxer.get());
      m_pDemuxer->GetPrograms(m_programs);
      UpdateContent();
      OpenDefaultStreams(false);

      // reevaluate HasVideo/Audio, we may have switched from/to a radio channel
      if(m_CurrentVideo.id < 0)
        m_HasVideo = false;
      if(m_CurrentAudio.id < 0)
        m_HasAudio = false;

      return true;
    }

    UpdateCorrection(packet, m_offset_pts);

    if(packet->iStreamId < 0)
      return true;

    if(m_pDemuxer)
    {
      stream = m_pDemuxer->GetStream(packet->demuxerId, packet->iStreamId);
      if (!stream)
      {
        CLog::Log(LOGERROR, "{} - Error demux packet doesn't belong to a valid stream",
                  __FUNCTION__);
        return false;
      }
      if(stream->source == STREAM_SOURCE_NONE)
      {
        m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX);
        m_SelectionStreams.Update(m_pInputStream, m_pDemuxer.get());
        UpdateContent();
      }
    }
    return true;
  }
  return false;
}

bool CVideoPlayer::IsValidStream(const CCurrentStream& stream)
{
  if(stream.id<0)
    return true; // we consider non selected as valid

  int source = STREAM_SOURCE_MASK(stream.source);
  if(source == STREAM_SOURCE_TEXT)
    return true;
  if (source == STREAM_SOURCE_DEMUX_SUB)
  {
    CDemuxStream* st = m_pSubtitleDemuxer->GetStream(stream.demuxerId, stream.id);
    if(st == NULL || st->disabled)
      return false;
    if(st->type != stream.type)
      return false;
    return true;
  }
  if (source == STREAM_SOURCE_DEMUX)
  {
    CDemuxStream* st = m_pDemuxer->GetStream(stream.demuxerId, stream.id);
    if(st == NULL || st->disabled)
      return false;
    if(st->type != stream.type)
      return false;

    if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
    {
      if (stream.type == STREAM_AUDIO && st->dvdNavId != m_dvd.iSelectedAudioStream)
        return false;
      if(stream.type == STREAM_SUBTITLE && st->dvdNavId != m_dvd.iSelectedSPUStream)
        return false;
    }

    return true;
  }
  if (source == STREAM_SOURCE_VIDEOMUX)
  {
    CDemuxStream* st = m_pCCDemuxer->GetStream(stream.id);
    if (st == NULL || st->disabled)
      return false;
    if (st->type != stream.type)
      return false;
    return true;
  }

  return false;
}

bool CVideoPlayer::IsBetterStream(const CCurrentStream& current, CDemuxStream* stream)
{
  // Do not reopen non-video streams if we're in video-only mode
  if (m_playerOptions.videoOnly && current.type != STREAM_VIDEO)
    return false;

  if(stream->disabled)
    return false;

  if (m_pInputStream && (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD) ||
                         m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY)))
  {
    int source_type;

    source_type = STREAM_SOURCE_MASK(current.source);
    if (source_type != STREAM_SOURCE_DEMUX &&
        source_type != STREAM_SOURCE_NONE)
      return false;

    source_type = STREAM_SOURCE_MASK(stream->source);
    if(source_type != STREAM_SOURCE_DEMUX ||
       stream->type != current.type ||
       stream->uniqueId == current.id)
      return false;

    if(current.type == STREAM_AUDIO && stream->dvdNavId == m_dvd.iSelectedAudioStream)
      return true;
    if(current.type == STREAM_SUBTITLE && stream->dvdNavId == m_dvd.iSelectedSPUStream)
      return true;
    if(current.type == STREAM_VIDEO && current.id < 0)
      return true;
  }
  else
  {
    if(stream->source == current.source &&
       stream->uniqueId == current.id &&
       stream->demuxerId == current.demuxerId)
      return false;

    if(stream->type != current.type)
      return false;

    if(current.type == STREAM_SUBTITLE)
      return false;

    if(current.id < 0)
      return true;
  }
  return false;
}

void CVideoPlayer::CheckBetterStream(CCurrentStream& current, CDemuxStream* stream)
{
  // Native navigation can postpone OpenDefaultStreams until the first packet.
  // Rebind a retained player before the old demuxer ID makes it look invalid.
  const bool reusePending = (current.type == STREAM_VIDEO && m_bdVideoReuse) ||
                            (current.type == STREAM_AUDIO && m_bdAudioReuse);
  if (reusePending)
  {
    if (stream->type != current.type || stream->disabled ||
        STREAM_SOURCE_MASK(stream->source) != STREAM_SOURCE_DEMUX ||
        (m_playerOptions.videoOnly && current.type != STREAM_VIDEO))
      return;
    if (current.type == STREAM_AUDIO)
    {
      if (m_dvd.iSelectedAudioStream >= 0)
      {
        if (stream->dvdNavId != m_dvd.iSelectedAudioStream)
          return;
      }
      else
      {
        PredicateAudioFilter filter(m_processInfo->GetVideoSettings().m_AudioStream,
                                    m_playerOptions.preferStereo);
        const auto candidates = m_SelectionStreams.Get(STREAM_AUDIO, filter);
        if (candidates.empty() || stream->uniqueId != candidates.front().id ||
            stream->demuxerId != candidates.front().demuxerId)
          return;
      }
    }
    OpenStream(current, stream->demuxerId, stream->uniqueId, stream->source);
    return;
  }

  IDVDStreamPlayer* player = GetStreamPlayer(current.player);
  if (!IsValidStream(current) && (player == NULL || player->IsStalled()))
    CloseStream(current, true);

  if (IsBetterStream(current, stream))
    OpenStream(current, stream->demuxerId, stream->uniqueId, stream->source);
}

namespace
{
constexpr double MENU_DOMAIN_RAMP_RATE = 0.75;
constexpr double MENU_DOMAIN_RAMP_HEADROOM = 0.5;
constexpr double MENU_DOMAIN_EMPTY_QUEUE_SECONDS = 0.05;
constexpr double MENU_DOMAIN_AUDIO_LOW_SECONDS = 0.4;
constexpr auto MENU_DOMAIN_EVAL_INTERVAL = std::chrono::milliseconds(250);
constexpr auto MENU_DOMAIN_STARVE_SUSTAIN = std::chrono::milliseconds(500);
constexpr auto MENU_DOMAIN_RAMP_MAX_STEP = std::chrono::milliseconds(1000);
} // namespace

void CVideoPlayer::UpdateMenuDomainQueueDepth(bool segmentOpen)
{
  const double clamp = static_cast<double>(CServiceBroker::GetSettingsComponent()
                                               ->GetAdvancedSettings()
                                               ->m_videoMenuDomainQueueTimeSize);
  if (clamp <= 0.0 || clamp >= m_messageQueueTimeSize)
    return;

  bool menuDomain = false;
  bool readDataPhase = false;
#if defined(HAVE_LIBBLURAY)
  if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY))
  {
    if (const std::shared_ptr<CDVDInputStreamBluray> bluray =
            std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
    {
      menuDomain = bluray->IsMenuDomainSegment();
      readDataPhase = bluray->IsReadInDataPhase();
    }
  }
#endif

  if (!menuDomain)
  {
    m_menuDomainSegment = false;
    m_menuDomainClampPending = false;
    m_menuDomainFillPending = false;
    m_menuDomainRampCap = 0.0;
    m_menuDomainStarveStart = {};
    if (!m_menuDomainLowLatency)
      return;

    m_menuDomainLowLatency = false;
    m_VideoPlayerAudio->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
    m_VideoPlayerVideo->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
    CLog::Log(LOGDEBUG, "menudomain: leaving low-latency mode, queue read-ahead {:.1f}s",
              m_messageQueueTimeSize);
    return;
  }

  const bool domainEntered = !m_menuDomainSegment;
  m_menuDomainSegment = true;

  if (m_menuDomainLowLatency)
  {
    const auto now = std::chrono::steady_clock::now();
    if (now - m_menuDomainEvalLast < MENU_DOMAIN_EVAL_INTERVAL)
      return;
    m_menuDomainEvalLast = now;

    const double videoSecs = m_VideoPlayerVideo->GetQueueTimeSize();
    const double audioSecs = m_VideoPlayerAudio->GetQueueTimeSize();

    if (m_menuDomainFillPending)
    {
      if (std::max(videoSecs, audioSecs) < clamp)
        return;
      m_menuDomainFillPending = false;
      m_menuDomainRampCap = 0.0;
      m_VideoPlayerAudio->SetMaxTimeSize(clamp, true);
      m_VideoPlayerVideo->SetMaxTimeSize(clamp, true);
      CLog::Log(LOGDEBUG,
                "menudomain: queue filled, entering low-latency mode, queue read-ahead {:.1f}s",
                clamp);
      return;
    }

    if (m_menuDomainRampCap > clamp)
    {
      const auto step = std::min<std::chrono::steady_clock::duration>(now - m_menuDomainRampLast,
                                                                      MENU_DOMAIN_RAMP_MAX_STEP);
      m_menuDomainRampLast = now;
      double next =
          m_menuDomainRampCap - std::chrono::duration<double>(step).count() * MENU_DOMAIN_RAMP_RATE;
      next = std::min(next, std::max(videoSecs, audioSecs) + MENU_DOMAIN_RAMP_HEADROOM);
      next = std::max(next, clamp);
      m_menuDomainRampCap = next;
      m_VideoPlayerAudio->SetMaxTimeSize(next, true);
      m_VideoPlayerVideo->SetMaxTimeSize(next, true);
      if (next <= clamp)
        CLog::Log(LOGDEBUG, "menudomain: engage ramp settled, queue read-ahead {:.1f}s", clamp);
      m_menuDomainStarveStart = {};
      return;
    }

    const bool starving = m_playSpeed == DVD_PLAYSPEED_NORMAL && readDataPhase && m_HasVideo &&
                          m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
                          videoSecs < MENU_DOMAIN_EMPTY_QUEUE_SECONDS &&
                          (m_CurrentAudio.id < 0 || audioSecs < MENU_DOMAIN_AUDIO_LOW_SECONDS) &&
                          m_VideoPlayerVideo->AcceptsData() && m_VideoPlayerAudio->AcceptsData();
    if (!starving)
    {
      m_menuDomainStarveStart = {};
      return;
    }
    if (m_menuDomainStarveStart == std::chrono::steady_clock::time_point{})
    {
      m_menuDomainStarveStart = now;
      return;
    }
    if (now - m_menuDomainStarveStart < MENU_DOMAIN_STARVE_SUSTAIN)
      return;

    m_menuDomainLowLatency = false;
    m_menuDomainRampCap = 0.0;
    m_menuDomainStarveStart = {};
    m_VideoPlayerAudio->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
    m_VideoPlayerVideo->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
    CLog::Log(
        LOGDEBUG,
        "menudomain: starvation release, queue read-ahead {:.1f}s until the next menu segment",
        m_messageQueueTimeSize);
    return;
  }

  if (segmentOpen || domainEntered)
    m_menuDomainClampPending = true;

  if (!m_menuDomainClampPending)
    return;

  if (m_HasVideo && m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_STARTING)
    return;

  m_menuDomainClampPending = false;
  m_menuDomainLowLatency = true;
  m_menuDomainEvalLast = std::chrono::steady_clock::now();
  m_menuDomainStarveStart = {};
  const double queuedSecs =
      std::max(m_VideoPlayerVideo->GetQueueTimeSize(), m_VideoPlayerAudio->GetQueueTimeSize());
  if (queuedSecs > clamp + MENU_DOMAIN_RAMP_HEADROOM)
  {
    m_menuDomainRampCap = queuedSecs + MENU_DOMAIN_RAMP_HEADROOM;
    m_menuDomainRampLast = m_menuDomainEvalLast;
    m_VideoPlayerAudio->SetMaxTimeSize(m_menuDomainRampCap, true);
    m_VideoPlayerVideo->SetMaxTimeSize(m_menuDomainRampCap, true);
    CLog::Log(
        LOGDEBUG,
        "menudomain: entering low-latency mode via ramp from {:.1f}s, queue read-ahead target "
        "{:.1f}s",
        m_menuDomainRampCap, clamp);
  }
  else if (queuedSecs >= clamp)
  {
    m_menuDomainRampCap = 0.0;
    m_VideoPlayerAudio->SetMaxTimeSize(clamp, true);
    m_VideoPlayerVideo->SetMaxTimeSize(clamp, true);
    CLog::Log(LOGDEBUG, "menudomain: entering low-latency mode, queue read-ahead {:.1f}s", clamp);
  }
  else
  {
    m_menuDomainFillPending = true;
    m_menuDomainRampCap = 0.0;
    CLog::Log(
        LOGDEBUG,
        "menudomain: deferring the clamp until the queue fills to {:.1f}s (currently {:.1f}s)",
        clamp, queuedSecs);
  }
}

void CVideoPlayer::Prepare()
{
  m_audioRecoveryPending = false;
  m_menuDomainSegment = false;
  m_menuDomainClampPending = false;
  m_menuDomainFillPending = false;
  m_menuDomainRampCap = 0.0;
  m_menuDomainStarveStart = {};
  if (m_menuDomainLowLatency)
  {
    m_menuDomainLowLatency = false;
    m_VideoPlayerAudio->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
    m_VideoPlayerVideo->SetMaxTimeSize(m_messageQueueTimeSize, m_inputTimeBound);
  }
  m_bdAudioReuse = false;
  m_bdVideoReuse = false;
  m_bdTimedStill = false;

  // Invalidate requests from the previous input even if its video queue never initialized.
  ++m_videoRecoveryGeneration;
  m_videoRecoveryGate.Reset();
  m_videoRecoveryEndOfStream = false;
  m_videoRecoveryStartPts = DVD_NOPTS_VALUE;
  m_videoRecoveryStartTime = DVD_NOPTS_VALUE;
  CFFmpegLog::SetLogLevel(1);
  SetPlaySpeed(DVD_PLAYSPEED_NORMAL);
  m_processInfo->SetSpeed(1.0);
  m_processInfo->SetTempo(1.0);
  m_processInfo->SetFrameAdvance(false);
  {
    std::unique_lock<CCriticalSection> lock(m_StateSection);
    m_State.Clear();
    m_avStartedPending = false;
    m_pendingLargeSkip.reset();
    m_rewindResync.reset();
    ClearSeekTarget();
  }
#if defined(HAS_LIBAMCODEC)
  // Prepare is shared by fresh opens and PLAYER_OPENFILE replacements.
  FinishActiveAreaProgress();
  m_activeAreaWaitStart = {};
  m_activeAreaVideoReady = false;
  aml_subtitle_active_area_startup_begin(
      m_item.GetProperty(PM4K_STARTUP::ITEM_TOKEN).asUnsignedInteger());
#endif
  m_chapterSeekTarget = 0;
  m_CurrentVideo.hint.Clear();
  m_CurrentAudio.hint.Clear();
  m_CurrentSubtitle.hint.Clear();
  m_CurrentTeletext.hint.Clear();
  m_CurrentRadioRDS.hint.Clear();
  m_CurrentAudioID3.hint.Clear();
  m_SpeedState.Reset(DVD_NOPTS_VALUE);
  m_offset_pts = 0;
  m_demuxSeekBasePts = DVD_NOPTS_VALUE;
  m_playlistAnchor = -1;
  m_CurrentAudio.lastdts = DVD_NOPTS_VALUE;
  m_CurrentVideo.lastdts = DVD_NOPTS_VALUE;

  IPlayerCallback *cb = &m_callback;
  CFileItem fileItem = m_item;
  m_outboundEvents->Submit([=]() {
    cb->RequestVideoSettings(fileItem);
  });

  if (!OpenInputStream())
  {
    m_bAbortRequest = true;
    m_error = true;
    return;
  }

  bool discStateRestored = false;
  if (std::shared_ptr<CDVDInputStream::IMenus> ptr = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream))
  {
    CLog::Log(LOGINFO, "VideoPlayer: playing a file with menus");

    if (!m_playerOptions.state.empty() && !(m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) &&
                                            m_State.menuType == MenuType::NONE))
    {
      discStateRestored = ptr->SetState(m_playerOptions.state);
    }
    else if(std::shared_ptr<CDVDInputStreamNavigator> nav = std::dynamic_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream))
    {
      nav->EnableSubtitleStream(m_processInfo->GetVideoSettings().m_SubtitleOn);
    }
  }

  if (!OpenDemuxStream())
  {
    m_bAbortRequest = true;
    m_error = true;
    return;
  }
  // give players a chance to reconsider now codecs are known
  CreatePlayers();

  if (!discStateRestored)
    OpenDefaultStreams();

  /*
   * Check to see if the demuxer should start at something other than time 0. This will be the case
   * if there was a start time specified as part of the "Start from where last stopped" (aka
   * auto-resume) feature or if there is an EDL cut or commercial break that starts at time 0.
   */
  EDL::Edit edit;
  int starttime = 0;
  if (m_playerOptions.starttime > 0 || m_playerOptions.startpercent > 0)
  {
    if (m_playerOptions.startpercent > 0 && m_pDemuxer)
    {
      int playerStartTime = static_cast<int>((static_cast<double>(
          m_pDemuxer->GetStreamLength() * (m_playerOptions.startpercent / 100.0))));
      starttime = m_Edl.GetTimeAfterRestoringCuts(playerStartTime);
    }
    else
    {
      starttime = m_Edl.GetTimeAfterRestoringCuts(
          static_cast<int>(m_playerOptions.starttime * 1000)); // s to ms
    }
    CLog::Log(LOGDEBUG, "{} - Start position set to last stopped position: {}", __FUNCTION__,
              starttime);
  }
  else if (m_Edl.InEdit(starttime, &edit))
  {
    // save last edit times
    m_Edl.SetLastEditTime(edit.start);
    m_Edl.SetLastEditActionType(edit.action);

    if (edit.action == EDL::Action::CUT)
    {
      starttime = edit.end;
      CLog::Log(LOGDEBUG, "{} - Start position set to end of first cut: {}", __FUNCTION__,
                starttime);
    }
    else if (edit.action == EDL::Action::COMM_BREAK)
    {
      if (m_SkipCommercials)
      {
        starttime = edit.end;
        CLog::Log(LOGDEBUG, "{} - Start position set to end of first commercial break: {}",
                  __FUNCTION__, starttime);
      }

      const std::shared_ptr<CAdvancedSettings> advancedSettings =
          CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
      if (advancedSettings && advancedSettings->m_EdlDisplayCommbreakNotifications)
      {
        const std::string timeString =
            StringUtils::SecondsToTimeString(edit.end / 1000, TIME_FORMAT_MM_SS);
        CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(25011), timeString);
      }
    }
  }

  if (starttime > 0)
  {
    double startpts = DVD_NOPTS_VALUE;
    if (m_pDemuxer)
    {
      if (m_pDemuxer->SeekTime(starttime, true, &startpts))
        CLog::Log(LOGDEBUG, "{} - starting demuxer from: {}", __FUNCTION__, starttime);
      else
        CLog::Log(LOGDEBUG, "{} - failed to start demuxing from: {}", __FUNCTION__, starttime);
    }

    if (m_pSubtitleDemuxer)
    {
      if (m_pSubtitleDemuxer->SeekTime(starttime, false, &startpts))
        CLog::Log(LOGDEBUG, "{} - starting subtitle demuxer from: {}", __FUNCTION__, starttime);
      else
        CLog::Log(LOGDEBUG, "{} - failed to start subtitle demuxing from: {}", __FUNCTION__,
                  starttime);
    }

    m_clock.Discontinuity(DVD_MSEC_TO_TIME(starttime));
  }

  UpdatePlayState(0);

  SetCaching(CACHESTATE_FLUSH);
}

void CVideoPlayer::Process()
{
  // Try to resolve the correct mime type. This can take some time, for example if a requested
  // item is located at a slow/not reachable remote source. So, do mime type detection in vp worker
  // thread, not directly when initalizing the player to keep GUI responsible.
  m_item.SetMimeTypeForInternetFile();

  CServiceBroker::GetWinSystem()->RegisterRenderLoop(this);

  Prepare();

  while (!m_bAbortRequest)
  {
    ContinueVS10Action();
    if (ParentLifecyclePending())
    {
      m_waitingForVideoFlush = true;
      HandleMessages();
      m_waitingForVideoFlush = false;
      const bool complete = ContinueParentLifecycle();
      SynchronizeStreams(false);
      if (!complete)
      {
        CThread::Sleep(10ms);
        continue;
      }
    }
    // check display lost
    if (m_displayLost)
    {
      // Startup synchronization may progress without admitting seeks, resets
      // or replacement while the display remains lost.
      m_waitingForVideoFlush = true;
      HandleMessages();
      m_waitingForVideoFlush = false;
      SynchronizeStreams(false);
      CThread::Sleep(50ms);
      continue;
    }

    // check if in an edit (cut or commercial break) that should be automatically skipped
    CheckAutoSceneSkip();

    // handle messages send to this thread, like seek or demuxer reset requests
    HandleMessages();

    if (m_bAbortRequest)
      break;
    if (ParentLifecyclePending())
      continue;

    // should we open a new input stream?
    if (!m_pInputStream)
    {
      if (OpenInputStream() == false)
      {
        m_bAbortRequest = true;
        break;
      }
    }

    // should we open a new demuxer?
    if (!m_pDemuxer)
    {
      if (m_pInputStream->NextStream() == CDVDInputStream::NEXTSTREAM_NONE)
        break;

      if (m_pInputStream->IsEOF())
        break;

      if (OpenDemuxStream() == false)
      {
        m_bAbortRequest = true;
        break;
      }

      // on channel switch we don't want to close stream players at this
      // time. we'll get the stream change event later
      if (!m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER) ||
          !m_SelectionStreams.m_Streams.empty())
        OpenDefaultStreams();
#if defined(HAVE_LIBBLURAY)
      if (auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
        bluray->RequestMenuOverlayRepost();
#endif

      UpdatePlayState(0);
    }

    UpdateMenuDomainQueueDepth(false);

#if defined(HAVE_LIBBLURAY)
    if (m_bdjPopupPaused && m_playSpeed == DVD_PLAYSPEED_PAUSE)
    {
      auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream);
      if (!disc || !disc->PollPausedPopup())
      {
        if (disc)
          disc->ResumePopupPlayback();
        SetBdjPopupPause(false);
      }
      if (!m_bdjPopupPaused)
        continue; // Apply the queued speed change before reading the next packet.
    }
#endif

    // handle eventual seeks due to playspeed
    HandlePlaySpeed();
    if (ParentLifecyclePending())
      continue;

    // The busy dialog stays up through the startup prime; leave it as soon as the hold ends.
    if (m_avStartedPending && !m_clock.IsStartupPresentationHeld())
    {
      NotifyAVStarted();
      UpdatePlayState(0);
    }
    else
      UpdatePlayState(200);

    // make sure we run subtitle process here
    m_VideoPlayerSubtitle->Process(m_clock.GetClock() + m_State.time_offset - m_VideoPlayerVideo->GetSubtitleDelay(), m_State.time_offset);

    if (m_bdjPopupPaused && m_playSpeed == DVD_PLAYSPEED_PAUSE)
    {
      CThread::Sleep(10ms);
      continue;
    }

    // tell demuxer if we want to fill buffers
    if (m_demuxerSpeed != DVD_PLAYSPEED_PAUSE)
    {
      int audioLevel = 90;
      int videoLevel = 90;
      bool fillBuffer = false;
      if (m_CurrentAudio.id >= 0)
        audioLevel = m_VideoPlayerAudio->GetLevel();
      if (m_CurrentVideo.id >= 0)
        videoLevel = m_VideoPlayerVideo->GetLevel();
      if (videoLevel < 85 && audioLevel < 85)
      {
        fillBuffer = true;
      }
      if (m_pDemuxer)
        m_pDemuxer->FillBuffer(fillBuffer);
    }

    // If the queues are full, no need to read more, unless the full queue belongs
    // to a stream that replays: its replayed packets are dropped and never reach it.
    // Once one of its packets can't be told apart, they may reach it again
    if ((!m_VideoPlayerAudio->AcceptsData() && m_CurrentAudio.id >= 0 &&
         !(m_CurrentAudio.replaying && !m_CurrentAudio.replayPasses)) ||
        (!m_VideoPlayerVideo->AcceptsData() && m_CurrentVideo.id >= 0 &&
         !(m_CurrentVideo.replaying && !m_CurrentVideo.replayPasses)))
    {
      if (m_playSpeed == DVD_PLAYSPEED_PAUSE &&
          m_demuxerSpeed != DVD_PLAYSPEED_PAUSE)
      {
        if (m_pDemuxer)
          m_pDemuxer->SetSpeed(DVD_PLAYSPEED_PAUSE);
        m_demuxerSpeed = DVD_PLAYSPEED_PAUSE;
      }
      CThread::Sleep(10ms);
      continue;
    }

    // adjust demuxer speed; some rtsp servers wants to know for i.e. ff
    // delay pause until queue is full
    if (m_playSpeed != DVD_PLAYSPEED_PAUSE &&
        m_demuxerSpeed != m_playSpeed)
    {
      if (m_pDemuxer)
        m_pDemuxer->SetSpeed(m_playSpeed);
      m_demuxerSpeed = m_playSpeed;
    }

    DemuxPacket* pPacket = NULL;
    CDemuxStream *pStream = NULL;
    ReadPacket(pPacket, pStream);
    if (ParentLifecyclePending())
    {
      // DVD navigation can initiate a flush inside the demux read. Do not
      // replay the navigation callback or submit a packet from that old read.
      if (pPacket)
        CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      continue;
    }
    if (pPacket && !pStream)
    {
      /* probably a empty packet, just free it and move on */
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      continue;
    }

    if (!pPacket)
    {
      // when paused, demuxer could be be returning empty
      if (m_playSpeed == DVD_PLAYSPEED_PAUSE)
        continue;

      // check for a still frame state
      if (std::shared_ptr<CDVDInputStream::IMenus> pStream = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream))
      {
        // stills will be skipped
        if(m_dvd.state == DVDSTATE_STILL)
        {
          if (m_dvd.iDVDStillTime > 0ms)
          {
            const auto now = std::chrono::steady_clock::now();
            const auto duration = now - m_dvd.iDVDStillStartTime;

            if (duration >= m_dvd.iDVDStillTime)
            {
              m_dvd.iDVDStillTime = 0ms;
              m_dvd.iDVDStillStartTime = {};
              m_dvd.state = DVDSTATE_NORMAL;
              m_bdTimedStill = false;
              pStream->SkipStill();
              continue;
            }
          }
        }
      }

      // A short clip can be read to its end before its video starts (decoder
      // open and a display mode switch take longer than reading a few seconds
      // of intro). Hold a natural boundary until that video is in sync so the
      // drain below plays it out instead of flushing it. Player messages and
      // start-up sync keep running on each pass; the hold is bounded.
      if (HoldBoundaryForVideoStart())
      {
        CThread::Sleep(10ms);
        continue;
      }

      // if there is another stream available, reopen demuxer
      CDVDInputStream::ENextStream next = m_pInputStream->NextStream();
      if(next == CDVDInputStream::NEXTSTREAM_OPEN)
      {
        CloseDemuxer();

        SetCaching(CACHESTATE_DONE);
        bool flushOldStreams = false;
        if (auto menu = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream))
          flushOldStreams = menu->ConsumeDiscontinuityFlush();
        bool videoKeepAlive = false;
        bool naturalChain = false;
#if defined(HAVE_LIBBLURAY)
        if (auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
        {
          // A title change can reopen the demuxer without a matching STILL 0.
          m_overlayContainer.SetMenuStill(false);
          videoKeepAlive = bluray->ConsumeVideoCompatBoundary();
          naturalChain = bluray->ConsumeNaturalChainBoundary();
        }
#endif
        if (naturalChain &&
            CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoBdBoundaryDrain)
          DrainStreamsAtBoundary();
        if (videoKeepAlive)
        {
          m_bdAudioReuse = true;
          m_bdVideoReuse = true;
          FlushBuffers(DVD_NOPTS_VALUE, false, true);
          continue;
        }
        m_bdAudioReuse = false;
        m_bdVideoReuse = false;
        CloseStream(m_CurrentAudio, !flushOldStreams);
        CloseStream(m_CurrentVideo, !flushOldStreams);

        m_CurrentAudio.Clear();
        m_CurrentVideo.Clear();
        m_CurrentSubtitle.Clear();
        // A menu jump can reopen on a clip with a different timestamp origin.
        // Do not send the old clip's seek target to the new decoder.
        if (flushOldStreams)
          m_videoPrerollTarget = DVD_NOPTS_VALUE;
        continue;
      }

      // input stream asked us to just retry
      if(next == CDVDInputStream::NEXTSTREAM_RETRY)
      {
#if defined(HAVE_LIBBLURAY) && defined(HAS_LIBAMCODEC)
        // The demuxer has now handed off the last packets of the menu.
        // Queue EOS behind both HEVC layers so the decoder releases the
        // reordered tail before still-frame repetition. A single picture
        // keeps its own EOS NAL path, and ordinary starvation never gets EOS.
        if (auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream);
            disc && disc->ConsumeTerminalMenuStill() && m_CurrentVideo.inited &&
            m_CurrentVideo.hint.codec == AV_CODEC_ID_HEVC && m_CurrentVideo.packets > 1 &&
            m_processInfo->IsVideoHwDecoder())
        {
          CLog::Log(LOGDEBUG, "Blu-ray: draining {} video packets into an infinite menu still",
                    m_CurrentVideo.packets);
          // The Java menu stays interactive while the decoder drains. Attach
          // its live graphics only to pictures from this terminal still.
          m_overlayContainer.SetMenuStill(true);
          m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::VIDEO_DRAIN, true), 0);
        }
#endif
        CThread::Sleep(100ms);
        continue;
      }

      // End of input: a recovery requested or admitted before this point must not
      // reseek and flush while the tail drains; admission and execution recheck it.
      m_videoRecoveryEndOfStream = true;
      m_videoRecoveryGate.CancelPending();
      if (m_CurrentVideo.inited)
      {
        m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::VIDEO_DRAIN, true));
      }

      // The audio counterpart. A decoder that answers later than it is asked
      // is still holding the end of the soundtrack when the demuxer runs dry,
      // and until it hears this it is waiting for input that will never come.
      // The audio player's HasData stays true until that tail is out.
      if (m_CurrentAudio.inited)
        m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_EOF));

      m_CurrentAudio.inited = false;
      m_CurrentVideo.inited = false;
      m_CurrentSubtitle.inited = false;
      m_CurrentTeletext.inited = false;
      m_CurrentRadioRDS.inited = false;
      m_CurrentAudioID3.inited = false;

      // if we are caching, start playing it again
      SetCaching(CACHESTATE_DONE);

      // while players are still playing, keep going to allow seekbacks
      if (m_VideoPlayerAudio->HasData() ||
          m_VideoPlayerVideo->HasData())
      {
        CThread::Sleep(100ms);
        continue;
      }

      if (!m_pInputStream->IsEOF())
        CLog::Log(LOGINFO, "{} - eof reading from demuxer", __FUNCTION__);

      break;
    }

    // Drop the packets the demuxer replays after a subtitle stream change
    if (IsReplayedPacket(pStream, pPacket))
    {
      CDVDDemuxUtils::FreeDemuxPacket(pPacket);
      continue;
    }

    // see if we can find something better to play
    CheckBetterStream(m_CurrentAudio, pStream);
    if (!pPacket->isELPackage)
      CheckBetterStream(m_CurrentVideo, pStream);
    else if (m_CurrentVideo.id < 0 || m_bdVideoReuse)
    {
      // A disc resume can deliver the DV enhancement layer first. Select its
      // paired base stream and keep the original EL packet for ProcessPacket.
      CDemuxStream* base = m_pDemuxer->GetStream(pStream->demuxerId, 0);
      if (base && !base->disabled && base->type == STREAM_VIDEO &&
          base->demuxerId == pStream->demuxerId && base->source == pStream->source &&
          static_cast<CDemuxStreamVideo*>(base)->is_dual_track)
        CheckBetterStream(m_CurrentVideo, base);
    }
    CheckBetterStream(m_CurrentSubtitle, pStream);
    CheckBetterStream(m_CurrentTeletext, pStream);
    CheckBetterStream(m_CurrentRadioRDS, pStream);
    CheckBetterStream(m_CurrentAudioID3, pStream);

    // if it's a video packet then set the 3D MVC subtitle plane
    if (CheckIsCurrent(m_CurrentVideo, pStream, pPacket)) {
      pPacket->subtitlePlane = m_CurrentSubtitle.hint.m_3dSubtitlePlane;
    }

    // demux video stream
    if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_SUBTITLES_PARSECAPTIONS) && CheckIsCurrent(m_CurrentVideo, pStream, pPacket))
    {
      if (m_pCCDemuxer)
      {
        bool first = true;
        while (!m_bAbortRequest)
        {
          DemuxPacket *pkt = m_pCCDemuxer->Read(first ? pPacket : NULL);
          if (!pkt)
            break;

          first = false;
          if (m_pCCDemuxer->GetNrOfStreams() != m_SelectionStreams.CountTypeOfSource(STREAM_SUBTITLE, STREAM_SOURCE_VIDEOMUX))
          {
            m_SelectionStreams.Clear(STREAM_SUBTITLE, STREAM_SOURCE_VIDEOMUX);
            m_SelectionStreams.Update(NULL, m_pCCDemuxer.get(), "");
            UpdateContent();
            OpenDefaultStreams(false);
          }
          CDemuxStream *pSubStream = m_pCCDemuxer->GetStream(pkt->iStreamId);
          if (pSubStream && m_CurrentSubtitle.id == pkt->iStreamId && m_CurrentSubtitle.source == STREAM_SOURCE_VIDEOMUX)
            ProcessSubData(pSubStream, pkt);
          else
            CDVDDemuxUtils::FreeDemuxPacket(pkt);
        }
      }
    }

    if (IsInMenuInternal())
    {
      if (std::shared_ptr<CDVDInputStream::IMenus> menu = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream))
      {
        double correction = menu->GetTimeStampCorrection();
        if (pPacket->dts != DVD_NOPTS_VALUE && pPacket->dts > correction)
          pPacket->dts -= correction;
        if (pPacket->pts != DVD_NOPTS_VALUE && pPacket->pts > correction)
          pPacket->pts -= correction;
      }
      if (m_dvd.syncClock)
      {
        m_clock.Discontinuity(pPacket->dts);
        m_dvd.syncClock = false;
      }
    }

    // process the packet
    ProcessPacket(pStream, pPacket);
  }
}

bool CVideoPlayer::CheckIsCurrent(const CCurrentStream& current,
                                  CDemuxStream* stream,
                                  DemuxPacket* pkg)
{
  if(current.id == pkg->iStreamId &&
     current.demuxerId == stream->demuxerId &&
     current.source == stream->source &&
     current.type == stream->type)
    return true;
  else
    return false;
}

bool CVideoPlayer::IsReplayedPacket(CDemuxStream* stream, DemuxPacket* packet)
{
  for (CCurrentStream* current : {&m_CurrentAudio, &m_CurrentVideo})
  {
    if (!current->replaying || !CheckIsCurrent(*current, stream, packet))
      continue;

    // The seek queued below is handled before the next read and its flush ends the replay.
    // Still replaying, it ended without one (not seekable, rejected by the demuxer, a failed
    // chapter seek): filter on.
    if (m_subtitleReplaySeek == SubtitleReplaySeek::QUEUED)
    {
      CLog::LogF(LOGWARNING, "seek for subtitle data ended without a flush");
      m_subtitleReplaySeek = SubtitleReplaySeek::SKIPPED;
    }

    // The demuxer reads a stream in order: up to the last packet delivered before the re-read
    // the packets are replayed, after it they are new. With a dts that is the cutoff, without
    // one the pts. Match position as well as PTS and size: an earlier packet
    // can acquire the same timestamp on reread. Count matches at that position
    // because several TrueHD frames can share one block. Any other DTS
    // past the cutoff ends the replay too.
    const double cutoff{current->replayDts};
    if (cutoff == DVD_NOPTS_VALUE)
    {
      current->replaying = false;
      return false;
    }
    if ((packet->dts == DVD_NOPTS_VALUE || packet->dts <= cutoff) &&
        packet->pts != DVD_NOPTS_VALUE && packet->pts == current->replayEnd.pts &&
        packet->iSize == current->replayEnd.size &&
        packet->filePosition == current->replayEnd.position && current->replayEndCount > 0 &&
        --current->replayEndCount == 0)
    {
      current->replaying = false;
      return true;
    }
    if (packet->dts != DVD_NOPTS_VALUE)
    {
      if (packet->dts <= cutoff)
        return true;
    }
    // Without a dts the packet is in decode order up to its pts (dts <= pts)
    else if (packet->pts != DVD_NOPTS_VALUE && packet->pts <= cutoff)
      return true;
    else
    {
      // Past the cutoff it may be reordered video. Before that last packet, one delivered with
      // the same pts and size is the replayed one.
      if (packet->pts != DVD_NOPTS_VALUE &&
          std::any_of(current->recentPackets.begin(), current->recentPackets.end(),
                      [packet](const CCurrentStream::RecentPacket& recent)
                      { return recent.pts == packet->pts && recent.size == packet->iSize; }))
        return true;
      // Without timestamps or a match it can't be told apart: a replayed packet the demuxer
      // gives another pts this time, one delivered without pts or forgotten (a reorder delay
      // longer than recentPackets), or a new one if the last packet came back changed. Seek as
      // without the replay. It goes on, the flush drops it, or it may be a duplicate if the seek
      // is skipped. Filtering goes on: replayed packets after it are still dropped.
      if (m_subtitleReplaySeek == SubtitleReplaySeek::NONE)
      {
        CLog::LogF(LOGDEBUG, "packet without dts while re-reading subtitle data, seeking");
        m_subtitleReplaySeek = SubtitleReplaySeek::QUEUED;
        SeekForSubtitleData();
      }
      current->replayPasses = true;
      return false;
    }

    current->replaying = false;
    return false;
  }

  return false;
}

void CVideoPlayer::ProcessPacket(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  // process packet if it belongs to selected stream.
  // for dvd's don't allow automatic opening of streams*/

  if (CheckIsCurrent(m_CurrentAudio, pStream, pPacket))
    ProcessAudioData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentVideo, pStream, pPacket))
    ProcessVideoData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentSubtitle, pStream, pPacket))
    ProcessSubData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentTeletext, pStream, pPacket))
    ProcessTeletextData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentRadioRDS, pStream, pPacket))
    ProcessRadioRDSData(pStream, pPacket);
  else if (CheckIsCurrent(m_CurrentAudioID3, pStream, pPacket))
    ProcessAudioID3Data(pStream, pPacket);
  else if (pPacket->isELPackage && m_CurrentVideo.id == 0 &&
           m_CurrentVideo.demuxerId == pStream->demuxerId && m_CurrentVideo.source == pStream->source)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayer::ProcessPacket packet from enhancement layer: size:{:d} dts:{:.3f} pts:{:.3f} dur:{:.3f}ms",
      pPacket->iSize, pPacket->dts/DVD_TIME_BASE, pPacket->pts/DVD_TIME_BASE, pPacket->duration/1000.0);
    m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, false));
  }
  else
  {
    CDVDDemuxUtils::FreeDemuxPacket(pPacket); // free it since we won't do anything with it
  }
}

void CVideoPlayer::CheckStreamChanges(CCurrentStream& current, CDemuxStream* stream)
{
  if (current.stream  != (void*)stream
  ||  current.changes != stream->changes)
  {
    /* check so that dmuxer hints or extra data hasn't changed */
    /* if they have, reopen stream */

    if (current.hint != CDVDStreamInfo(*stream, true))
    {
      m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_DEMUX);
      m_SelectionStreams.Update(m_pInputStream, m_pDemuxer.get());
      UpdateContent();
      OpenDefaultStreams(false);
    }

    current.stream = (void*)stream;
    current.changes = stream->changes;
  }
}

void CVideoPlayer::ProcessAudioData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentAudio, pStream);

  bool checkcont = CheckContinuity(m_CurrentAudio, pPacket);
  UpdateTimestamps(m_CurrentAudio, pPacket);

  if (checkcont && (m_CurrentAudio.avsync == CCurrentStream::AV_SYNC_CHECK))
    m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;

  bool drop = false;
  if (CheckPlayerInit(m_CurrentAudio))
    drop = true;

  /*
   * If CheckSceneSkip() returns true then demux point is inside an EDL cut and the packets are dropped.
   */
  EDL::Edit edit;
  if (CheckSceneSkip(m_CurrentAudio))
    drop = true;
  else if (m_Edl.InEdit(DVD_TIME_TO_MSEC(m_CurrentAudio.dts + m_offset_pts), &edit) &&
           edit.action == EDL::Action::MUTE)
  {
    drop = true;
  }
  CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayer::ProcessAudioData size:{:d} dts:{:.3f} pts:{:.3f} dur:{:.3f}ms, clock:{:.3f} drop:{:d} level:{:d}",
    pPacket->iSize, pPacket->dts/DVD_TIME_BASE, pPacket->pts/DVD_TIME_BASE, pPacket->duration/1000.0, m_clock.GetClock() / DVD_TIME_BASE, drop, m_VideoPlayerAudio->GetLevel());

  m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));

  if (!drop)
    m_CurrentAudio.packets++;
}

void CVideoPlayer::ProcessVideoData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentVideo, pStream);
  bool checkcont = false;

  if( pPacket->iSize != 4) //don't check the EOF_SEQUENCE of stillframes
  {
    checkcont = CheckContinuity(m_CurrentVideo, pPacket);
    UpdateTimestamps(m_CurrentVideo, pPacket);
  }
  if (checkcont && (m_CurrentVideo.avsync == CCurrentStream::AV_SYNC_CHECK))
    m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;

  bool drop = false;
  if (CheckPlayerInit(m_CurrentVideo))
    drop = true;

  if (CheckSceneSkip(m_CurrentVideo))
    drop = true;

  m_CurrentVideo.lastdts = pPacket->dts;

  // CLog::Log(LOGDEBUG, "CVideoPlayer::ProcessVideoData size:{:d} dts:{:.3f} pts:{:.3f} dur:{:.3f}ms, clock:{:.3f} level:{:d}",
  //   pPacket->iSize, pPacket->dts/DVD_TIME_BASE, pPacket->pts/DVD_TIME_BASE, pPacket->duration/1000.0,
  //   static_cast<double>(m_clock.GetClock()/DVD_TIME_BASE), m_VideoPlayerVideo->GetLevel());

  m_VideoPlayerVideo->SendMessage(
      std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop, m_videoPrerollTarget));

  if (!drop)
    m_CurrentVideo.packets++;
}

namespace
{
// Text subtitle codecs whose events we can cache and re-emit cheaply on seek.
// Image subtitles (PGS/DVB/DVD/XSUB -> CDVDOverlayCodecFFmpeg) are excluded:
// large packets, and a windowed cache for them was found unreliable.
bool IsCachableTextSubtitle(AVCodecID codec)
{
  switch (codec)
  {
    case AV_CODEC_ID_TEXT:
    case AV_CODEC_ID_SUBRIP:
    case AV_CODEC_ID_SSA:
    case AV_CODEC_ID_ASS:
    case AV_CODEC_ID_MOV_TEXT:
    case AV_CODEC_ID_WEBVTT:
      return true;
    default:
      return false;
  }
}

// Deep-copy the fields a subtitle packet carries. Text subtitles have no crypto
// and effectively no side data, so neither is copied.
DemuxPacket* CopySubtitlePacket(const DemuxPacket* src)
{
  DemuxPacket* copy = CDVDDemuxUtils::AllocateDemuxPacket(src->iSize);
  if (!copy)
    return nullptr;
  if (src->iSize > 0 && src->pData)
    std::memcpy(copy->pData, src->pData, src->iSize);
  copy->iSize = src->iSize;
  copy->pts = src->pts;
  copy->dts = src->dts;
  copy->duration = src->duration;
  copy->iStreamId = src->iStreamId;
  copy->demuxerId = src->demuxerId;
  copy->iGroupId = src->iGroupId;
  copy->subtitlePlane = src->subtitlePlane;
  copy->m_ptsOffsetCorrection = src->m_ptsOffsetCorrection;
  return copy;
}

constexpr size_t SUBTITLE_SEEK_CACHE_MAX_BYTES = 32 * 1024 * 1024;
} // namespace

void CVideoPlayer::ProcessSubData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentSubtitle, pStream);

  UpdateTimestamps(m_CurrentSubtitle, pPacket);

  bool drop = false;
  if (CheckPlayerInit(m_CurrentSubtitle))
    drop = true;

  if (CheckSceneSkip(m_CurrentSubtitle))
    drop = true;

  // Drop from delivery a packet that re-reads an event the last seek already
  // re-emitted, so it is not added a second time. NOTE: the subtitle player
  // ignores the message drop flag, so flagging the packet is not enough - it must
  // not be handed over at all. Both ASS and SubRip render via libass, but the add
  // paths differ: the SSA codec uses ass_process_chunk, which dedups re-reads by
  // the file's ReadOrder (so this stayed invisible for ASS); SubRip/text goes
  // through CSubtitlesAdapter::AddEvent, which allocates a fresh event with no
  // dedup, so a delivered re-read becomes a visible second copy. Matched once,
  // then forgotten. The packet is still cached below.
  bool suppressDup = false;
  if (!m_subtitleReinjectedPts.empty() && pPacket->pts != DVD_NOPTS_VALUE &&
      m_subtitleSeekCacheStreamId == m_CurrentSubtitle.id)
  {
    const double eps = DVD_MSEC_TO_TIME(1);
    auto it = std::find_if(m_subtitleReinjectedPts.begin(), m_subtitleReinjectedPts.end(),
                           [&](double p) { return std::abs(p - pPacket->pts) < eps; });
    if (it != m_subtitleReinjectedPts.end())
    {
      suppressDup = true;
      m_subtitleReinjectedPts.erase(it);
      // TEMP (doubled-subtitle-on-seek diagnostic): re-read matched a reinjected line.
      CLog::Log(LOGDEBUG, "CVideoPlayer: subtitle re-read suppressed at {:.3f}s",
                pPacket->pts / DVD_TIME_BASE);
    }
    else
    {
      // TEMP diagnostic: a re-read that did NOT match. If it is near a reinjected pts
      // (just outside the 1ms window) it is the same line drifted -> the double.
      double best = std::abs(m_subtitleReinjectedPts.front() - pPacket->pts);
      for (double p : m_subtitleReinjectedPts)
        best = std::min(best, std::abs(p - pPacket->pts));
      if (best < DVD_MSEC_TO_TIME(100))
        CLog::Log(LOGDEBUG,
                  "CVideoPlayer: subtitle re-read NOT suppressed at {:.3f}s (nearest "
                  "reinjected {:.1f}ms away) - possible double",
                  pPacket->pts / DVD_TIME_BASE, best * 1000.0 / DVD_TIME_BASE);
    }
  }

  // Cache the selected embedded text subtitle so the event active at a later
  // seek target can be re-emitted (the demuxer won't re-read it after a seek).
  // This fast path is always on (free); must happen before SendMessage takes
  // ownership of the packet.
  if (STREAM_SOURCE_MASK(pStream->source) == STREAM_SOURCE_DEMUX &&
      IsCachableTextSubtitle(pStream->codec))
  {
    if (m_subtitleSeekCacheStreamId != m_CurrentSubtitle.id ||
        m_subtitleSeekCacheDemuxerId != m_CurrentSubtitle.demuxerId)
    {
      ClearSubtitleSeekCache(); // selection changed -> rebuild for the new stream
      m_subtitleSeekCacheStreamId = m_CurrentSubtitle.id;
      m_subtitleSeekCacheDemuxerId = m_CurrentSubtitle.demuxerId;
    }
    CacheSubtitlePacket(pPacket);
  }

  if (suppressDup)
    CDVDDemuxUtils::FreeDemuxPacket(pPacket); // own it; free since we won't deliver it
  else
    m_VideoPlayerSubtitle->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));

  if(m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
    m_VideoPlayerSubtitle->UpdateOverlayInfo(std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream), LIBDVDNAV_BUTTON_NORMAL);
}

void CVideoPlayer::ProcessTeletextData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentTeletext, pStream);

  UpdateTimestamps(m_CurrentTeletext, pPacket);

  bool drop = false;
  if (CheckPlayerInit(m_CurrentTeletext))
    drop = true;

  if (CheckSceneSkip(m_CurrentTeletext))
    drop = true;

  m_VideoPlayerTeletext->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
}

void CVideoPlayer::ProcessRadioRDSData(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentRadioRDS, pStream);

  UpdateTimestamps(m_CurrentRadioRDS, pPacket);

  bool drop = false;
  if (CheckPlayerInit(m_CurrentRadioRDS))
    drop = true;

  if (CheckSceneSkip(m_CurrentRadioRDS))
    drop = true;

  m_VideoPlayerRadioRDS->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
}

void CVideoPlayer::ProcessAudioID3Data(CDemuxStream* pStream, DemuxPacket* pPacket)
{
  CheckStreamChanges(m_CurrentAudioID3, pStream);

  UpdateTimestamps(m_CurrentAudioID3, pPacket);

  bool drop = false;
  if (CheckPlayerInit(m_CurrentAudioID3))
    drop = true;

  if (CheckSceneSkip(m_CurrentAudioID3))
    drop = true;

  m_VideoPlayerAudioID3->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(pPacket, drop));
}

void CVideoPlayer::ClearSubtitleSeekCache()
{
  for (auto& [pts, pkt] : m_subtitleSeekCache)
    CDVDDemuxUtils::FreeDemuxPacket(pkt);
  m_subtitleSeekCache.clear();
  m_subtitleSeekCovered.clear();
  m_subtitleReinjectedPts.clear();
  m_subtitleSeekNewRun = true;
  m_subtitleSeekCurRun = -1;
  m_subtitleSeekCacheStreamId = -1;
  m_subtitleSeekCacheDemuxerId = -1;
  m_subtitleSeekCacheBytes = 0;
  m_pSubtitleCatchupDemuxer.reset();
  m_pSubtitleCatchupInput.reset();
}

void CVideoPlayer::CacheSubtitlePacket(DemuxPacket* pPacket)
{
  if (!pPacket || pPacket->pts == DVD_NOPTS_VALUE)
    return;

  const double start = pPacket->pts;
  const double end = pPacket->duration > 0 ? start + pPacket->duration : start;

  // Extend the current contiguous coverage run (a new run was armed by the last
  // seek / file open). Gaps between events within a run are absorbed so they
  // read as "demuxed, no subtitle" rather than "never read".
  if (m_subtitleSeekNewRun || m_subtitleSeekCurRun < 0 ||
      m_subtitleSeekCurRun >= static_cast<int>(m_subtitleSeekCovered.size()))
  {
    m_subtitleSeekCovered.emplace_back(start, end);
    m_subtitleSeekCurRun = static_cast<int>(m_subtitleSeekCovered.size()) - 1;
    m_subtitleSeekNewRun = false;
  }
  else
  {
    auto& run = m_subtitleSeekCovered[m_subtitleSeekCurRun];
    run.first = std::min(run.first, start);
    run.second = std::max(run.second, end);
  }

  // Already cached (re-read after a seek-back) -> dedup on pts key.
  if (m_subtitleSeekCache.find(start) != m_subtitleSeekCache.end())
    return;

  if (m_subtitleSeekCacheBytes + static_cast<size_t>(pPacket->iSize) >
      SUBTITLE_SEEK_CACHE_MAX_BYTES)
  {
    if (m_subtitleSeekCacheBytes < SUBTITLE_SEEK_CACHE_MAX_BYTES)
      CLog::Log(LOGWARNING,
                "CVideoPlayer: subtitle seek-recall cache hit {} MiB cap; not caching further",
                SUBTITLE_SEEK_CACHE_MAX_BYTES / (1024 * 1024));
    m_subtitleSeekCacheBytes = SUBTITLE_SEEK_CACHE_MAX_BYTES; // latch so the warn fires once
    return;
  }

  DemuxPacket* copy = CopySubtitlePacket(pPacket);
  if (!copy)
    return;
  m_subtitleSeekCacheBytes += static_cast<size_t>(copy->iSize);
  m_subtitleSeekCache[start] = copy;
}

std::vector<DemuxPacket*> CVideoPlayer::FindActiveSubtitlePackets(double pts)
{
  std::vector<DemuxPacket*> active;
  for (const auto& [start, pkt] : m_subtitleSeekCache)
  {
    if (start > pts)
      break; // map is ordered by start; nothing later can be active at pts
    if (pkt->duration > 0 && start + pkt->duration > pts)
      active.push_back(pkt);
  }
  return active;
}

bool CVideoPlayer::IsSubtitlePtsCovered(double pts) const
{
  // Small tolerance so a seek that lands a frame inside the run boundary still
  // counts as covered.
  const double eps = DVD_MSEC_TO_TIME(200);
  for (const auto& [from, to] : m_subtitleSeekCovered)
  {
    if (pts >= from - eps && pts <= to + eps)
      return true;
  }
  return false;
}

void CVideoPlayer::ReinjectSubtitlePackets(const std::vector<DemuxPacket*>& packets)
{
  for (const DemuxPacket* src : packets)
  {
    DemuxPacket* copy = CopySubtitlePacket(src);
    if (!copy)
      continue;
    // Straight to the subtitle player: this bypasses ProcessSubData/CheckPlayerInit,
    // whose dts < startpts rule would otherwise drop an event that began before the
    // seek target. drop=false -> the overlay codec decodes it and adds the overlay.
    m_VideoPlayerSubtitle->SendMessage(std::make_shared<CDVDMsgDemuxerPacket>(copy, false));
    // TEMP (doubled-subtitle-on-seek diagnostic): what was re-fed at the seek.
    CLog::Log(LOGDEBUG, "CVideoPlayer: subtitle reinject [{:.3f}..{:.3f}]s",
              src->pts / DVD_TIME_BASE,
              (src->pts + (src->duration > 0 ? src->duration : 0)) / DVD_TIME_BASE);
    // Remember it so the demuxer's own re-read of the same event is suppressed
    // once (see ProcessSubData), preventing a doubled overlay.
    if (src->pts != DVD_NOPTS_VALUE)
      m_subtitleReinjectedPts.push_back(src->pts);
  }
}

void CVideoPlayer::FetchActiveSubtitleFromFile(double seekTimeMs, double targetPts, int streamId)
{
  // Lazily stand up a second demuxer on the same file. Its own input stream means
  // its own file position, so seeking it cannot disturb playback. Mirrors the
  // .sup branch of AddSubtitleFile().
  if (!m_pSubtitleCatchupDemuxer)
  {
    auto input = CDVDFactoryInputStream::CreateInputStream(nullptr, m_item);
    if (!input || !input->Open())
      return;
    if (auto hlsInput = CDVDFactoryInputStream::ReopenIfRedirectedToHls(input))
    {
      input = hlsInput;
      if (!input->Open())
        return;
    }
    auto demux = std::make_shared<CDVDDemuxFFmpeg>();
    if (!demux->Open(input, false))
      return;
    m_pSubtitleCatchupInput = input;
    m_pSubtitleCatchupDemuxer = demux;
  }

  // No cache-level pre-check here: this runs straight after FlushBuffers /
  // SetCaching(CACHESTATE_FLUSH), so the player is always in the caching state
  // with level 0 at this point - a pre-check would skip the fallback every time
  // (it did). The wall-clock budget below is the real guard: it bounds how long
  // this synchronous read can hold up playback on slow storage, regardless.

  // Read from a window before the target so an event that began earlier (a long
  // sign) is still seen; the backward seek lands on the video keyframe <= that,
  // so the effective reach is >= the window. Kept modest so the bounded read can
  // actually finish - dialogue events are short.
  constexpr double CATCHUP_WINDOW_MS = 10000.0;
  double from = seekTimeMs - CATCHUP_WINDOW_MS;
  if (from < 0)
    from = 0;
  if (!m_pSubtitleCatchupDemuxer->SeekTime(from, true))
    return;

  // Read forward to the target, keeping the active event(s) for the wanted stream.
  // The wall-clock budget bounds how long this synchronous read can delay playback
  // resume on slow storage (we block the Process thread while reading); a packet
  // count caps pathological input. On a budget/packet abort the recall is simply
  // skipped - best-effort, never a stall.
  constexpr int MAX_PACKETS = 8000;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
  int wanted = 0;
  bool reachedTarget = false;
  for (int i = 0; i < MAX_PACKETS; ++i)
  {
    if (std::chrono::steady_clock::now() >= deadline)
    {
      CLog::Log(LOGDEBUG, "CVideoPlayer: subtitle seek-recall fallback hit time budget");
      break;
    }

    DemuxPacket* pkt = m_pSubtitleCatchupDemuxer->Read();
    if (!pkt)
      break;

    // Bring raw demuxer timestamps onto the player's corrected timeline (same as
    // CVideoPlayer::ReadPacket does for the main demuxer), so they match the
    // cache keys and the playback clock.
    UpdateCorrection(pkt, m_offset_pts);

    const bool isWanted = pkt->iStreamId == streamId && pkt->pts != DVD_NOPTS_VALUE;
    if (isWanted)
    {
      CacheSubtitlePacket(pkt); // copies into the cache + extends coverage
      ++wanted;
    }

    // Stop once any stream has advanced past the target (pts increase monotonically
    // within the contiguous read).
    const double ref = pkt->pts != DVD_NOPTS_VALUE ? pkt->pts : pkt->dts;
    const bool passedTarget = ref != DVD_NOPTS_VALUE && ref > targetPts;
    CDVDDemuxUtils::FreeDemuxPacket(pkt);
    if (passedTarget)
    {
      reachedTarget = true;
      break;
    }
  }

  auto active = FindActiveSubtitlePackets(targetPts);
  ReinjectSubtitlePackets(active);
  if (active.empty())
  {
    // Still nothing active: distinguish a genuine dialogue gap at the target from
    // an event that began before the read window (a long sign). Log the cached
    // events bracketing the target.
    double prevS = -1.0, prevE = -1.0, nextS = -1.0;
    auto next = m_subtitleSeekCache.lower_bound(targetPts);
    if (next != m_subtitleSeekCache.end())
      nextS = next->first / DVD_TIME_BASE;
    if (next != m_subtitleSeekCache.begin())
    {
      auto prev = std::prev(next);
      prevS = prev->first / DVD_TIME_BASE;
      prevE = (prev->second->duration > 0 ? prev->first + prev->second->duration : prev->first) /
              DVD_TIME_BASE;
    }
    CLog::Log(LOGDEBUG,
              "CVideoPlayer: subtitle seek-recall fallback no active event at {:.3f}s "
              "(reachedTarget={}, read {} events, prev [{:.3f}..{:.3f}]s, next {:.3f}s, cache {})",
              targetPts / DVD_TIME_BASE, reachedTarget, wanted, prevS, prevE, nextS,
              m_subtitleSeekCache.size());
  }
}

void CVideoPlayer::RecallSubtitlesAfterSeek(double startPts, double seekTimeMs)
{
  // Only embedded text subtitles; the cache must be for the current stream.
  if (m_CurrentSubtitle.id < 0 || startPts == DVD_NOPTS_VALUE ||
      m_subtitleSeekCacheStreamId != m_CurrentSubtitle.id)
    return;

  m_subtitleReinjectedPts.clear();

  // Fast path (always on): the active event was already demuxed during playback.
  std::vector<DemuxPacket*> active = FindActiveSubtitlePackets(startPts);
  if (!active.empty())
  {
    CLog::Log(LOGDEBUG, "CVideoPlayer: subtitle seek-recall hit ({} event(s)) at {:.3f}s",
              active.size(), startPts / DVD_TIME_BASE);
    ReinjectSubtitlePackets(active);
    return;
  }

  // Cache miss: the target is in never-demuxed territory (e.g. seeking back before
  // a resume point). Reading it from the file competes for I/O, so it is gated by
  // a setting (default on) and skipped if the cache is already low.
  if (m_subtitleSeekRecallFromFile && !IsSubtitlePtsCovered(startPts))
  {
    CLog::Log(LOGDEBUG, "CVideoPlayer: subtitle seek-recall miss at {:.3f}s; reading from file",
              startPts / DVD_TIME_BASE);
    FetchActiveSubtitleFromFile(seekTimeMs, startPts, m_CurrentSubtitle.id);
  }
}

CacheInfo CVideoPlayer::GetCachingTimes()
{
  CacheInfo info{};

  if (!m_pInputStream || !m_pDemuxer)
    return info;

  XFILE::SCacheStatus status;
  if (!m_pInputStream->GetCacheStatus(&status))
    return info;

  const uint64_t& maxforward = status.maxforward;
  const uint64_t& cached = status.forward;
  const uint32_t& currate = status.currate;
  const uint32_t& maxrate = status.maxrate;
  const uint32_t& lowrate = status.lowrate;

  int64_t length = m_pInputStream->GetLength();
  int64_t remain = length - m_pInputStream->Seek(0, SEEK_CUR);

  if (length <= 0 || remain < 0)
    return info;

  double queueTime = GetQueueTime();
  double play_sbp = DVD_MSEC_TO_TIME(m_pDemuxer->GetStreamLength()) / length;
  double queued = 1000.0 * queueTime / play_sbp;

  info.level = 0.0;
  info.offset = (cached + queued) / length;
  info.time = 0.0;
  info.valid = true;

  if (currate == 0)
    return info;

  // estimated playback time of current cached bytes
  const double cacheTime = (static_cast<double>(cached) / currate) + (queueTime / 1000.0);

  // cache level as current forward bytes / max forward bytes [0.0 - 1.0]
  const double cacheLevel = (maxforward > 0) ? static_cast<double>(cached) / maxforward : 0.0;

  info.time = cacheTime;

  if (lowrate > 0)
  {
    // buffer is full & our read rate is too low
    CLog::Log(LOGDEBUG, "Readrate {} was too low with {} required", lowrate, maxrate);
    info.level = -1.0;
  }
  else
    info.level = cacheLevel;

  return info;
}

void CVideoPlayer::SynchronizeStreams(bool allowRecovery)
{
  if (!m_pInputStream || ParentLifecyclePending() || m_bAbortRequest || m_bStop)
    return;
  if (WaitForActiveAreaDetection())
  {
    SetCaching(CACHESTATE_INIT);
    return;
  }
  // sync streams to clock
  if ((m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
      (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC))
  {
    unsigned int threshold = 20;
    if (m_pInputStream->IsRealtime())
      threshold = 40;

    bool video = (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
                 (m_CurrentVideo.packets == 0 && m_CurrentAudio.packets > threshold) ||
                 (!m_VideoPlayerAudio->AcceptsData() && (m_VideoPlayerVideo->GetLevel() < 10));
    bool audio = m_CurrentAudio.id < 0 || (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC) ||
                 (m_CurrentAudio.packets == 0 && m_CurrentVideo.packets > threshold) ||
                 (!m_VideoPlayerVideo->AcceptsData() && (m_VideoPlayerAudio->GetLevel() < 10));

    // Bounded wait for a real start PTS before anchoring the master clock.
    // After a seek the Amlogic codec can answer the brief post-reset DRAIN with
    // a spurious VC_EOF, so the video player reports a NOPTS start time; the
    // demuxer likewise hands NOPTS on the first post-seek packet, so both start
    // times can come back unset. The "video && audio" branch below would then
    // fall through to m_clock.Discontinuity(0), pinning the master clock tens of
    // seconds behind the real stream position: every frame gets a huge ttd, the
    // renderer holds the whole AML capture-buffer pool, the decoder starves, and
    // the 5s frame-timeout reset loop produces a long picture freeze while audio
    // keeps running. Defer anchoring until a real PTS arrives (it lands within a
    // few frames); bound the wait so a genuinely timestamp-less stream still
    // starts, then anchor exactly as before.
    bool deferNoPts = (m_CurrentAudio.starttime == DVD_NOPTS_VALUE &&
                       m_CurrentVideo.starttime == DVD_NOPTS_VALUE);
    bool provisionalDiscClock = false;
    if (deferNoPts)
    {
      if (m_syncStartPtsWait == std::chrono::steady_clock::time_point{})
        m_syncStartPtsWait = std::chrono::steady_clock::now();
      else if (std::chrono::steady_clock::now() - m_syncStartPtsWait >=
               std::chrono::milliseconds(2000))
      {
        CLog::Log(LOGWARNING, "VideoPlayer::Sync - no valid start pts after 2000ms, "
                              "anchoring clock anyway");
        deferNoPts = false;
        provisionalDiscClock = m_CurrentVideo.id >= 0 &&
                               m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY);
      }
    }
    else
      m_syncStartPtsWait = {};

    if (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC &&
        (m_CurrentAudio.avsync == CCurrentStream::AV_SYNC_CONT ||
         m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC))
    {
      CLog::Log(LOGDEBUG, LOGAUDIO, "VideoPlayer::Sync - Audio - Waiting, clock: {:.3f}", m_clock.GetClock());
      m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;
      m_VideoPlayerAudio->SendMessage(
          std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, m_clock.GetClock()), 1);
    }
    else if (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC &&
             (m_CurrentVideo.avsync == CCurrentStream::AV_SYNC_CONT ||
             m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC))
    {
      CLog::Log(LOGDEBUG, LOGVIDEO, "VideoPlayer::Sync - Video - Waiting, clock: {:.3f}", m_clock.GetClock());
      m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_videoRecoveryStartPts = DVD_NOPTS_VALUE;
      m_videoRecoveryStartTime = DVD_NOPTS_VALUE;
      m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;
      m_VideoPlayerVideo->SendMessage(
          std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, m_clock.GetClock()), 1);
    }
    else if (video && audio && !deferNoPts)
    {
      double clock = 0;
      if (m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
        CLog::Log(LOGDEBUG, "VideoPlayer::Sync - Audio - pts: {:.3f}, cache: {:.3f}, totalcache: {:.3f}, packets:{:d} level:{:d}",
                             m_CurrentAudio.starttime / DVD_TIME_BASE, m_CurrentAudio.cachetime / DVD_TIME_BASE, m_CurrentAudio.cachetotal / DVD_TIME_BASE, m_CurrentAudio.packets, m_VideoPlayerAudio->GetLevel());
      if (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
        CLog::Log(LOGDEBUG, "VideoPlayer::Sync - Video - pts: {:.3f}, cache: {:.3f}, totalcache: {:.3f}, packets:{:d} level:{:d}",
                             m_CurrentVideo.starttime / DVD_TIME_BASE, m_CurrentVideo.cachetime / DVD_TIME_BASE, m_CurrentVideo.cachetotal / DVD_TIME_BASE, m_CurrentVideo.packets, m_VideoPlayerVideo->GetLevel());

      // LAV sync fix: When using LAV passthrough sync with both audio and video streams,
      // wait for video to have valid PTS before sending RESYNC to audio.
      // This prevents audio from syncing to a clock that doesn't account for video latency.
      // NOTE: We still process video RESYNC normally - only audio RESYNC is delayed.
      int algoValue = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
                                        CSettings::SETTING_COREELEC_AMLOGIC_DV_AUDIO_SEAMLESSBRANCH);
      bool enableLavStyle = ((algoValue == 3) || (algoValue == 5));
      bool waitingForVideoPts = enableLavStyle && (m_CurrentVideo.id >= 0) && (m_CurrentVideo.starttime == DVD_NOPTS_VALUE);
      const double firstAudioPts = m_VideoPlayerAudio->GetFirstSourcePts();
      // Audio packets are quantized, so after a key-frame cut or resume seek the first
      // audio frame may start up to one audio frame (32 ms AC3/EAC3) after the first
      // video frame. The anchored clock then drops only that much leading video.
      constexpr double startupAudioLeadTolerance = DVD_MSEC_TO_TIME(50);
      // Hold every decoded start and every supported bitstream; the engine releases the hold
      // at once when the receiver is already locked to the output format.
      const bool startupCodec =
          !IsPassthrough() || AEStartupPrime::IsPrimeCodec(m_CurrentAudio.hint.codec);
      // With the setting off the startup hold, prime and display-reset restart never run,
      // so playback keeps the stock start.
      const bool startupEnabled = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_AUDIO_STARTUP_PRIME);
      const bool startupCandidate =
          startupEnabled && m_startupSyncPending && !waitingForVideoPts &&
          !m_pInputStream->IsRealtime() && m_playSpeed == DVD_PLAYSPEED_NORMAL &&
          firstAudioPts != DVD_NOPTS_VALUE && startupCodec;
      const bool startupHandoff =
          startupCandidate &&
          (m_CurrentVideo.id < 0 ||
           firstAudioPts <= m_CurrentVideo.starttime + startupAudioLeadTolerance);
      if (startupCandidate && !startupHandoff)
        CLog::Log(LOGINFO, "VideoPlayer::Sync - startup hold skipped, audio starts {:.3f}s after video",
                  (firstAudioPts - m_CurrentVideo.starttime) / DVD_TIME_BASE);

      if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && m_CurrentVideo.packets > 0 &&
          m_playSpeed == DVD_PLAYSPEED_PAUSE)
      {
        clock = m_CurrentVideo.starttime;
      }
      else if (m_CurrentAudio.starttime != DVD_NOPTS_VALUE && m_CurrentAudio.packets > 0)
      {
        clock = m_CurrentAudio.starttime - m_CurrentAudio.cachetime;

        // Live streams start with the reserve upstream keeps: the whole sink cache
        // plus 400 ms. Without it the live audio queue runs dry shortly after a
        // tune, the realtime speed adjust drops the clock 5% for 10-16 s and, with
        // no resampling, ActiveAE corrects audio by 100+ ms every ~2 s.
        if (m_pInputStream->IsRealtime())
          clock = m_CurrentAudio.starttime - m_CurrentAudio.cachetotal - DVD_MSEC_TO_TIME(400);

        if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && (m_CurrentVideo.packets > 0))
        {
          const double videoClock = m_CurrentVideo.starttime - m_CurrentVideo.cachetotal;
          if (m_pInputStream->IsRealtime())
          {
            // For live streams, keep the audio-derived clock even when video starts
            // later. MPEG-TS muxing puts audio PTS hundreds of ms before video PTS
            // (normal for H264 keyframe intervals). Pulling the clock up to video via
            // max(audio, video) forces ActiveAE to skip/delay hundreds of ms of audio:
            // passthrough can only correct in 32ms AC3 frame steps (6-8s convergence),
            // and decoded audio skip loops race against incoming data causing multi-
            // second mute. The video decoder catches up almost instantly by dropping
            // early frames; ~1s of blank screen during channel switch is invisible.
            // The previous -1000ms realtime offset was always negated by max() anyway.
            CLog::Log(LOGDEBUG, "VideoPlayer::Sync - live stream: keeping audio "
                      "clock {:.3f}, video starts {:.3f}s later",
                      clock / DVD_TIME_BASE,
                      (videoClock - clock) / DVD_TIME_BASE);
          }
          else if (videoClock < clock)
          {
            // Video starts before audio. After a seek the demuxer hands the
            // decoder a key-frame at or before the seek target while audio
            // starts at the target itself, so videoClock can sit up to a full
            // GOP behind. Pulling the master clock back to videoClock either
            // makes ActiveAE crawl forward one passthrough frame at a time
            // (TrueHD/AC3 — audible multi-second dropouts) or leaves decoded
            // audio queued waiting for the clock to advance to its PTS
            // (multi-second silence). Cap at 2s so the clock stays anchored
            // on the audio seek target; the late-frame drop in
            // VideoPlayerVideo::OutputPicture then prevents the renderer
            // from presenting the pre-target reference frames.
            if ((clock - videoClock) > DVD_SEC_TO_TIME(2))
            {
              CLog::Log(LOGDEBUG, "VideoPlayer::Sync - video start {:.3f}s behind audio, "
                        "limiting clock pullback (video:{:.3f} audio:{:.3f})",
                        (clock - videoClock) / DVD_TIME_BASE,
                        videoClock / DVD_TIME_BASE, clock / DVD_TIME_BASE);
            }
            else
            {
              clock = videoClock;
            }
          }
          else
          {
            // Sync to the later start time to avoid desync
            clock = std::max(clock, videoClock);
          }
        }
      }
      else if (m_CurrentVideo.starttime != DVD_NOPTS_VALUE && m_CurrentVideo.packets > 0)
      {
        clock = m_CurrentVideo.starttime - m_CurrentVideo.cachetotal;
      }

      m_clock.Discontinuity(clock);
      if (!startupHandoff)
        m_clock.ReleaseStartupPresentation();
      else
      {
        // Publish the owner before arming: a display loss racing the arm then still
        // records a re-prime, which is dropped again if the arm fails.
        const auto menus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
        const bool canRestart = CanSeek() && !IsInMenuInternal() &&
                                (!menus || menus->IsTimeSearchAllowed());
        {
          std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
          if (g_startupWindowOwner != this)
          {
            g_startupWindowOwner = this;
            g_startupWindowStart = {};
            g_startupRestarts = 0;
          }
          if (g_startupWindowStart == std::chrono::steady_clock::time_point{})
            g_startupWindowStart = std::chrono::steady_clock::now();
          g_startupReprimeOwner = this;
          g_startupReprimePending = false;
          g_startupReprimeCanRestart = canRestart;
        }
        // The clock stays frozen at this position until AE commits the first
        // native burst's presentation time, so video cannot move ahead of audio.
        if (m_VideoPlayerAudio->ArmStartupSync(true))
          SetCaching(CACHESTATE_DONE);
        else
        {
          m_clock.ReleaseStartupPresentation();
          ClearStartupReprime(this);
          CLog::Log(LOGDEBUG, "VideoPlayer::Sync - startup hold unavailable");
        }
      }
      m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_videoRecoveryStartPts = DVD_NOPTS_VALUE;
      m_videoRecoveryStartTime = DVD_NOPTS_VALUE;
      m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_NONE;
      m_VideoPlayerVideo->SendMessage(
          std::make_shared<CDVDMsgDouble>(
              provisionalDiscClock ? CDVDMsg::VIDEO_RESYNC_NO_PTS : CDVDMsg::GENERAL_RESYNC, clock),
          1);

      // Only send RESYNC to audio if video PTS is valid (LAV sync fix)
      // This prevents audio from syncing to garbage during video startup
      if (!waitingForVideoPts)
      {
        m_startupSyncPending = false;
        m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_INSYNC;
        m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_NONE;
        m_VideoPlayerAudio->SendMessage(
            std::make_shared<CDVDMsgDouble>(CDVDMsg::GENERAL_RESYNC, clock), 1);
      }

      SetCaching(CACHESTATE_DONE);
      UpdatePlayState(0);

      m_syncTimer.Set(3000ms);

      if (!m_State.streamsReady)
      {
        // The startup prime keeps pictures off screen. Keep the busy dialog of the open
        // up instead of a black fullscreen video until audio and video start together.
        if (m_clock.IsStartupPresentationHeld())
          m_avStartedPending = true;
        else
          NotifyAVStarted();
        m_State.streamsReady = true;
#if defined(HAS_LIBAMCODEC)
        // Audio-only startup has no video hint; retire the file's hold as well
        // so a video stream added later retains normal playback I/O protection.
        if (m_CurrentVideo.id < 0)
          aml_subtitle_active_area_startup_complete(aml_subtitle_active_area_source());
#endif
      }
    }
    else
    {
      // exceptions for which stream players won't start properly
      // Open and flush also set stalled. Wait until the worker has actually run out
      // of input before discarding the startup packets to find another keyframe.
      if (allowRecovery && m_CurrentAudio.id >= 0 && m_CurrentVideo.id >= 0 &&
          !m_VideoPlayerAudio->AcceptsData() &&
          m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_STARTING &&
          m_CurrentVideo.packets > 10 && m_VideoPlayerVideo->IsInputExhausted() &&
          m_VideoPlayerVideo->IsStalled())
      {
        m_VideoPlayerAudio->AcceptsData();
        CLog::Log(LOGWARNING, "VideoPlayer::Sync - stream player video does not start, flushing buffers");
        FlushBuffers(DVD_NOPTS_VALUE, true, true, {}, true);
      }
    }
  }
}

void CVideoPlayer::CheckCacheReadStall()
{
  // This runs on the player thread with a demux read on the stack. Only pause
  // for the existing non-realtime starvation policy; completion and recovery
  // stay in HandlePlaySpeed after the read returns. Never flush or seek here.
  if (m_bAbortRequest || m_bStop || m_displayLost || ParentLifecyclePending() ||
      m_caching != CACHESTATE_DONE || m_playSpeed != DVD_PLAYSPEED_NORMAL || !m_pInputStream ||
      m_pInputStream->IsRealtime() || IsInMenuInternal() ||
      (m_CurrentVideo.hint.flags & StreamFlags::FLAG_STILL_IMAGES))
    return;

  if (((m_VideoPlayerAudio->IsStalled() && m_CurrentAudio.inited) ||
       (m_VideoPlayerVideo->IsStalled() && m_CurrentVideo.inited)) &&
      m_syncTimer.IsTimePast() &&
      (m_VideoPlayerAudio->GetLevel() <= 20 || m_VideoPlayerVideo->GetLevel() <= 20))
    SetCaching(CACHESTATE_FULL);
}

void CVideoPlayer::HandlePlaySpeed()
{
  if (WaitForActiveAreaDetection())
  {
    SetCaching(CACHESTATE_INIT);
    // Intentional startup waiting must not look like a stalled/broken stream.
    m_videoWedgePts = DVD_NOPTS_VALUE;
    m_brokenFileStallStart = {};
    m_brokenFileStallBytes = -1;
    m_brokenFileStallStarveLogged = false;
    return;
  }
  const bool isInMenu = IsInMenuInternal();
  const bool tolerateStall =
      isInMenu || (m_CurrentVideo.hint.flags & StreamFlags::FLAG_STILL_IMAGES);

  if (tolerateStall && m_caching != CACHESTATE_DONE)
    SetCaching(CACHESTATE_DONE);

  if (m_caching == CACHESTATE_FULL)
  {
    CacheInfo cache = GetCachingTimes();
    if (cache.valid)
    {
      if (cache.level < 0.0)
      {
        CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(21454), g_localizeStrings.Get(21455));
        SetCaching(CACHESTATE_INIT);
      }
      // Note: Previously used cache.level >= 1 would keep video stalled
      // event after cache was full
      // Talk link: https://github.com/xbmc/xbmc/pull/23760
      if (cache.time > m_messageQueueTimeSize)
        SetCaching(CACHESTATE_INIT);
    }
    else
    {
      if ((!m_VideoPlayerAudio->AcceptsData() && m_CurrentAudio.id >= 0) ||
          (!m_VideoPlayerVideo->AcceptsData() && m_CurrentVideo.id >= 0))
        SetCaching(CACHESTATE_INIT);
    }

    // if audio stream stalled, wait until demux queue filled 10%
    if (m_pInputStream->IsRealtime() &&
        (m_CurrentAudio.id < 0 || m_VideoPlayerAudio->GetLevel() > 10))
    {
      SetCaching(CACHESTATE_INIT);
    }
  }

  if (m_caching == CACHESTATE_INIT)
  {
    // if all enabled streams have been inited we are done
    if ((m_CurrentVideo.id >= 0 || m_CurrentAudio.id >= 0) &&
        (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_STARTING) &&
        (m_CurrentAudio.id < 0 || m_CurrentAudio.syncState != IDVDStreamPlayer::SYNC_STARTING))
      SetCaching(CACHESTATE_PLAY);

    // handle exceptions
    if (m_CurrentAudio.id >= 0 && m_CurrentVideo.id >= 0)
    {
      if ((!m_VideoPlayerAudio->AcceptsData() || !m_VideoPlayerVideo->AcceptsData()) &&
          m_cachingTimer.IsTimePast())
      {
        SetCaching(CACHESTATE_DONE);
      }
    }
  }

  if (m_caching == CACHESTATE_PLAY)
  {
    // if all enabled streams have started playing we are done
    if ((m_CurrentVideo.id < 0 || !m_VideoPlayerVideo->IsStalled()) &&
        (m_CurrentAudio.id < 0 || !m_VideoPlayerAudio->IsStalled()))
      SetCaching(CACHESTATE_DONE);
  }

  // Do not count intentional holds toward the playing-output watchdog.
  const bool watchVideoOutput = !m_clock.IsPaused() && m_playSpeed == DVD_PLAYSPEED_NORMAL &&
                                m_caching == CACHESTATE_DONE && !tolerateStall;
  if (!watchVideoOutput)
    m_videoWedgePts = DVD_NOPTS_VALUE;

  if (m_caching == CACHESTATE_DONE)
  {
    if (m_playSpeed == DVD_PLAYSPEED_NORMAL && !tolerateStall)
    {
      // take action if audio or video stream is stalled
      if (((m_VideoPlayerAudio->IsStalled() && m_CurrentAudio.inited) ||
           (m_VideoPlayerVideo->IsStalled() && m_CurrentVideo.inited)) &&
          m_syncTimer.IsTimePast())
      {
        if (m_pInputStream->IsRealtime())
        {
          if ((m_CurrentAudio.id >= 0 && m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
               m_VideoPlayerAudio->IsStalled()) ||
              (m_CurrentVideo.id >= 0 && m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
               (m_VideoPlayerVideo->GetLevel() == 0)))
          {
            CLog::Log(LOGDEBUG, "Stream stalled, start buffering. Audio: {} - Video: {}",
                      m_VideoPlayerAudio->GetLevel(), m_VideoPlayerVideo->GetLevel());

            if (m_VideoPlayerAudio->AcceptsData() && m_VideoPlayerVideo->AcceptsData())
              SetCaching(CACHESTATE_FULL);
            else
            {
              FlushBuffers(DVD_NOPTS_VALUE, false, true);
              return;
            }
          }
        }
        else
        {
          // start caching if audio and video are running dry
          if ((m_VideoPlayerAudio->GetLevel() <= 20) || (m_VideoPlayerVideo->GetLevel() <= 20))
          {
            SetCaching(CACHESTATE_FULL);
          }
          else if (m_CurrentAudio.id >= 0 && m_CurrentAudio.inited &&
                   m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
                   m_VideoPlayerAudio->GetLevel() == 0)
          {
            CLog::Log(LOGDEBUG,"CVideoPlayer::HandlePlaySpeed - audio stream stalled, triggering re-sync");
            FlushBuffers(DVD_NOPTS_VALUE, true, true, [this] {
              CDVDMsgPlayerSeek::CMode mode;
              mode.time = (int)GetUpdatedTime();
              mode.backward = false;
              mode.accurate = true;
              mode.sync = true;
              m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
            }, true);
            return;
          }
        }
      }
      // care for live streams
      else if (m_pInputStream->IsRealtime())
      {
        // Skip SpeedAdjust for passthrough audio: the message queue level (aq)
        // drains near-instantly for passthrough since packets are tiny, so aq:0
        // triggers SpeedAdjust -0.05 immediately and aq>4 is never reached to
        // restore it. The clock then drifts at -50ms/s for the entire session,
        // creating persistent sync oscillation in ActiveAE.
        if (m_CurrentAudio.id >= 0 && !IsPassthrough() &&
            m_clock.GetClock() > DVD_MSEC_TO_TIME(1000))
        {
          double adjust = -1.0; // a unique value
          if (m_clock.GetSpeedAdjust() >= 0 && m_VideoPlayerAudio->GetLevel() < 1) {
            CLog::Log(LOGDEBUG, "VideoPlayer:Speed adjust:-0.05 aq:{:d}", m_VideoPlayerAudio->GetLevel());
             adjust = -0.05;
          }
          if (m_clock.GetSpeedAdjust() < 0 && m_VideoPlayerAudio->GetLevel() > 4) {
            CLog::Log(LOGDEBUG, "VideoPlayer:Speed adjust:0.0 aq:{:d}", m_VideoPlayerAudio->GetLevel());
            adjust = 0.0;
          }
          if (adjust != -1.0)
          {
            m_clock.SetSpeedAdjust(adjust);
          }
        }
      }

      // Video feed/drain WEDGE recovery. Amlogic can get stuck retrying
      // codec_write in AddData and never drain GetPicture. An accurate
      // reseek aborts that write and resynchronizes both streams.
      if (watchVideoOutput)
      {
        const double rpts = m_renderManager.GetFramePts();
        const bool saturated =
            m_CurrentVideo.id >= 0 && m_CurrentVideo.inited &&
            m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
            !m_VideoPlayerVideo->AcceptsData();

        // A time-limited queue can refill between samples. New packets
        // prove the feed progressed even if both samples report full.
        // A real deadlock can still fill only the time limit.
        const auto now = std::chrono::steady_clock::now();
        const bool displayLost = m_displayLost;
        const unsigned int displayGeneration = m_displayResetGeneration;
        if (!saturated || rpts == DVD_NOPTS_VALUE || displayLost)
          m_videoWedgePts = DVD_NOPTS_VALUE;
        else if (rpts != m_videoWedgePts || displayGeneration != m_videoWedgeDisplayGeneration ||
                 (m_inputTimeBound && m_CurrentVideo.packets != m_videoWedgePackets))
        {
          m_videoWedgePts = rpts;
          m_videoWedgeDisplayGeneration = displayGeneration;
          m_videoWedgePackets = m_CurrentVideo.packets;
          m_videoWedgeStart = now;
        }
        else if (now - m_videoWedgeStart > std::chrono::milliseconds(2000))
        {
          CLog::Log(LOGWARNING,
                    "CVideoPlayer::HandlePlaySpeed - video output wedged (input "
                    "full, render pts frozen at {:.3f}s for >2s) - reseeking to recover",
                    rpts / DVD_TIME_BASE);
          m_videoWedgePts = DVD_NOPTS_VALUE; // disarm; re-arms next pass
          FlushBuffers(DVD_NOPTS_VALUE, true, true, [this] {
            CDVDMsgPlayerSeek::CMode mode;
            mode.time = (int)GetUpdatedTime();
            mode.backward = false;
            mode.accurate = true;
            mode.sync = true;
            m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
          }, true);
          return;
        }
      }
    }
  }

  // Broken-file gate: both A/V streams stalled for 5+ seconds while we
  // expect normal forward playback. Corrupt mkv index / mid-stream cluster
  // breakage manifests here -- the demuxer can't produce packets but isn't
  // returning EOF either. On some Amlogic setups this leads the kernel codec
  // into a stall or crash; we abort early instead.
  //
  // Corroborated by source read progress: a garbage / zero-filled tail
  // (aborted unrar, partial download) keeps the demuxer reading at I/O
  // speed without producing a single packet, while a stalled source (NFS
  // outage, sleeping disk) reads next to nothing. Only the former is a
  // broken file; plain starvation is left to the rebuffering path above.
  //
  // (Seek-wedge variant -- av_seek_frame stuck on the same kind of corrupt
  //  source -- is handled separately inside CDVDDemuxFFmpeg::SeekTime, since
  //  this thread is itself blocked during that case.)
  const bool brokenFileSetting =
      m_pDemuxer && m_pInputStream && !m_pInputStream->IsRealtime() &&
      m_playSpeed == DVD_PLAYSPEED_NORMAL && !tolerateStall &&
      m_CurrentAudio.inited && m_CurrentVideo.inited &&
      m_VideoPlayerAudio->IsStalled() && m_VideoPlayerVideo->IsStalled() &&
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_VIDEOPLAYER_DETECT_BROKEN_FILES);
  if (brokenFileSetting)
  {
    const auto now = std::chrono::steady_clock::now();
    if (m_brokenFileStallStart == std::chrono::steady_clock::time_point{})
    {
      m_brokenFileStallStart = now;
      m_brokenFileStallBytes = m_pDemuxer->GetSourceReadBytes();
    }
    else if (now - m_brokenFileStallStart >= std::chrono::seconds(5))
    {
      const int64_t readBytes = m_pDemuxer->GetSourceReadBytes();
      if (readBytes >= 0 && m_brokenFileStallBytes >= 0 &&
          readBytes - m_brokenFileStallBytes >= CDVDDemux::BROKEN_SOURCE_MIN_SCAN_BYTES)
      {
        if (!m_brokenFileNotified)
        {
          m_brokenFileNotified = true;
          CLog::Log(LOGERROR,
                    "CVideoPlayer::HandlePlaySpeed - broken file: audio and "
                    "video both stalled for 5+ seconds during normal playback "
                    "while the demuxer keeps reading - stopping playback");
          CGUIDialogKaiToast::QueueNotification(CGUIDialogKaiToast::Warning,
                                                g_localizeStrings.Get(55009),
                                                g_localizeStrings.Get(55010),
                                                TOAST_DISPLAY_TIME * 2);
        }
        m_pDemuxer->MarkBroken();
      }
      else if (!m_brokenFileStallStarveLogged)
      {
        m_brokenFileStallStarveLogged = true;
        CLog::Log(LOGWARNING,
                  "CVideoPlayer::HandlePlaySpeed - audio and video stalled "
                  "for 5+ seconds without demuxer read progress - treating "
                  "as I/O starvation, not a broken file");
      }
    }
  }
  else
  {
    m_brokenFileStallStart = {};
    m_brokenFileStallBytes = -1;
    m_brokenFileStallStarveLogged = false;
  }

  SynchronizeStreams(true);
  if (ParentLifecyclePending())
    return;

  // handle ff/rw
  if (m_playSpeed != DVD_PLAYSPEED_NORMAL && m_playSpeed != DVD_PLAYSPEED_PAUSE)
  {
    if (isInMenu)
    {
      // this can't be done in menu
      SetPlaySpeed(DVD_PLAYSPEED_NORMAL);

    }
    else
    {
      bool check = true;

      // tempo is normal playback at a different clock speed: every frame is
      // decoded and shown, so there is no ff/rw lag to catch up on
      if (DVD_IsTempoSpeed(m_playSpeed))
        check = false;
      // only check if we have video
      else if (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC)
        check = false;
      // video message queue either initiated or already seen eof
      else if (m_CurrentVideo.inited == false && m_playSpeed >= 0)
        check = false;
      // don't check if time has not advanced since last check
      else if (m_SpeedState.lasttime == GetTime())
        check = false;
      // skip if frame at screen has no valid timestamp
      else if (m_VideoPlayerVideo->GetCurrentPts() == DVD_NOPTS_VALUE)
        check = false;
      // skip if frame on screen has not changed
      else if (m_SpeedState.lastpts == m_VideoPlayerVideo->GetCurrentPts() &&
               (m_SpeedState.lastpts > m_State.dts || m_playSpeed > 0))
        check = false;

      if (check)
      {
        m_SpeedState.lastpts  = m_VideoPlayerVideo->GetCurrentPts();
        m_SpeedState.lasttime = GetTime();
        m_SpeedState.lastabstime = m_clock.GetAbsoluteClock();

        double error;
        error  = m_clock.GetClock() - m_SpeedState.lastpts;
        error *= m_playSpeed / abs(m_playSpeed);

        // allow a bigger error when going ff, the faster we go
        // the the bigger is the error we allow
        if (m_playSpeed > DVD_PLAYSPEED_NORMAL)
        {
          double errorwin = static_cast<double>(m_playSpeed) / DVD_PLAYSPEED_NORMAL;
          if (errorwin > 8.0)
            errorwin = 8.0;
          error /= errorwin;
        }
        CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayer::Process - ffd/rwd: lastpts:{:.3f} clock:{:.3f} lastseekpts:{:.3f} speed:{:d} error:{:.3f}",
          m_SpeedState.lastpts / 1000000.0, m_clock.GetClock() / 1000000.0, m_SpeedState.lastseekpts / 1000000.0, (int)m_playSpeed, error / 1000000.0);

        if (std::abs(error) > DVD_MSEC_TO_TIME(1000))
        {
          error  = (m_clock.GetClock() - m_SpeedState.lastseekpts) / 1000;

          if (std::abs(error) > 1000 || (m_VideoPlayerVideo->IsRewindStalled() && std::abs(error) > 100))
          {
            m_SpeedState.lastseekpts = m_clock.GetClock();
            int direction = (m_playSpeed > 0) ? 1 : -1;
            double iTime = (m_clock.GetClock() + m_State.time_offset + 1000000.0 * direction) / 1000;
            CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayer::Process - Seeking to catch up, error was: {:.3f} time:{:.3f}", error / 1000.0, iTime/1000.0);
            CDVDMsgPlayerSeek::CMode mode;
            mode.time = iTime;
            mode.backward = (m_playSpeed < 0);
            mode.accurate = false;
            mode.restore = false;
            mode.trickplay = true;
            // A trickplay seek without sync marks an FF/RW scan step; the seek
            // handler drops such a step when any newer seek is queued.
            mode.sync = false;
            QueueScanSeek(mode);
          }
        }
      }
    }
  }

  // reset tempo
  if (!m_State.cantempo)
  {
    float currentTempo = m_processInfo->GetNewTempo();
    if (currentTempo != 1.0f)
    {
      SetTempo(1.0f);
    }
  }
}

bool CVideoPlayer::CheckPlayerInit(CCurrentStream& current)
{
  if (current.inited)
    return false;

  if (current.startpts != DVD_NOPTS_VALUE)
  {
    if(current.dts == DVD_NOPTS_VALUE)
    {
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayer::{} - Dropping packet type:{:d} dts:{:.3f} to get to start point at {:.3f}",
        __FUNCTION__, current.player,  current.dts / 1000000.0, current.startpts / 1000000.0);
      return true;
    }

    if ((current.startpts - current.dts) > DVD_SEC_TO_TIME(20))
    {
      CLog::Log(LOGDEBUG, "{} - too far to decode before finishing seek", __FUNCTION__);
      // Keep the decoded-video floor in step when either stream relaxes preroll.
      if (m_videoPrerollTarget != DVD_NOPTS_VALUE)
        m_videoPrerollTarget = current.dts;
      if(m_CurrentAudio.startpts != DVD_NOPTS_VALUE)
        m_CurrentAudio.startpts = current.dts;
      if(m_CurrentVideo.startpts != DVD_NOPTS_VALUE)
        m_CurrentVideo.startpts = current.dts;
      if(m_CurrentSubtitle.startpts != DVD_NOPTS_VALUE)
        m_CurrentSubtitle.startpts = current.dts;
      if(m_CurrentTeletext.startpts != DVD_NOPTS_VALUE)
        m_CurrentTeletext.startpts = current.dts;
      if(m_CurrentRadioRDS.startpts != DVD_NOPTS_VALUE)
        m_CurrentRadioRDS.startpts = current.dts;
      if (m_CurrentAudioID3.startpts != DVD_NOPTS_VALUE)
        m_CurrentAudioID3.startpts = current.dts;
    }

    if(current.dts < current.startpts)
    {
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayer::{} - dropping packet type:{:d} dts:{:.3f} to get to start point at {:.3f}",
        __FUNCTION__, current.player,  current.dts / 1000000.0, current.startpts / 1000000.0);
      return true;
    }
  }

  if (current.dts != DVD_NOPTS_VALUE)
  {
    // More input after end of stream (e.g. a growing file): the tail was not the end.
    if (current.type == STREAM_VIDEO && !current.inited)
      m_videoRecoveryEndOfStream = false;
    current.inited = true;
    current.startpts = current.dts;
  }
  return false;
}

void CVideoPlayer::UpdateCorrection(DemuxPacket* pkt, double correction)
{
  pkt->m_ptsOffsetCorrection = correction;

  if(pkt->dts != DVD_NOPTS_VALUE)
    pkt->dts -= correction;
  if(pkt->pts != DVD_NOPTS_VALUE)
    pkt->pts -= correction;
}

void CVideoPlayer::UpdateTimestamps(CCurrentStream& current, DemuxPacket* pPacket)
{
  double dts = current.dts;
  /* update stored values */
  if(pPacket->dts != DVD_NOPTS_VALUE)
    dts = pPacket->dts;
  else if(pPacket->pts != DVD_NOPTS_VALUE)
    dts = pPacket->pts;
  current.dtsFromPts = pPacket->dts == DVD_NOPTS_VALUE;

  // A demuxer can fill in a missing PTS on reread. Keep the original size
  // even when both timestamps are absent. Only a real flush clears history.
  auto& slot = current.recentPackets[current.recentPacketsNext];
  if (slot.pts == DVD_NOPTS_VALUE)
  {
    if (slot.size >= 0)
      current.evictedMissingPts = true;
  }
  else if (current.recentPacketsEvictedPts == DVD_NOPTS_VALUE ||
           slot.pts > current.recentPacketsEvictedPts)
    current.recentPacketsEvictedPts = slot.pts;

  slot = {pPacket->pts, pPacket->iSize, pPacket->filePosition};
  current.lastPacket = slot;
  current.recentPacketsNext = (current.recentPacketsNext + 1) % current.recentPackets.size();

  /* calculate some average duration */
  if(pPacket->duration != DVD_NOPTS_VALUE)
    current.dur = pPacket->duration;
  else if(dts != DVD_NOPTS_VALUE && current.dts != DVD_NOPTS_VALUE)
    current.dur = 0.1 * (current.dur * 9 + (dts - current.dts));

  current.dts = dts;

  // CheckContinuity can withhold both timestamps while confirming a seam.
  // In that case dts still belongs to the previous packet.
  if (pPacket->dts != DVD_NOPTS_VALUE || pPacket->pts != DVD_NOPTS_VALUE)
    current.dispTime = pPacket->dispTime;
}

static void UpdateLimits(double& minimum, double& maximum, double dts)
{
  if(dts == DVD_NOPTS_VALUE)
    return;
  if(minimum == DVD_NOPTS_VALUE || minimum > dts) minimum = dts;
  if(maximum == DVD_NOPTS_VALUE || maximum < dts) maximum = dts;
}

bool CVideoPlayer::CheckContinuity(CCurrentStream& current, DemuxPacket* pPacket)
{
  if (m_playSpeed < DVD_PLAYSPEED_PAUSE)
    return false;

  if( pPacket->dts == DVD_NOPTS_VALUE || current.dts == DVD_NOPTS_VALUE)
    return false;

  double mindts = DVD_NOPTS_VALUE, maxdts = DVD_NOPTS_VALUE;
  UpdateLimits(mindts, maxdts, m_CurrentAudio.dts);
  UpdateLimits(mindts, maxdts, m_CurrentVideo.dts);
  UpdateLimits(mindts, maxdts, m_CurrentAudio.dts_end());
  UpdateLimits(mindts, maxdts, m_CurrentVideo.dts_end());

  /* if we don't have max and min, we can't do anything more */
  if( mindts == DVD_NOPTS_VALUE || maxdts == DVD_NOPTS_VALUE )
    return false;

  double correction = 0.0;
  if( pPacket->dts > maxdts + DVD_MSEC_TO_TIME(1000))
  {
    CLog::Log(LOGDEBUG,
              "CVideoPlayer::CheckContinuity - resync forward :{}, prev:{:f}, curr:{:f}, diff:{:f}",
              current.type, current.dts, pPacket->dts, pPacket->dts - maxdts);
    correction = pPacket->dts - maxdts;
  }

  /* if it's large scale jump, correct for it after having confirmed the jump
   * Files with DTS classic audio need a wider threshold to avoid false corrections */
  const bool hasDTSClassic = m_CurrentAudio.hint.codec == AV_CODEC_ID_DTS &&
                             m_CurrentAudio.hint.profile == AV_PROFILE_DTS;
  const double backwardThreshold = DVD_MSEC_TO_TIME(hasDTSClassic ? 1000 : 500);
  if (pPacket->dts + backwardThreshold < current.dts_end())
  {
    // At stream open the demuxer can emit packets whose DTS reflects the H.264
    // reorder buffer (up to ~bframes × frame_period — ~680ms for x264 with
    // bframes=16 b_pyramid=2 at 25fps) before the stream-start packet with
    // DTS≈0 arrives. That looks like a backward resync but is just the
    // encoder's reorder buffer normalising; applying a correction here drops
    // a PTS discontinuity into the audio queue that already holds
    // pre-correction packets, and ActiveAE::SyncStream then thrashes on it
    // for several seconds (audible IEC bitstream glitches on passthrough).
    // Real seeks always FlushBuffers, which resets current.packets to 0 —
    // so this gate distinguishes "stream just opened" from "stream seeked".
    // Scoped to H.264 video to match the reproduced root cause; other codecs
    // hit the outer 500ms threshold only in genuine resync cases.
    const bool isStreamStartReorderArtefact =
        current.type == STREAM_VIDEO &&
        current.hint.codec == AV_CODEC_ID_H264 &&
        current.packets < 64 && pPacket->dts < DVD_MSEC_TO_TIME(100);
    if (isStreamStartReorderArtefact)
    {
      CLog::Log(LOGDEBUG,
                "CVideoPlayer::CheckContinuity - stream-start reorder :{}, "
                "prev:{:f}, curr:{:f}, diff:{:f}",
                current.type, current.dts, pPacket->dts, pPacket->dts - current.dts);
    }
    else
    {
      CLog::Log(
          LOGDEBUG,
          "CVideoPlayer::CheckContinuity - resync backward :{}, prev:{:f}, curr:{:f}, diff:{:f}",
          current.type, current.dts, pPacket->dts, pPacket->dts - current.dts);
      correction = pPacket->dts - current.dts_end();
    }
  }
  else if(pPacket->dts < current.dts)
  {
    CLog::Log(LOGDEBUG,
              "CVideoPlayer::CheckContinuity - wrapback :{}, prev:{:f}, curr:{:f}, diff:{:f}",
              current.type, current.dts, pPacket->dts, pPacket->dts - current.dts);
  }

  double lastdts = pPacket->dts;
  if(correction != 0.0)
  {
    // we want the dts values of two streams to close, or for one to be invalid (e.g. from a missing audio stream)
    double this_dts = pPacket->dts;
    double that_dts = current.type == STREAM_AUDIO ? m_CurrentVideo.lastdts : m_CurrentAudio.lastdts;

    if (m_CurrentAudio.id == -1 || m_CurrentVideo.id == -1 ||
       current.lastdts == DVD_NOPTS_VALUE ||
       fabs(this_dts - that_dts) < DVD_MSEC_TO_TIME(1000))
    {
      m_offset_pts += correction;
      UpdateCorrection(pPacket, correction);
      lastdts = pPacket->dts;
      CLog::Log(LOGDEBUG, "CVideoPlayer::CheckContinuity - update correction: {:f}", correction);
      if (current.avsync == CCurrentStream::AV_SYNC_CHECK)
        current.avsync = CCurrentStream::AV_SYNC_CONT;
    }
    else
    {
      // not sure yet - flags the packets as unknown until we get confirmation on another audio/video packet
      pPacket->dts = DVD_NOPTS_VALUE;
      pPacket->pts = DVD_NOPTS_VALUE;
    }
  }
  else
  {
    if (current.avsync == CCurrentStream::AV_SYNC_CHECK)
      current.avsync = CCurrentStream::AV_SYNC_CONT;
  }
  current.lastdts = lastdts;
  return true;
}

bool CVideoPlayer::CheckSceneSkip(const CCurrentStream& current)
{
  if (!m_Edl.HasEdits())
    return false;

  if(current.dts == DVD_NOPTS_VALUE)
    return false;

  if(current.inited == false)
    return false;

  EDL::Edit edit;
  return m_Edl.InEdit(DVD_TIME_TO_MSEC(current.dts + m_offset_pts), &edit) &&
         edit.action == EDL::Action::CUT;
}

void CVideoPlayer::CheckAutoSceneSkip()
{
  if (!m_Edl.HasEdits())
    return;

  // Check that there is an audio and video stream.
  if((m_CurrentAudio.id < 0 || m_CurrentAudio.syncState != IDVDStreamPlayer::SYNC_INSYNC) ||
     (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC))
    return;

  // If there is a startpts defined for either the audio or video stream then VideoPlayer is still
  // still decoding frames to get to the previously requested seek point.
  if (m_CurrentAudio.inited == false ||
      m_CurrentVideo.inited == false)
    return;

  const int64_t clock = GetTime();

  const double correctClock = m_Edl.GetTimeAfterRestoringCuts(clock);
  EDL::Edit edit;
  if (!m_Edl.InEdit(correctClock, &edit))
  {
    // @note: Users are allowed to jump back into EDL commercial breaks
    // do not reset the last edit time if the last surpassed edit is a commercial break
    if (m_Edl.GetLastEditActionType() != EDL::Action::COMM_BREAK)
    {
      m_Edl.ResetLastEditTime();
    }
    return;
  }

  if (edit.action == EDL::Action::CUT)
  {
    if ((m_playSpeed > 0 && correctClock < (edit.start + 1000)) ||
        (m_playSpeed < 0 && correctClock < (edit.end - 1000)))
    {
      CLog::Log(LOGDEBUG, "{} - Clock in EDL cut [{} - {}]: {}. Automatically skipping over.",
                __FUNCTION__, CEdl::MillisecondsToTimeString(edit.start),
                CEdl::MillisecondsToTimeString(edit.end), CEdl::MillisecondsToTimeString(clock));

      // Seeking either goes to the start or the end of the cut depending on the play direction.
      int seek = m_playSpeed >= 0 ? edit.end : edit.start;
      if (m_Edl.GetLastEditTime() != seek)
      {
        CDVDMsgPlayerSeek::CMode mode;
        mode.time = seek;
        mode.backward = true;
        mode.accurate = true;
        mode.restore = false;
        mode.trickplay = false;
        mode.sync = true;
        m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));

        m_Edl.SetLastEditTime(seek);
        m_Edl.SetLastEditActionType(edit.action);
      }
    }
  }
  else if (edit.action == EDL::Action::COMM_BREAK)
  {
    // marker for commbreak may be inaccurate. allow user to skip into break from the back
    if (m_playSpeed >= 0 && m_Edl.GetLastEditTime() != edit.start && clock < edit.end - 1000)
    {
      const std::shared_ptr<CAdvancedSettings> advancedSettings =
          CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
      if (advancedSettings && advancedSettings->m_EdlDisplayCommbreakNotifications)
      {
        const std::string timeString =
            StringUtils::SecondsToTimeString((edit.end - edit.start) / 1000, TIME_FORMAT_MM_SS);
        CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(25011), timeString);
      }

      m_Edl.SetLastEditTime(edit.start);
      m_Edl.SetLastEditActionType(edit.action);

      if (m_SkipCommercials)
      {
        CLog::Log(LOGDEBUG,
                  "{} - Clock in commercial break [{} - {}]: {}. Automatically skipping to end of "
                  "commercial break",
                  __FUNCTION__, CEdl::MillisecondsToTimeString(edit.start),
                  CEdl::MillisecondsToTimeString(edit.end), CEdl::MillisecondsToTimeString(clock));

        CDVDMsgPlayerSeek::CMode mode;
        mode.time = edit.end;
        mode.backward = true;
        mode.accurate = true;
        mode.restore = false;
        mode.trickplay = false;
        mode.sync = true;
        m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
      }
    }
  }
}


void CVideoPlayer::SynchronizeDemuxer()
{
  if(IsCurrentThread())
    return;
  if(!m_messenger.IsInited())
    return;

  auto message = std::make_shared<CDVDMsgGeneralSynchronize>(500ms, SYNCSOURCE_PLAYER);
  m_messenger.Put(message);
  message->Wait(m_bStop, 0);
}

IDVDStreamPlayer* CVideoPlayer::GetStreamPlayer(unsigned int target)
{
  if(target == VideoPlayer_AUDIO)
    return m_VideoPlayerAudio;
  if(target == VideoPlayer_VIDEO)
    return m_VideoPlayerVideo;
  if(target == VideoPlayer_SUBTITLE)
    return m_VideoPlayerSubtitle;
  if(target == VideoPlayer_TELETEXT)
    return m_VideoPlayerTeletext;
  if(target == VideoPlayer_RDS)
    return m_VideoPlayerRadioRDS;
  if (target == VideoPlayer_ID3)
    return m_VideoPlayerAudioID3.get();
  return NULL;
}

void CVideoPlayer::SendPlayerMessage(std::shared_ptr<CDVDMsg> pMsg, unsigned int target)
{
  IDVDStreamPlayer* player = GetStreamPlayer(target);
  if(player)
    player->SendMessage(std::move(pMsg), 0);
}

void CVideoPlayer::OnExit()
{
  m_bdjPopupPaused = false;
  m_vs10Action.EndStream();
  CancelParentLifecycle();
  CLog::Log(LOGINFO, "CVideoPlayer::OnExit()");

#if defined(HAS_LIBAMCODEC)
  aml_subtitle_active_area_startup_complete(
      m_CurrentVideo.id >= 0 ? m_CurrentVideo.hint.subtitleProbeSource
                             : aml_subtitle_active_area_source());
#endif
  // set event to inform openfile something went wrong in case openfile is still waiting for this event
  SetCaching(CACHESTATE_DONE);

  // A failed or stopped open leaves an early prime without a stream.
  if (IAE* ae = CServiceBroker::GetActiveAE())
    ae->CancelEarlyPrime(m_earlyPrimeGen);

  FinishActiveAreaProgress();

  // close each stream
  if (!m_bAbortRequest)
    CLog::Log(LOGINFO, "VideoPlayer: eof, waiting for queues to empty");

  CFileItem fileItem(m_item);
  UpdateFileItemStreamDetails(fileItem);

  CloseStream(m_CurrentAudio, !m_bAbortRequest);
  CloseStream(m_CurrentVideo, !m_bAbortRequest);
  aml_detector_end_playback(m_detectorPlaybackId);
  CloseStream(m_CurrentTeletext,!m_bAbortRequest);
  CloseStream(m_CurrentRadioRDS, !m_bAbortRequest);
  CloseStream(m_CurrentAudioID3, !m_bAbortRequest);
  CloseStream(m_CurrentSubtitle, false);

  CServiceBroker::GetWinSystem()->UnregisterRenderLoop(this);

  IPlayerCallback *cb = &m_callback;
  CVideoSettings vs = m_processInfo->GetVideoSettings();
  m_outboundEvents->Submit([=]() {
    cb->StoreVideoSettings(fileItem, vs);
  });

  CBookmark bookmark;
  bookmark.totalTimeInSeconds = 0;
  bookmark.timeInSeconds = 0;
  if (m_State.startTime == 0)
  {
    bookmark.totalTimeInSeconds = m_State.timeMax / 1000;
    bookmark.timeInSeconds = m_State.time / 1000;
  }
  bookmark.player = m_name;
  bookmark.playerState = GetPlayerState();
  m_outboundEvents->Submit([=]() {
    cb->OnPlayerCloseFile(fileItem, bookmark);
  });

  // destroy objects
  m_renderManager.Flush(false, false);
  m_pDemuxer.reset();
  m_pSubtitleDemuxer.reset();
  m_subtitleDemuxerMap.clear();
  ClearSubtitleSeekCache();
  m_pCCDemuxer.reset();
  if (m_pInputStream.use_count() > 1)
    throw std::runtime_error("m_pInputStream reference count is greater than 1");
  m_pInputStream.reset();
  // Closing a disc can publish a final menu composition, even without a subtitle track.
  m_overlayContainer.Clear();

  // clean up all selection streams
  m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_NONE);

  // A queued restart seek is discarded below and would leave its clock pause behind.
  ReleaseStartupRestartClock(this, m_clock);
  m_messenger.End();

  CFFmpegLog::ClearLogLevel();
  m_bStop = true;

  bool error = m_error;
  bool close = m_bCloseRequest;
  m_outboundEvents->Submit([=]() {
    if (close)
      cb->OnPlayBackStopped();
    else if (error)
      cb->OnPlayBackError();
    else
      cb->OnPlayBackEnded();
  });
}

void CVideoPlayer::FinishSeek(bool trickplay)
{
  if (!trickplay)
    m_processInfo->SeekFinished(0);
  // DVDs issue a HOP_CHANNEL following the completed seek.
  if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
    m_dvd.state = DVDSTATE_SEEK;
  m_processInfo->SetStateSeeking(false);
}

void CVideoPlayer::QueueScanSeek(const CDVDMsgPlayerSeek::CMode& mode)
{
  // A scan step targets the clock from before any queued user seek, so queued
  // behind that seek it would undo it. User time and chapter seeks queue under
  // the same lock, so they are either seen here or queued behind the step,
  // which the seek handler then drops.
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (!GetVideoSeekQueueState().HasQueuedUserSeek())
    m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
}

void CVideoPlayer::QueueChapterSeek(int chapter)
{
  // Serialized with QueueScanSeek; see there.
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(chapter));
}

void CVideoPlayer::QueueRewindResync(bool backward)
{
  // A queued user seek realigns the clock itself, and a seek from the current
  // pts queued behind it would undo it. Owe the resync to that seek instead;
  // the seek branch re-queues it if the user seek ends without a flush.
  double iTime = m_VideoPlayerVideo->GetCurrentPts();
  if (iTime == DVD_NOPTS_VALUE)
    iTime = m_clock.GetClock();

  // Seek admission queues under the same lock, so a user seek is either seen
  // here or queued behind the resync, which then hands its debt to that seek.
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (GetVideoSeekQueueState().HasQueuedUserSeek())
  {
    m_rewindResync = backward;
    return;
  }
  m_rewindResync.reset();

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = (iTime + m_State.time_offset) / 1000;
  mode.backward = backward;
  mode.accurate = true;
  mode.trickplay = true;
  mode.sync = true;
  mode.restore = false;
  mode.rewindResync = true;
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
}

bool CVideoPlayer::QueueTimeSeek(const CDVDMsgPlayerSeek::CMode& mode,
                                 bool largeStep,
                                 std::optional<uint64_t> expectedIntent)
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  // Every intent change is admitted under this lock, so a delayed request
  // that was based on an older intent can't override a newer destination.
  if (expectedIntent && CServiceBroker::GetDataCacheCore().GetSeekIntent() != *expectedIntent)
  {
    CLog::Log(LOGDEBUG, "CVideoPlayer::QueueTimeSeek - dropped superseded seek to {:.0f}",
              mode.time);
    return false;
  }
  auto request = std::make_shared<CDVDMsgPlayerSeek>(mode);
  if (m_messenger.Put(request) == MSGQ_OK)
  {
    m_pendingSeek = request;
    int64_t target = std::llround(mode.time + (mode.relative ? m_State.time : 0));
    if (!mode.restore)
      target = m_Edl.GetTimeWithoutCuts(target);
    // The limits are zero until the first state update after Prepare().
    if (m_State.timeMax > m_State.timeMin)
      target = std::clamp(target, static_cast<int64_t>(m_State.timeMin),
                          static_cast<int64_t>(m_State.timeMax));
    CServiceBroker::GetDataCacheCore().AdmitSeekTarget(target);
    m_pendingLargeSkip = largeStep ? std::move(request) : nullptr;
  }
  return true;
}

void CVideoPlayer::ClearSeekTarget()
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  m_pendingSeek.reset();
  CServiceBroker::GetDataCacheCore().SetSeekTarget(std::nullopt);
}

void CVideoPlayer::ClearRejectedLargeSkip(const CDVDMsg* request)
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (m_pendingLargeSkip.get() == request)
    m_pendingLargeSkip.reset();
  if (m_pendingSeek.get() == request)
    ClearSeekTarget();
}

void CVideoPlayer::CompleteFileReplacement()
{
  m_pDemuxer.reset();
  m_pSubtitleDemuxer.reset();
  m_subtitleDemuxerMap.clear();
  ClearSubtitleSeekCache();
  m_pCCDemuxer.reset();
  if (m_pInputStream.use_count() > 1)
    throw std::runtime_error("m_pInputStream reference count is greater than 1");
  m_pInputStream.reset();
  m_overlayContainer.Clear();

  m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_NONE);

  // A direct replacement skips CloseFile(). The next decoder may never publish
  // source HDR or DV details, so retire them before Prepare opens the new file.
  CServiceBroker::GetDataCacheCore().ResetVideoHdrMetadata();

  // The replacement file starts like a fresh open: its first sync runs the startup handoff.
  m_startupSyncPending = true;
  ResetStartupWindow(this);
  HoldStartupPresentation(m_clock);

  Prepare();
}

CVideoSeekQueueState CVideoPlayer::GetVideoSeekQueueState()
{
  // The recovery seek has its own message type so it cannot coalesce away a user seek.
  // A queued startup restart seek is player bookkeeping and must never supersede user input.
  std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
  return SeekQueueStateLocked(this, m_messenger);
}

std::optional<double> CVideoPlayer::GetVideoRecoveryStartupPosition() const
{
  // Until A/V sync re-anchors the clock, it still describes the previous position.
  if (m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC ||
      m_videoRecoveryStartPts == DVD_NOPTS_VALUE || !m_pInputStream)
    return std::nullopt;

  if (m_pInputStream->GetIPosTime())
    return m_videoRecoveryStartTime;
  if (m_demuxSeekBasePts != DVD_NOPTS_VALUE)
    return DVD_TIME_TO_MSEC(m_videoRecoveryStartPts - m_demuxSeekBasePts);
  return DVD_TIME_TO_MSEC(m_videoRecoveryStartPts + m_State.time_offset);
}

std::chrono::milliseconds CVideoPlayer::GetVideoRecoveryPosition() const
{
  double position = m_State.time;
  if (const auto startup = GetVideoRecoveryStartupPosition())
  {
    position = *startup;
    // The budget follows displayed playback time, which already excludes EDL cuts.
    if (m_Edl.HasCuts())
      position = m_Edl.GetTimeWithoutCuts(static_cast<int>(position));
  }
  return std::chrono::milliseconds(llrint(position));
}

CVideoRecoveryGate::Conditions CVideoPlayer::GetVideoRecoveryConditions(uint64_t generation)
{
  CVideoRecoveryGate::Conditions conditions;
  conditions.generationMatches = generation == m_videoRecoveryGeneration && !m_bAbortRequest &&
                                 !m_bStop && !m_waitingForVideoFlush && !ParentLifecyclePending();
  conditions.userSeekQueued = GetVideoSeekQueueState().HasQueuedUserSeek();
  conditions.canSeek = m_State.canseek;
  conditions.normalPlayback =
      m_playSpeed == DVD_PLAYSPEED_NORMAL && m_processInfo->GetNewSpeed() == 1.0f;
  conditions.streamPlaying = m_streamPlayerSpeed == DVD_PLAYSPEED_NORMAL;
  conditions.cacheReady = m_caching == CACHESTATE_DONE;
  CVideoRecoveryPlaybackState playback;
  playback.normalPlayback = conditions.normalPlayback;
  playback.streamPaused = m_streamPlayerSpeed == DVD_PLAYSPEED_PAUSE;
  playback.buffering = m_caching == CACHESTATE_FULL || m_caching == CACHESTATE_INIT;
  playback.streamStarting = m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_STARTING;
  playback.videoQueueFull = !m_VideoPlayerVideo->AcceptsData();
  conditions.decoderOutputBlocked = playback.DecoderOutputBlocked();
  conditions.displayAvailable = !m_displayLost;
  conditions.endOfStream = m_videoRecoveryEndOfStream;
  conditions.position = GetVideoRecoveryPosition();
  const auto menus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
  conditions.sourceEligible =
      (!menus || menus->IsTimeSearchAllowed()) && m_pInputStream && m_pDemuxer &&
      m_CurrentVideo.id >= 0 && !m_pInputStream->IsRealtime() && m_dvd.state == DVDSTATE_NORMAL &&
      !IsInMenuInternal() && !(m_CurrentVideo.hint.flags & StreamFlags::FLAG_STILL_IMAGES);
  return conditions;
}

void CVideoPlayer::HandleMessages()
{
  std::shared_ptr<CDVDMsg> pMsg = nullptr;

  int lifecyclePriority = 0;
  while (m_messenger.Get(pMsg, 0ms, lifecyclePriority, (m_waitingForVideoFlush || ParentLifecyclePending()) ? 2 : 0) == MSGQ_OK)
  {
    lifecyclePriority = 0;
    if (pMsg->IsType(CDVDMsg::PLAYER_OPENFILE) &&
        m_messenger.GetPacketCount(CDVDMsg::PLAYER_OPENFILE) == 0)
    {
      CDVDMsgOpenFile& msg(*std::static_pointer_cast<CDVDMsgOpenFile>(pMsg));

      IPlayerCallback *cb = &m_callback;
      CFileItem fileItem(m_item);
      UpdateFileItemStreamDetails(fileItem);
      CVideoSettings vs = m_processInfo->GetVideoSettings();
      m_outboundEvents->Submit([=]() {
        cb->StoreVideoSettings(fileItem, vs);
      });

      CBookmark bookmark;
      bookmark.totalTimeInSeconds = 0;
      bookmark.timeInSeconds = 0;
      if (m_State.startTime == 0)
      {
        bookmark.totalTimeInSeconds = m_State.timeMax / 1000;
        bookmark.timeInSeconds = m_State.time / 1000;
      }
      bookmark.player = m_name;
      bookmark.playerState = GetPlayerState();
      m_outboundEvents->Submit([=]() {
        cb->OnPlayerCloseFile(fileItem, bookmark);
      });

      m_item = msg.GetItem();
      m_detectorPlaybackId = aml_dv_detect_set_playback_file(m_item.GetDynPath(),
          m_item.GetProperty(DETECTOR_ADMISSION::ITEM_SKIP).asBoolean(), m_item.GetDetectorBinding());
      m_playerOptions = msg.GetOptions();

      m_processInfo->SetPlayTimes(0,0,0,0);

      m_outboundEvents->Submit([this]() {
        m_callback.OnPlayBackStarted(m_item);
      });

      FlushBuffers(DVD_NOPTS_VALUE, true, true, [this] {
        m_rendererRetirement = m_renderManager.RequestFlush(false, true);
        if (!m_rendererRetirement)
          m_bAbortRequest = true;
      });
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_VIDEO_RECOVERY))
    {
      const auto& msg = *std::static_pointer_cast<CDVDMsgVideoRecoveryRequest>(pMsg);
      const auto conditions = GetVideoRecoveryConditions(msg.GetGeneration());

      if (!m_videoRecoveryGate.TryBegin(std::chrono::steady_clock::now(), conditions))
      {
        CLog::Log(LOGDEBUG,
                  "CVideoPlayer::HandleMessages - ignored video recovery request "
                  "(generation {}/{}, queued seek {}, can seek {}, speed {}/{}, cache ready {}, "
                  "display {}, source {}, end of stream {})",
                  msg.GetGeneration(), m_videoRecoveryGeneration, conditions.userSeekQueued,
                  conditions.canSeek, m_playSpeed, m_streamPlayerSpeed, conditions.cacheReady,
                  conditions.displayAvailable, conditions.sourceEligible, conditions.endOfStream);
        continue;
      }

      CLog::Log(LOGWARNING,
                "CVideoPlayer::HandleMessages - repeated Amlogic no-output timeouts in generation "
                "{}; requesting one accurate reseek",
                msg.GetGeneration());
      CDVDMsgPlayerSeek::CMode mode;
      mode.time = 0;
      mode.relative = true;
      if (const auto startup = GetVideoRecoveryStartupPosition())
      {
        mode.time = *startup;
        mode.relative = false;
      }
      mode.backward = false;
      mode.accurate = true;
      mode.sync = true;
      mode.restore = false;
      mode.trickplay = true;
      mode.recovery = true;
      mode.videoRecovery = true;
      mode.videoRecoveryGeneration = msg.GetGeneration();
      m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SEEK) ||
             pMsg->IsType(CDVDMsg::PLAYER_VIDEO_RECOVERY_SEEK))
    {
      CDVDMsgPlayerSeek& msg(*std::static_pointer_cast<CDVDMsgPlayerSeek>(pMsg));
      // Taken at entry so a rejected or superseded restart seek drops its marker.
      const auto restartTake = TakeStartupRestartMsg(pMsg.get());
      const bool startupRestartSeek = restartTake == CStartupRestartSeek::Take::Run;
      // Also covers a dropped or rejected restart seek, which has no flush.
      struct ClockRelease
      {
        CVideoPlayer* player;
        ~ClockRelease() { ReleaseStartupRestartClock(player, player->m_clock); }
      } clockRelease{this};
      if (restartTake == CStartupRestartSeek::Take::Drop ||
          (startupRestartSeek && m_playSpeed != DVD_PLAYSPEED_NORMAL))
      {
        // A seek or flush since the display reset, or pause/trickplay: do not rewind
        // behind the user.
        CLog::Log(LOGINFO, "VideoPlayer: startup restart seek dropped, speed {} superseded {}",
                  m_playSpeed, restartTake == CStartupRestartSeek::Take::Drop);
        {
          std::unique_lock<CCriticalSection> lock(m_StateSection);
          if (m_pendingSeek == pMsg)
            ClearSeekTarget();
        }
        m_processInfo->SetStateSeeking(false);
        continue;
      }

      if (!msg.IsVideoRecovery())
        m_videoRecoveryGate.CancelPending();

      bool seekSuperseded;
      {
        std::unique_lock<CCriticalSection> lock(m_StateSection);
        seekSuperseded = GetVideoSeekQueueState().HasQueuedUserSeek();
        // Only user seeks supersede a user seek, but a newer seek of any kind still
        // replaces a queued FF/RW scan step, so scanning does not lag behind.
        if (!seekSuperseded && msg.GetTrickPlay() && !msg.GetSync())
          seekSuperseded = m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK) > 0;
        if (!seekSuperseded && !msg.GetTrickPlay() && m_pendingLargeSkip != pMsg)
          m_pendingLargeSkip.reset();
        if (!seekSuperseded && !msg.GetTrickPlay() && m_pendingSeek != pMsg)
          ClearSeekTarget();
      }
      if (seekSuperseded)
      {
        if (msg.IsVideoRecovery())
        {
          CLog::Log(LOGDEBUG,
                    "CVideoPlayer::HandleMessages - user seek superseded video recovery seek "
                    "(generation {}/{})",
                    msg.GetVideoRecoveryGeneration(), m_videoRecoveryGeneration);
          m_videoRecoveryGate.CancelPending();
        }
        // The user seek queued after a dropped rewind resync owes it instead.
        if (msg.IsRewindResync())
          m_rewindResync = msg.GetBackward();
        continue;
      }

      if (msg.IsVideoRecovery())
      {
        const auto conditions = GetVideoRecoveryConditions(msg.GetVideoRecoveryGeneration());
        if (!m_videoRecoveryGate.CanExecute(conditions))
        {
          CLog::Log(LOGDEBUG,
                    "CVideoPlayer::HandleMessages - canceled ineligible video recovery seek "
                    "(generation {}/{}, queued seek {}, can seek {}, speed {}/{}, cache ready {}, "
                    "display {}, source {}, end of stream {})",
                    msg.GetVideoRecoveryGeneration(), m_videoRecoveryGeneration,
                    conditions.userSeekQueued, conditions.canSeek, m_playSpeed, m_streamPlayerSpeed,
                    conditions.cacheReady, conditions.displayAvailable, conditions.sourceEligible,
                    conditions.endOfStream);
          m_videoRecoveryGate.CancelPending();
          continue;
        }
      }

      if (!m_State.canseek)
      {
        ClearRejectedLargeSkip(pMsg.get());
        if (msg.IsVideoRecovery())
          m_videoRecoveryGate.CancelPending();
        m_processInfo->SetStateSeeking(false);
        continue;
      }

      // A recovery reseek needs a time search. Disc menus loop and seam by
      // design, and discs mask time search on menus and many BD-J screens: a
      // refused seek still flushes and shows the user a "prohibited" notice
      // for a seek they never made.
      const auto menus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
      if (msg.GetRecovery() &&
          (IsInMenuInternal() || (menus && !menus->IsTimeSearchAllowed())))
      {
        ClearRejectedLargeSkip(pMsg.get());
        CLog::Log(LOGDEBUG,
                  "CVideoPlayer - corruption recovery reseek skipped (disc menu or time search "
                  "masked)");
        m_processInfo->SetStateSeeking(false);
        continue;
      }

      // skip seeks if player has not finished the last seek
      // Coalesce only in-flight FF/RW trickplay scans during startup; never
      // drop a deliberate seek. Previously gated on !GetAccurate(), which was
      // a safe proxy only while SeekTime was hardcoded accurate=true. The
      // fastseek toggle made deliberate SeekTime/resume seeks accurate=false,
      // so this guard began discarding PKC-style resume seeks issued before
      // SYNC_INSYNC -> playback started from 0. trickplay is the real signal.
      if (m_CurrentVideo.id >= 0 &&
          m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC)
      {
        double now = m_clock.GetAbsoluteClock();
        // Synchronized return/recovery seeks are trickplay only to stay silent;
        // they must reanchor playback even while the previous scan is starting.
        if (m_playSpeed == DVD_PLAYSPEED_NORMAL && (now - m_State.lastSeek) / 1000 < 2000 &&
            msg.GetTrickPlay() && !msg.GetSync() && !msg.IsVideoRecovery())
        {
          m_processInfo->SetStateSeeking(false);
          continue;
        }
      }

      if (msg.IsVideoRecovery())
        m_videoRecoveryGate.OnExecute(GetVideoRecoveryPosition());

      // A return from FF/RW deferred its resync to this seek; re-queue it if
      // this seek ends without a flush.
      const std::optional<bool> owedResync = std::exchange(m_rewindResync, std::nullopt);

      const ECacheState cacheStateBeforeSeek = m_caching;
      if (!msg.GetTrickPlay())
      {
        m_processInfo->SeekFinished(0);
        SetCaching(CACHESTATE_FLUSH);
      }

      // Restore the pending chapter on unchanged rejection only if a newer
      // chapter request has not arrived while the demuxer was checking the seek.
      const int chapterTargetBeforeSeek = m_chapterSeekTarget.exchange(0);

      double start = DVD_NOPTS_VALUE;

      double time = msg.GetTime();
      if (msg.GetRelative())
        time = (m_clock.GetClock() + m_State.time_offset) / 1000l + time;

      time = msg.GetRestore() ? m_Edl.GetTimeAfterRestoringCuts(time) : time;

      // if input stream doesn't support IPosTime, convert back to pts
      //! @todo
      //! After demuxer we add an offset to input pts so that displayed time and clock are
      //! increasing steadily. For seeking we need to determine the boundaries and offset
      //! of the desired segment. With the current approach calculated time may point
      //! to nirvana
      if (m_pInputStream->GetIPosTime() == nullptr)
      {
        if (m_demuxSeekBasePts != DVD_NOPTS_VALUE)
          time += static_cast<double>(DVD_TIME_TO_MSEC(m_demuxSeekBasePts));
        else
          time -= m_State.time_offset / 1000l;
      }

      CLog::Log(LOGDEBUG, "demuxer seek to: {:f}", time);
      const bool seekSucceeded = m_pDemuxer && m_pDemuxer->SeekTime(time, msg.GetBackward(), &start);
      if (!seekSucceeded)
        ClearRejectedLargeSkip(pMsg.get());
      if (seekSucceeded)
      {
        CLog::Log(LOGDEBUG, "demuxer seek to: {:f}, success", time);
        if(m_pSubtitleDemuxer)
        {
          if(!m_pSubtitleDemuxer->SeekTime(time, msg.GetBackward()))
            CLog::Log(LOGDEBUG, "failed to seek subtitle demuxer: {:f}, success", time);
        }
        // dts after successful seek
        if (start == DVD_NOPTS_VALUE)
          start = DVD_MSEC_TO_TIME(time) - m_State.time_offset;

        m_State.dts = start;
        m_State.lastSeek = m_clock.GetAbsoluteClock();

        if (startupRestartSeek)
          g_startupRestartFlush = this;
        FlushBuffers(start, msg.GetAccurate(), msg.GetSync(),
                     [this, start, time, trickplay = msg.GetTrickPlay()] {
          CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayer::HandleMessages: flush buffers: dts:{:.3f} lastSeek:{:.3f} clock:{:.3f}", start / 1000000., m_State.lastSeek / 1000000.0, m_clock.GetClock() / 1000000.0);

          // A raw clip target plus the previous clip's display offset cannot
          // reconstruct the requested title position during decoder startup.
          if (m_videoRecoveryStartTime != DVD_NOPTS_VALUE && m_pInputStream &&
              m_pInputStream->GetIPosTime())
            m_videoRecoveryStartTime = time;

          // The flush emptied the subtitle player; re-emit the event active at the
          // target so an embedded text subtitle that began before the seek lands
          // does not vanish until the next event. Coverage starts a fresh run here.
          m_subtitleSeekNewRun = true;
          RecallSubtitlesAfterSeek(start, time);
          FinishSeek(trickplay);
        }, true);
        // A deferred nested flush must not carry the restart to an unrelated flush.
        if (g_startupRestartFlush == this)
          g_startupRestartFlush = nullptr;
      }
      else if (m_pDemuxer && m_pDemuxer->WasSeekRejectedWithoutChange())
      {
        CLog::Log(LOGDEBUG, "VideoPlayer: seek rejected without changing demux state; "
                           "keeping queued playback");
        // No flush follows, so end a recovery attempt here (it still counts: retrying
        // the same rejected seek after each cooldown would not help).
        if (msg.IsVideoRecovery())
          m_videoRecoveryGate.CancelPending();
        int expectedChapterTarget = 0;
        m_chapterSeekTarget.compare_exchange_strong(expectedChapterTarget, chapterTargetBeforeSeek);
        if (!msg.GetTrickPlay())
          SetCaching(cacheStateBeforeSeek);
        FinishSeek(msg.GetTrickPlay());
        if (owedResync)
          QueueRewindResync(*owedResync);
      }
      else if (m_pDemuxer)
      {
        CLog::Log(LOGDEBUG, "VideoPlayer: seek failed or hit end of stream");
        // dts after successful seek
        if (start == DVD_NOPTS_VALUE)
          start = DVD_MSEC_TO_TIME(time) - m_State.time_offset;

        m_State.dts = start;

        FlushBuffers(start, false, true, [this, trickplay = msg.GetTrickPlay()] {
          m_subtitleSeekNewRun = true;
          if (m_playSpeed != DVD_PLAYSPEED_PAUSE)
            SetPlaySpeed(DVD_PLAYSPEED_NORMAL);
          FinishSeek(trickplay);
        }, true);
      }
      else
      {
        FinishSeek(msg.GetTrickPlay());
        if (owedResync)
          QueueRewindResync(*owedResync);
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SEEK_CHAPTER))
    {
      m_videoRecoveryGate.CancelPending();
      {
        std::unique_lock<CCriticalSection> lock(m_StateSection);
        if (GetVideoSeekQueueState().HasQueuedUserSeek())
          continue;
        m_pendingLargeSkip.reset();
        ClearSeekTarget();
      }
      const std::optional<bool> owedResync = std::exchange(m_rewindResync, std::nullopt);

      m_processInfo->SeekFinished(0);
      SetCaching(CACHESTATE_FLUSH);

      CDVDMsgPlayerSeekChapter& msg(*std::static_pointer_cast<CDVDMsgPlayerSeekChapter>(pMsg));
      double start = DVD_NOPTS_VALUE;
      const bool blurayChapter =
          m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY);
      double chapterTime = DVD_NOPTS_VALUE;
      int offset = 0;
      bool chapterSeekAccepted = false;

      // This should always be the case.
      if(m_pDemuxer && m_pDemuxer->SeekChapter(msg.GetChapter(), &start, &chapterTime))
      {
        chapterSeekAccepted = true;
        FlushBuffers(start, true, true, [this, start, blurayChapter, chapterTime, chapter = msg.GetChapter()] {
          const int64_t beforeSeek = GetTime();
          // Decoder start PTS may retain a native clip origin; UI seek offsets
          // use the captured title marker, never that decoder timestamp.
          if (blurayChapter && start != DVD_NOPTS_VALUE && chapterTime != DVD_NOPTS_VALUE)
            m_videoRecoveryStartTime = chapterTime;
          const int64_t offset = blurayChapter
                                     ? (chapterTime != DVD_NOPTS_VALUE
                                            ? static_cast<int64_t>(chapterTime) - beforeSeek
                                            : 0)
                                     : DVD_TIME_TO_MSEC(start) - static_cast<int>(beforeSeek);
          m_callback.OnPlayBackSeekChapter(chapter);
          m_processInfo->SeekFinished(offset);
        }, true);
      }
      else if (m_pInputStream)
      {
        CDVDInputStream::IChapter* pChapter = m_pInputStream->GetIChapter();
        if (pChapter && pChapter->SeekChapter(msg.GetChapter()))
        {
          chapterSeekAccepted = true;
          FlushBuffers(start, true, true, [this, start, blurayChapter, chapterTime, chapter = msg.GetChapter()] {
            const int64_t beforeSeek = GetTime();
            // Decoder start PTS may retain a native clip origin; UI seek offsets
            // use the captured title marker, never that decoder timestamp.
            if (blurayChapter && start != DVD_NOPTS_VALUE && chapterTime != DVD_NOPTS_VALUE)
              m_videoRecoveryStartTime = chapterTime;
            const int64_t offset = blurayChapter
                                         ? (chapterTime != DVD_NOPTS_VALUE
                                                ? static_cast<int64_t>(chapterTime) - beforeSeek
                                                : 0)
                                         : DVD_TIME_TO_MSEC(start) - static_cast<int>(beforeSeek);
            m_callback.OnPlayBackSeekChapter(chapter);
            m_processInfo->SeekFinished(offset);
          }, true);
        }
      }
      if (!chapterSeekAccepted)
      {
        if (owedResync)
          QueueRewindResync(*owedResync);
        // A rejected request cannot be the base for the next chapter action.
        // Keep any newer queued intent, including another request for this chapter.
        std::unique_lock<CCriticalSection> lock(m_StateSection);
        int failedChapter = std::max(msg.GetChapter(), 1);
        if (m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK_CHAPTER) == 0)
          m_chapterSeekTarget.compare_exchange_strong(failedChapter, 0);
      }
      if (!ParentLifecyclePending())
        m_processInfo->SeekFinished(offset);
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_RESET))
    {
      m_CurrentAudio.stream = NULL;
      m_CurrentVideo.stream = NULL;
      m_CurrentSubtitle.stream = NULL;

      // we need to reset the demuxer, probably because the streams have changed
      if(m_pDemuxer)
        m_pDemuxer->Reset();
      if(m_pSubtitleDemuxer)
        m_pSubtitleDemuxer->Reset();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_AUDIOSTREAM))
    {
      auto pMsg2 = std::static_pointer_cast<CDVDMsgPlayerSetAudioStream>(pMsg);

      SelectionStream& st = m_SelectionStreams.Get(STREAM_AUDIO, pMsg2->GetStreamId());
      if(st.source != STREAM_SOURCE_NONE)
      {
        if(st.source == STREAM_SOURCE_NAV && m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
        {
          std::shared_ptr<CDVDInputStreamNavigator> pStream = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);
          if(pStream->SetActiveAudioStream(st.id))
          {
            m_dvd.iSelectedAudioStream = -1;
            CloseStream(m_CurrentAudio, false);
            m_audioRecoveryPending = true;
          }
        }
        else
        {
#if defined(HAVE_LIBBLURAY)
          if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) && m_pDemuxer)
          {
            CDemuxStream* demuxStream = m_pDemuxer->GetStream(st.demuxerId, st.id);
            if (demuxStream)
            {
              std::static_pointer_cast<CDVDInputStreamBluray>(m_pInputStream)
                  ->SetActiveAudioStream(demuxStream->dvdNavId);
            }
          }
#endif

          CloseStream(m_CurrentAudio, false);
          OpenStream(m_CurrentAudio, st.demuxerId, st.id, st.source);
          AdaptForcedSubtitles();

          m_audioRecoveryPending = true;
        }
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_VIDEOSTREAM))
    {
      auto pMsg2 = std::static_pointer_cast<CDVDMsgPlayerSetVideoStream>(pMsg);

      SelectionStream& st = m_SelectionStreams.Get(STREAM_VIDEO, pMsg2->GetStreamId());
      if (st.source != STREAM_SOURCE_NONE)
      {
        if (st.source == STREAM_SOURCE_NAV && m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
        {
          std::shared_ptr<CDVDInputStreamNavigator> pStream = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);
          if (pStream->SetAngle(st.id))
          {
            m_dvd.iSelectedVideoStream = st.id;

            CDVDMsgPlayerSeek::CMode mode;
            mode.time = (int)GetUpdatedTime();
            mode.backward = true;
            mode.accurate = true;
            mode.trickplay = true;
            mode.sync = true;
            m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
          }
        }
        else
        {
          CloseStream(m_CurrentVideo, false);
          OpenStream(m_CurrentVideo, st.demuxerId, st.id, st.source);
          CDVDMsgPlayerSeek::CMode mode;
          mode.time = (int)GetUpdatedTime();
          mode.backward = true;
          mode.accurate = true;
          mode.trickplay = true;
          mode.sync = true;
          m_messenger.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
        }
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_SUBTITLESTREAM))
    {
      auto pMsg2 = std::static_pointer_cast<CDVDMsgPlayerSetSubtitleStream>(pMsg);

      // A download can renumber the tracks after the caller has made its choice.
      int index = pMsg2->index;
      if (pMsg2->source != STREAM_SOURCE_NONE)
      {
        const auto tracks = m_SelectionStreams.Get(STREAM_SUBTITLE);
        const auto it = std::find_if(tracks.begin(), tracks.end(),
                                     [&](const auto& track)
                                     {
                                       return track.source == pMsg2->source &&
                                              track.demuxerId == pMsg2->demuxerId &&
                                              track.id == pMsg2->id;
                                     });
        if (it == tracks.end())
          continue;
        index = static_cast<int>(std::distance(tracks.begin(), it));
      }
      SelectionStream& st = m_SelectionStreams.Get(STREAM_SUBTITLE, index);
      std::optional<SubtitleIdentity> identity;
      if(st.source != STREAM_SOURCE_NONE)
      {
        if(st.source == STREAM_SOURCE_NAV && m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
        {
          std::shared_ptr<CDVDInputStreamNavigator> pStream = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);
          if (!pStream->SetActiveSubtitleStream(st.id))
            continue;
          m_dvd.iSelectedSPUStream = -1;
          CloseStream(m_CurrentSubtitle, false);
        }
        else
        {
#if defined(HAVE_LIBBLURAY)
          if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) && m_pDemuxer)
          {
            CDemuxStream* demuxStream = m_pDemuxer->GetStream(st.demuxerId, st.id);
            if (demuxStream)
            {
              std::static_pointer_cast<CDVDInputStreamBluray>(m_pInputStream)
                  ->SetActiveSubtitleStream(demuxStream->dvdNavId);
            }
          }
#endif

          // PM4K reselects the current embedded track to restart subtitle rendering.
          identity = st.GetSubtitleIdentity();
          if (!ReopenSubtitleStream(st.demuxerId, st.id, st.source))
            continue;
        }
      }
      else if (index != -1)
        continue;
      m_processInfo->GetVideoSettingsLocked().SetSubtitleStream(index, std::move(identity));
      NotifySubtitleUpdate(SubtitleChange::FLAG_STREAMINFO_CHANGE);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_SUBTITLESTREAM_VISIBLE))
    {
      bool isVisible = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;

      if (!isVisible)
        SetEnableStream(m_CurrentSubtitle, false);
      else if (m_CurrentSubtitle.demuxDisabled)
        ReopenSubtitleStream(m_CurrentSubtitle.demuxerId, m_CurrentSubtitle.id,
                             m_CurrentSubtitle.source);

      SetSubtitleVisibleInternal(isVisible);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_PROGRAM))
    {
      auto msg = std::static_pointer_cast<CDVDMsgInt>(pMsg);
      if (m_pDemuxer)
      {
        m_pDemuxer->SetProgram(msg->m_value);
        FlushBuffers(DVD_NOPTS_VALUE, false, true);
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_STATE))
    {
      SetCaching(CACHESTATE_FLUSH);

      auto pMsgPlayerSetState = std::static_pointer_cast<CDVDMsgPlayerSetState>(pMsg);

      if (std::shared_ptr<CDVDInputStream::IMenus> ptr = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream))
      {
        if(ptr->SetState(pMsgPlayerSetState->GetState()))
        {
          m_dvd.state = DVDSTATE_NORMAL;
          m_dvd.iDVDStillStartTime = {};
          m_dvd.iDVDStillTime = 0ms;
        }
      }

      m_processInfo->SeekFinished(0);
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))
    {
      FlushBuffers(DVD_NOPTS_VALUE, true, true);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      int speed = std::static_pointer_cast<CDVDMsgPlayerSetSpeed>(pMsg)->GetSpeed();
#if defined(HAVE_LIBBLURAY)
      // The user can also resume with Play or by dismissing the popup.
      if (speed != DVD_PLAYSPEED_PAUSE && m_bdjPopupPaused.exchange(false))
      {
        if (auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
          disc->ResumePopupPlayback();
      }
#endif
      // FF/RW replaces a pending destination; a tempo change keeps it.
      if (speed != DVD_PLAYSPEED_NORMAL && speed != DVD_PLAYSPEED_PAUSE &&
          !std::static_pointer_cast<CDVDMsgPlayerSetSpeed>(pMsg)->IsTempo())
      {
        m_rewindResync.reset();
        std::unique_lock<CCriticalSection> lock(m_StateSection);
        const auto queued = GetVideoSeekQueueState();
        if (!queued.HasQueuedUserSeek())
          ClearSeekTarget();
      }

      // correct our current clock, as it would start going wrong otherwise
      if (m_State.timestamp > 0)
      {
        double offset;
        offset = m_clock.GetAbsoluteClock() - m_State.timestamp;
        offset *= m_playSpeed / DVD_PLAYSPEED_NORMAL;
        offset = DVD_TIME_TO_MSEC(offset);
        if (offset > 1000)
          offset = 1000;
        if (offset < -1000)
          offset = -1000;
        m_State.time += offset;
        m_State.timestamp = m_clock.GetAbsoluteClock();
      }

      if (speed != DVD_PLAYSPEED_PAUSE && m_playSpeed != DVD_PLAYSPEED_PAUSE && speed != m_playSpeed)
      {
        m_callback.OnPlayBackSpeedChanged(speed / DVD_PLAYSPEED_NORMAL);
        m_processInfo->SeekFinished(0);
      }

      if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER) && speed != m_playSpeed)
      {
        std::shared_ptr<CInputStreamPVRBase> pvrinputstream = std::static_pointer_cast<CInputStreamPVRBase>(m_pInputStream);
        pvrinputstream->Pause(speed == 0);
      }

      // Reanchor when leaving trickplay, including for a real pause. Otherwise
      // pause -> normal resumes the old trickplay timeline without a seek.
      // Not after tempo: the clock stayed in step with the pts, and a trickplay
      // seek would skip back to the last keyframe.
      if ((speed == DVD_PLAYSPEED_NORMAL || speed == DVD_PLAYSPEED_PAUSE) &&
          (m_playSpeed != DVD_PLAYSPEED_NORMAL) &&
          (m_playSpeed != DVD_PLAYSPEED_PAUSE) &&
          !DVD_IsTempoSpeed(m_playSpeed))
        QueueRewindResync(m_playSpeed < 0);

      if (std::static_pointer_cast<CDVDMsgPlayerSetSpeed>(pMsg)->IsTempo())
        m_processInfo->SetTempo(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);
      else
        m_processInfo->SetSpeed(static_cast<float>(speed) / DVD_PLAYSPEED_NORMAL);

      m_processInfo->SetFrameAdvance(false);

      m_playSpeed = speed;
      // A display reset re-primes only normal-speed startup playback.
      if (speed != DVD_PLAYSPEED_NORMAL)
        ClearStartupReprime(this);

      m_caching = CACHESTATE_DONE;
      if (WaitForActiveAreaDetection())
        SetCaching(CACHESTATE_INIT);
      else
      {
        m_clock.SetSpeed(speed);
        m_VideoPlayerAudio->SetSpeed(speed);
        m_VideoPlayerVideo->SetSpeed(speed);
        m_streamPlayerSpeed = speed;
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_FRAME_ADVANCE))
    {
      if (m_playSpeed == DVD_PLAYSPEED_PAUSE)
      {
        int frames = std::static_pointer_cast<CDVDMsgInt>(pMsg)->m_value;
        double time = DVD_TIME_BASE / static_cast<double>(m_processInfo->GetVideoFps()) * frames;
        m_processInfo->SetFrameAdvance(true);
        m_clock.Advance(time, frames);
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_VS10_ACTION))
    {
      using Intent = CPlayerNativeAction<StreamHdrType>::Intent;
      m_vs10Action.Queue(std::static_pointer_cast<CDVDMsgType<Intent>>(pMsg)->m_value);
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_GUI_ACTION))
      OnAction(std::static_pointer_cast<CDVDMsgType<CAction>>(pMsg)->m_value);
    else if (pMsg->IsType(CDVDMsg::PLAYER_STARTED))
    {
      SStartMsg& msg = std::static_pointer_cast<CDVDMsgType<SStartMsg>>(pMsg)->m_value;
      if ((msg.player == VideoPlayer_AUDIO && msg.epoch != m_VideoPlayerAudio->GetSyncEpoch()) ||
          (msg.player == VideoPlayer_VIDEO && msg.epoch != m_VideoPlayerVideo->GetSyncEpoch()))
        continue; // A report from before the current flush/stream retirement.
      if (msg.lateVideoPts)
      {
        // A disc still can release the startup wait at zero before its first
        // video picture arrives. A distant future PTS then pins every capture
        // buffer. Use the normal video-only anchor once, unless audio or a
        // replacement stream has already established the timeline.
        if (msg.player == VideoPlayer_VIDEO && m_CurrentVideo.id >= 0 &&
            msg.subtitleProbeSource == m_CurrentVideo.hint.subtitleProbeSource &&
            m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
            m_CurrentVideo.starttime == DVD_NOPTS_VALUE && msg.timestamp != DVD_NOPTS_VALUE &&
            m_CurrentAudio.starttime == DVD_NOPTS_VALUE && !ParentLifecyclePending() &&
            !m_bAbortRequest && !m_bStop)
        {
          m_CurrentVideo.starttime = msg.timestamp;
          const double clock = m_playSpeed == DVD_PLAYSPEED_PAUSE
                                   ? msg.timestamp
                                   : msg.timestamp - msg.cachetotal;
          if (clock - m_clock.GetClock() > DVD_TIME_BASE)
          {
            CLog::Log(LOGINFO, "VideoPlayer::Sync - late Blu-ray start PTS, anchoring at {:.3f}s",
                      clock / DVD_TIME_BASE);
            m_clock.Discontinuity(clock);
          }
        }
        continue;
      }
      if (msg.player == VideoPlayer_AUDIO)
      {
        m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
        m_CurrentAudio.cachetime = msg.cachetime;
        m_CurrentAudio.cachetotal = msg.cachetotal;
        m_CurrentAudio.starttime = msg.timestamp;
      }
      if (msg.player == VideoPlayer_VIDEO)
      {
        // Stream changes queue in the video thread. A start of an older stream
        // cannot release or hold the startup of the stream selected last.
        if (msg.subtitleProbeSource == m_CurrentVideo.hint.subtitleProbeSource)
          m_activeAreaVideoReady = true;
        m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
        m_CurrentVideo.cachetime = msg.cachetime;
        m_CurrentVideo.cachetotal = msg.cachetotal;
        m_CurrentVideo.starttime = msg.timestamp;
      }
      CLog::Log(LOGDEBUG, "CVideoPlayer::HandleMessages - player started {}", msg.player);
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REPORT_STATE))
    {
      SStateMsg& msg = std::static_pointer_cast<CDVDMsgType<SStateMsg>>(pMsg)->m_value;
      if ((msg.player == VideoPlayer_AUDIO && msg.epoch != m_VideoPlayerAudio->GetSyncEpoch()) ||
          (msg.player == VideoPlayer_VIDEO && msg.epoch != m_VideoPlayerVideo->GetSyncEpoch()))
        continue; // A report from before the current flush/stream retirement.
      if (msg.player == VideoPlayer_AUDIO)
      {
        m_CurrentAudio.syncState = msg.syncState;
      }
      if (msg.player == VideoPlayer_VIDEO)
      {
        m_CurrentVideo.syncState = msg.syncState;
      }
      CLog::Log(LOGDEBUG, "CVideoPlayer::HandleMessages - player {} reported state: {}", msg.player,
                msg.syncState);
    }
    else if (pMsg->IsType(CDVDMsg::SUBTITLE_ADDFILE))
    {
      const auto msg = std::static_pointer_cast<CDVDMsgSubtitleAddFile>(pMsg);
      if (!msg->m_download.videoPath.empty() && msg->m_download.videoPath != m_item.GetDynPath())
        continue;
      const auto& sidecars = msg->m_download.sidecars;
      const bool isFileSidecar =
          std::find(sidecars.begin(), sidecars.end(), msg->m_value) != sidecars.end();
      int index = AddSubtitleFile(msg->m_value, {}, isFileSidecar);
      if (index >= 0)
      {
        // Select the file before a queued audio change can adapt the previous forced subtitle.
        const SelectionStream& stream = m_SelectionStreams.Get(STREAM_SUBTITLE, index);
        const auto source = STREAM_SOURCE_MASK(stream.source);
        if (stream.type_index == index &&
            (source == STREAM_SOURCE_TEXT || source == STREAM_SOURCE_DEMUX_SUB) &&
            ReopenSubtitleStream(stream.demuxerId, stream.id, stream.source))
        {
          const auto identity = stream.GetSubtitleIdentity();
          index = OrderDownloadedSubtitle(index, sidecars);
          m_processInfo->GetVideoSettingsLocked().SetSubtitleStream(index, identity);
          SetSubtitleVisibleInternal(true);
          NotifySubtitleUpdate(SubtitleChange::FLAG_STREAMINFO_CHANGE);
        }
      }
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_PLAYER))
        CLog::Log(LOGDEBUG, "CVideoPlayer - CDVDMsg::GENERAL_SYNCHRONIZE");
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_AVCHANGE))
    {
      CServiceBroker::GetDataCacheCore().SignalAudioInfoChange();
      CServiceBroker::GetDataCacheCore().SignalVideoInfoChange();
      CServiceBroker::GetDataCacheCore().SignalSubtitleInfoChange();
      IPlayerCallback *cb = &m_callback;
      m_outboundEvents->Submit([=]() {
        cb->OnAVChange();
      });
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_ABORT))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayer - CDVDMsg::PLAYER_ABORT");
      m_bAbortRequest = true;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SET_UPDATE_STREAM_DETAILS))
      m_UpdateStreamDetails = true;
  }

  QueueAudioRecoverySeek();
}

void CVideoPlayer::QueueAudioRecoverySeek()
{
  if (!m_audioRecoveryPending || m_bAbortRequest || m_bStop || m_waitingForVideoFlush ||
      ParentLifecyclePending())
    return;

  if (!m_State.canseek)
  {
    // The seek handler cannot perform recovery for this stream either.
    m_audioRecoveryPending = false;
    return;
  }

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = static_cast<double>(GetUpdatedTime());
  mode.backward = true;
  mode.accurate = true;
  mode.trickplay = true;
  mode.sync = true;
  // A deliberate time/chapter seek must keep its target. Retain the obligation
  // until a sync flush starts: a refused chapter or non-sync scan cannot fulfill it.
  m_messenger.PutIfNoMessages(std::make_shared<CDVDMsgPlayerSeek>(mode),
                              {CDVDMsg::PLAYER_SEEK, CDVDMsg::PLAYER_SEEK_CHAPTER});
}

bool CVideoPlayer::WaitForActiveAreaDetection()
{
#if defined(HAS_LIBAMCODEC)
  const bool videoReady = !m_bAbortRequest && !m_bStop && m_State.streamsReady &&
                          m_activeAreaVideoReady &&
                          m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC;
  aml_subtitle_active_area_startup_set_video_ready(m_CurrentVideo.hint.subtitleProbeSource, videoReady);
  int completed, total;
  const bool pending = !m_bAbortRequest && !m_bStop && m_CurrentVideo.id >= 0 &&
      aml_subtitle_active_area_startup_progress(m_CurrentVideo.hint.subtitleProbeSource,
                                              completed, total);
  // Initial decode and A/V resync must run before pausing. In particular, an
  // audio-first/full-queue fallback must still be able to feed video a keyframe.
  const bool held = pending &&
                    !aml_subtitle_active_area_startup_external_pending(m_CurrentVideo.hint.subtitleProbeSource) &&
                    videoReady;
  if (held && aml_subtitle_active_area_startup_try_hold(
                  m_CurrentVideo.hint.subtitleProbeSource, [this] { SetCaching(CACHESTATE_INIT); }))
  {
    const int modes = aml_subtitle_active_area_startup_modes(m_CurrentVideo.hint.subtitleProbeSource);
    const int title = modes == 2 ? 69378 : (modes == 3 ? 69379 : 69376);
    // Admission applied the buffering pause before releasing scanner I/O.
    const auto now = std::chrono::steady_clock::now();
    if (total > 0 && m_activeAreaWaitStart == std::chrono::steady_clock::time_point{})
      m_activeAreaWaitStart = now;
    // Cached/immediate outcomes should not flash a notification.
    if (total > 0 && !m_activeAreaProgress && now - m_activeAreaWaitStart >= 500ms)
    {
      auto* gui = CServiceBroker::GetGUI();
      auto* dialog = gui ? gui->GetWindowManager().GetWindow<CGUIDialogExtendedProgressBar>(
                              WINDOW_DIALOG_EXT_PROGRESS) : nullptr;
      if (dialog)
      {
        m_activeAreaProgress = dialog->GetHandle(g_localizeStrings.Get(title), true);
      }
    }
    if (m_activeAreaProgress)
    {
      if (total > 0)
      {
        m_activeAreaProgress->SetText(
            StringUtils::Format(g_localizeStrings.Get(69377), completed, total));
        m_activeAreaProgress->SetProgress(completed, total);
      }
      else
      {
        m_activeAreaProgress->SetText(g_localizeStrings.Get(title));
        m_activeAreaProgress->SetPercentage(0.0f);
      }
    }
    return true;
  }
  aml_subtitle_active_area_startup_set_held(m_CurrentVideo.hint.subtitleProbeSource, false);
  if (!pending && m_State.streamsReady)
    aml_subtitle_active_area_startup_complete(m_CurrentVideo.hint.subtitleProbeSource);
#endif
  FinishActiveAreaProgress();
  return false;
}

void CVideoPlayer::FinishActiveAreaProgress()
{
  if (m_activeAreaProgress)
  {
    m_activeAreaProgress->MarkFinished();
    m_activeAreaProgress = nullptr;
  }
}

void CVideoPlayer::SetCaching(ECacheState state)
{
  if ((state == CACHESTATE_PLAY || state == CACHESTATE_DONE) && WaitForActiveAreaDetection())
    state = CACHESTATE_INIT;
  if(state == CACHESTATE_FLUSH)
  {
    CacheInfo cache = GetCachingTimes();
    if (cache.valid)
      state = CACHESTATE_FULL;
    else
      state = CACHESTATE_INIT;
  }

  if(m_caching == state)
    return;

  CLog::Log(LOGDEBUG, LOGVIDEO, "CVideoPlayer::SetCaching - caching state {:d} clock:{:.3f} start pts:{:.3f}",
    state, m_clock.GetClock() / 1000000.0,
    m_CurrentVideo.starttime == DVD_NOPTS_VALUE ? -1.0 : m_CurrentVideo.starttime / 1000000.0);
  if (state == CACHESTATE_FULL ||
      state == CACHESTATE_INIT)
  {
    m_clock.SetSpeed(DVD_PLAYSPEED_PAUSE);

    m_VideoPlayerAudio->SetSpeed(DVD_PLAYSPEED_PAUSE);
    m_VideoPlayerVideo->SetSpeed(DVD_PLAYSPEED_PAUSE);
    m_streamPlayerSpeed = DVD_PLAYSPEED_PAUSE;

    m_cachingTimer.Set(5000ms);
  }

  if (state == CACHESTATE_PLAY ||
     (state == CACHESTATE_DONE && m_caching != CACHESTATE_PLAY))
  {
    m_clock.SetSpeed(m_playSpeed);
    m_VideoPlayerAudio->SetSpeed(m_playSpeed);
    m_VideoPlayerVideo->SetSpeed(m_playSpeed);
    m_streamPlayerSpeed = m_playSpeed;
  }
  m_caching = state;

  m_clock.SetSpeedAdjust(0);
}

void CVideoPlayer::SetPlaySpeed(int speed)
{
  if (IsPlaying())
  {
    CDVDMsgPlayerSetSpeed::SpeedParams params = { speed, false };
    m_messenger.Put(std::make_shared<CDVDMsgPlayerSetSpeed>(params));
  }
  else
  {
    m_playSpeed = speed;
    m_streamPlayerSpeed = speed;
  }
}

bool CVideoPlayer::CanPause() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.canpause;
}

void CVideoPlayer::Pause()
{
  // toggle between pause and normal speed
  if (m_processInfo->GetNewSpeed() == 0)
  {
    SetSpeed(1);
  }
  else
  {
    SetSpeed(0);
  }
}

bool CVideoPlayer::HasVideo() const
{
  return m_HasVideo;
}

bool CVideoPlayer::HasAudio() const
{
  return m_HasAudio;
}

bool CVideoPlayer::HasRDS() const
{
  return m_CurrentRadioRDS.id >= 0;
}

bool CVideoPlayer::HasID3() const
{
  return m_CurrentAudioID3.id >= 0;
}

bool CVideoPlayer::IsPassthrough() const
{
  return m_VideoPlayerAudio->IsPassthrough();
}

bool CVideoPlayer::CanSeek() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.canseek;
}

void CVideoPlayer::Seek(bool bPlus, bool bLargeStep, bool bChapterOverride)
{
  if (!m_State.canseek)
    return;

  if (bLargeStep && bChapterOverride && GetChapter() > 0 && GetChapterCount() > 1)
  {
    // Step from the still-pending chapter target when playback hasn't caught
    // up with it yet (see m_chapterSeekTarget), otherwise from the clock's
    // current chapter as before.
    const int pending = m_chapterSeekTarget;
    if (!bPlus)
    {
      if (pending > 0)
        SeekChapter(pending - 1);
      else
        SeekChapter(GetPreviousChapter());
      return;
    }
    else
    {
      const int chapter = pending > 0 ? pending : GetChapter();
      if (chapter < GetChapterCount())
      {
        SeekChapter(chapter + 1);
        return;
      }
    }
  }

  int64_t seekTarget;
  const std::shared_ptr<CAdvancedSettings> advancedSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();
  const bool isStack = g_application.CurrentFileItem().IsStack();
  const int64_t totalTime = m_processInfo->GetMaxTime();
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  const int64_t time = llrint(m_State.time);
  const int64_t baseTime =
      bLargeStep && m_pendingLargeSkip
          ? std::clamp(static_cast<int64_t>(m_pendingLargeSkip->GetTime()), int64_t{0},
                       std::max(totalTime, int64_t{0}))
          : time;
  if (advancedSettings->m_videoUseTimeSeeking &&
      totalTime > 2000 * advancedSettings->m_videoTimeSeekForwardBig)
  {
    if (bLargeStep)
      seekTarget = bPlus ? advancedSettings->m_videoTimeSeekForwardBig :
                           advancedSettings->m_videoTimeSeekBackwardBig;
    else
      seekTarget = bPlus ? advancedSettings->m_videoTimeSeekForward :
                           advancedSettings->m_videoTimeSeekBackward;
    seekTarget *= 1000;
    seekTarget += baseTime;
  }
  else
  {
    int percent;
    if (bLargeStep)
      percent = bPlus ? advancedSettings->m_videoPercentSeekForwardBig : advancedSettings->m_videoPercentSeekBackwardBig;
    else
      percent = bPlus ? advancedSettings->m_videoPercentSeekForward : advancedSettings->m_videoPercentSeekBackward;
    const float percentage = totalTime ? baseTime * 100 / static_cast<float>(totalTime) : 0.0f;
    seekTarget = static_cast<int64_t>(totalTime * (percentage + percent) / 100);
  }

  bool restore = true;

  if (isStack && (seekTarget > totalTime || seekTarget < 0))
  {
    lock.unlock();
    g_application.SeekTime((seekTarget - time) * 0.001 + g_application.GetTime());
    // warning, don't access any VideoPlayer variables here as
    // the VideoPlayer object may have been destroyed
    return;
  }

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = static_cast<double>(seekTarget);
  mode.backward = !bPlus;
  mode.accurate = false;
  mode.restore = restore;
  mode.trickplay = false;
  mode.sync = true;

  QueueTimeSeek(mode, bLargeStep);
  lock.unlock();
  SynchronizeDemuxer();
  if (seekTarget < 0)
    seekTarget = 0;
  m_callback.OnPlayBackSeek(seekTarget, seekTarget - time);
}

bool CVideoPlayer::SeekScene(bool bPlus)
{
  if (!m_Edl.HasSceneMarker())
    return false;

  /*
   * There is a 5 second grace period applied when seeking for scenes backwards. If there is no
   * grace period applied it is impossible to go backwards past a scene marker.
   */
  int64_t clock = GetTime();
  if (!bPlus && clock > 5 * 1000) // 5 seconds
    clock -= 5 * 1000;

  int iScenemarker;
  if (m_Edl.GetNextSceneMarker(bPlus, clock, &iScenemarker))
  {
    /*
     * Seeking is flushed and inaccurate, just like Seek()
     */
    CDVDMsgPlayerSeek::CMode mode;
    mode.time = iScenemarker;
    mode.backward = !bPlus;
    mode.accurate = false;
    mode.restore = false;
    mode.trickplay = false;
    mode.sync = true;

    QueueTimeSeek(mode);
    SynchronizeDemuxer();
    return true;
  }
  return false;
}

void CVideoPlayer::GetGeneralInfo(std::string& strGeneralInfo)
{
  
  // Moving Average variables.
  static const int BUFFER_SIZE = 128;
  static int index = 0;
  static bool bufferFilled = false;
  static bool resetDone = false;

  static double bufferAudio[BUFFER_SIZE] = {0};
  static double bufferVideo[BUFFER_SIZE] = {0};
  static double bufferDelta[BUFFER_SIZE] = {0};
  
  static double bufferAudioFrame[BUFFER_SIZE] = {0};
  static double bufferVideoFrame[BUFFER_SIZE] = {0};
  static double bufferDeltaFrame[BUFFER_SIZE] = {0};

  static double sumAudio = 0;
  static double sumVideo = 0;
  static double sumDelta = 0;

  static double sumAudioFrame = 0;
  static double sumVideoFrame = 0;
  static double sumDeltaFrame = 0;  

  if (!m_bStop && (m_playSpeed == DVD_PLAYSPEED_NORMAL))
  {
    resetDone = false;

    double clock = m_clock.GetClock();
    double apts = m_VideoPlayerAudio->GetCurrentPts();
    double vpts = m_VideoPlayerVideo->GetCurrentPts();

    double afpts = m_VideoPlayerAudio->GetCurrentFramePts();
    double vfpts = m_VideoPlayerVideo->GetCurrentFramePts();

    bool have_apts = (apts != DVD_NOPTS_VALUE);
    bool have_vpts = (vpts != DVD_NOPTS_VALUE);

    bool have_afpts = (afpts != DVD_NOPTS_VALUE);
    bool have_vfpts = (vfpts != DVD_NOPTS_VALUE);

    double dDiffAudio = (have_apts) ? (apts - clock) / DVD_TIME_BASE : 0;
    double dDiffVideo = (have_vpts) ? (vpts - clock) / DVD_TIME_BASE : 0;

    double dDiffAudioFrame = (have_afpts) ? (afpts - clock) / DVD_TIME_BASE : 0;
    double dDiffVideoFrame = (have_vfpts) ? (vfpts - clock) / DVD_TIME_BASE : 0;

    double dDiff = (have_apts && have_vpts) ? (apts - vpts) / DVD_TIME_BASE : 0;
    double dDiffFrame = (have_afpts && have_vfpts) ? (afpts - vfpts) / DVD_TIME_BASE : 0;

    // Moving Average Delta of Audio and Video
    sumDelta -= bufferDelta[index];  // subtract "oldest" value from sum
    sumDelta += dDiff;               // add new value to sum
    bufferDelta[index] = dDiff;      // store new value at the index of "oldest"

    // Moving Average Delta of Audio and Video
    sumDeltaFrame -= bufferDeltaFrame[index];  // subtract "oldest" value from sum
    sumDeltaFrame += dDiffFrame;               // add new value to sum
    bufferDeltaFrame[index] = dDiffFrame;      // store new value at the index of "oldest"

    // Moving Average Delta of Audio and Clock
    sumAudio -= bufferAudio[index];  // subtract "oldest" value from sum
    sumAudio += dDiffAudio;          // add new value to sum
    bufferAudio[index] = dDiffAudio; // store new value at the index of "oldest"

    // Moving Average Delta of Audio and Clock
    sumAudioFrame -= bufferAudioFrame[index];  // subtract "oldest" value from sum
    sumAudioFrame += dDiffAudioFrame;          // add new value to sum
    bufferAudioFrame[index] = dDiffAudioFrame; // store new value at the index of "oldest"

    // Moving Average Delta of Video and Clock
    sumVideo -= bufferVideo[index];  // subtract "oldest" value from sum
    sumVideo += dDiffVideo;          // add new value to sum
    bufferVideo[index] = dDiffVideo; // store new value at the index of "oldest" 

    // Moving Average Delta of Video and Clock
    sumVideoFrame -= bufferVideoFrame[index];  // subtract "oldest" value from sum
    sumVideoFrame += dDiffVideoFrame;          // add new value to sum
    bufferVideoFrame[index] = dDiffVideoFrame; // store new value at the index of "oldest" 

    index = (index + 1) % BUFFER_SIZE;            // next slot in ring buffers, wraps back to 0 for last index entry @ 127
    bufferFilled = bufferFilled || (index == 0);  // buffer already filled or index wrapped i.e. all buffer slots now have a value so filled
    int filled = bufferFilled ? BUFFER_SIZE : index;

    // calc moving average from sum and how many entries in buffer
    double dDiffDeltaMovingAverage = sumDelta / filled;
    double dDiffAudioMovingAverage = sumAudio / filled;
    double dDiffVideoMovingAverage = sumVideo / filled;

    double dDiffDeltaFrameMovingAverage = sumDeltaFrame / filled;
    double dDiffAudioFrameMovingAverage = sumAudioFrame / filled;
    double dDiffVideoFrameMovingAverage = sumVideoFrame / filled;

    std::string strBuf;
    std::unique_lock<CCriticalSection> lock(m_StateSection);
    if (m_State.cache_bytes >= 0)
    {
      strBuf += StringUtils::Format("fwd: {} / {:2.0f}% / {:6.3f}s / {:.3f}%",
                                    StringUtils::SizeToString(m_State.cache_bytes), 
                                    m_State.cache_level * 100.0, m_State.cache_time,
                                    m_State.cache_offset * 100.0);
    }

    strGeneralInfo = StringUtils::Format("P: a/v:{: 6.3f}, a/c:{: 6.3f}, v/c:{: 6.3f}, af/vf:{: 6.3f}, af/c:{: 6.3f}, vf/c:{: 6.3f}, {}",
        dDiffDeltaMovingAverage, dDiffAudioMovingAverage, dDiffVideoMovingAverage,
        dDiffDeltaFrameMovingAverage, dDiffAudioFrameMovingAverage, dDiffVideoFrameMovingAverage, 
        strBuf);
  }
  else if (!resetDone)
  {
    // Reset the Moving Average variables.
    index = 0;
    bufferFilled = false;

    memset(bufferAudio, 0, sizeof(bufferAudio));
    memset(bufferVideo, 0, sizeof(bufferVideo));
    memset(bufferDelta, 0, sizeof(bufferDelta));
    memset(bufferAudioFrame, 0, sizeof(bufferAudioFrame));
    memset(bufferVideoFrame, 0, sizeof(bufferVideoFrame));
    memset(bufferDeltaFrame, 0, sizeof(bufferDeltaFrame));

    sumAudio = 0;
    sumVideo = 0;
    sumDelta = 0;

    sumAudioFrame = 0;
    sumVideoFrame = 0;
    sumDeltaFrame = 0;

    resetDone = true;
  }
}

void CVideoPlayer::SeekPercentage(float iPercent)
{
  int64_t iTotalTime = m_processInfo->GetMaxTime();

  if (!iTotalTime)
    return;

  SeekTime((int64_t)(iTotalTime * iPercent / 100));
}

float CVideoPlayer::GetPercentage()
{
  int64_t iTotalTime = m_processInfo->GetMaxTime();

  if (!iTotalTime)
    return 0.0f;

  return GetTime() * 100 / (float)iTotalTime;
}

float CVideoPlayer::GetCachePercentage() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return (float) (m_State.cache_offset * 100); // NOTE: Percentage returned is relative
}

void CVideoPlayer::SetAVDelay(float fValue)
{
  m_processInfo->GetVideoSettingsLocked().SetAudioDelay(fValue);
  m_renderManager.SetDelay(static_cast<int>(fValue * 1000.0f));
}

float CVideoPlayer::GetAVDelay()
{
  return static_cast<float>(m_renderManager.GetDelay()) / 1000.0f;
}

void CVideoPlayer::SetSubTitleDelay(float fValue)
{
  m_processInfo->GetVideoSettingsLocked().SetSubtitleDelay(fValue);
  m_VideoPlayerVideo->SetSubtitleDelay(static_cast<double>(-fValue) * DVD_TIME_BASE);
}

float CVideoPlayer::GetSubTitleDelay()
{
  return (float) -m_VideoPlayerVideo->GetSubtitleDelay() / DVD_TIME_BASE;
}

bool CVideoPlayer::GetSubtitleVisible() const
{
  if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
  {
    std::shared_ptr<CDVDInputStreamNavigator> pStream = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);
    return pStream->IsSubtitleStreamEnabled();
  }

  return m_VideoPlayerVideo->IsSubtitleEnabled();
}

void CVideoPlayer::SetSubtitleVisible(bool bVisible)
{
  m_messenger.Put(
      std::make_shared<CDVDMsgBool>(CDVDMsg::PLAYER_SET_SUBTITLESTREAM_VISIBLE, bVisible));
  m_processInfo->GetVideoSettingsLocked().SetSubtitleVisible(bVisible);
  CVariant data;
  data["player"]["playerid"] = m_item.GetProperty("playlist_type_hint").asInteger32(-1);
  data["property"]["subtitleenabled"] = bVisible;
  CServiceBroker::GetAnnouncementManager()->Announce(ANNOUNCEMENT::Player, "OnPropertyChanged",
                                                     data);
}

void CVideoPlayer::SetEnableStream(CCurrentStream& current, bool isEnabled)
{
  if (m_pDemuxer && STREAM_SOURCE_MASK(current.source) == STREAM_SOURCE_DEMUX)
  {
    // FFmpeg keeps delivering packets when subtitles are hidden.
    if (m_pDemuxer->EnableStream(current.demuxerId, current.id, isEnabled))
      current.demuxDisabled = !isEnabled;
  }
}

void CVideoPlayer::SetSubtitleVisibleInternal(bool bVisible)
{
  m_VideoPlayerVideo->EnableSubtitle(bVisible);

  if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
    std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream)->EnableSubtitleStream(bVisible);

  CServiceBroker::GetDataCacheCore().SignalSubtitleInfoChange();
}

bool CVideoPlayer::ReopenSubtitleStream(int64_t demuxerId, int id, int source)
{
  CloseStream(m_CurrentSubtitle, false);
  if (!OpenStream(m_CurrentSubtitle, demuxerId, id, source))
  {
    // The track can disappear while hidden. Publish the cleared stream index.
    UpdateContentState();
    return false;
  }

  // For embedded subtitles the demuxer is ahead of playback (AV buffers
  // are full), so the subtitle packets for the current playback time have
  // already been read and discarded. Read them again, without interrupting
  // playback if possible, otherwise seek back to the current time like
  // audio stream switching does.
  // A seek already queued re-reads them as well and must not be overridden.
  if (STREAM_SOURCE_MASK(source) == STREAM_SOURCE_DEMUX &&
      m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK) == 0 &&
      m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK_CHAPTER) == 0 && RereadSubtitleData())
    return true;

  if (STREAM_SOURCE_MASK(source) == STREAM_SOURCE_DEMUX)
    SeekForSubtitleData();
  return true;
}

void CVideoPlayer::SeekForSubtitleData()
{
  CDVDMsgPlayerSeek::CMode mode;
  // Fast seeks have a title target before there is a packet DTS. The
  // presentation clock still points at the previous scene until A/V sync.
  const bool starting = m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_STARTING ||
                        m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_STARTING;
  if (starting && m_videoRecoveryStartTime != DVD_NOPTS_VALUE && m_pInputStream &&
      m_pInputStream->GetIPosTime())
    mode.time = m_videoRecoveryStartTime;
  else if (starting && m_State.dts != DVD_NOPTS_VALUE)
    mode.time = static_cast<double>(DVD_TIME_TO_MSEC(m_State.dts + m_State.time_offset));
  else
  {
    mode.time = static_cast<double>(GetUpdatedTime());
  }
  mode.backward = true;
  mode.accurate = true;
  mode.trickplay = true;
  mode.sync = true;
  m_messenger.PutIfNoMessages(std::make_shared<CDVDMsgPlayerSeek>(mode),
                              {CDVDMsg::PLAYER_SEEK, CDVDMsg::PLAYER_SEEK_CHAPTER});
}

bool CVideoPlayer::RereadSubtitleData()
{
  // Seeks the demuxer back on its own. The stream players keep their data, the packets
  // the demuxer replays for them are dropped in Process(). Only for a file, other inputs
  // seek in their own way and may reset the demuxer or restart the timeline. Not if the
  // player can't seek, the fallback seek must be possible. Not while
  // fast-forwarding or rewinding, the demuxer discards frames there. Not while A/V sync
  // is still starting after a seek, the clock isn't valid yet. The player time has to be
  // the demuxer time. Not for a Dolby Vision dual-track file, its enhancement layer
  // packets aren't recognized as replayed. Returns false if not done, the player has to
  // seek then.
  const bool ffrw{
      m_playSpeed != DVD_PLAYSPEED_NORMAL && m_playSpeed != DVD_PLAYSPEED_PAUSE &&
      !m_processInfo->IsTempoAllowed(static_cast<float>(m_playSpeed) / DVD_PLAYSPEED_NORMAL)};
  if (ffrw || m_offset_pts != 0.0 || !m_State.canseek || !m_pDemuxer || !m_pInputStream ||
      !m_pInputStream->IsStreamType(DVDSTREAM_TYPE_FILE) || m_pInputStream->IsEOF() ||
      m_CurrentVideo.hint.is_dual_track)
    return false;

  // After a seek the clock keeps the old time until A/V are in sync
  for (const CCurrentStream* current : {&m_CurrentAudio, &m_CurrentVideo})
  {
    if (current->id >= 0 && current->syncState != IDVDStreamPlayer::SYNC_INSYNC)
      return false;
  }

  // Replayed packets are found by dts, the demuxer has to be ahead of the clock. Keep a
  // margin, a seek can land a little after the target. A pts standing in for a missing dts
  // isn't in decode order, B-frames would be delivered again.
  double clock{m_clock.GetClock()};
  if (m_CurrentVideo.startpts != DVD_NOPTS_VALUE && clock < m_CurrentVideo.startpts)
    clock = m_CurrentVideo.startpts;
  for (const CCurrentStream* current : {&m_CurrentAudio, &m_CurrentVideo})
  {
    if (current->id >= 0 &&
        (current->dts == DVD_NOPTS_VALUE || current->dtsFromPts ||
         current->dts < clock + DVD_MSEC_TO_TIME(1000)))
      return false;
    // A formerly untimed packet of the same size could acquire the end
    // marker's PTS and consume its count early, even with a valid DTS.
    // Once such a packet leaves the ring we no longer know its size. Use
    // the synchronized seek before moving the demuxer in either case.
    if (current->id >= 0 &&
        (current->lastPacket.pts == DVD_NOPTS_VALUE || current->evictedMissingPts ||
         std::any_of(current->recentPackets.begin(), current->recentPackets.end(),
                     [current, this](const CCurrentStream::RecentPacket& recent) {
                       if (recent.size < 0)
                         return false;
                       const auto& end = current->lastPacket;
                       if (recent.pts == DVD_NOPTS_VALUE)
                         return recent.size == end.size;
                       if (recent.position != end.position)
                         return false;
                       // At a shared or unknown position, a new PTS on
                       // a same-sized packet could consume the marker.
                       if (recent.size == end.size)
                         return recent.pts != end.pts;
                       // Also guard a video packet changing size. Laced
                       // audio can legitimately mix sizes at one PTS.
                       return current == &m_CurrentVideo && recent.pts == end.pts;
                     })))
      return false;
    // The replay ends after as many packets with the pts and size of the last one as were
    // delivered. If one with a pts as high was forgotten, the count may be short (hundreds of
    // PCM packets can share a pts, reordered video can interleave older ones).
    if (current->id >= 0 && current->lastPacket.pts != DVD_NOPTS_VALUE &&
        current->recentPacketsEvictedPts != DVD_NOPTS_VALUE &&
        current->recentPacketsEvictedPts >= current->lastPacket.pts)
      return false;
  }

  // The clock is in demuxer time
  const double time{static_cast<double>(DVD_TIME_TO_MSEC(clock))};

  if (!m_pDemuxer->SeekTime(time, true))
    return false;

  for (CCurrentStream* current : {&m_CurrentAudio, &m_CurrentVideo})
  {
    current->replaying = current->id >= 0;
    current->replayDts = current->dts;
    current->replayEnd = current->lastPacket;
    current->replayEndCount =
        current->replayEnd.pts == DVD_NOPTS_VALUE
            ? 0
            : std::count_if(current->recentPackets.begin(), current->recentPackets.end(),
                            [current](const CCurrentStream::RecentPacket& recent)
                            {
                              return recent.pts == current->replayEnd.pts &&
                                     recent.size == current->replayEnd.size &&
                                     recent.position == current->replayEnd.position;
                            });
    current->replayPasses = false;
  }
  m_subtitleReplaySeek = SubtitleReplaySeek::NONE;

  CLog::LogF(LOGDEBUG, "re-reading subtitle data from demuxer time {:.0f}", time);

  // As after a seek: show the cached line that is active now (it may start before the
  // reread point) and start a new coverage run
  m_subtitleSeekNewRun = true;
  RecallSubtitlesAfterSeek(clock, time);
  return true;
}

void CVideoPlayer::SetSubtitleVerticalPosition(int value, bool save)
{
  m_processInfo->GetVideoSettingsLocked().SetSubtitleVerticalPosition(value, save);
  m_renderManager.SetSubtitleVerticalPosition(value, save);
}

std::shared_ptr<TextCacheStruct_t> CVideoPlayer::GetTeletextCache()
{
  if (m_CurrentTeletext.id < 0)
    return nullptr;

  return m_VideoPlayerTeletext->GetTeletextCache();
}

bool CVideoPlayer::HasTeletextCache() const
{
  return m_CurrentTeletext.id >= 0;
}

void CVideoPlayer::LoadPage(int p, int sp, unsigned char* buffer)
{
  if (m_CurrentTeletext.id < 0)
      return;

  return m_VideoPlayerTeletext->LoadPage(p, sp, buffer);
}

void CVideoPlayer::SeekTime(int64_t iTime)
{
  SeekTimeAbsolute(iTime, std::nullopt);
}

void CVideoPlayer::SeekTimeAbsolute(int64_t iTime, std::optional<uint64_t> expectedIntent)
{
  int64_t seekOffset = iTime - GetTime();

  // Fast (keyframe-accurate) seek toggle. When on, accurate=false tells the
  // pipeline not to drop pre-target packets in CheckPlayerInit — audio
  // anchors at the demuxer's keyframe landing time instead of the seek
  // target, matching video. Result: clean snap to keyframe with both
  // streams in sync, at the cost of landing up to one GOP-length earlier
  // than requested. Off retains accurate positioning: decode the preceding
  // reference frames while suppressing their presentation before the target.
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool fastSeek =
      settings && settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_FAST_SEEK);

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = static_cast<double>(iTime);
  mode.backward = true;
  mode.accurate = !fastSeek;
  mode.trickplay = false;
  mode.sync = true;

  if (!QueueTimeSeek(mode, false, expectedIntent))
    return;
  SynchronizeDemuxer();
  m_callback.OnPlayBackSeek(iTime, seekOffset);
  m_processInfo->SeekFinished(seekOffset);
}

bool CVideoPlayer::SeekTimeRelative(int64_t iTime)
{
  return SeekTimeRelative(iTime, std::nullopt, std::nullopt);
}

bool CVideoPlayer::SeekTimeRelative(int64_t iTime,
                                    std::optional<int64_t> origin,
                                    std::optional<uint64_t> expectedIntent)
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  const auto pendingTarget = origin ? origin : CServiceBroker::GetDataCacheCore().GetSeekTarget();
  const int64_t abstime = pendingTarget.value_or(GetTime()) + iTime;

  // if the file has EDL cuts we can't rely on m_clock for relative seeks
  // EDL cuts remove time from the original file, hence we might seek to
  // positions too far from the current m_clock position. Seek to absolute
  // time instead
  if (m_Edl.HasCuts())
  {
    lock.unlock();
    SeekTimeAbsolute(abstime, expectedIntent);
    return true;
  }

  CDVDMsgPlayerSeek::CMode mode;
  mode.time = static_cast<double>(pendingTarget ? abstime : iTime);
  mode.relative = !pendingTarget;
  mode.backward = (iTime < 0) ? true : false;
  mode.accurate = false;
  mode.trickplay = false;
  mode.sync = true;

  // A superseded preview is handled by dropping it, not by an absolute fallback.
  if (!QueueTimeSeek(mode, false, expectedIntent))
    return true;
  lock.unlock();
  m_processInfo->SetStateSeeking(true);

  m_callback.OnPlayBackSeek(abstime, iTime);
  m_processInfo->SeekFinished(iTime);
  return true;
}

// return the time in milliseconds
int64_t CVideoPlayer::GetTime()
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return llrint(m_State.time);
}

void CVideoPlayer::SetSpeed(float speed)
{
  // can't rewind in menu as seeking isn't possible
  // forward is fine
  if (speed < 0 && IsInMenu())
    return;

  if (!CanSeek() && !CanPause())
    return;

  int iSpeed = static_cast<int>(speed * DVD_PLAYSPEED_NORMAL);

  if (!CanSeek())
  {
    if ((iSpeed != DVD_PLAYSPEED_NORMAL) && (iSpeed != DVD_PLAYSPEED_PAUSE))
      return;
  }

  float currentSpeed = m_processInfo->GetNewSpeed();
  m_processInfo->SetNewSpeed(speed);
  if (iSpeed != currentSpeed)
  {
    if (iSpeed == DVD_PLAYSPEED_NORMAL)
      m_callback.OnPlayBackResumed();
    else if (iSpeed == DVD_PLAYSPEED_PAUSE)
      m_callback.OnPlayBackPaused();

    if (iSpeed == DVD_PLAYSPEED_NORMAL)
    {
      float currentTempo = m_processInfo->GetNewTempo();
      if (currentTempo != 1.0f)
      {
        SetTempo(currentTempo);
        return;
      }
    }
    SetPlaySpeed(iSpeed);
  }
}

void CVideoPlayer::SetTempo(float tempo)
{
  tempo = floor(tempo * 100.0f + 0.5f) / 100.0f;
  if (m_processInfo->IsTempoAllowed(tempo))
  {
    int speed = tempo * DVD_PLAYSPEED_NORMAL;
    CDVDMsgPlayerSetSpeed::SpeedParams params = { speed, true };
    m_messenger.Put(std::make_shared<CDVDMsgPlayerSetSpeed>(params));

    m_processInfo->SetNewTempo(tempo);
  }
}

void CVideoPlayer::FrameAdvance(int frames)
{
  float currentSpeed = m_processInfo->GetNewSpeed();
  if (currentSpeed != DVD_PLAYSPEED_PAUSE)
    return;

  m_messenger.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_FRAME_ADVANCE, frames));
}

bool CVideoPlayer::SupportsTempo() const
{
  return m_State.cantempo;
}

bool CVideoPlayer::OpenStream(CCurrentStream& current, int64_t demuxerId, int iStream, int source, bool reset /*= true*/)
{
  CDemuxStream* stream = NULL;
  CDVDStreamInfo hint;

  CLog::Log(LOGINFO, "Opening stream: {} source: {}", iStream, source);

  if(STREAM_SOURCE_MASK(source) == STREAM_SOURCE_DEMUX_SUB)
  {
    int index = m_SelectionStreams.TypeIndexOf(current.type, source, demuxerId, iStream);
    if (index < 0)
      return false;
    const SelectionStream& st = m_SelectionStreams.Get(current.type, index);

    CLog::Log(LOGINFO, "Opening Subtitle file: {}", CURL::GetRedacted(st.filename));
    m_pSubtitleDemuxer.reset();
    const auto demux = m_subtitleDemuxerMap.find(demuxerId);
    if (demux == m_subtitleDemuxerMap.end())
    {
      CLog::Log(LOGINFO, "No demuxer found for file {}", CURL::GetRedacted(st.filename));
      return false;
    }

    m_pSubtitleDemuxer = demux->second;

    double pts = m_VideoPlayerVideo->GetCurrentPts();
    if(pts == DVD_NOPTS_VALUE)
      pts = m_CurrentVideo.dts;
    if(pts == DVD_NOPTS_VALUE)
      pts = 0;
    pts += m_offset_pts;
    if (!m_pSubtitleDemuxer->SeekTime((int)(1000.0 * pts / (double)DVD_TIME_BASE)))
      CLog::Log(LOGDEBUG, "{} - failed to start subtitle demuxing from: {:f}", __FUNCTION__, pts);
    stream = m_pSubtitleDemuxer->GetStream(demuxerId, iStream);
    if(!stream || stream->disabled)
      return false;

    m_pSubtitleDemuxer->EnableStream(demuxerId, iStream, true);

    hint.Assign(*stream, true);
  }
  else if(STREAM_SOURCE_MASK(source) == STREAM_SOURCE_TEXT)
  {
    int index = m_SelectionStreams.TypeIndexOf(current.type, source, demuxerId, iStream);
    if(index < 0)
      return false;

    hint.Clear();
    hint.filename = m_SelectionStreams.Get(current.type, index).filename;
    hint.fpsscale = m_CurrentVideo.hint.fpsscale;
    hint.fpsrate  = m_CurrentVideo.hint.fpsrate;
  }
  else if(STREAM_SOURCE_MASK(source) == STREAM_SOURCE_DEMUX)
  {
    if(!m_pDemuxer)
      return false;

    m_pDemuxer->OpenStream(demuxerId, iStream);

    stream = m_pDemuxer->GetStream(demuxerId, iStream);
    if (!stream || stream->disabled)
      return false;

    hint.Assign(*stream, true);

    if(m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
      hint.filename = "dvd";
    if (hint.fpsscale > 0 && hint.fpsrate / hint.fpsscale > 200) {
      hint.fpsrate = 60000;
      hint.fpsscale = 1001;
    }
  }
  else if(STREAM_SOURCE_MASK(source) == STREAM_SOURCE_VIDEOMUX)
  {
    if(!m_pCCDemuxer)
      return false;

    stream = m_pCCDemuxer->GetStream(iStream);
    if(!stream || stream->disabled)
      return false;

    hint.Assign(*stream, false);
  }

  bool res;
  switch(current.type)
  {
    case STREAM_AUDIO:
      res = OpenAudioStream(hint, reset);
      break;
    case STREAM_VIDEO:
      m_vs10Action.EndStream();
      m_videoRecoverySameStream =
          current.id == iStream && current.demuxerId == demuxerId && current.source == source;
      res = OpenVideoStream(hint, reset);
      m_videoRecoverySameStream = false;
      break;
    case STREAM_SUBTITLE:
      res = OpenSubtitleStream(hint);
      break;
    case STREAM_TELETEXT:
      res = OpenTeletextStream(hint);
      break;
    case STREAM_RADIO_RDS:
      res = OpenRadioRDSStream(hint);
      break;
    case STREAM_AUDIO_ID3:
      res = OpenAudioID3Stream(hint);
      break;
    default:
      res = false;
      break;
  }

  if (res)
  {
    int oldId = current.id;
    // A stream-info refresh can reopen the same stream during replay.
    // Only a new identity invalidates the remembered packet sequence.
    if (current.id != iStream || current.demuxerId != demuxerId || current.source != source)
      current.ResetReplayHistory();
    current.id = iStream;
    current.demuxerId = demuxerId;
    current.source = source;
    current.demuxDisabled = false;
    current.hint = hint;
    current.stream = (void*)stream;
    current.lastdts = DVD_NOPTS_VALUE;
    if (current.type == STREAM_VIDEO)
    {
      m_vs10Action.BeginStream(hint.hdrType);
      UpdateMenuDomainQueueDepth(true);
    }
    if (oldId >= 0 && current.avsync != CCurrentStream::AV_SYNC_FORCE)
      current.avsync = CCurrentStream::AV_SYNC_CHECK;
    if(stream)
      current.changes = stream->changes;
  }
  else
  {
    if(stream)
    {
      /* mark stream as disabled, to disallow further attempts*/
      CLog::Log(LOGWARNING, "{} - Unsupported stream {}. Stream disabled.", __FUNCTION__,
                stream->uniqueId);
      stream->disabled = true;
    }
  }

  UpdateContentState();
  CServiceBroker::GetDataCacheCore().SignalAudioInfoChange();
  CServiceBroker::GetDataCacheCore().SignalVideoInfoChange();
  CServiceBroker::GetDataCacheCore().SignalSubtitleInfoChange();

  return res;
}

bool CVideoPlayer::OpenAudioStream(CDVDStreamInfo& hint, bool reset)
{
  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentAudio.player);
  if(player == nullptr)
    return false;

  const bool reuse =
      m_bdAudioReuse && m_CurrentAudio.id >= 0 &&
      m_CurrentAudio.hint.Equal(hint, CDVDStreamInfo::COMPARE_ALL & ~CDVDStreamInfo::COMPARE_ID);
  m_bdAudioReuse = false;
  if (!reuse && (m_CurrentAudio.id < 0 || m_CurrentAudio.hint != hint))
  {
    if (!player->OpenStream(hint))
      return false;

    SyncDisplayPause(*player);

    static_cast<IDVDStreamPlayerAudio*>(player)->SetSpeed(m_streamPlayerSpeed);
    m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentAudio.packets = 0;
  }
  else if (reset && !reuse)
    player->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESET), 0);

  m_HasAudio = true;

  static_cast<IDVDStreamPlayerAudio*>(player)->SendMessage(
      std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_REQUEST_STATE), 1);

  SetAVChange("OpenAudioStream");

  return true;
}

bool CVideoPlayer::OpenVideoStream(CDVDStreamInfo& hint, bool reset)
{
  m_processInfo->SetVideoInterlaced((hint.codecOptions & CODEC_INTERLACED) == CODEC_INTERLACED);
  if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
  {
    /* set aspect ratio as requested by navigator for dvd's */
    float aspect = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream)->GetVideoAspectRatio();
    if (aspect != 0.0f)
    {
      hint.aspect = static_cast<double>(aspect);
      hint.forced_aspect = true;
    }
    hint.dvd = true;
  }
  else if (m_pInputStream && m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER))
  {
    // set framerate if not set by demuxer
    if (hint.fpsrate == 0 || hint.fpsscale == 0)
    {
      int fpsidx = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_PVRPLAYBACK_FPS);
      if (fpsidx == 1)
      {
        hint.fpsscale = 1000;
        hint.fpsrate = 50000;
      }
      else if (fpsidx == 2)
      {
        hint.fpsscale = 1001;
        hint.fpsrate = 60000;
      }
    }
  }

  std::shared_ptr<CDVDInputStream::IMenus> pMenus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
  if(pMenus && pMenus->IsInMenu())
    hint.stills = true;

  if (hint.stereo_mode.empty())
  {
    CGUIComponent *gui = CServiceBroker::GetGUI();
    if (gui != nullptr)
    {
      const CStereoscopicsManager &stereoscopicsManager = gui->GetStereoscopicsManager();
      hint.stereo_mode = stereoscopicsManager.DetectStereoModeByString(m_item.GetPath());

      // Filename-detected stereo files bypass DVDDemuxFFmpeg::SelectAspect,
      // so hint.aspect stays as the full-frame DAR.  For full-SBS/TAB this
      // is double the per-eye DAR; the renderer needs per-eye to fit one
      // view into the halved viewport.  Width/height-based heuristic is
      // safe here because no MKV stereo_mode tag is present (we only enter
      // this branch when hint.stereo_mode was empty), so there's no SAR
      // scaling from the container's DisplayWidth tag to interfere.
      if (!hint.stereo_mode.empty() && hint.width > 0 && hint.height > 0 && hint.aspect > 0.0)
      {
        if (hint.stereo_mode == "left_right" || hint.stereo_mode == "right_left")
          hint.aspect /= (hint.width / 1920.0);
        else if (hint.stereo_mode == "top_bottom" || hint.stereo_mode == "bottom_top")
          hint.aspect *= (hint.height / 1080.0);
      }
    }
  }

  if (hint.flags & AV_DISPOSITION_ATTACHED_PIC)
    return false;

  // set desired refresh rate
  if (m_CurrentVideo.id < 0 && m_playerOptions.fullscreen &&
      CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenRoot() && hint.fpsrate != 0 &&
      hint.fpsscale != 0)
  {
    if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) != ADJUST_REFRESHRATE_OFF)
    {
      double framerate = DVD_TIME_BASE / CDVDCodecUtils::NormalizeFrameduration(
                                                   (double)DVD_TIME_BASE * hint.fpsscale /
                                                   (hint.fpsrate * (hint.interlaced ? 2 : 1)));

      // The demuxer already doubles fpsrate to the field rate when it detects
      // a per-field time_base (DVDDemuxFFmpeg.cpp), so multiplying again by
      // (interlaced ? 2 : 1) here produces 100fps for 1080i25 (any codec —
      // MPEG-2 DVB, HEVC, H.264 MBAFF/PAFF). Re-derive without the interlace
      // factor when the result exceeds plausible interlaced refresh rates,
      // and halve once more in the rare case fpsrate was over-doubled at the
      // demuxer (avg_frame_rate already at field rate + non-per-field tbn).
      if (hint.interlaced && framerate > 61.0)
      {
        framerate = DVD_TIME_BASE / CDVDCodecUtils::NormalizeFrameduration(
                                                     (double)DVD_TIME_BASE * hint.fpsscale /
                                                     hint.fpsrate);
        if (framerate > 61.0)
          framerate /= 2.0;
        m_processInfo->SetVideoInterlaced(true);
      }

      if (hint.interlaced)
      {
        if (MathUtils::FloatEquals(25.0f, static_cast<float>(framerate), 0.01f))
        {
          framerate = 50.0;
          m_processInfo->SetVideoInterlaced(true);
        }
        if (MathUtils::FloatEquals(29.97f, static_cast<float>(framerate), 0.01f))
        {
          framerate = 60000.0 / 1001.0;
          m_processInfo->SetVideoInterlaced(true);
        }
      }
      m_processInfo->SetVideoFps(static_cast<float>(framerate));
      m_renderManager.TriggerUpdateResolution(framerate, hint.width, hint.height, hint.stereo_mode);
    }
  }

  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentVideo.player);
  if(player == nullptr)
    return false;

  // A stream that keeps the running video thread keeps the selection of that thread.
  hint.subtitleProbeSource = m_CurrentVideo.hint.subtitleProbeSource;
  const bool reuse =
      m_bdVideoReuse && m_CurrentVideo.id >= 0 &&
      m_CurrentVideo.hint.Equal(hint, CDVDStreamInfo::COMPARE_ALL & ~CDVDStreamInfo::COMPARE_ID);
  m_bdVideoReuse = false;
  if (!reuse && (m_CurrentVideo.id < 0 || m_CurrentVideo.hint != hint))
  {
    if (hint.codec == AV_CODEC_ID_MPEG2VIDEO || hint.codec == AV_CODEC_ID_H264)
      m_pCCDemuxer.reset();

    // The codec-change message carries this token into the video thread.
    const uint64_t previousGeneration = m_videoRecoveryGeneration++;
    auto* videoPlayer = static_cast<IDVDStreamPlayerVideo*>(player);
    videoPlayer->SetRecoveryGeneration(m_videoRecoveryGeneration);
    // Only hints that reach the video thread may start a new active-area selection:
    // the startup wait releases through the selection the video thread holds.
    hint.subtitleProbeSource = aml_subtitle_active_area_source(
        dynamic_cast<CDVDDemuxFFmpeg*>(m_pDemuxer.get()) ? hint.uniqueId : -1, hint.codec);
    if (!videoPlayer->OpenStream(hint))
    {
      // Refused before any codec change was queued: the running stream keeps its identity,
      // otherwise its recovery requests would be rejected until the next flush.
      m_videoRecoveryGeneration = previousGeneration;
      videoPlayer->SetRecoveryGeneration(previousGeneration);
      return false;
    }
    m_activeAreaVideoReady = false;

    // A replacement stream gets its own recovery budget; seeks/flushes keep their cooldown.
    // Changed hints on the same stream (e.g. revealed by post-seek packets) only cancel
    // a pending request: resetting there would let recovery repeat without limit.
    if (m_videoRecoverySameStream)
      m_videoRecoveryGate.CancelPending();
    else
      m_videoRecoveryGate.Reset();
    m_videoRecoveryEndOfStream = false;
    // Post-seek packets may reveal new codec hints before the first frame.
    // The startup target belongs to the seek, independently of codec replacement.
    if (m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_STARTING)
    {
      m_videoRecoveryStartPts = DVD_NOPTS_VALUE;
      m_videoRecoveryStartTime = DVD_NOPTS_VALUE;
    }

    SyncDisplayPause(*player);

    const std::shared_ptr<CDVDInputStream::IExtentionStream>  pExt = std::dynamic_pointer_cast<CDVDInputStream::IExtentionStream>(m_pInputStream);
    if (pExt && !videoPlayer->SupportsExtention())
      pExt->DisableExtention();

    // look for any EDL files
    m_Edl.Clear();
    float fFramesPerSecond = 0.0f;
    if (m_CurrentVideo.hint.fpsscale > 0.0f)
      fFramesPerSecond = static_cast<float>(m_CurrentVideo.hint.fpsrate) / static_cast<float>(m_CurrentVideo.hint.fpsscale);
    m_Edl.ReadEditDecisionLists(m_item, fFramesPerSecond);
    CServiceBroker::GetDataCacheCore().SetEditList(m_Edl.GetEditList());
    CServiceBroker::GetDataCacheCore().SetCuts(m_Edl.GetCutMarkers());
    CServiceBroker::GetDataCacheCore().SetSceneMarkers(m_Edl.GetSceneMarkers());

    videoPlayer->SetSpeed(m_streamPlayerSpeed);
    m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentVideo.packets = 0;
  }
  else if (reset && !reuse)
  {
    // A request raised before the decoder reset must not reseek after it.
    ++m_videoRecoveryGeneration;
    static_cast<IDVDStreamPlayerVideo*>(player)->SetRecoveryGeneration(m_videoRecoveryGeneration);
    m_videoRecoveryGate.CancelPending();
    player->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESET), 0);
  }

  m_HasVideo = true;

  static_cast<IDVDStreamPlayerVideo*>(player)->SendMessage(
      std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_REQUEST_STATE), 1);

  // open CC demuxer if video is mpeg2
  if ((hint.codec == AV_CODEC_ID_MPEG2VIDEO || hint.codec == AV_CODEC_ID_H264) && !m_pCCDemuxer)
  {
    m_pCCDemuxer = std::make_unique<CDVDDemuxCC>(hint.codec);
    m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_VIDEOMUX);
  }

  SetAVChange("OpenVideoStream");

  return true;
}

bool CVideoPlayer::OpenSubtitleStream(const CDVDStreamInfo& hint)
{
  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentSubtitle.player);
  if(player == nullptr)
    return false;

  if(m_CurrentSubtitle.id < 0 ||
     m_CurrentSubtitle.hint != hint)
  {
    // Propagate video color info so subtitle codecs can detect PGS HDR authoring.
    CDVDStreamInfo subHint(hint);
    subHint.colorPrimaries = m_CurrentVideo.hint.colorPrimaries;
    subHint.colorTransferCharacteristic = m_CurrentVideo.hint.colorTransferCharacteristic;
    subHint.dovi = m_CurrentVideo.hint.dovi;

    if (!player->OpenStream(subHint))
      return false;
  }

  return true;
}

void CVideoPlayer::AdaptForcedSubtitles()
{
  SelectionStream ss = m_SelectionStreams.Get(STREAM_SUBTITLE, GetSubtitle());
  if (ss.flags & StreamFlags::FLAG_FORCED)
  {
    SelectionStream as = m_SelectionStreams.Get(STREAM_AUDIO, GetAudioStream());
    bool isVisible = false;
    for (const auto &stream : m_SelectionStreams.Get(STREAM_SUBTITLE))
    {
      if (stream.flags & StreamFlags::FLAG_FORCED && g_LangCodeExpander.CompareISO639Codes(stream.language, as.language))
      {
        if (OpenStream(m_CurrentSubtitle, stream.demuxerId, stream.id, stream.source))
        {
          isVisible = true;
          break;
        }
      }
    }
    // SetEnableStream only if not visible, when visible OpenStream already implied that stream is enabled
    if (!isVisible)
      SetEnableStream(m_CurrentSubtitle, false);

    SetSubtitleVisibleInternal(isVisible);
  }
}

bool CVideoPlayer::OpenTeletextStream(CDVDStreamInfo& hint)
{
  if (!m_VideoPlayerTeletext->CheckStream(hint))
    return false;

  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentTeletext.player);
  if(player == nullptr)
    return false;

  if(m_CurrentTeletext.id < 0 ||
     m_CurrentTeletext.hint != hint)
  {
    if (!player->OpenStream(hint))
      return false;
  }

  return true;
}

bool CVideoPlayer::OpenRadioRDSStream(CDVDStreamInfo& hint)
{
  if (!m_VideoPlayerRadioRDS->CheckStream(hint))
    return false;

  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentRadioRDS.player);
  if(player == nullptr)
    return false;

  if(m_CurrentRadioRDS.id < 0 ||
     m_CurrentRadioRDS.hint != hint)
  {
    if (!player->OpenStream(hint))
      return false;
  }

  return true;
}

bool CVideoPlayer::OpenAudioID3Stream(CDVDStreamInfo& hint)
{
  if (!m_VideoPlayerAudioID3->CheckStream(hint))
    return false;

  IDVDStreamPlayer* player = GetStreamPlayer(m_CurrentAudioID3.player);
  if (player == nullptr)
    return false;

  if (m_CurrentAudioID3.id < 0 || m_CurrentAudioID3.hint != hint)
  {
    if (!player->OpenStream(hint))
      return false;
  }

  return true;
}

bool CVideoPlayer::CloseStream(CCurrentStream& current, bool bWaitForBuffers)
{
  if (current.type == STREAM_VIDEO)
  {
    m_vs10Action.EndStream();
    m_bdVideoReuse = false;
    ++m_videoRecoveryGeneration;
    m_videoRecoveryGate.CancelPending();
  }
  else if (current.type == STREAM_AUDIO)
    m_bdAudioReuse = false;
  if (current.id < 0)
    return false;

  CLog::Log(LOGINFO, "Closing stream player {}", current.player);

  if(bWaitForBuffers)
    SetCaching(CACHESTATE_DONE);

  SetEnableStream(current, false);

  IDVDStreamPlayer* player = GetStreamPlayer(current.player);
  if (player)
  {
    if ((current.type == STREAM_AUDIO && current.syncState != IDVDStreamPlayer::SYNC_INSYNC) ||
        (current.type == STREAM_VIDEO && current.syncState != IDVDStreamPlayer::SYNC_INSYNC) ||
        m_bAbortRequest)
      bWaitForBuffers = false;
    player->CloseStream(bWaitForBuffers);
  }

  current.Clear();
  return true;
}

void CVideoPlayer::FlushBuffers(double pts, bool accurate, bool sync, std::function<void()> complete,
                               bool preserveSubtitleGeometry)
{
  m_startupSyncPending = false;
  m_clock.CancelStartupHold();
  ClearStartupReprime(this);
  // A restart seek still queued would rewind behind this flush; its own flush has
  // already taken the marker.
  CancelStartupRestartSeek(this);
  ReleaseStartupRestartClock(this, m_clock);
#if defined(HAS_LIBAMCODEC)
  aml_subtitle_active_area_invalidate(preserveSubtitleGeometry, true);
#endif
  m_vs10Action.Suspend();
  if (m_pendingFlush)
  {
    if (m_deferredFlush)
    {
      CLog::Log(LOGERROR, "CVideoPlayer: nested flush capacity exceeded");
      m_bAbortRequest = true;
      return;
    }
    m_deferredFlush = DeferredFlush{pts, accurate, sync, std::move(complete), preserveSubtitleGeometry};
    // The restart intent travels with this deferred flush (single slot).
    g_startupRestartDeferred = std::exchange(g_startupRestartFlush, nullptr) == this ? this : nullptr;
    return;
  }
  m_pendingFlush.emplace();
  m_pendingFlush->complete = std::move(complete);
  if (g_startupRestartFlush == this)
  {
    // This is the restart seek queued by a display reset during startup: the next
    // sync runs the startup handoff (and its prime) again.
    g_startupRestartFlush = nullptr;
    m_startupSyncPending = true;
    HoldStartupPresentation(m_clock);
    CLog::Log(LOGINFO, "CVideoPlayer::FlushBuffers - restarting startup handoff after display reset");
  }
  CLog::Log(LOGDEBUG, "CVideoPlayer::FlushBuffers - flushing buffers");

  m_videoRecoveryGate.OnFlush();
  // A seek leaves the drained tail; playback resumes from new input.
  m_videoRecoveryEndOfStream = false;
  m_videoRecoveryStartPts = sync ? pts : DVD_NOPTS_VALUE;
  m_videoRecoveryStartTime = m_videoRecoveryStartPts != DVD_NOPTS_VALUE
                                 ? DVD_TIME_TO_MSEC(m_videoRecoveryStartPts + m_State.time_offset)
                                 : DVD_NOPTS_VALUE;
  if (m_VideoPlayerVideo->IsInited())
    ++m_videoRecoveryGeneration;

  m_SpeedState.Reset(pts);

  if (sync)
  {
    m_activeAreaVideoReady = false;
    m_audioRecoveryPending = false;
    m_CurrentAudio.inited = false;
    m_CurrentAudio.avsync = CCurrentStream::AV_SYNC_FORCE;
    m_CurrentAudio.starttime = DVD_NOPTS_VALUE;
    m_CurrentVideo.inited = false;
    m_CurrentVideo.avsync = CCurrentStream::AV_SYNC_FORCE;
    m_CurrentVideo.starttime = DVD_NOPTS_VALUE;
    m_syncStartPtsWait = {};
    m_CurrentSubtitle.inited = false;
    m_CurrentTeletext.inited = false;
    m_CurrentRadioRDS.inited  = false;

    // Reset offset_pts to prevent accumulation of timestamp corrections across seeks
    // This fixes desync issues with external subtitles after multiple seeks (issue #26647).
    // Gated on an external (separate-demuxer) subtitle being loaded: m_offset_pts is the
    // global timeline-renormalisation offset subtracted from every packet, so the clock runs
    // on the (raw - offset) timeline while a seek's startpts is the raw demuxer dts. Zeroing
    // it on flush shifts the clock domain across the seek, which the renderer resyncs as a
    // one-time discontinuity (judder after seek on files with real DTS discontinuities). Only
    // external subs come from a separate clean timeline that the accumulated offset corrupts,
    // so restrict the reset to that case and leave embedded-sub / no-sub playback untouched.
    if (m_pSubtitleDemuxer &&
        CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
            CSettings::SETTING_COREELEC_RESET_PTS_ON_SEEK))
      m_offset_pts = 0.0;
  }

  // Packet DTS/PTS have m_offset_pts removed. Apply the same projection to
  // accurate input targets after deciding whether external subtitles reset it.
  const double startpts = accurate && pts != DVD_NOPTS_VALUE ? pts - m_offset_pts : DVD_NOPTS_VALUE;
  m_videoPrerollTarget = startpts;
  m_playlistAnchor = -1;

  m_CurrentAudio.dts         = DVD_NOPTS_VALUE;
  m_CurrentAudio.ResetReplayHistory();
  m_CurrentAudio.startpts    = startpts;
  m_CurrentAudio.packets = 0;

  m_CurrentVideo.dts         = DVD_NOPTS_VALUE;
  m_CurrentVideo.ResetReplayHistory();
  m_CurrentVideo.startpts    = startpts;
  m_CurrentVideo.packets = 0;
  m_CurrentVideo.lastdts = DVD_NOPTS_VALUE;

  m_CurrentSubtitle.dts      = DVD_NOPTS_VALUE;
  m_CurrentSubtitle.startpts = startpts;
  m_CurrentSubtitle.packets = 0;

  m_CurrentTeletext.dts      = DVD_NOPTS_VALUE;
  m_CurrentTeletext.startpts = startpts;
  m_CurrentTeletext.packets = 0;

  m_CurrentRadioRDS.dts      = DVD_NOPTS_VALUE;
  m_CurrentRadioRDS.startpts = startpts;
  m_CurrentRadioRDS.packets = 0;

  m_CurrentAudioID3.dts = DVD_NOPTS_VALUE;
  m_CurrentAudioID3.startpts = startpts;
  m_CurrentAudioID3.packets = 0;

  const bool synchronize =
      m_playSpeed == DVD_PLAYSPEED_NORMAL || m_playSpeed == DVD_PLAYSPEED_PAUSE ||
      (m_playSpeed >= DVD_PLAYSPEED_NORMAL * m_processInfo->MinTempoPlatform() &&
       m_playSpeed <= DVD_PLAYSPEED_NORMAL * m_processInfo->MaxTempoPlatform());
  if (synchronize && sync)
  {
    m_CurrentAudio.syncState = IDVDStreamPlayer::SYNC_STARTING;
    m_CurrentVideo.syncState = IDVDStreamPlayer::SYNC_STARTING;
  }

  m_VideoPlayerAudio->Flush(sync, synchronize && pts != DVD_NOPTS_VALUE);
  m_VideoPlayerVideo->SetRecoveryGeneration(m_videoRecoveryGeneration);
  m_VideoPlayerVideo->Flush(sync);
  m_pendingFlush->video = m_VideoPlayerVideo->GetFlushRequest();
  m_VideoPlayerSubtitle->Flush();
  m_VideoPlayerTeletext->Flush();
  m_VideoPlayerRadioRDS->Flush();
  m_VideoPlayerAudioID3->Flush();

  if (synchronize)
  {
    // Preserve the media synchronization event's one-second timeout policy.
    // It is polled separately and never substitutes for the device receipt.
    auto msg = std::make_shared<CDVDMsgGeneralSynchronize>(1s, SYNCSOURCE_AUDIO | SYNCSOURCE_VIDEO);
    m_pendingFlush->streams = msg;
    m_VideoPlayerAudio->SendMessage(msg, 1);
    m_VideoPlayerVideo->SendMessage(msg, 1);
  }
}

void CVideoPlayer::CancelParentLifecycle()
{
  ClearSeekTarget();
  m_audioRecoveryPending = false;
  m_videoRecoveryGate.CancelPending();
  ++m_videoRecoveryGeneration;
  m_pendingFlush.reset();
  m_deferredFlush.reset();
  if (g_startupRestartDeferred == this)
    g_startupRestartDeferred = nullptr;
  m_rendererRetirement.reset();
}

bool CVideoPlayer::ContinueParentLifecycle()
{
  if (m_bAbortRequest || m_bStop)
  {
    CancelParentLifecycle();
    return false;
  }
  if (m_pendingFlush)
  {
    const auto& request = m_pendingFlush->video;
    if (request && (request != m_VideoPlayerVideo->GetFlushRequest() ||
                    request->state == CVideoFlushRequest::State::CANCELLED))
    {
      m_bAbortRequest = true;
      CancelParentLifecycle();
      return false;
    }
    if (request && request->state == CVideoFlushRequest::State::PENDING)
      return false;
    if (m_pendingFlush->streams && !m_pendingFlush->streams->Wait(0ms, 0))
      return false;

    // Starts are tagged with the flush epoch. Keep matching reports that arrived
    // while pending; purging the whole queue would lose a valid startup handshake.
    if (m_pendingFlush->streams)
      SetCaching(CACHESTATE_FLUSH);
    m_CurrentVideo.lastdts = DVD_NOPTS_VALUE;
    UpdatePlayState(0);
    m_demuxerSpeed = DVD_PLAYSPEED_NORMAL;
    if (m_pDemuxer)
      m_pDemuxer->SetSpeed(DVD_PLAYSPEED_NORMAL);

    auto complete = std::move(m_pendingFlush->complete);
    m_pendingFlush.reset();
    if (complete)
      complete();
    if (m_deferredFlush)
    {
      auto deferred = std::move(*m_deferredFlush);
      m_deferredFlush.reset();
      if (g_startupRestartDeferred == this)
      {
        g_startupRestartDeferred = nullptr;
        g_startupRestartFlush = this;
      }
      FlushBuffers(deferred.pts, deferred.accurate, deferred.sync, std::move(deferred.complete),
                   deferred.preserveSubtitleGeometry);
      return false;
    }
  }
  if (m_rendererRetirement)
  {
    const auto status = m_rendererRetirement->status.load();
    if (status == CRenderLifecycle::Status::PENDING || status == CRenderLifecycle::Status::EXECUTING)
      return false;
    m_rendererRetirement.reset();
    if (status != CRenderLifecycle::Status::COMPLETED)
    {
      m_bAbortRequest = true;
      return false;
    }
    CompleteFileReplacement();
  }
  return !ParentLifecyclePending() && !m_bAbortRequest && !m_bStop;
}

bool CVideoPlayer::HoldBoundaryForVideoStart()
{
#if defined(HAVE_LIBBLURAY)
  if (auto bluray = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream);
      bluray && bluray->HasNaturalChainBoundary() && m_CurrentVideo.id >= 0 &&
      m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC &&
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoBdBoundaryDrain)
  {
    if (!m_boundaryStartWait)
    {
      m_boundaryStartWait = true;
      m_boundaryStartTimer.Set(5000ms);
      CLog::Log(LOGDEBUG, "CVideoPlayer - holding a natural disc boundary until the ending "
                          "video starts");
    }
    if (!m_boundaryStartTimer.IsTimePast())
      return true;
    CLog::Log(LOGWARNING, "CVideoPlayer - ending video did not start within 5s, continuing "
                          "the disc boundary");
  }
  m_boundaryStartWait = false;
#endif
  return false;
}

void CVideoPlayer::DrainStreamsAtBoundary()
{
  if (m_bAbortRequest || m_playSpeed != DVD_PLAYSPEED_NORMAL)
  {
    return;
  }

  const bool videoActive =
      m_CurrentVideo.id >= 0 && m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC;
  const bool audioActive =
      m_CurrentAudio.id >= 0 && m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC;
  if (!videoActive && !audioActive)
  {
    CLog::Log(LOGDEBUG,
              "CVideoPlayer::DrainStreamsAtBoundary - skipped: no stream in sync (video id {} "
              "sync {}, audio id {} sync {})",
              m_CurrentVideo.id, m_CurrentVideo.syncState, m_CurrentAudio.id,
              m_CurrentAudio.syncState);
    return;
  }

  const double videoSecs = videoActive ? m_VideoPlayerVideo->GetQueueTimeSize() : 0.0;
  const double audioSecs = audioActive ? m_VideoPlayerAudio->GetQueueTimeSize() : 0.0;
  CLog::Log(LOGDEBUG, "CVideoPlayer::DrainStreamsAtBoundary - draining (video {}{:.1f}s, audio {}{:.1f}s)",
            videoActive ? "" : "inactive ", videoSecs, audioActive ? "" : "inactive ", audioSecs);
  if (videoActive)
    // The next clip continues in the same decoder
    m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::VIDEO_DRAIN, false), 0);

  const auto ceiling = std::chrono::milliseconds(
      std::clamp(static_cast<int>(std::max(videoSecs, audioSecs) * 1000.0) + 3000, 8000, 30000));

  XbmcThreads::EndTime<> totalTimer(ceiling);
  XbmcThreads::EndTime<> stallTimer(1500ms);
  const double startVideoPts = videoActive ? m_VideoPlayerVideo->GetCurrentPts() : DVD_NOPTS_VALUE;
  const double startAudioPts = audioActive ? m_VideoPlayerAudio->GetCurrentPts() : DVD_NOPTS_VALUE;
  double lastVideoPts = startVideoPts;
  double lastAudioPts = startAudioPts;

  XbmcThreads::EndTime<> quietTimer(100ms);
  const char* exitReason = "abort";
  bool videoHasData = false, videoEos = false, videoStill = false, audioHasData = false;
  int renderQueued = 0;
  double audioSinkDelay = 0.0;
  bool audioPlayOutArmed = false;
  XbmcThreads::EndTime<> audioPlayOut;
  bool heldForDisplay = false;
  while (true)
  {
    if (m_bAbortRequest)
    {
      break;
    }
    // A stream player posts an A/V parameter note while it plays out, e.g.
    // across a refresh-rate switch; that note waits. Anything else needs the
    // player thread, so the drain ends. That includes PLAYER_STARTED: its
    // sender waits in SYNC_WAITSYNC for the resync only this thread sends.
    if (m_messenger.HasMessagesExcept({CDVDMsg::PLAYER_AVCHANGE}))
    {
      exitReason = "message pending";
      break;
    }
    if (totalTimer.IsTimePast())
    {
      exitReason = "ceiling";
      break;
    }

    int late = 0, queued = 0, discard = 0;
    double renderPts = DVD_NOPTS_VALUE;
    if (videoActive)
      m_renderManager.GetStats(late, renderPts, queued, discard);
    // Video is played out when the decoder reported EOF and nothing is left
    // to render, or when the stream player ran out of packets long enough to
    // switch to still-frame output. That output repeats the last picture, so
    // one picture stays queued (more are real frames) and no progress is
    // reported. The Amlogic decoder
    // returns EOF only once its buffer level reads empty or its drain timeout
    // (5 s) passes.
    videoHasData = videoActive && m_VideoPlayerVideo->HasData();
    videoEos = videoActive && m_VideoPlayerVideo->IsEOS();
    videoStill = videoActive && m_VideoPlayerVideo->IsStalled();
    renderQueued = queued;
    const bool videoBusy =
        videoActive && (videoHasData || (videoStill ? queued > 1 : !videoEos || queued > 0));

    // Audio is played out when the sink delay drops, or, once the stream
    // player ran out of packets, when the delay the sink held at that point
    // has passed. A passthrough sink keeps a constant delay (432 ms on an
    // AVR chain) and never drops below 50 ms.
    audioHasData = audioActive && m_VideoPlayerAudio->HasData();
    audioSinkDelay = audioActive ? m_VideoPlayerAudio->GetSinkDelay() : 0.0;
    // A display reset pauses the sink with real audio still in it: measure
    // again once the display is back.
    const bool audioOut =
        audioActive && !audioHasData && m_VideoPlayerAudio->IsStalled() && !m_displayLost;
    if (!audioOut)
      audioPlayOutArmed = false;
    else if (!audioPlayOutArmed)
    {
      audioPlayOutArmed = true;
      audioPlayOut.Set(std::chrono::milliseconds(static_cast<int>(
          std::clamp(audioSinkDelay / 1000.0, 0.0, 1500.0))));
    }
    const bool audioBusy =
        audioActive && (audioHasData || (audioSinkDelay > DVD_MSEC_TO_TIME(50) &&
                                          !(audioPlayOutArmed && audioPlayOut.IsTimePast())));
    if (videoBusy || audioBusy)
      quietTimer.Set(100ms);
    else if (quietTimer.IsTimePast())
    {
      exitReason = "drained";
      break;
    }

    bool progressed = false;
    if (videoActive)
    {
      const double pts = m_VideoPlayerVideo->GetCurrentPts();
      if (pts != DVD_NOPTS_VALUE && pts != lastVideoPts)
      {
        lastVideoPts = pts;
        progressed = true;
      }
    }
    if (audioActive)
    {
      const double pts = m_VideoPlayerAudio->GetCurrentPts();
      if (pts != DVD_NOPTS_VALUE && pts != lastAudioPts)
      {
        lastAudioPts = pts;
        progressed = true;
      }
    }
    // A display reset (refresh-rate switch) pauses the clock on purpose;
    // no progress while it lasts is not a stall. Giving up there flushed
    // the rest of the clip (the tail of an intro's audio).
    if (m_displayLost)
      heldForDisplay = true;
    if (progressed || m_displayLost)
      stallTimer.Set(1500ms);
    else if (stallTimer.IsTimePast())
    {
      exitReason = "stalled";
      break;
    }

    CThread::Sleep(25ms);
  }

  if (CServiceBroker::GetLogging().IsLogLevelLogged(LOGDEBUG))
  {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - totalTimer.GetStartTime());
    // A stalled stream can stop reporting PTS as its queue empties.
    const auto ptsMs = [](double pts, double fallback = DVD_NOPTS_VALUE)
    {
      if (pts == DVD_NOPTS_VALUE)
        pts = fallback;
      return pts == DVD_NOPTS_VALUE ? "n/a" : std::to_string(DVD_TIME_TO_MSEC(pts));
    };
    CLog::Log(
        LOGDEBUG,
        "CVideoPlayer::DrainStreamsAtBoundary - ended: {} after {}ms "
        "(queued video {:.3f}s audio {:.3f}s, PTS ms start to last valid video {}->{} "
        "audio {}->{}, ceiling {}ms{}; last check: video data {} eos {} still {} "
        "render queued {}, audio data {} sink {:.0f}ms)",
        exitReason, elapsed.count(), videoActive ? m_VideoPlayerVideo->GetQueueTimeSize() : 0.0,
        audioActive ? m_VideoPlayerAudio->GetQueueTimeSize() : 0.0, ptsMs(startVideoPts),
        ptsMs(videoActive ? m_VideoPlayerVideo->GetCurrentPts() : DVD_NOPTS_VALUE, lastVideoPts),
        ptsMs(startAudioPts),
        ptsMs(audioActive ? m_VideoPlayerAudio->GetCurrentPts() : DVD_NOPTS_VALUE, lastAudioPts),
        ceiling.count(), heldForDisplay ? ", held through a display reset" : "", videoHasData,
        videoEos, videoStill, renderQueued, audioHasData, audioSinkDelay / 1000.0);
  }
}

// Player thread only. Repeated rate requests must not toggle playback.
void CVideoPlayer::SetBdjPopupPause(bool pause)
{
  if (m_bdjPopupPaused.exchange(pause) == pause)
    return;

  SetPlaySpeed(pause ? DVD_PLAYSPEED_PAUSE : DVD_PLAYSPEED_NORMAL);
  if (pause)
    m_callback.OnPlayBackPaused();
  else
    m_callback.OnPlayBackResumed();
}

int CVideoPlayer::OnDiscNavResult(void* pData, int iMessage)
{
  if (!m_pInputStream)
    return 0;

#if defined(HAVE_LIBBLURAY)
  if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY))
  {
    // libbluray reports Java rate changes as STILL. A pause from the
    // feature popup owns playback speed, not the authored still timer.
    if (iMessage == BD_EVENT_STILL)
    {
      const bool pause = *static_cast<int*>(pData) != 0;
      if (m_bdjPopupPaused ||
          (pause && m_dvd.state == DVDSTATE_NORMAL && m_playSpeed == DVD_PLAYSPEED_NORMAL &&
           std::static_pointer_cast<CDVDInputStreamBluray>(m_pInputStream)->IsBdjFeaturePopup()))
      {
        SetBdjPopupPause(pause);
        return 0;
      }
    }
    if (m_bdjPopupPaused && (iMessage == BD_EVENT_PLAYLIST_STOP ||
                             iMessage == BD_EVENT_STILL_TIME || iMessage == BD_EVENT_MENU_ERROR ||
                             (iMessage == BD_EVENT_MENU && !*static_cast<uint32_t*>(pData))))
    {
      std::static_pointer_cast<CDVDInputStreamBluray>(m_pInputStream)->ResumePopupPlayback();
      SetBdjPopupPause(false);
    }

    switch (iMessage)
    {
    case BD_EVENT_MENU_OVERLAY:
    {
      const auto& composition = *static_cast<std::shared_ptr<CDVDOverlay>*>(pData);
      // A timed menu page gets the continuity correction demux packets get
      // (UpdateCorrection subtracts it).
      if (composition && composition->iPTSStartTime != DVD_NOPTS_VALUE)
        composition->iPTSStartTime -= m_offset_pts;
      m_overlayContainer.ProcessAndAddOverlayIfValid(composition);
      break;
    }
    case BD_EVENT_MENU_OVERLAY_REPOST:
    {
      const auto& composition = *static_cast<std::shared_ptr<CDVDOverlay>*>(pData);
      if (composition)
        composition->iPTSStartTime = m_overlayContainer.GetNewestDiscMenuStart();
      m_overlayContainer.ProcessAndAddOverlayIfValid(composition);
      break;
    }
    case BD_EVENT_MENU:
      // Interactive menu visible?
      if (*static_cast<uint32_t*>(pData) == false)
      {
        m_overlayContainer.SetMenuStill(false);
        m_dvd.state = DVDSTATE_NORMAL;
        m_bdTimedStill = false;
        m_dvd.iDVDStillTime = 0ms;
        m_dvd.iDVDStillStartTime = {};
        CLog::Log(LOGDEBUG, "BD_EVENT_MENU - libbluray leave menu (DVDSTATE_NORMAL)");
      }
      break;
    case BD_EVENT_PLAYLIST_STOP:
    {
      m_overlayContainer.SetMenuStill(false);
      m_dvd.state = DVDSTATE_NORMAL;
      m_bdTimedStill = false;
      m_dvd.iDVDStillTime = 0ms;
      m_dvd.iDVDStillStartTime = {};
      bool naturalChain = false;
      if (CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoBdBoundaryDrain)
      {
        if (std::shared_ptr<CDVDInputStreamBluray> bluray =
                std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
          naturalChain = bluray->IsNaturalChainBoundaryInFlight();
      }
      if (naturalChain)
        CLog::Log(LOGDEBUG,
                  "BD_EVENT_PLAYLIST_STOP flush suppressed - natural chain boundary in flight");
      else
        m_messenger.Put(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_FLUSH));
      break;
    }
    case BD_EVENT_AUDIO_STREAM:
      m_dvd.iSelectedAudioStream = *static_cast<int*>(pData);
      break;

    case BD_EVENT_PG_TEXTST_STREAM:
      m_dvd.iSelectedSPUStream = *static_cast<int*>(pData);
      break;
    case BD_EVENT_PG_TEXTST:
    {
      bool enable = (*static_cast<int*>(pData) != 0);
      m_VideoPlayerVideo->EnableSubtitle(enable);
    }
    break;
    case BD_EVENT_STILL_TIME:
    {
      if (!m_bdTimedStill)
      {
        m_bdTimedStill = true;
        // else notify the player we have received a still frame

        m_dvd.iDVDStillTime = std::chrono::milliseconds(*static_cast<int*>(pData));
        m_dvd.iDVDStillStartTime = std::chrono::steady_clock::now();

        if (m_dvd.iDVDStillTime > 0ms)
          m_dvd.iDVDStillTime *= 1000;

        /* adjust for the output delay in the video queue */
        std::chrono::milliseconds time = 0ms;
        if (m_CurrentVideo.stream && m_dvd.iDVDStillTime > 0ms)
        {
          time = std::chrono::milliseconds(
              static_cast<int>(m_VideoPlayerVideo->GetOutputDelay() / (DVD_TIME_BASE / 1000)));
          if (time < 10000ms && time > 0ms)
            m_dvd.iDVDStillTime += time;
        }
        m_dvd.state = DVDSTATE_STILL;
        CLog::Log(LOGDEBUG, "BD_EVENT_STILL_TIME - waiting {} msec, with delay of {} msec",
                  m_dvd.iDVDStillTime.count(), time.count());
      }
    }
    break;
    case BD_EVENT_STILL:
    {
      bool on = static_cast<bool>(*static_cast<int*>(pData));
      if (on && m_dvd.state != DVDSTATE_STILL)
      {
        m_dvd.state = DVDSTATE_STILL;
        m_dvd.iDVDStillStartTime = std::chrono::steady_clock::now();
        m_dvd.iDVDStillTime = 0ms;
        CLog::Log(LOGDEBUG, "CDVDPlayer::OnDVDNavResult - libbluray DVDSTATE_STILL start");
      }
      else if (!on && m_dvd.state == DVDSTATE_STILL)
      {
        m_overlayContainer.SetMenuStill(false);
        m_dvd.state = DVDSTATE_NORMAL;
        m_bdTimedStill = false;
        m_dvd.iDVDStillStartTime = {};
        m_dvd.iDVDStillTime = 0ms;
        CLog::Log(LOGDEBUG, "CDVDPlayer::OnDVDNavResult - libbluray DVDSTATE_STILL end");
      }
    }
    break;
    case BD_EVENT_MENU_ERROR:
    {
      m_overlayContainer.SetMenuStill(false);
      m_dvd.state = DVDSTATE_NORMAL;
      m_bdTimedStill = false;
      CLog::Log(LOGDEBUG, "CVideoPlayer::OnDiscNavResult - libbluray menu not supported (DVDSTATE_NORMAL)");
      CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(25008), g_localizeStrings.Get(25009));
    }
    break;
    case BD_EVENT_ENC_ERROR:
    {
      m_overlayContainer.SetMenuStill(false);
      m_dvd.state = DVDSTATE_NORMAL;
      m_bdTimedStill = false;
      CLog::Log(LOGDEBUG, "CVideoPlayer::OnDiscNavResult - libbluray the disc/file is encrypted and can't be played (DVDSTATE_NORMAL)");
      CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(16026), g_localizeStrings.Get(29805));
    }
    break;
    default:
      break;
    }

    return 0;
  }
#endif

  if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
  {
    std::shared_ptr<CDVDInputStreamNavigator> pStream = std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);

    switch (iMessage)
    {
    case DVDNAV_STILL_FRAME:
      {
        //CLog::Log(LOGDEBUG, "DVDNAV_STILL_FRAME");

        dvdnav_still_event_t *still_event = static_cast<dvdnav_still_event_t*>(pData);
        // should wait the specified time here while we let the player running
        // after that call dvdnav_still_skip(m_dvdnav);

        if (m_dvd.state != DVDSTATE_STILL)
        {
          // else notify the player we have received a still frame

          if(still_event->length < 0xff)
            m_dvd.iDVDStillTime = std::chrono::seconds(still_event->length);
          else
            m_dvd.iDVDStillTime = 0ms;

          m_dvd.iDVDStillStartTime = std::chrono::steady_clock::now();

          /* adjust for the output delay in the video queue */
          std::chrono::milliseconds time = 0ms;
          if (m_CurrentVideo.stream && m_dvd.iDVDStillTime > 0ms)
          {
            time = std::chrono::milliseconds(
                static_cast<int>(m_VideoPlayerVideo->GetOutputDelay() / (DVD_TIME_BASE / 1000)));
            if (time < 10000ms && time > 0ms)
              m_dvd.iDVDStillTime += time;
          }
          m_dvd.state = DVDSTATE_STILL;
          CLog::Log(LOGDEBUG, "DVDNAV_STILL_FRAME - waiting {} sec, with delay of {} msec",
                    still_event->length, time.count());
        }
        return NAVRESULT_HOLD;
      }
      break;
    case DVDNAV_SPU_CLUT_CHANGE:
      {
        m_VideoPlayerSubtitle->SendMessage(
            std::make_shared<CDVDMsgSubtitleClutChange>((uint8_t*)pData));
      }
      break;
    case DVDNAV_SPU_STREAM_CHANGE:
      {
        dvdnav_spu_stream_change_event_t* event = static_cast<dvdnav_spu_stream_change_event_t*>(pData);

        int iStream = event->physical_wide;
        bool visible = !(iStream & 0x80);

        SetSubtitleVisibleInternal(visible);

        if (iStream >= 0)
          m_dvd.iSelectedSPUStream = (iStream & ~0x80);
        else
          m_dvd.iSelectedSPUStream = -1;

        m_CurrentSubtitle.stream = NULL;
      }
      break;
    case DVDNAV_AUDIO_STREAM_CHANGE:
      {
        dvdnav_audio_stream_change_event_t* event = static_cast<dvdnav_audio_stream_change_event_t*>(pData);
        // Tell system what audiostream should be opened by default
        m_dvd.iSelectedAudioStream = event->physical;
        m_CurrentAudio.stream = NULL;
      }
      break;
    case DVDNAV_HIGHLIGHT:
      {
        //dvdnav_highlight_event_t* pInfo = (dvdnav_highlight_event_t*)pData;
        int iButton = pStream->GetCurrentButton();
        CLog::Log(LOGDEBUG, "DVDNAV_HIGHLIGHT: Highlight button {}", iButton);
        m_VideoPlayerSubtitle->UpdateOverlayInfo(std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream), LIBDVDNAV_BUTTON_NORMAL);
      }
      break;
    case DVDNAV_VTS_CHANGE:
      {
        //dvdnav_vts_change_event_t* vts_change_event = (dvdnav_vts_change_event_t*)pData;
        CLog::Log(LOGDEBUG, "DVDNAV_VTS_CHANGE");

        //Make sure we clear all the old overlays here, or else old forced items are left.
        m_overlayContainer.Clear();

        //Force an aspect ratio that is set in the dvdheaders if available
        m_CurrentVideo.hint.aspect = static_cast<double>(pStream->GetVideoAspectRatio());
        if( m_VideoPlayerVideo->IsInited() )
          m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgDouble>(
              CDVDMsg::VIDEO_SET_ASPECT, m_CurrentVideo.hint.aspect));

        m_SelectionStreams.Clear(STREAM_NONE, STREAM_SOURCE_NAV);
        m_SelectionStreams.Update(m_pInputStream, m_pDemuxer.get());
        UpdateContent();

        return NAVRESULT_HOLD;
      }
      break;
    case DVDNAV_CELL_CHANGE:
      {
        //dvdnav_cell_change_event_t* cell_change_event = (dvdnav_cell_change_event_t*)pData;
        CLog::Log(LOGDEBUG, "DVDNAV_CELL_CHANGE");

        if (m_dvd.state != DVDSTATE_STILL)
          m_dvd.state = DVDSTATE_NORMAL;
      }
      break;
    case DVDNAV_NAV_PACKET:
      {
          //pci_t* pci = (pci_t*)pData;

          // this should be possible to use to make sure we get
          // seamless transitions over these boundaries
          // if we remember the old vobunits boundaries
          // when a packet comes out of demuxer that has
          // pts values outside that boundary, it belongs
          // to the new vobunit, which has new timestamps
          UpdatePlayState(0);
      }
      break;
    case DVDNAV_HOP_CHANNEL:
      {
        // This event is issued whenever a non-seamless operation has been executed.
        // Applications with fifos should drop the fifos content to speed up responsiveness.
        CLog::Log(LOGDEBUG, "DVDNAV_HOP_CHANNEL");
        if(m_dvd.state == DVDSTATE_SEEK)
          m_dvd.state = DVDSTATE_NORMAL;
        else
        {
          bool sync = !IsInMenuInternal();
          FlushBuffers(DVD_NOPTS_VALUE, false, sync, [this] {
            m_dvd.syncClock = true;
            m_dvd.state = DVDSTATE_NORMAL;
            if (m_pDemuxer)
              m_pDemuxer->Flush();
          });
        }

        return NAVRESULT_ERROR;
      }
      break;
    case DVDNAV_STOP:
      {
        CLog::Log(LOGDEBUG, "DVDNAV_STOP");
        m_dvd.state = DVDSTATE_NORMAL;
      }
      break;
    case DVDNAV_ERROR:
      {
        CLog::Log(LOGDEBUG, "DVDNAV_ERROR");
        m_dvd.state = DVDSTATE_NORMAL;
        CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(16026),
                                              g_localizeStrings.Get(16029));
      }
      break;
    default:
    {}
      break;
    }
  }
  return NAVRESULT_NOP;
}

void CVideoPlayer::GetVideoResolution(unsigned int &width, unsigned int &height)
{
  RESOLUTION_INFO res = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
  width = res.iWidth;
  height = res.iHeight;
}

void CVideoPlayer::QueueVS10Action(int action)
{
  auto intent = m_vs10Action.Capture(action);
  if (intent.stream)
    m_messenger.Put(std::make_shared<CDVDMsgType<CPlayerNativeAction<StreamHdrType>::Intent>>(
        CDVDMsg::PLAYER_VS10_ACTION, std::move(intent)));
}

void CVideoPlayer::ContinueVS10Action()
{
  // Decoder startup and flush must progress without an action's global fence.
  // This continuation only runs on this player's original parent thread.
  if (ParentLifecyclePending() || m_displayLost ||
      m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC)
  {
    m_vs10Action.Suspend();
    return;
  }
  m_vs10Action.Continue([this](const auto& intent) {
    const StreamHdrType hdrType = *intent.stream;
    unsigned int mode;
    switch (intent.action)
    {
      case ACTION_VS10_ORIGINAL:
        mode = hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION
                   ? DOLBY_VISION_OUTPUT_MODE_IPT
                   : DOLBY_VISION_OUTPUT_MODE_BYPASS;
        break;
      case ACTION_VS10_SDR:
        mode = DOLBY_VISION_OUTPUT_MODE_SDR10;
        break;
      case ACTION_VS10_HDR10:
        mode = DOLBY_VISION_OUTPUT_MODE_HDR10;
        break;
      case ACTION_VS10_DV:
        mode = DOLBY_VISION_OUTPUT_MODE_IPT;
        break;
      default:
        return;
    }
    aml_dv_set_vs10_mode(mode, hdrType, m_processInfo->IsVideoHwDecoder());
  });
}

bool CVideoPlayer::OnAction(const CAction &action)
{
#define THREAD_ACTION(action) \
  do \
  { \
    if (!IsCurrentThread()) \
    { \
      m_messenger.Put( \
          std::make_shared<CDVDMsgType<CAction>>(CDVDMsg::GENERAL_GUI_ACTION, action)); \
      return true; \
    } \
  } while (false)

  std::shared_ptr<CDVDInputStream::IMenus> pMenus = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
  if (pMenus)
  {
    if (m_dvd.state == DVDSTATE_STILL && m_dvd.iDVDStillTime != 0ms &&
        pMenus->GetTotalButtons() == 0)
    {
      switch(action.GetID())
      {
        case ACTION_NEXT_ITEM:
        case ACTION_MOVE_RIGHT:
        case ACTION_MOVE_UP:
        case ACTION_SELECT_ITEM:
          {
            THREAD_ACTION(action);
            /* this will force us out of the stillframe */
            CLog::Log(LOGDEBUG, "{} - User asked to exit stillframe", __FUNCTION__);
            m_dvd.iDVDStillStartTime = {};
            m_dvd.iDVDStillTime = 1ms;
          }
          return true;
      }
    }


    switch (action.GetID())
    {
/* this code is disabled to allow switching playlist items (dvdimage "stacks") */
#if 0
    case ACTION_PREV_ITEM:  // SKIP-:
      {
        THREAD_ACTION(action);
        CLog::Log(LOGDEBUG, " - pushed prev");
        pMenus->OnPrevious();
        m_processInfo->SeekFinished(0);
        return true;
      }
      break;
    case ACTION_NEXT_ITEM:  // SKIP+:
      {
        THREAD_ACTION(action);
        CLog::Log(LOGDEBUG, " - pushed next");
        pMenus->OnNext();
        m_processInfo->SeekFinished(0);
        return true;
      }
      break;
#endif
    case ACTION_SHOW_VIDEOMENU:   // start button
      {
        THREAD_ACTION(action);
        CLog::LogF(LOGDEBUG, "Trying to go to the menu");
        CDVDInputStream::IMenus::MenuCall menuCall = CDVDInputStream::IMenus::MenuCall::Auto;
        if (action.GetName() == "popup")
          menuCall = CDVDInputStream::IMenus::MenuCall::Popup;
        else if (action.GetName() == "top")
          menuCall = CDVDInputStream::IMenus::MenuCall::Top;
        if (pMenus->OnMenu(menuCall))
        {
          if (m_playSpeed == DVD_PLAYSPEED_PAUSE)
          {
            SetPlaySpeed(DVD_PLAYSPEED_NORMAL);
            m_callback.OnPlayBackResumed();
          }

          // send a message to everyone that we've gone to the menu
          CGUIMessage msg(GUI_MSG_VIDEO_MENU_STARTED, 0, 0);
          CServiceBroker::GetGUI()->GetWindowManager().SendThreadMessage(msg);
        }
        return true;
      }
      break;
      case ACTION_TELETEXT_RED:
      case ACTION_TELETEXT_GREEN:
      case ACTION_TELETEXT_YELLOW:
      case ACTION_TELETEXT_BLUE:
        THREAD_ACTION(action);
        if (pMenus->OnColorKey(action.GetID() - ACTION_TELETEXT_RED))
          return true;
        break;
    }

    bool menuInput = pMenus->IsInMenu();
#if defined(HAVE_LIBBLURAY)
    if (!menuInput && m_dvd.state == DVDSTATE_STILL)
    {
      if (auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(pMenus))
        menuInput = disc->HasBdjStillMenu();
    }
#endif
    if (menuInput)
    {
      switch (action.GetID())
      {
      case ACTION_NEXT_ITEM:
        THREAD_ACTION(action);
        CLog::Log(LOGDEBUG, " - pushed next in menu, stream will decide");
        if (pMenus->CanSeek() && GetChapterCount() > 0 && GetChapter() < GetChapterCount())
          m_messenger.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(GetChapter() + 1));
        else
          pMenus->OnNext();

        m_processInfo->SeekFinished(0);
        return true;
      case ACTION_PREV_ITEM:
        THREAD_ACTION(action);
        CLog::Log(LOGDEBUG, " - pushed prev in menu, stream will decide");
        if (pMenus->CanSeek() && GetChapterCount() > 0 && GetChapter() > 0)
          m_messenger.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(GetPreviousChapter()));
        else
          pMenus->OnPrevious();

        m_processInfo->SeekFinished(0);
        return true;
      case ACTION_PREVIOUS_MENU:
      case ACTION_NAV_BACK:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - menu back");
          pMenus->OnBack();
        }
        break;
      case ACTION_MOVE_LEFT:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - move left");
          pMenus->OnLeft();
        }
        break;
      case ACTION_MOVE_RIGHT:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - move right");
          pMenus->OnRight();
        }
        break;
      case ACTION_MOVE_UP:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - move up");
          pMenus->OnUp();
        }
        break;
      case ACTION_MOVE_DOWN:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - move down");
          pMenus->OnDown();
        }
        break;

      case ACTION_MOUSE_MOVE:
      case ACTION_MOUSE_LEFT_CLICK:
        {
          CRect rs, rd, rv;
          m_renderManager.GetVideoRect(rs, rd, rv);
          CPoint pt(action.GetAmount(), action.GetAmount(1));
          if (!rd.PtInRect(pt))
            return false; // out of bounds
          THREAD_ACTION(action);
          // convert to video coords...
          pt -= CPoint(rd.x1, rd.y1);
          pt.x *= rs.Width() / rd.Width();
          pt.y *= rs.Height() / rd.Height();
          pt += CPoint(rs.x1, rs.y1);
          if (action.GetID() == ACTION_MOUSE_LEFT_CLICK)
          {
            if (pMenus->OnMouseClick(pt))
              return true;
            else
            {
              CServiceBroker::GetAppMessenger()->PostMsg(
                  TMSG_GUI_ACTION, WINDOW_INVALID, -1,
                  static_cast<void*>(new CAction(ACTION_TRIGGER_OSD)));
              return false;
            }
          }
          return pMenus->OnMouseMove(pt);
        }
        break;
      case ACTION_SELECT_ITEM:
        {
          THREAD_ACTION(action);
          CLog::Log(LOGDEBUG, " - button select");
          // show button pushed overlay
          if(m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD))
            m_VideoPlayerSubtitle->UpdateOverlayInfo(std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream), LIBDVDNAV_BUTTON_CLICKED);

          pMenus->ActivateButton();
        }
        break;
      case REMOTE_0:
      case REMOTE_1:
      case REMOTE_2:
      case REMOTE_3:
      case REMOTE_4:
      case REMOTE_5:
      case REMOTE_6:
      case REMOTE_7:
      case REMOTE_8:
      case REMOTE_9:
        {
          THREAD_ACTION(action);
          // Offset from key codes back to button number
          int button = action.GetID() - REMOTE_0;
          CLog::Log(LOGDEBUG, " - button pressed {}", button);
          pMenus->SelectButton(button);
        }
       break;
      default:
        return false;
        break;
      }
      return true; // message is handled
    }
  }

  pMenus.reset();

  switch (action.GetID())
  {
    case ACTION_NEXT_ITEM:
      if (GetChapter() > 0 && GetChapter() < GetChapterCount())
      {
        QueueChapterSeek(GetChapter() + 1);
        m_processInfo->SeekFinished(0);
        return true;
      }
      else if (SeekScene(true))
        return true;
      else
        break;
    case ACTION_PREV_ITEM:
      if (GetChapter() > 0)
      {
        QueueChapterSeek(GetPreviousChapter());
        m_processInfo->SeekFinished(0);
        return true;
      }
      else if (SeekScene(false))
        return true;
      else
        break;
    case ACTION_TOGGLE_COMMSKIP:
      m_SkipCommercials = !m_SkipCommercials;
      CGUIDialogKaiToast::QueueNotification(g_localizeStrings.Get(25011),
                                            g_localizeStrings.Get(m_SkipCommercials ? 25013 : 25012));
      break;
    case ACTION_PLAYER_DEBUG:
      m_renderManager.ToggleDebug();
      break;
    case ACTION_PLAYER_DEBUG_VIDEO:
      m_renderManager.ToggleDebugVideo();
      break;

    case ACTION_PLAYER_PROCESS_INFO:
      if (CServiceBroker::GetGUI()->GetWindowManager().GetActiveWindow() != WINDOW_DIALOG_PLAYER_PROCESS_INFO)
      {
        CServiceBroker::GetGUI()->GetWindowManager().ActivateWindow(WINDOW_DIALOG_PLAYER_PROCESS_INFO);
        return true;
      }
      break;

    case ACTION_VS10_ORIGINAL:
    case ACTION_VS10_SDR:
    case ACTION_VS10_HDR10:
    case ACTION_VS10_DV:
      QueueVS10Action(action.GetID());
      return true;

    case ACTION_TOGGLE_VIDEO_FREERUN_MODE:
      aml_toogle_video_freerun_mode();
      return true;
  }

  // return false to inform the caller we didn't handle the message
  return false;
}

bool CVideoPlayer::IsInMenuInternal() const
{
  std::shared_ptr<CDVDInputStream::IMenus> pStream = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);
  if (pStream)
  {
    if (m_dvd.state == DVDSTATE_STILL)
      return true;
    else
      return pStream->IsInMenu();
  }
  return false;
}


bool CVideoPlayer::IsInMenu() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.isInMenu;
}

MenuType CVideoPlayer::GetSupportedMenuType() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.menuType;
}

std::string CVideoPlayer::GetPlayerState()
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.player_state;
}

bool CVideoPlayer::SetPlayerState(const std::string& state)
{
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSetState>(state));
  return true;
}

int CVideoPlayer::GetChapterCount() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.chapters.size();
}

int CVideoPlayer::GetChapter() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return m_State.chapter;
}

void CVideoPlayer::GetChapterName(std::string& strChapterName, int chapterIdx) const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (chapterIdx == -1 && m_State.chapter > 0 && m_State.chapter <= (int) m_State.chapters.size())
    strChapterName = m_State.chapters[m_State.chapter - 1].first;
  else if (chapterIdx > 0 && chapterIdx <= (int) m_State.chapters.size())
    strChapterName = m_State.chapters[chapterIdx - 1].first;
}

int CVideoPlayer::SeekChapter(int iChapter)
{
  if (GetChapter() > 0)
  {
    if (iChapter < 0)
      iChapter = 0;
    if (iChapter > GetChapterCount())
      return 0;

    {
      // Publish the intent and its message together with respect to playback
      // state publication, which retires completed chapter targets.
      std::unique_lock<CCriticalSection> lock(m_StateSection);
      // The demuxer clamps requests below 1 to chapter 1.
      if (m_messenger.Put(std::make_shared<CDVDMsgPlayerSeekChapter>(iChapter)) == MSGQ_OK)
      {
        m_chapterSeekTarget = std::max(iChapter, 1);
        m_pendingLargeSkip.reset();
        m_pendingSeek.reset();
        CServiceBroker::GetDataCacheCore().AdmitSeekTarget(std::nullopt);
      }
    }
    SynchronizeDemuxer();
  }

  return 0;
}

int64_t CVideoPlayer::GetChapterPos(int chapterIdx) const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (chapterIdx > 0 && chapterIdx <= (int) m_State.chapters.size())
    return m_State.chapters[chapterIdx - 1].second;

  return -1;
}

int CVideoPlayer::GetPreviousChapter()
{
  // 5-second grace period from chapter start to skip backwards to previous chapter
  // Afterwards skip to start of current chapter.
  const int chapter = GetChapter();

  if (chapter > 0 && (GetTime() < (GetChapterPos(chapter) + 5) * 1000))
    return chapter - 1;
  else
    return chapter;
}

int CVideoPlayer::OrderDownloadedSubtitle(int index, const std::vector<std::string>& sidecars)
{
  if (sidecars.empty() || m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD) ||
      m_pInputStream->IsStreamType(DVDSTREAM_TYPE_PVRMANAGER))
    return index;

  const SelectionStream downloaded = m_SelectionStreams.Get(STREAM_SUBTITLE, index);
  if (!m_SelectionStreams.OrderDownloadedSubtitles(sidecars, downloaded))
    return index;

  if (STREAM_SOURCE_MASK(downloaded.source) == STREAM_SOURCE_DEMUX_SUB)
  {
    for (auto it = m_subtitleDemuxerMap.begin(); it != m_subtitleDemuxerMap.end();)
    {
      if (it->first != downloaded.demuxerId && it->second->GetFileName() == downloaded.filename)
        it = m_subtitleDemuxerMap.erase(it);
      else
        ++it;
    }
  }

  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  UpdateContent();
  UpdateContentState();
  return m_content.m_subtitleIndex;
}

void CVideoPlayer::AddSubtitle(const std::string& strSubPath, const SubtitleDownload& download)
{
  m_messenger.Put(std::make_shared<CDVDMsgSubtitleAddFile>(strSubPath, download));
}

bool CVideoPlayer::IsCaching() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return !m_State.isInMenu && m_State.caching;
}

int CVideoPlayer::GetCacheLevel() const
{
  std::unique_lock<CCriticalSection> lock(m_StateSection);
  return (int)(m_State.cache_level * 100);
}

double CVideoPlayer::GetQueueTime()
{
  int a = m_VideoPlayerAudio->GetLevel();
  int v = m_VideoPlayerVideo->GetLevel();
  return std::max(a, v) * m_messageQueueTimeSize * 1000.0 / 100;
}

int CVideoPlayer::AddSubtitleFile(const std::string& filename,
                                  const std::string& subfilename,
                                  bool isFileSidecar)
{
  std::string ext = URIUtils::GetExtension(filename);
  std::string vobsubfile = subfilename;
  if (ext == ".idx" || ext == ".sup")
  {
    std::shared_ptr<CDVDDemux> pDemux;
    if (ext == ".idx")
    {
      if (vobsubfile.empty())
      {
        // find corresponding .sub (e.g. in case of manually selected .idx sub)
        vobsubfile = CUtil::GetVobSubSubFromIdx(filename);
        if (vobsubfile.empty())
          return -1;
      }

      auto pDemuxVobsub = std::make_shared<CDVDDemuxVobsub>();
      if (!pDemuxVobsub->Open(filename, STREAM_SOURCE_NONE, vobsubfile))
        return -1;

      m_SelectionStreams.Update(nullptr, pDemuxVobsub.get(), vobsubfile);
      pDemux = pDemuxVobsub;
    }
    else // .sup file
    {
      CFileItem item(filename, false);
      std::shared_ptr<CDVDInputStream> pInput;
      pInput = CDVDFactoryInputStream::CreateInputStream(nullptr, item);
      if (!pInput || !pInput->Open())
        return -1;

      auto pDemuxFFmpeg = std::make_shared<CDVDDemuxFFmpeg>();
      if (!pDemuxFFmpeg->Open(pInput, false))
        return -1;

      m_SelectionStreams.Update(nullptr, pDemuxFFmpeg.get(), filename);
      pDemux = pDemuxFFmpeg;
    }

    ExternalStreamInfo info =
        CUtil::GetExternalStreamDetailsFromFilename(m_item.GetDynPath(), filename);

    for (auto sub : pDemux->GetStreams())
    {
      if (sub->type != STREAM_SUBTITLE)
        continue;

      int index = m_SelectionStreams.TypeIndexOf(STREAM_SUBTITLE,
        m_SelectionStreams.Source(STREAM_SOURCE_DEMUX_SUB, filename),
        sub->demuxerId, sub->uniqueId);
      SelectionStream& stream = m_SelectionStreams.Get(STREAM_SUBTITLE, index);

      stream.isFileSidecar = stream.isFileSidecar || isFileSidecar;
      if (stream.name.empty())
        stream.name = info.name;

      if (stream.language.empty())
        stream.language = info.language;

      if (static_cast<StreamFlags>(info.flag) != StreamFlags::FLAG_NONE)
        stream.flags = static_cast<StreamFlags>(info.flag);
    }

    UpdateContent();
    // the demuxer id is unique
    m_subtitleDemuxerMap[pDemux->GetDemuxerId()] = pDemux;
    return m_SelectionStreams.TypeIndexOf(
        STREAM_SUBTITLE, m_SelectionStreams.Source(STREAM_SOURCE_DEMUX_SUB, filename),
        pDemux->GetDemuxerId(), 0);
  }

  if(ext == ".sub")
  {
    // if this looks like vobsub file (i.e. .idx found), add it as such
    std::string vobsubidx = CUtil::GetVobSubIdxFromSub(filename);
    if (!vobsubidx.empty())
      return AddSubtitleFile(vobsubidx, filename, isFileSidecar);
  }

  SelectionStream s;
  s.isFileSidecar = isFileSidecar;
  s.source   = m_SelectionStreams.Source(STREAM_SOURCE_TEXT, filename);
  s.type     = STREAM_SUBTITLE;
  s.id       = 0;
  s.filename = filename;
  ExternalStreamInfo info = CUtil::GetExternalStreamDetailsFromFilename(m_item.GetDynPath(), filename);
  s.name = info.name;
  s.language = info.language;
  if (static_cast<StreamFlags>(info.flag) != StreamFlags::FLAG_NONE)
    s.flags = static_cast<StreamFlags>(info.flag);

  m_SelectionStreams.Update(s);
  UpdateContent();
  return m_SelectionStreams.TypeIndexOf(STREAM_SUBTITLE, s.source, s.demuxerId, s.id);
}

void CVideoPlayer::NotifyAVStarted()
{
  m_avStartedPending = false;
  if (m_playerOptions.fullscreen)
    CServiceBroker::GetAppMessenger()->PostMsg(TMSG_SWITCHTOFULLSCREEN);

  IPlayerCallback* cb = &m_callback;
  CFileItem fileItem = m_item;
  m_outboundEvents->Submit([=]() { cb->OnAVStarted(fileItem); });
}

void CVideoPlayer::UpdatePlayState(double timeout)
{
  if (m_State.timestamp != 0 &&
      m_State.timestamp + DVD_MSEC_TO_TIME(timeout) > m_clock.GetAbsoluteClock())
    return;

  SPlayerState state(m_State);

  state.dts = DVD_NOPTS_VALUE;
  if (m_CurrentVideo.dts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentVideo.dts;
  else if (m_CurrentAudio.dts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentAudio.dts;
  else if (m_CurrentVideo.startpts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentVideo.startpts;
  else if (m_CurrentAudio.startpts != DVD_NOPTS_VALUE)
    state.dts = m_CurrentAudio.startpts;

  state.startTime = 0;
  state.timeMin = 0;

  std::shared_ptr<CDVDInputStream::IMenus> pMenu = std::dynamic_pointer_cast<CDVDInputStream::IMenus>(m_pInputStream);

  bool waitingForPlaylistClock = false;
  state.discClockPending = false;
  bool chaptersFromClock = false;
  if (m_pDemuxer)
  {
    chaptersFromClock = true;
    state.chapters.clear();
    if (m_pDemuxer->GetChapterCount() > 0)
    {
      for (int i = 0, ie = m_pDemuxer->GetChapterCount(); i < ie; ++i)
      {
        std::string name;
        m_pDemuxer->GetChapterName(name, i + 1);
        state.chapters.emplace_back(name, m_pDemuxer->GetChapterPos(i + 1));
      }
    }
    CServiceBroker::GetDataCacheCore().SetChapters(state.chapters);

    state.time = m_clock.GetClock(false) * 1000 / DVD_TIME_BASE;
    state.timeMax = m_pDemuxer->GetStreamLength();
  }

  double chapterTime = state.time;

  state.canpause = false;
  state.canseek = false;
  state.cantempo = false;
  state.isInMenu = false;
  state.menuType = MenuType::NONE;

  if (m_pInputStream)
  {
    CDVDInputStream::IChapter* pChapter = m_pInputStream->GetIChapter();
    if (pChapter)
    {
      chaptersFromClock = false;
      if (IsInMenuInternal() && pMenu && !pMenu->CanSeek())
        state.chapter = 0;
      else
        state.chapter = pChapter->GetChapter();

      state.chapters.clear();
      if (pChapter->GetChapterCount() > 0)
      {
        for (int i = 0, ie = pChapter->GetChapterCount(); i < ie; ++i)
        {
          std::string name;
          pChapter->GetChapterName(name, i + 1);
          state.chapters.emplace_back(name, pChapter->GetChapterPos(i + 1));
        }
      }
      CServiceBroker::GetDataCacheCore().SetChapters(state.chapters);
    }

    CDVDInputStream::ITimes* pTimes = m_pInputStream->GetITimes();
    CDVDInputStream::IDisplayTime* pDisplayTime = m_pInputStream->GetIDisplayTime();

    CDVDInputStream::ITimes::Times times;
    if (pTimes && pTimes->GetTimes(times))
    {
      state.startTime = times.startTime;
      state.time = (m_clock.GetClock(false) - times.ptsStart) * 1000 / DVD_TIME_BASE;
      state.timeMax = (times.ptsEnd - times.ptsStart) * 1000 / DVD_TIME_BASE;
      state.timeMin = (times.ptsBegin - times.ptsStart) * 1000 / DVD_TIME_BASE;
      state.time_offset = -times.ptsStart;
    }
#if defined(HAVE_LIBBLURAY)
    else if (!m_pDemuxer && pDisplayTime && pMenu &&
             pMenu->GetSupportedMenuType() == MenuType::NATIVE &&
             std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
    {
      // Flush completion can publish between closing and reopening the demuxer.
      // The copied time already includes the clip offset and any EDL cuts.
      state.discClockPending = m_dvd.state != DVDSTATE_STILL;
      state.timeMax = pDisplayTime->GetTotalTime();
    }
#endif
    else if (pDisplayTime && pDisplayTime->GetTotalTime() > 0)
    {
#if defined(HAVE_LIBBLURAY)
      // Reopening publishes before the first packet, then potentially with a
      // new DTS but the old clock. Learn the new offset while awaiting sync.
      if (m_State.discClockPending && m_dvd.state != DVDSTATE_STILL && pMenu &&
          pMenu->GetSupportedMenuType() == MenuType::NATIVE)
      {
        const auto& stream = m_CurrentVideo.id >= 0 ? m_CurrentVideo : m_CurrentAudio;
        state.discClockPending = state.dts == DVD_NOPTS_VALUE ||
                                 stream.syncState != IDVDStreamPlayer::SYNC_INSYNC;
      }
#endif
      const bool playlistClock = pDisplayTime->UsePlayerDisplayClock();
      const int previousAnchor = m_playlistAnchor;
      if (playlistClock)
      {
        // A startpts is a preroll target, not a packet. Keep the previous
        // mapping until the renderer and the new packet clock agree.
        const auto& stream = m_CurrentVideo.id >= 0 && m_CurrentVideo.dts != DVD_NOPTS_VALUE
                                 ? m_CurrentVideo
                                 : m_CurrentAudio;
        if (stream.id >= 0 && stream.dts != DVD_NOPTS_VALUE &&
            stream.syncState == IDVDStreamPlayer::SYNC_INSYNC &&
            (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC) &&
            stream.dispTime != m_playlistAnchor)
        {
          m_playlistAnchor = stream.dispTime;
          state.time_offset = DVD_MSEC_TO_TIME(stream.dispTime) - stream.dts;
        }
        waitingForPlaylistClock = m_playlistAnchor < 0;
      }
      else if (state.dts != DVD_NOPTS_VALUE)
      {
        int dispTime = 0;
        if (m_CurrentVideo.id >= 0 && m_CurrentVideo.dispTime)
          dispTime = m_CurrentVideo.dispTime;
        else if (m_CurrentAudio.dispTime)
          dispTime = m_CurrentAudio.dispTime;

        state.time_offset = DVD_MSEC_TO_TIME(dispTime) - state.dts;

        // Capture demux base PTS for accurate seeking when IPosTime is unavailable
        if (m_demuxSeekBasePts == DVD_NOPTS_VALUE)
        {
          const double base = state.dts - DVD_MSEC_TO_TIME(state.time);
          if (std::isfinite(base))
            m_demuxSeekBasePts = base;
        }
      }
      state.time += state.time_offset * 1000 / DVD_TIME_BASE;
      if (playlistClock)
      {
        // Decoder preroll can start before title zero. During forward playback
        // a new read anchor can also fall just behind the last displayed mark.
        // FlushBuffers clears the anchor for real jumps, including backward seeks.
        state.time = std::max(state.time, state.timeMin);
        if (previousAnchor >= 0 && m_playlistAnchor >= previousAnchor && m_playSpeed > 0 &&
            !m_Edl.HasCuts())
          state.time = std::max(state.time, m_State.time);
      }
      state.timeMax = pDisplayTime->GetTotalTime();
    }
    else
    {
      state.time_offset = 0;
    }

    // Chapter markers use title time, while native Blu-ray packets/clock can
    // retain a clip PTS origin. Save the normalized playback position before
    // menu/still UI time overrides it; EDL cuts below also leave marks unchanged.
    chapterTime = state.time;

    if (pMenu)
    {
      if (!pMenu->GetState(state.player_state))
        state.player_state = "";

      if (m_dvd.state == DVDSTATE_STILL)
      {
        const auto now = std::chrono::steady_clock::now();
        const auto duration =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - m_dvd.iDVDStillStartTime);
        state.time = duration.count();
        state.timeMax = m_dvd.iDVDStillTime.count();
        state.isInMenu = true;
      }
      else if (IsInMenuInternal())
      {
        // A popup over the feature shares its presentation clock. The
        // libbluray read position can be many seconds ahead of that frame.
        bool useMenuTime = true;
#if defined(HAVE_LIBBLURAY)
        if (auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream))
          useMenuTime = !disc->IsBdjFeaturePopup();
#endif
        if (useMenuTime && pDisplayTime)
        {
          state.time = pDisplayTime->GetTime();
          state.discClockPending = false;
        }
        state.isInMenu = true;
        if (!pMenu->CanSeek())
          state.time_offset = 0;
      }
      state.menuType = pMenu->GetSupportedMenuType();
    }

    state.canpause = m_pInputStream->CanPause();

    bool realtime = m_pInputStream->IsRealtime();

    // Tempo (pitch-corrected speed change) needs decoded audio: bitstreamed
    // (passthrough) audio cannot be time-stretched. The display-as-clock gate
    // upstream used here is gone on Amlogic (A/V sync is the software presenter
    // against CDVDClock, which follows the tempo speed).
    state.cantempo = !realtime && !m_VideoPlayerAudio->IsPassthrough();

    m_processInfo->SetStateRealtime(realtime);
    m_renderManager.SetRealtimeStream(realtime);
  }

  if (chaptersFromClock)
  {
    state.chapter = 0;
    if (!(IsInMenuInternal() && pMenu && !pMenu->CanSeek()))
    {
      // Use the normalized playback clock, not the demuxer's read-ahead position.
      for (size_t i = 0; i < state.chapters.size(); ++i)
      {
        const double chapterStartMs = state.chapters[i].second * 1000.0;
        if (chapterTime >= chapterStartMs)
          state.chapter = static_cast<int>(i) + 1;
        else
          break;
      }
    }
  }

  if (m_Edl.HasCuts())
  {
    if (!state.discClockPending)
      state.time = static_cast<double>(m_Edl.GetTimeWithoutCuts(state.time));
    state.timeMax = state.timeMax - static_cast<double>(m_Edl.GetTotalCutTime());
  }

  if (m_caching > CACHESTATE_DONE && m_caching < CACHESTATE_PLAY)
    state.caching = true;
  else
    state.caching = false;

  double queueTime = GetQueueTime();
  CacheInfo cache = GetCachingTimes();

  if (cache.valid)
  {
    state.cache_level = std::max(0.0, std::min(1.0, cache.level));
    state.cache_offset = cache.offset;
    state.cache_time = cache.time;
  }
  else
  {
    state.cache_level = std::min(1.0, queueTime /(m_messageQueueTimeSize * 1000.0));
    state.cache_offset = queueTime / state.timeMax;
    state.cache_time = queueTime / 1000.0;
  }

  XFILE::SCacheStatus status;
  if (m_pInputStream && m_pInputStream->GetCacheStatus(&status))
  {
    state.cache_bytes = status.forward;
    if(state.timeMax)
      state.cache_bytes += m_pInputStream->GetLength() * (int64_t)(queueTime / state.timeMax);
  }
  else
    state.cache_bytes = 0;

  state.timestamp = m_clock.GetAbsoluteClock();

  if (state.timeMax <= 0)
  {
    state.timeMax = state.time;
    state.timeMin = state.time;
  }
  if (state.timeMin == state.timeMax)
  {
    state.canseek = false;
    state.cantempo = false;
  }
  else
  {
    state.canseek = true;
    state.canpause = true;
  }

#if defined(HAVE_LIBBLURAY)
  if (state.discClockPending)
  {
    const bool sameTitle = state.timeMax == m_State.timeMax && state.chapters == m_State.chapters;
    state.time = sameTitle ? m_State.time : 0;
    state.chapter = sameTitle ? m_State.chapter : 0;
  }

  // A scene jump can give us the new clip's display offset while the clock
  // still belongs to the old clip. Keep the last published title position
  // until HandlePlaySpeed anchors the clock and calls UpdatePlayState again.
  if (state.menuType == MenuType::NATIVE && state.streamsReady && chaptersFromClock &&
      m_CurrentVideo.id >= 0 && m_CurrentVideo.syncState != IDVDStreamPlayer::SYNC_INSYNC &&
      m_dvd.state != DVDSTATE_STILL && m_State.chapter > 0 &&
      state.timeMax == m_State.timeMax && state.chapters == m_State.chapters)
  {
    const auto disc = std::dynamic_pointer_cast<CDVDInputStreamBluray>(m_pInputStream);
    if (disc && (!state.isInMenu || (disc->CanSeek() && disc->IsBdjFeaturePopup())))
    {
      state.time = m_State.time;
      state.chapter = m_State.chapter;
    }
  }
#endif

  // The saved position already includes any EDL cuts.
  if (waitingForPlaylistClock && state.timeMax == m_State.timeMax &&
      state.chapters == m_State.chapters)
  {
    state.time = m_State.time;
    state.chapter = m_State.chapter;
  }

  m_processInfo->SetPlayTimes(state.startTime, state.time, state.timeMin, state.timeMax);

  std::unique_lock<CCriticalSection> lock(m_StateSection);
  if (pMenu && m_State.isInMenu != state.isInMenu)
    CLog::Log(LOGDEBUG, "VideoPlayer: disc input route changed to {}",
              state.isInMenu ? "menu" : "playback");
  m_State = state;

  // Retain intent until the sought streams have resynchronized and the clock
  // reaches the marker. Pause/speed changes can end caching before that point.
  // Ordinary chapter stepping then uses the current chapter's five-second grace.
  int pendingChapter = m_chapterSeekTarget;
  if (IsCurrentThread() && m_caching == CACHESTATE_DONE &&
      (m_CurrentVideo.id < 0 || m_CurrentVideo.syncState == IDVDStreamPlayer::SYNC_INSYNC) &&
      (m_CurrentAudio.id < 0 || m_CurrentAudio.syncState == IDVDStreamPlayer::SYNC_INSYNC) &&
      !ParentLifecyclePending())
  {
    if (pendingChapter > 0 && state.chapter >= pendingChapter &&
        m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK_CHAPTER) == 0)
      m_chapterSeekTarget.compare_exchange_strong(pendingChapter, 0);
    if (m_pendingLargeSkip && m_messenger.GetPacketCount(CDVDMsg::PLAYER_SEEK) == 0)
      m_pendingLargeSkip.reset();
    if (m_pendingSeek && !GetVideoSeekQueueState().HasQueuedUserSeek())
      ClearSeekTarget();
  }
}

int64_t CVideoPlayer::GetUpdatedTime()
{
  UpdatePlayState(0);
  return llrint(m_State.time);
}

void CVideoPlayer::SetDynamicRangeCompression(long drc)
{
  m_processInfo->GetVideoSettingsLocked().SetVolumeAmplification(static_cast<float>(drc) / 100);
  m_VideoPlayerAudio->SetDynamicRangeCompression(drc);
}

CVideoSettings CVideoPlayer::GetVideoSettings() const
{
  return m_processInfo->GetVideoSettings();
}

void CVideoPlayer::SetVideoSettings(CVideoSettings& settings)
{
  m_processInfo->SetVideoSettings(settings);
  m_renderManager.SetVideoSettings(settings);
  m_renderManager.SetDelay(static_cast<int>(settings.m_AudioDelay * 1000.0f));
  m_renderManager.SetSubtitleVerticalPosition(settings.m_subtitleVerticalPosition,
                                              settings.m_subtitleVerticalPositionSave);
  m_VideoPlayerVideo->EnableSubtitle(settings.m_SubtitleOn);
  m_VideoPlayerVideo->SetSubtitleDelay(static_cast<int>(-settings.m_SubtitleDelay * DVD_TIME_BASE));
}

void CVideoPlayer::FrameMove()
{
  std::shared_ptr<const CDVDOverlayGroup> menu;
  if (m_bdjPopupPaused)
  {
    std::unique_lock<CCriticalSection> lock(m_overlayContainer);
    for (const auto& overlay : *m_overlayContainer.GetOverlays())
    {
      if (!overlay->IsDiscMenuOverlay())
        continue;
      if (overlay->iPTSStartTime != DVD_NOPTS_VALUE ||
          !overlay->IsOverlayType(DVDOVERLAY_TYPE_GROUP))
      {
        menu.reset();
        break;
      }
      menu = std::static_pointer_cast<const CDVDOverlayGroup>(overlay->GetPublishedRenderContent());
    }
  }
  m_renderManager.SetPausedMenu(std::move(menu));
  m_renderManager.FrameMove();
}

void CVideoPlayer::Render(bool clear, uint32_t alpha, bool gui)
{
  m_renderManager.Render(clear, 0, alpha, gui);
}

bool CVideoPlayer::FlushRenderer()
{
  return m_renderManager.Flush(true, true);
}

bool CVideoPlayer::FlushRendererForSkinReload(std::function<void()>& restore)
{
  return m_renderManager.FlushForSkinReload(restore);
}

void CVideoPlayer::SetRenderViewMode(int mode, float zoom, float par, float shift, bool stretch)
{
  m_processInfo->GetVideoSettingsLocked().SetViewMode(mode, zoom, par, shift, stretch);
  m_renderManager.SetVideoSettings(m_processInfo->GetVideoSettings());
  m_renderManager.SetViewMode(mode);
}

float CVideoPlayer::GetRenderAspectRatio() const
{
  return m_renderManager.GetAspectRatio();
}

void CVideoPlayer::TriggerUpdateResolution()
{
  std::string stereomode;
  m_renderManager.TriggerUpdateResolution(0, 0, 0, stereomode);
}

void CVideoPlayer::TriggerUpdateResolutionHdr(StreamHdrType hdrType)
{
  m_renderManager.TriggerUpdateResolutionHdr(hdrType);
}

void CVideoPlayer::UpdateAudioLatencyTweak(double audioLatency)
{
  m_renderManager.UpdateAudioLatencyTweak(audioLatency);
}

bool CVideoPlayer::IsRenderingVideo() const
{
  return m_renderManager.IsConfigured();
}

bool CVideoPlayer::IsVideoPresentationIndependent() const
{
  return m_renderManager.IsVideoPresentationIndependent();
}

bool CVideoPlayer::Supports(EINTERLACEMETHOD method) const
{
  if (!m_processInfo)
    return false;
  return m_processInfo->Supports(method);
}

EINTERLACEMETHOD CVideoPlayer::GetDeinterlacingMethodDefault() const
{
  if (!m_processInfo)
    return EINTERLACEMETHOD::VS_INTERLACEMETHOD_NONE;
  return m_processInfo->GetDeinterlacingMethodDefault();
}

bool CVideoPlayer::Supports(ESCALINGMETHOD method) const
{
  return m_renderManager.Supports(method);
}

bool CVideoPlayer::Supports(ERENDERFEATURE feature) const
{
  return m_renderManager.Supports(feature);
}

unsigned int CVideoPlayer::RenderCaptureAlloc()
{
  return m_renderManager.AllocRenderCapture();
}

void CVideoPlayer::RenderCapture(unsigned int captureId, unsigned int width, unsigned int height, int flags)
{
  m_renderManager.StartRenderCapture(captureId, width, height, flags);
}

void CVideoPlayer::RenderCaptureRelease(unsigned int captureId)
{
  m_renderManager.ReleaseRenderCapture(captureId);
}

bool CVideoPlayer::RenderCaptureGetPixels(unsigned int captureId, unsigned int millis, uint8_t *buffer, unsigned int size)
{
  return m_renderManager.RenderCaptureGetPixels(captureId, millis, buffer, size);
}

void CVideoPlayer::VideoParamsChange()
{
  m_messenger.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
}

void CVideoPlayer::GetDebugInfo(std::string &audio, std::string &video, std::string &general)
{
  audio = m_VideoPlayerAudio->GetPlayerInfo();
  video = m_VideoPlayerVideo->GetPlayerInfo();
  GetGeneralInfo(general);
}

void CVideoPlayer::UpdateClockSync(bool enabled)
{
  m_processInfo->SetRenderClockSync(enabled);
}

void CVideoPlayer::UpdateRenderInfo(CRenderInfo &info)
{
  m_processInfo->UpdateRenderInfo(info);
}

void CVideoPlayer::UpdateRenderBuffers(int queued, int discard, int free)
{
  m_processInfo->UpdateRenderBuffers(queued, discard, free);
}

void CVideoPlayer::UpdateGuiRender(bool gui)
{
  m_processInfo->SetGuiRender(gui);
}

void CVideoPlayer::UpdateVideoRender(bool video)
{
  m_processInfo->SetVideoRender(video);
}

void CVideoPlayer::SyncDisplayPause(IDVDStreamPlayer& player)
{
  // A display callback can run during OpenStream. Read and queue the initial
  // state together so a stale pause cannot overtake the callback's resume.
  std::lock_guard lock(m_displayPauseMutex);
  player.SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, m_displayLost), 1);
}

// IDispResource interface
void CVideoPlayer::OnLostDisplay()
{
  std::lock_guard lock(m_displayPauseMutex);
  CLog::Log(LOGINFO, "VideoPlayer: OnLostDisplay received");
  bool owned = false;
  {
    std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
    // The display pause below takes over a restart clock hold; reset decides again.
    if (g_startupRestartClockHeld == this)
      g_startupRestartClockHeld = nullptr;
    owned = g_startupReprimeOwner == this && g_startupWindowOwner == this &&
            std::chrono::steady_clock::now() - g_startupWindowStart < STARTUP_REPRIME_WINDOW;
  }
  if (owned)
  {
    // The clock is still held at the startup position here. Read outside the re-prime
    // mutex: the lock order is state section, then re-prime mutex.
    const int64_t heldTime = GetTime();
    std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
    owned = g_startupReprimeOwner == this;
    if (owned)
    {
      g_startupReprimePending = true;
      // Negative while the prime leads pts 0; restart from the stream start then.
      g_startupRestartTime = std::max<int64_t>(heldTime, 0);
      CLog::Log(LOGINFO, "VideoPlayer: display lost during startup, re-prime on reset");
    }
  }
  // Before the pause is queued: the audio thread can handle it after the display reset
  // has re-armed the startup hold, and must then cancel only the hold it interrupted.
  m_VideoPlayerAudio->NoteDisplayPause();
  m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, true), 1);
  // Only while a startup prime is owned: the audio thread is usually parked in
  // AddPackets on a full sink and would read the pause only at its ~2.4s deadline,
  // after a modeset this long has already reset the display. The wake stops the
  // stream promptly and changes no player state.
  if (owned)
    m_VideoPlayerAudio->WakeForMessages();
  m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, true), 1);
  m_clock.Pause(true);
  m_displayLost = true;
  // Causes https://github.com/xbmc/xbmc/issues/15447
  // FlushRenderer();
}

void CVideoPlayer::OnResetDisplay()
{
  std::lock_guard lock(m_displayPauseMutex);
  if (!m_displayLost)
    return;

  CLog::Log(LOGINFO, "VideoPlayer: OnResetDisplay received");
  // Eligibility (codec, passthrough, normal speed, seekability) was captured on the
  // player thread when the hold was armed; player state is not read here.
  bool reprime = false;
  bool restartEligible = false;
  int64_t restartTime = -1;
  uint64_t restartGeneration = 0;
  {
    std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
    if (g_startupReprimeOwner == this && g_startupReprimePending)
    {
      g_startupReprimePending = false;
      reprime = true;
      restartGeneration = g_startupRestart.Generation();
      restartTime = g_startupRestartTime;
      g_startupRestartTime = -1;
      restartEligible = g_startupReprimeCanRestart && restartTime >= 0 &&
                        g_startupRestarts < STARTUP_RESTART_MAX;
    }
  }
  if (!reprime)
  {
    m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, false), 1);
    m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, false), 1);
    m_clock.Pause(false);
    ++m_displayResetGeneration;
    m_displayLost = false;
    m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_DISPLAY_RESET), 1);
    return;
  }

  // A startup prime owned this display loss. The clock must run again before the hold
  // can freeze it; the hold is armed before the streams resume so AE restarts sync and
  // primes the reopened sink. A restart keeps it paused until the restart seek is handled.
  bool restart = false;
  bool superseded = false;
  const char* restartResult = "ineligible";
  {
    // Lock order: state section, then re-prime mutex. Admission is revalidated and the
    // seek queued under both, so a flush or user seek cannot slip in between.
    std::unique_lock<CCriticalSection> lock(m_StateSection);
    std::lock_guard<std::mutex> restartLock(g_startupReprimeMutex);
    if (g_startupRestart.HasLiveRestart(this))
    {
      // An earlier display reset's restart seek is still queued; it restarts from the same
      // held position and keeps its restart semantics, so it is not replaced.
      restart = true;
      restartResult = "kept-queued";
      g_startupRestartClockHeld = this;
    }
    else if (g_startupRestart.Generation() != restartGeneration)
    {
      // A flush, speed change or re-arm failure since this reset read the startup state;
      // checked whether or not a restart is eligible, so a cleared startup is not re-armed.
      restartResult = "superseded";
      superseded = true;
    }
    else if (restartEligible && SeekQueueStateLocked(this, m_messenger).HasQueuedUserSeek())
      // A user seek already queued would run first and then be rewound by the restart.
      restartResult = "user-seek-queued";
    else if (restartEligible)
    {
      CDVDMsgPlayerSeek::CMode mode;
      mode.time = static_cast<double>(restartTime);
      mode.backward = true;
      mode.accurate = true;
      mode.trickplay = false;
      // GetTime() excludes EDL cuts.
      mode.restore = true;
      mode.sync = true;
      auto request = std::make_shared<CDVDMsgPlayerSeek>(mode);
      restartResult = "outstanding";
      if (g_startupRestart.Queue(this, request.get(), restartGeneration))
      {
        if (m_messenger.Put(request) == MSGQ_OK)
        {
          restart = true;
          restartResult = "queued";
          g_startupRestartClockHeld = this;
          ++g_startupRestarts;
          m_pendingSeek = request;
          // std::clamp needs a valid range; a stream that hasn't reported its times yet has none.
          if (m_State.timeMax > m_State.timeMin)
            CServiceBroker::GetDataCacheCore().SetSeekTarget(
                std::clamp(restartTime, static_cast<int64_t>(m_State.timeMin),
                           static_cast<int64_t>(m_State.timeMax)));
          m_pendingLargeSkip = nullptr;
        }
        else
        {
          g_startupRestart.Abandon(request.get());
          restartResult = "rejected";
        }
      }
    }
  }
  CLog::Log(LOGINFO, "VideoPlayer: startup reset restart_time={} restart={} ({})", restartTime,
            restart, restartResult);
  if (!restart)
  {
    {
      std::lock_guard<std::mutex> lock(g_startupReprimeMutex);
      if (g_startupRestartClockHeld == this)
        g_startupRestartClockHeld = nullptr;
    }
    m_clock.Pause(false);
    if (superseded)
      // The startup state this reset read is gone; that seek or flush owns the start now.
      CLog::Log(LOGINFO, "VideoPlayer: startup hold not re-armed, superseded after display reset");
    else if (m_VideoPlayerAudio->ArmStartupSync(false))
      CLog::Log(LOGINFO, "VideoPlayer: startup hold re-armed after display reset");
    else
      CLog::Log(LOGINFO, "VideoPlayer: startup hold re-arm unavailable after display reset");
  }
  m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, false), 1);
  m_VideoPlayerVideo->SendMessage(std::make_shared<CDVDMsgBool>(CDVDMsg::GENERAL_PAUSE, false), 1);
  // Process skips HandlePlaySpeed while the display is lost. Invalidate
  // the pre-switch sample before letting the player observe the reset.
  ++m_displayResetGeneration;
  m_displayLost = false;
  m_VideoPlayerAudio->SendMessage(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_DISPLAY_RESET), 1);
}

void CVideoPlayer::UpdateFileItemStreamDetails(CFileItem& item)
{
  if (!m_UpdateStreamDetails)
    return;
  m_UpdateStreamDetails = false;

  CLog::Log(LOGDEBUG, "CVideoPlayer: updating file item stream details with available streams");

  VideoStreamInfo videoInfo;
  AudioStreamInfo audioInfo;
  SubtitleStreamInfo subtitleInfo;
  CVideoInfoTag* info = item.GetVideoInfoTag();
  const int duration = m_processInfo->GetMaxTime() / 1000;

  // Seed the details with the first video stream, which is what SetStreams() needs to reset them
  // and record the duration, then add the rest in stream order. Reporting only the stream being
  // played would drop every other one from the library entry once these details are stored.
  GetVideoStreamInfo(0, videoInfo);
  info->m_streamDetails.SetStreams(videoInfo, duration, audioInfo, subtitleInfo);

  for (int i = 1; i < GetVideoStreamCount(); i++)
  {
    // A fresh one each time: GetVideoStreamInfo() assigns the language only when the stream states
    // one, so reusing a struct would hand the previous stream's language to an untagged stream.
    VideoStreamInfo additionalVideoInfo;
    GetVideoStreamInfo(i, additionalVideoInfo);
    if (additionalVideoInfo.valid)
      info->m_streamDetails.AddStream(new CStreamDetailVideo(additionalVideoInfo, duration));
  }

  //grab all the audio and subtitle info and save it

  for (int i = 0; i < GetAudioStreamCount(); i++)
  {
    GetAudioStreamInfo(i, audioInfo);
    info->m_streamDetails.AddStream(new CStreamDetailAudio(audioInfo));
  }

  for (int i = 0; i < GetSubtitleCount(); i++)
  {
    GetSubtitleStreamInfo(i, subtitleInfo);
    info->m_streamDetails.AddStream(new CStreamDetailSubtitle(subtitleInfo));
  }
}

//------------------------------------------------------------------------------
// content related methods
//------------------------------------------------------------------------------

void CVideoPlayer::UpdateContent()
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  m_content.m_selectionStreams = m_SelectionStreams;
  m_content.m_programs = m_programs;
}

void CVideoPlayer::UpdateContentState()
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);

  m_content.m_videoIndex = m_SelectionStreams.TypeIndexOf(STREAM_VIDEO, m_CurrentVideo.source,
                                                      m_CurrentVideo.demuxerId, m_CurrentVideo.id);
  m_content.m_audioIndex = m_SelectionStreams.TypeIndexOf(STREAM_AUDIO, m_CurrentAudio.source,
                                                      m_CurrentAudio.demuxerId, m_CurrentAudio.id);
  m_content.m_subtitleIndex = m_SelectionStreams.TypeIndexOf(STREAM_SUBTITLE, m_CurrentSubtitle.source,
                                                         m_CurrentSubtitle.demuxerId, m_CurrentSubtitle.id);

  if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_DVD) && m_content.m_videoIndex == -1 &&
      m_content.m_audioIndex == -1)
  {
    std::shared_ptr<CDVDInputStreamNavigator> nav =
          std::static_pointer_cast<CDVDInputStreamNavigator>(m_pInputStream);

    m_content.m_videoIndex = m_SelectionStreams.TypeIndexOf(STREAM_VIDEO, STREAM_SOURCE_NAV, -1,
                                                            nav->GetActiveAngle());
    m_content.m_audioIndex = m_SelectionStreams.TypeIndexOf(STREAM_AUDIO, STREAM_SOURCE_NAV, -1,
                                                            nav->GetActiveAudioStream());

    // only update the subtitle index in libdvdnav if the subtitle is provided by the dvd itself,
    // i.e. for external subtitles the index is always greater than the subtitlecount in dvdnav
    if (m_content.m_subtitleIndex < nav->GetSubTitleStreamCount())
    {
      m_content.m_subtitleIndex = m_SelectionStreams.TypeIndexOf(
          STREAM_SUBTITLE, STREAM_SOURCE_NAV, -1, nav->GetActiveSubtitleStream());
    }
  }

  if (m_pInputStream->IsStreamType(DVDSTREAM_TYPE_BLURAY) && m_State.menuType == MenuType::NATIVE)
  {
    // Update settings with changes made in bluray menu
    CVideoSettings settings{m_processInfo->GetVideoSettings()};
    settings.m_AudioStream = m_content.m_audioIndex;
    settings.m_SubtitleStream = m_content.m_subtitleIndex;
    settings.m_subtitleIdentity.reset();
    m_processInfo->SetVideoSettings(settings);
  }
}

void CVideoPlayer::GetVideoStreamInfo(int streamId, VideoStreamInfo& info) const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);

  if (streamId == CURRENT_STREAM)
    streamId = m_content.m_videoIndex;

  if (streamId < 0 || streamId > GetVideoStreamCount() - 1)
  {
    info.valid = false;
    return;
  }

  const SelectionStream& s = m_content.m_selectionStreams.Get(STREAM_VIDEO, streamId);
  if (s.language.length() > 0)
    info.language = s.language;

  if (s.name.length() > 0)
    info.name = s.name;

  m_renderManager.GetVideoRect(info.SrcRect, info.DestRect, info.VideoRect);

  info.valid = true;
  info.bitrate = s.bitrate;
  info.width = s.width;
  info.height = s.height;
  info.codecName = s.codec;
  info.videoAspectRatio = s.aspect_ratio;
  info.stereoMode = s.stereo_mode;
  info.flags = s.flags;
  info.hdrType = s.hdrType;
}

int CVideoPlayer::GetVideoStreamCount() const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_selectionStreams.CountType(STREAM_VIDEO);
}

int CVideoPlayer::GetVideoStream() const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_videoIndex;
}

void CVideoPlayer::SetVideoStream(int iStream)
{
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSetVideoStream>(iStream));
  m_processInfo->GetVideoSettingsLocked().SetVideoStream(iStream);
  SynchronizeDemuxer();
  NotifyVideoUpdate();
}

void CVideoPlayer::GetAudioStreamInfo(int index, AudioStreamInfo& info) const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);

  if (index == CURRENT_STREAM)
    index = m_content.m_audioIndex;

  if (index < 0 || index > GetAudioStreamCount() - 1)
  {
    info.valid = false;
    return;
  }

  const SelectionStream& s = m_content.m_selectionStreams.Get(STREAM_AUDIO, index);
  info.language = s.language;
  info.name = s.name;

  if (s.type == STREAM_NONE)
    info.name += " (Invalid)";

  info.valid = true;
  info.bitrate = s.bitrate;
  info.channels = s.channels;
  info.channelLayout = s.channelLayout;
  info.samplerate = s.samplerate;
  info.codecName = s.codec;
  info.codecDesc = s.codecDesc;
  info.flags = s.flags;
}

int CVideoPlayer::GetAudioStreamCount() const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_selectionStreams.CountType(STREAM_AUDIO);
}

int CVideoPlayer::GetAudioStream()
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_audioIndex;
}

void CVideoPlayer::SetAudioStream(int iStream)
{
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSetAudioStream>(iStream));
  m_processInfo->GetVideoSettingsLocked().SetAudioStream(iStream);
  SynchronizeDemuxer();
  NotifyAudioUpdate();
}

void CVideoPlayer::GetSubtitleStreamInfo(int index, SubtitleStreamInfo& info) const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);

  if (index == CURRENT_STREAM)
    index = m_content.m_subtitleIndex;

  if (index < 0 || index > GetSubtitleCount() - 1)
  {
    info.valid = false;
    info.language.clear();
    info.flags = StreamFlags::FLAG_NONE;
    return;
  }

  const SelectionStream& s = m_content.m_selectionStreams.Get(STREAM_SUBTITLE, index);
  info.name = s.name;
  info.codecName = s.codec;

  if (s.type == STREAM_NONE)
    info.name += "(Invalid)";

  info.valid = true;
  info.language = s.language;
  info.flags = s.flags;
}

void CVideoPlayer::SetSubtitle(int iStream)
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  const auto& stream = m_content.m_selectionStreams.Get(STREAM_SUBTITLE, iStream);
  m_messenger.Put(std::make_shared<CDVDMsgPlayerSetSubtitleStream>(iStream, stream.source,
                                                                   stream.demuxerId, stream.id));
}

int CVideoPlayer::GetSubtitleCount() const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_selectionStreams.CountType(STREAM_SUBTITLE);
}

int CVideoPlayer::GetSubtitle()
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_content.m_subtitleIndex;
}

int CVideoPlayer::GetPrograms(std::vector<ProgramInfo>& programs)
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  programs = m_programs;
  return programs.size();
}

void CVideoPlayer::SetProgram(int progId)
{
  m_messenger.Put(std::make_shared<CDVDMsgInt>(CDVDMsg::PLAYER_SET_PROGRAM, progId));
}

int CVideoPlayer::GetProgramsCount() const
{
  std::unique_lock<CCriticalSection> lock(m_content.m_section);
  return m_programs.size();
}

void CVideoPlayer::SetUpdateStreamDetails()
{
  m_messenger.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_SET_UPDATE_STREAM_DETAILS));
}

void CVideoPlayer::NotifySubtitleUpdate(int flags)
{
  CVariant data;
  data["player"]["playerid"] = m_item.GetProperty("playlist_type_hint").asInteger32(-1);
  if ((flags & SubtitleChange::FLAG_STATUS_CHANGE) != 0)
  {
    data["property"]["subtitleenabled"] = m_processInfo->GetVideoSettings().m_SubtitleOn;
  }
  if ((flags & SubtitleChange::FLAG_STREAMINFO_CHANGE) != 0)
  {
    const int stream = m_processInfo->GetVideoSettings().m_SubtitleStream;
    SubtitleStreamInfo info;
    GetSubtitleStreamInfo(stream, info);
    if (!info.valid)
    {
      // Only proceed if we're also sending status change
      if ((flags & SubtitleChange::FLAG_STATUS_CHANGE) == 0)
        return;
    }
    else
    {
      // Only add stream info if valid
      CVariant contentEntry(CVariant::VariantTypeObject);
      contentEntry["index"] = stream;
      contentEntry["isdefault"] = (info.flags & StreamFlags::FLAG_DEFAULT) != 0;
      contentEntry["isforced"] = (info.flags & StreamFlags::FLAG_FORCED) != 0;
      contentEntry["isimpaired"] = (info.flags & StreamFlags::FLAG_VISUAL_IMPAIRED) != 0;
      contentEntry["language"] = info.language;
      contentEntry["name"] = info.name;
      data["property"]["currentsubtitle"] = contentEntry;
    }
  }
  CServiceBroker::GetAnnouncementManager()->Announce(ANNOUNCEMENT::Player, "OnPropertyChanged",
                                                     data);
}

void CVideoPlayer::NotifyAudioUpdate()
{
  AudioStreamInfo info;
  const int stream = m_processInfo->GetVideoSettings().m_AudioStream;
  GetAudioStreamInfo(stream, info);
  if (!info.valid)
    return;
  CVariant data;
  data["player"]["playerid"] = m_item.GetProperty("playlist_type_hint").asInteger32(-1);
  CVariant contentEntry(CVariant::VariantTypeObject);
  contentEntry["index"] = stream;
  contentEntry["bitrate"] = info.bitrate;
  contentEntry["channels"] = info.channels;
  contentEntry["samplerate"] = info.samplerate;
  contentEntry["codec"] = info.codecDesc;
  contentEntry["isdefault"] = (info.flags & StreamFlags::FLAG_DEFAULT) != 0;
  contentEntry["isimpaired"] = (info.flags & StreamFlags::FLAG_HEARING_IMPAIRED) != 0;
  contentEntry["isoriginal"] = (info.flags & StreamFlags::FLAG_ORIGINAL) != 0;
  contentEntry["language"] = info.language;
  contentEntry["name"] = info.name;
  data["property"]["currentaudiostream"] = contentEntry;
  CServiceBroker::GetAnnouncementManager()->Announce(ANNOUNCEMENT::Player, "OnPropertyChanged",
                                                     data);
}

void CVideoPlayer::NotifyVideoUpdate()
{
  VideoStreamInfo info;
  const int stream = m_processInfo->GetVideoSettings().m_VideoStream;
  GetVideoStreamInfo(stream, info);
  if (!info.valid)
    return;
  CVariant data;
  data["player"]["playerid"] = m_item.GetProperty("playlist_type_hint").asInteger32(-1);
  CVariant contentEntry(CVariant::VariantTypeObject);
  contentEntry["index"] = stream;
  contentEntry["codec"] = info.codecName;
  contentEntry["height"] = info.height;
  contentEntry["width"] = info.width;
  contentEntry["language"] = info.language;
  contentEntry["name"] = info.name;
  data["property"]["currentvideostream"] = contentEntry;
  CServiceBroker::GetAnnouncementManager()->Announce(ANNOUNCEMENT::Player, "OnPropertyChanged",
                                                     data);
}
