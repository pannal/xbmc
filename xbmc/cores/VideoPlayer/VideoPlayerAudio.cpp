/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "VideoPlayerAudio.h"

#include "DVDCodecs/Audio/DVDAudioCodec.h"
#include "DVDCodecs/Audio/DVDAudioCodecPassthrough.h"
#include "DVDCodecs/DVDFactoryCodec.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "settings/Settings.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/SettingsManager.h"
#include "utils/MathUtils.h"
#include "utils/StreamUtils.h"
#include "utils/log.h"

#include "utils/AMLUtils.h"
#include "cores/DataCacheCore.h"
#include "ServiceBroker.h"

#include <algorithm>
#include <mutex>
#include <set>
#include <string>

#ifdef TARGET_RASPBERRY_PI
#include "platform/linux/RBP.h"
#endif

#include <sstream>
#include <iomanip>
#include <math.h>

#include <unistd.h>

using namespace std::chrono_literals;

namespace
{
/*
 * Whether the rest of a frame has to wait for GENERAL_RESYNC instead of being
 * written now.
 *
 * Startup and a seek fill a paused sink, and in SYNC_WAITSYNC only the
 * GENERAL_RESYNC handler starts it again. Until then nothing leaves the stream,
 * so a write that does not fit cannot finish by itself: CAudioSinkAE::AddPackets
 * waits for room until its deadline - the sink delay, the frame and two seconds -
 * with the resync that would make the room queued behind it. Only a speed
 * change, a flush or a display loss cuts the wait short. On the device the
 * resync, and with it the start, came about 2.5 s late.
 *
 * Most decoders never get there. No packet is read in SYNC_WAITSYNC, and a
 * decoder that answers each packet with a frame has nothing more to give. One
 * that serves output it already holds does: Omniphony hands over its rendered
 * reserve block by block and fills the stream.
 *
 * GetCacheTotal() - GetCacheTime() never claims room that is not there: ActiveAE
 * gives the stream whole buffers that hold at least GetCacheTotal() between
 * them, and every buffer in use is full but the one being filled. A frame that
 * would just have fit into a pool rounded up past GetCacheTotal() waits too,
 * and goes out once the resync has started the sink.
 *
 * Only a sink that is really paused: a packet drop and a seamless-branch reset
 * restart the sync with the stream still playing, and room comes by itself.
 * Passthrough packets are left as they are.
 */
bool WaitsForResync(IDVDStreamPlayer::ESyncState syncState,
                    CAudioSinkAE& sink,
                    const DVDAudioFrame& frame)
{
  if (syncState != IDVDStreamPlayer::SYNC_WAITSYNC || frame.passthrough ||
      frame.nb_frames <= frame.framesOut || !sink.IsPaused())
    return false;

  const double rest = frame.duration / DVD_TIME_BASE * (frame.nb_frames - frame.framesOut) /
                      frame.nb_frames;
  return sink.GetCacheTime() + rest > sink.GetCacheTotal();
}

/*
 * What a channel count is called. The count alone does not say where the
 * channels are, so this is the convention rather than a reading of the stream -
 * the same one every skin already applies to VideoPlayer.AudioChannels, which
 * is the figure this is given. Sharing it is the point: a row saying 7.1 and a
 * row saying 7.1.4 have to be describing the same bed.
 *
 * Empty for a count with no conventional name, which leaves the layout unnamed
 * rather than invented.
 */
std::string BedLayoutName(int channels)
{
  switch (channels)
  {
    case 1:
      return "1.0";
    case 2:
      return "2.0";
    case 3:
      return "2.1";
    case 4:
      return "4.0";
    case 5:
      return "5.0";
    case 6:
      return "5.1";
    case 7:
      return "6.1";
    case 8:
      return "7.1";
    default:
      return {};
  }
}

// "5 Objects", and the " + 5 Objects" tail most of these rows end with, so the
// figure a listener looks for sits in the same place in all of them. Same
// spelling as OmniphonyDescribeSpatialBed(), which already writes this sentence
// for the decoded path.
std::string ObjectCountName(int objectCount)
{
  return std::to_string(objectCount) + (objectCount == 1 ? " Object" : " Objects");
}

std::string ObjectSuffix(int objectCount)
{
  return " + " + ObjectCountName(objectCount);
}

/*
 * A DTS:X presentation: the bed the demuxer reported, the heights over it, and
 * the objects if the stream declared any.
 *
 * With objects the bed is context and the count is the news, so the bed folds
 * into a layout number and the objects follow it - "7.1.4 + 1 Object". With
 * none the heights are the news and are spelled out instead - "7.1 + 4 Heights"
 * - because "7.1.4" reads as a speaker layout the room is expected to have.
 * Both forms are how OmniphonyDescribeSpatialBed() writes the same thing.
 *
 * Heights the stream has not stated are left out rather than assumed, so a
 * presentation with none and one that did not say both read "5.1 + 1 Object".
 */
std::string DescribeDTSXLayout(int bedChannels, int heightCount, int objectCount)
{
  const std::string bed = BedLayoutName(bedChannels);
  if (bed.empty())
    return {};

  const std::string layout = heightCount > 0 ? bed + "." + std::to_string(heightCount) : bed;
  if (objectCount > 0)
    return layout + ObjectSuffix(objectCount);

  if (heightCount > 0)
    return bed + " + " + std::to_string(heightCount) + " Heights";

  return {};
}

/*
 * An Atmos presentation, described the way it describes itself: a total of
 * elements, and how many of those move. Both codecs state the total - TrueHD as
 * 16ch_channel_count, DD+ as the object_count in its own metadata - so the
 * difference is the static part, the bed, and nothing else in either format
 * says what that bed holds. So it is named by its width: one channel is the
 * LFE, which is the only bed a dynamic-object-only program can carry and the
 * shape almost every TrueHD Atmos presentation has, and more than one is a bed
 * of that many channels. A presentation that is objects all the way down has no
 * bed to name and the count stands alone.
 *
 * A mix declaring no objects has nothing here that the ordinary channel row
 * does not already say, so it says nothing.
 */
std::string DescribeAtmosLayout(int elementCount, int objectCount)
{
  if (objectCount <= 0)
    return {};

  const int bedChannels = elementCount > objectCount ? elementCount - objectCount : 0;

  if (bedChannels == 1)
    return "LFE" + ObjectSuffix(objectCount);
  if (bedChannels > 1)
    return std::to_string(bedChannels) + " Channels" + ObjectSuffix(objectCount);

  return ObjectCountName(objectCount);
}

/*
 * The speakers of a file, listed the way AudioEngine lists those of a decoded
 * frame. CAEUtil::GetAEChannelLayout() is for routing and leaves out every
 * speaker that AudioEngine has no channel for, such as wide, top side or a
 * second LFE, so these get FFmpeg's names.
 */
std::string DescribeSpeakers(uint64_t channelMask)
{
  std::string speakers;
  for (int channel = 0; channel < 64; ++channel)
  {
    const uint64_t bit = channelMask & (uint64_t{1} << channel);
    if (!bit)
      continue;

    char name[16];
    av_channel_name(name, sizeof(name), static_cast<AVChannel>(channel));
    const CAEChannelInfo known = CAEUtil::GetAEChannelLayout(bit);
    speakers += (speakers.empty() ? "" : ", ") + (known.Count() ? std::string(known) : name);
  }
  return speakers;
}
} // unnamed namespace

//==============================================================================
// LAV PTS validation utilities (same as DVDAudioCodecPassthrough.cpp)
//==============================================================================
// Sentinel for invalid PTS (avoids confusion with garbage values like DVD_NOPTS_VALUE cast to double)
constexpr double LOCAL_NOPTS = -1.0;

// Maximum reasonable PTS value (24 hours in DVD_TIME_BASE units)
constexpr double MAX_REASONABLE_PTS = 86400.0 * DVD_TIME_BASE;

// Check if a PTS value is valid (not sentinel and not garbage)
inline bool IsValidPts(double pts) {
    return (pts >= 0.0) && (pts <= MAX_REASONABLE_PTS);
}

// Tightened SYNC_DISCON gate used when LAV Full sync is active and the vsync
// reference clock drives CDVDClock (ErrorAdjust then quantizes corrections to
// whole frame times inside its +20/-27ms window, so the outer gate only needs
// to admit errors that window can act on).
constexpr unsigned int DISCON_VSYNC_ADJUST_TIME_MS = 20;

// Anchor epoch (see the SYNC_DISCON block): after a resync, clock corrections
// are held until the AE error average has settled - two consecutive averages
// agreeing within SETTLE on a value at or above MIN, no earlier than MIN_AGE
// after the disturbance, or the WINDOW expiring.
constexpr unsigned int ANCHOR_TRIM_MIN_MS = 10;
constexpr auto ANCHOR_TRIM_WINDOW_MS = std::chrono::milliseconds(10000);
constexpr unsigned int ANCHOR_TRIM_SETTLE_MS = 5;
constexpr auto ANCHOR_TRIM_MIN_AGE_MS = std::chrono::milliseconds(3000);

// An error this big during an open epoch is not churn - let it through
// immediately rather than accumulating behind the suppression.
constexpr unsigned int ANCHOR_EPOCH_ESCAPE_MS = 45;

// Hysteresis after a clock correction: for this long, an error must exceed the
// normal gate by this much to trigger another one. Sized so a correction that
// lands near the far edge of ErrorAdjust's deadband cannot be re-triggered by
// measurement noise, while real drift still gets corrected promptly.
constexpr auto CORRECTION_COOLDOWN_MS = std::chrono::milliseconds(10000);
constexpr unsigned int CORRECTION_HYSTERESIS_MS = 15;

// One recovery reseek per damaged region: a corrupt span can make the parser
// lose sync several times in quick succession, and each reseek costs a brief
// interruption.
constexpr auto SYNC_LOST_RECOVERY_DEBOUNCE_MS = std::chrono::milliseconds(30000);

// After a reseek we requested ourselves, the pending flush and resync make the
// current AE error average meaningless. Corrections stay held until the
// resync re-arms the anchor epoch, which then carries the suppression until
// the average has settled; this timeout is only the fallback for a resync
// that never arrives (seek failed, stream ended), so it is generous rather
// than tuned - a slow network seek must not expire it early.
constexpr auto POST_RESEEK_HOLD_MS = std::chrono::milliseconds(10000);

class CDVDMsgAudioCodecChange : public CDVDMsg
{
public:
  CDVDMsgAudioCodecChange(const CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec)
    : CDVDMsg(GENERAL_STREAMCHANGE), m_codec(std::move(codec)), m_hints(hints)
  {}
  ~CDVDMsgAudioCodecChange() override = default;

  std::unique_ptr<CDVDAudioCodec> m_codec;
  CDVDStreamInfo  m_hints;
};


CVideoPlayerAudio::CVideoPlayerAudio(
    CDVDClock* pClock,
    CDVDMessageQueue& parent,
    CRenderManager& renderManager,
    CProcessInfo &processInfo,
    double messageQueueTimeSize)
: CThread("VideoPlayerAudio"), IDVDStreamPlayerAudio(processInfo)
, m_messageQueue("audio")
, m_messageParent(parent)
, m_renderManager(renderManager)
, m_audioSink(pClock)
{
  m_pClock = pClock;
  m_audioClock = 0;
  m_speed = DVD_PLAYSPEED_NORMAL;
  m_stalled = true;
  m_paused = false;
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;
  m_synctype = SYNC_DISCON;
  m_prevsynctype = -1;
  m_prevskipped = false;
  m_maxspeedadjust = 0.0;

  // allows max bitrate of 128 Mbit/s (e.g. UHD Blu-Ray) during messageQueueTimeSize seconds
  m_messageQueue.SetMaxDataSize(18 * messageQueueTimeSize / 8 * 1024 * 1024);
  m_messageQueue.SetMaxTimeSize(messageQueueTimeSize);

  m_disconAdjustTimeMs = processInfo.GetMaxPassthroughOffSyncDuration();

  // react to mid-playback changes of the passthrough codec toggles
  // (override.ini / JSON-RPC / GUI) by re-evaluating the codec choice
  std::set<std::string> settingSet = {CSettings::SETTING_AUDIOOUTPUT_AC3PASSTHROUGH,
                                      CSettings::SETTING_AUDIOOUTPUT_AC3TRANSCODE,
                                      CSettings::SETTING_AUDIOOUTPUT_EAC3PASSTHROUGH,
                                      CSettings::SETTING_AUDIOOUTPUT_DTSPASSTHROUGH,
                                      CSettings::SETTING_AUDIOOUTPUT_DTSHDPASSTHROUGH,
                                      CSettings::SETTING_AUDIOOUTPUT_TRUEHDPASSTHROUGH,
                                      CSettings::SETTING_AUDIOOUTPUT_DTSHDCOREFALLBACK};
  CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager()->RegisterCallback(
      this, settingSet);
}

CVideoPlayerAudio::~CVideoPlayerAudio()
{
  CServiceBroker::GetSettingsComponent()->GetSettings()->GetSettingsManager()->UnregisterCallback(
      this);

  StopThread();

  // close the stream, and don't wait for the audio to be finished
  // CloseStream(true);
}

void CVideoPlayerAudio::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  // only registered for the passthrough codec toggles - any of them changing
  // warrants a codec re-evaluation on the player thread
  if (setting)
    m_audioSettingsChanged = true;
}

bool CVideoPlayerAudio::OpenStream(CDVDStreamInfo hints)
{
  CLog::Log(LOGINFO, "Finding audio codec for: {}", hints.codec);
  m_audioSettingsChanged = false;
  bool allowpassthrough = true;

  CAEStreamInfo::DataType streamType =
      m_audioSink.GetPassthroughStreamType(hints.codec, hints.samplerate, hints.profile);
  std::unique_ptr<CDVDAudioCodec> codec = CDVDFactoryCodec::CreateAudioCodec(
      hints, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);
  if(!codec)
  {
    CLog::Log(LOGERROR, "Unsupported audio codec");
    return false;
  }

  if(m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgAudioCodecChange>(hints, std::move(codec)), 0);
  else
  {
    m_syncEpoch = ++m_syncRequest;
    OpenStream(hints, std::move(codec));
    m_messageQueue.Init();
    CLog::Log(LOGINFO, "Creating audio thread");
    Create();
  }
  return true;
}

void CVideoPlayerAudio::OpenStream(CDVDStreamInfo& hints, std::unique_ptr<CDVDAudioCodec> codec)
{
  m_pAudioCodec = std::move(codec);

  //============================================================================
  // LAV A/V Sync Enablement
  //============================================================================
  // LAV Full (internal clock + jitter tracking + seamless branch)
  // LAV SB (seamless branch fix ONLY)
  int algoValue = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
                                    CSettings::SETTING_COREELEC_AMLOGIC_DV_AUDIO_SEAMLESSBRANCH);
  bool enableLavFull = ((algoValue == 3) || (algoValue == 5));
  bool enableLavSeamlessBranch = ((algoValue != 0) && (algoValue != 3) && (algoValue != 5));

  // Enable LAV sync for passthrough codec if applicable
  // For passthrough: enable in the codec, NOT in this class (PCM sync would interfere)
  // For PCM/decoded: enable in this class
  if (m_pAudioCodec->NeedPassthrough())
  {
    m_lavStylePcmSyncEnabled = false;  // Passthrough has its own LAV sync in codec
    m_lavFullSyncEnabled = false;
    CDVDAudioCodecPassthrough* passthroughCodec =
        dynamic_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get());
    if (passthroughCodec)
    {
      // Full LAV sync, Seamless branch only
      passthroughCodec->SetLavStyleSyncEnabled(enableLavFull);
      if (enableLavSeamlessBranch && !enableLavFull)
        passthroughCodec->SetLavSeamlessBranchEnabled(true);
      m_lavFullSyncEnabled = enableLavFull;

      CLog::Log(LOGDEBUG, "CVideoPlayerAudio::OpenStream - LAV passthrough: {}",
                enableLavFull ? "FULL" : 
                (enableLavSeamlessBranch ? "SEAMLESS BRANCH ONLY" : "disabled"));

      // A recreated Full LAV codec normally follows the running master clock.
      // DTS must acquire its content timestamp from the next parsed frame:
      // a clock/delay estimate can leave a persistent difference below its
      // jitter tolerance in every subsequent audio label.
      if (enableLavFull && hints.codec != AV_CODEC_ID_DTS &&
          m_syncState == IDVDStreamPlayer::SYNC_INSYNC && m_pClock)
      {
        double masterClock = m_pClock->GetClock();
        double audioDelay = m_audioSink.GetDelay();
        // Both the master clock and sink delay are already in DVD_TIME_BASE units.
        double syncPts = masterClock + audioDelay;
        passthroughCodec->SyncToResyncPts(syncPts);
        CLog::Log(LOGDEBUG, "CVideoPlayerAudio::OpenStream - Synced new codec to master clock {:.3f}s (delay {:.3f}s)",
                  masterClock / DVD_TIME_BASE, audioDelay / DVD_TIME_BASE);
      }
    }
  }
  else
  {
    m_lavStylePcmSyncEnabled = enableLavFull;  // PCM uses this class for LAV sync
    m_lavFullSyncEnabled = enableLavFull;
    CLog::Log(LOGDEBUG, "CVideoPlayerAudio::OpenStream - LAV PCM sync {}",
              enableLavFull ? "ENABLED" : "disabled");
  }

  /* store our stream hints */
  m_streaminfo = hints;
  m_streaminfoOrig = hints;

  /* update codec information from what codec gave out, if any */
  int channelsFromCodec   = m_pAudioCodec->GetFormat().m_channelLayout.Count();
  int samplerateFromCodec = m_pAudioCodec->GetFormat().m_sampleRate;

  if (channelsFromCodec > 0)
    m_streaminfo.channels = channelsFromCodec;
  if (samplerateFromCodec > 0)
    m_streaminfo.samplerate = samplerateFromCodec;

  /* check if we only just got sample rate, in which case the previous call
   * to CreateAudioCodec() couldn't have started passthrough */
  if (hints.samplerate != m_streaminfo.samplerate)
    SwitchCodecIfNeeded();

  m_audioClock = 0;
  m_hasAudioTimestamp = false;
  m_seekResyncPending = false;
  m_trueHDStartPending = m_streaminfo.codec == AV_CODEC_ID_TRUEHD && m_lavFullSyncEnabled;
  m_stalled = m_messageQueue.GetPacketCount(CDVDMsg::DEMUXER_PACKET) == 0;
  m_avrStartResyncDone = false;
  m_anchorTrimFromReset = false;
  m_lastSyncLostCount = 0;
  m_awaitingReseekResync = false;

  m_prevsynctype = -1;
  m_synctype = m_processInfo.IsRealtimeStream() ? SYNC_RESAMPLE : SYNC_DISCON;

  if (m_synctype == SYNC_DISCON)
    CLog::LogF(LOGINFO, "Allowing max Out-Of-Sync Value of {} ms", m_disconAdjustTimeMs);

  m_prevskipped = false;

  m_maxspeedadjust = 5.0;

  m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));
  m_syncState = IDVDStreamPlayer::SYNC_STARTING;

  // This overload also serves a codec change mid-playback, which reaches us
  // without a CloseStream, so retire the outgoing stream's figures here too
  // rather than let them describe the incoming one until its first frame lands.
  m_dataCacheCore.SetAudioDialNorm();
  m_processInfo.SetAudioObjectCount(-1);
  m_processInfo.SetAudioElementCount(-1);
  m_processInfo.SetAudioObjectFormat("");
  m_processInfo.SetAudioObjectLayout("");

  // LAV: Reset PCM jitter tracking on stream open
  if (m_lavStylePcmSyncEnabled)
  {
    m_pcmJitterTracker.Reset();
    m_pcmOutputClock = LOCAL_NOPTS;
    m_pcmResyncTimestamp = true;
  }
}

void CVideoPlayerAudio::CloseStream(bool bWaitForBuffers)
{
  bool bWait = bWaitForBuffers && m_speed > 0 && !CServiceBroker::GetActiveAE()->IsSuspended();

  // wait until buffers are empty
  if (bWait)
    m_messageQueue.WaitUntilEmpty();

  // send abort message to the audio queue
  ++m_syncRequest; // Reject reports still queued by the retiring stream.
  m_messageQueue.Abort();
  // A sink still sending its startup prime takes no data for up to its length; with the
  // queue aborted, the thread exits as soon as AddPackets lets go. At the end of the
  // stream the last frame is still played out.
  if (!bWait)
    m_audioSink.AbortAddPackets();

  CLog::Log(LOGINFO, "Waiting for audio thread to exit");

  // shut down the adio_decode thread and wait for it
  StopThread(); // will set this->m_bStop to true

  // Whatever an end of stream was still waiting for goes with the stream.
  // CVideoPlayer keeps this player for the next file, and one that has no
  // audio would otherwise never see HasData go false at its end.
  m_eofDraining = false;
  m_eofPending = false;

  // destroy audio device
  CLog::Log(LOGINFO, "Closing audio device");
  if (bWait)
  {
    m_bStop = false;
    m_audioSink.Drain();
    m_bStop = true;
  }
  else
  {
    m_audioSink.Flush();
  }

  m_audioSink.Destroy(true);

  // uninit queue
  m_messageQueue.End();

  CLog::Log(LOGINFO, "Deleting audio codec");
  if (m_pAudioCodec)
  {
    m_pAudioCodec->Dispose();
    m_pAudioCodec.reset();
  }

  std::ostringstream s;
  SInfo info;
  info.info        = s.str();
  info.pts         = DVD_NOPTS_VALUE;
  info.fpts        = DVD_NOPTS_VALUE;
  info.passthrough = false;

  { std::unique_lock<CCriticalSection> lock(m_info_section);
    m_info = info;
  }

  // No frames will arrive to say otherwise once the codec is gone, so the last
  // figures this stream published have to be retired here.
  m_dataCacheCore.SetAudioDialNorm();
  m_processInfo.SetAudioObjectCount(-1);
  m_processInfo.SetAudioElementCount(-1);
  m_processInfo.SetAudioObjectFormat("");
  m_processInfo.SetAudioObjectLayout("");
}

void CVideoPlayerAudio::OnStartup()
{
}

void CVideoPlayerAudio::UpdatePlayerInfo()
{
  std::ostringstream s;
  s << "aq:"     << std::setw(2) << std::min(99,m_messageQueue.GetLevel()) << "% (" << std::setw(2) << std::min(99,m_messageQueue.GetLevel(true)) << "%)";
  s << ", Kb/s:" << std::fixed << std::setprecision(2) << m_audioStats.GetBitrate() / 1024.0;
  s << ", ac:"   << m_processInfo.GetAudioDecoderName().c_str();
  if (!m_info.passthrough)
    s << ", chan:" << m_processInfo.GetAudioChannels().c_str();
  s << ", " << m_streaminfo.samplerate/1000 << " kHz";

  // print a/v discontinuity adjustments counter when audio is not resampled (passthrough mode)
  if (m_synctype == SYNC_DISCON)
    s << ", a/v corrections (" << m_disconAdjustTimeMs << "ms): " << m_disconAdjustCounter;

  //print the inverse of the resample ratio, since that makes more sense
  //if the resample ratio is 0.5, then we're playing twice as fast
  else if (m_synctype == SYNC_RESAMPLE)
    s << ", rr:" << std::fixed << std::setprecision(5) << 1.0 / m_audioSink.GetResampleRatio();

  SInfo info;
  info.info        = s.str();
  info.pts         = m_audioSink.GetPlayingPts();
  info.fpts        = m_audioSink.GetPlayingFramePts();
  info.passthrough = m_pAudioCodec && m_pAudioCodec->NeedPassthrough();

  {
    std::unique_lock<CCriticalSection> lock(m_info_section);
    m_info = info;
  }

  m_dataCacheCore.SetAudioLiveBitRate(m_audioStats.GetBitrate());  
  m_dataCacheCore.SetAudioQueueLevel(std::min(99,m_messageQueue.GetLevel()));
  m_dataCacheCore.SetAudioQueueDataLevel(std::min(99,m_messageQueue.GetLevel(true)));
}

void CVideoPlayerAudio::Process()
{
  CLog::Log(LOGINFO, "running thread: CVideoPlayerAudio::Process()");

  DVDAudioFrame audioframe;
  audioframe.nb_frames = 0;
  audioframe.framesOut = 0;
  m_audioStats.Start();
  m_disconAdjustCounter = 0;

  bool onlyPrioMsgs = false;

  while (!m_bStop)
  {
    std::shared_ptr<CDVDMsg> pMsg;
    auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::duration<double, std::ratio<1>>(m_audioSink.GetCacheTime()));

    // read next packet and return -1 on error
    int priority = 1;
    //Do we want a new audio frame?
    if (m_syncState == IDVDStreamPlayer::SYNC_STARTING ||              /* when not started */
        m_processInfo.IsTempoAllowed(static_cast<float>(m_speed)/DVD_PLAYSPEED_NORMAL) ||
        m_speed <  DVD_PLAYSPEED_PAUSE  || /* when rewinding */
        (m_speed >  DVD_PLAYSPEED_NORMAL && m_audioClock < m_pClock->GetClock())) /* when behind clock in ff */
      priority = 0;

    if (m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC)
      priority = 1;

    if (m_paused)
    {
      priority = 1;
      // An empty sink has zero cache time. Wait for the reset message
      // instead of polling while the display is unavailable.
      timeout = std::max(timeout, 10ms);
    }

    // Startup can prebuffer at a paused speed. Display loss suspends the
    // sink in every sync state, including startup and resync.
    const bool sinkPaused =
        m_paused || (m_syncState == IDVDStreamPlayer::SYNC_INSYNC &&
                     !m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL));

    // A frame the paused sink has no room for waits on the queue, which hands over
    // the resync the moment it arrives - see WaitsForResync. Its codec storage
    // stays as it is meanwhile: SYNC_WAITSYNC reads no packet, and
    // ProcessDecoderOutput is not called for it.
    const bool waitForResync = WaitsForResync(m_syncState, m_audioSink, audioframe);

    // Control messages clear onlyPrioMsgs, but a partially submitted frame still
    // borrows codec storage. Submit it before another AddData can overwrite it.
    const bool pendingOutput =
        audioframe.nb_frames > audioframe.framesOut && !sinkPaused && !waitForResync;
    if (!m_paused && (onlyPrioMsgs || pendingOutput))
    {
      priority = 1;
      // AE can still be suspended from the preceding title's mode switch.
      // Wait on the control queue so flush, pause and stop remain immediate.
      timeout = pendingOutput && m_rendererPending ? 50ms : 0ms;
    }

    MsgQueueReturnCode ret = m_messageQueue.Get(pMsg, timeout, priority);

    onlyPrioMsgs = false;

    if (MSGQ_IS_ERROR(ret))
    {
      if (!m_messageQueue.ReceivedAbortRequest())
        CLog::Log(LOGERROR, "MSGQ_IS_ERROR returned true ({})", ret);

      break;
    }
    else if (ret == MSGQ_TIMEOUT)
    {
      if (!sinkPaused && !waitForResync && ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
        continue;
      }

      // Everything GENERAL_EOF asked the codec for has reached the sink - or
      // cannot, at a speed the sink does not play, where the packet path drops
      // audio too - so as far as CVideoPlayer's HasData is concerned this
      // stream has ended. Not while the display is lost: the rest is served
      // when GENERAL_PAUSE resumes the sink. Nor while a frame waits for the
      // resync, which is still to reach the sink.
      if (m_eofDraining && !m_paused && !waitForResync)
      {
        m_eofDraining = false;
        m_eofPending = false;
      }

      // if we only wanted priority messages, this isn't a stall
      if (priority)
        continue;

      if (m_processInfo.IsTempoAllowed(static_cast<float>(m_speed)/DVD_PLAYSPEED_NORMAL) &&
          !m_stalled && m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        // while AE sync is active, we still have time to fill buffers
        if (m_syncTimer.IsTimePast())
        {
          CLog::Log(LOGINFO, "CVideoPlayerAudio::Process - stream stalled");
          m_stalled = true;
        }
      }
      if (timeout == 0ms)
        CThread::Sleep(10ms);

      continue;
    }

    // handle messages
    if (pMsg->IsType(CDVDMsg::GENERAL_SYNCHRONIZE))
    {
      if (std::static_pointer_cast<CDVDMsgGeneralSynchronize>(pMsg)->Wait(100ms, SYNCSOURCE_AUDIO))
        CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_SYNCHRONIZE");
      else
        m_messageQueue.Put(pMsg, 1); // push back as prio message, to process other prio messages
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESYNC))
    { //player asked us to set internal clock
      const bool preserveStartupClock = m_audioSink.ConsumeStartupResync();
      double pts = std::static_pointer_cast<CDVDMsgDouble>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio - CDVDMsg::GENERAL_RESYNC({:.3f} level: {:d} cache:{:.3f}",
                pts / DVD_TIME_BASE, m_messageQueue.GetLevel(), m_audioSink.GetDelay() / DVD_TIME_BASE);

      double delay = m_audioSink.GetDelay();
      const bool flushSink =
          !preserveStartupClock && pts > m_audioClock - delay + 0.5 * DVD_TIME_BASE;
      const bool passthrough = m_pAudioCodec && m_pAudioCodec->NeedPassthrough();
      auto* passthroughCodec = passthrough
                                   ? dynamic_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get())
                                   : nullptr;
      // A startup sync that kept the primed clock has already placed the MAT bursts.
      const bool bufferedMAT = !preserveStartupClock &&
                               (m_seekResyncPending || m_trueHDStartPending) && !flushSink &&
                               m_hasAudioTimestamp && m_syncState == IDVDStreamPlayer::SYNC_WAITSYNC &&
                               m_streaminfo.codec == AV_CODEC_ID_TRUEHD && passthroughCodec &&
                               passthroughCodec->IsLavStyleSyncEnabled() &&
                               passthroughCodec->HasTrueHDMatClock() && m_audioSink.GetCacheTime() > 0;
      const bool trueHDSeek = bufferedMAT && m_seekResyncPending;
      AEStreamResume reason = AEStreamResume::NORMAL;
      if (trueHDSeek && m_speed == DVD_PLAYSPEED_NORMAL)
        reason = AEStreamResume::TRUEHD_SEEK;
      else if (bufferedMAT && m_trueHDStartPending && IsTrueHDStartupLead(pts, delay))
        reason = AEStreamResume::TRUEHD_START;

      m_trueHDStartPending = false;
      m_seekResyncPending = false;
      if (flushSink)
      {
        m_audioSink.Flush();
        // the rest of a partly written frame belongs to the flushed audio: resubmitted
        // through pendingOutput it would put old audio after the resync and advance the
        // clock reset below by its length
        audioframe.nb_frames = 0;
        audioframe.framesOut = 0;
      }
      if (!preserveStartupClock)
        m_audioClock = pts + delay;
      // Not while the display is lost: GENERAL_PAUSE resumes it when it returns.
      if (m_speed != DVD_PLAYSPEED_PAUSE && !m_paused)
        m_audioSink.Resume(reason);
      m_syncState = IDVDStreamPlayer::SYNC_INSYNC;
      m_syncTimer.Set(3000ms);

      // DTS keeps its content clock: RESYNC coordinates playback without
      // replacing the buffered audio. Relabelling its next frame with pts+delay
      // can leave a permanent offset below the 100ms jitter threshold. A codec
      // reset clears the clock for the next source PTS.
      // On the first resync after a seek, timestamped TrueHD MAT bursts are
      // already queued. Keep the next burst on that timeline too. The player
      // clock and sink still follow the coordinated resync above.
      // Other LAV formats retain their coordinated reset, clearing jitter first.
      if (!preserveStartupClock && passthrough)
      {
        if (passthroughCodec && m_streaminfo.codec != AV_CODEC_ID_DTS &&
            passthroughCodec->IsLavStyleSyncEnabled() && !trueHDSeek)
        {
          passthroughCodec->ResetLavSyncState();  // Clear jitter tracker FIRST
          passthroughCodec->SyncToResyncPts(pts + delay);
          CLog::Log(LOGDEBUG, "CVideoPlayerAudio::RESYNC - Reset and synced passthrough codec to {:.3f}s",
                    (pts + delay) / DVD_TIME_BASE);
        }
      }
      // LAV PCM: reset output clock to resync with new PTS baseline
      else if (!preserveStartupClock && m_lavStylePcmSyncEnabled)
      {
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
        m_pcmJitterTracker.Reset();
      }

      // a reseek we requested has landed - corrections may resume (the epoch
      // is armed only for display-reset starts, see ArmAnchorTrim)
      m_awaitingReseekResync = false;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_RESET))
    {
      m_dataCacheCore.SetAudioDialNorm();
      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
      m_audioSink.Flush();
      m_stalled = true;
      m_audioClock = 0;
      m_hasAudioTimestamp = false;
      m_seekResyncPending = false;
      m_trueHDStartPending = false;
      audioframe.nb_frames = 0;
      m_syncState = IDVDStreamPlayer::SYNC_STARTING;

      // LAV: Reset PCM jitter tracking on GENERAL_RESET
      if (m_lavStylePcmSyncEnabled)
      {
        m_pcmJitterTracker.Reset();
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
      }      
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_FLUSH))
    {
      m_dataCacheCore.SetAudioDialNorm();
      const auto flush = std::static_pointer_cast<CDVDMsgStreamFlush>(pMsg);
      m_syncEpoch = flush->epoch;
      const bool sync = flush->m_value;
      m_seekResyncPending = sync && flush->isSeek;
      m_trueHDStartPending = false;
      m_audioSink.Flush();
      m_stalled = true;
      m_audioClock = 0;
      m_hasAudioTimestamp = false;
      audioframe.nb_frames = 0;

      if (sync)
      {
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        m_audioSink.Pause();
      }

      if (m_pAudioCodec)
        m_pAudioCodec->Reset();
      // Nothing is left to drain, and an end of stream sent after the flush
      // must not be taken for this one - see Flush.
      m_eofDraining = false;

      // LAV: Reset PCM jitter tracking on GENERAL_FLUSH
      if (m_lavStylePcmSyncEnabled)
      {
        m_pcmJitterTracker.Reset();
        m_pcmOutputClock = LOCAL_NOPTS;
        m_pcmResyncTimestamp = true;
      }      
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_EOF))
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_EOF");
      if (m_pAudioCodec)
      {
        m_pAudioCodec->Drain();

        // Drain() may have made delayed output available without another demux
        // packet. The priority-only pass serves it until the codec reports that
        // nothing remains, and it is also the pass that keeps it out of a sink
        // paused for a speed it cannot play at.
        m_eofDraining = true;
        onlyPrioMsgs = true;
      }
      else
        m_eofPending = false;
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_SETSPEED))
    {
      const SpeedMsg& speedMsg = std::static_pointer_cast<CDVDMsgType<SpeedMsg>>(pMsg)->m_value;
      double speed = speedMsg.speed;
      CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio - CDVDMsg::PLAYER_SETSPEED: {:f} last: {:d}", speed, m_speed);

      if (m_processInfo.IsTempoAllowed(static_cast<float>(speed)/DVD_PLAYSPEED_NORMAL))
      {
        if (speed != m_speed)
        {
          if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
          {
            if (!m_paused)
              m_audioSink.Resume();
            m_stalled = false;


          }
        }
      }
      else if (!m_audioSink.PauseForSpeed(speedMsg.armSerial))
      {
        CLog::Log(LOGDEBUG, "CVideoPlayerAudio - speed {:f} pause superseded by startup hold",
                  speed);
      }
      m_speed = (int)speed;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_STREAMCHANGE))
    {
      // The outgoing codec owns any frame still awaiting a renderer.
      audioframe.nb_frames = 0;
      auto msg = std::static_pointer_cast<CDVDMsgAudioCodecChange>(pMsg);
      OpenStream(msg->m_hints, std::move(msg->m_codec));
      msg->m_codec = NULL;
    }
    else if (pMsg->IsType(CDVDMsg::GENERAL_PAUSE))
    {
      const bool wasPaused = m_paused;
      m_paused = std::static_pointer_cast<CDVDMsgBool>(pMsg)->m_value;
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio - CDVDMsg::GENERAL_PAUSE: {}", m_paused);

      // Sent while the display is being reconfigured, which CVideoPlayer stops
      // the clock for. ActiveAE suspends its own output through that only for
      // HDMI, so on any other device the sound played on while the clock
      // waited - for as long as the delay after a refresh-rate change - and
      // ActiveAE then silenced it until the picture caught up. Stop the stream
      // with the clock and start it again with it. Only on a change: opening a
      // stream sends the current state as well.
      if (m_paused && !wasPaused)
        m_audioSink.PauseForDisplay();
      else if (!m_paused && wasPaused && m_syncState == IDVDStreamPlayer::SYNC_INSYNC &&
               m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL))
        m_audioSink.Resume();
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_REQUEST_STATE))
    {
      SStateMsg msg;
      msg.epoch = m_syncEpoch;
      msg.player = VideoPlayer_AUDIO;
      msg.syncState = m_syncState;
      m_messageParent.Put(
          std::make_shared<CDVDMsgType<SStateMsg>>(CDVDMsg::PLAYER_REPORT_STATE, msg));
    }
    else if (pMsg->IsType(CDVDMsg::DEMUXER_PACKET))
    {
      DemuxPacket* pPacket = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacket();
      bool bPacketDrop = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pMsg)->GetPacketDrop();

      if (bPacketDrop)
      {
        if (m_syncState != IDVDStreamPlayer::SYNC_STARTING)
        {
          m_audioSink.Drain();
          m_audioSink.Flush();
          audioframe.nb_frames = 0;
        }
        m_hasAudioTimestamp = false;
        m_trueHDStartPending = false;
        m_syncState = IDVDStreamPlayer::SYNC_STARTING;
        continue;
      }

      if (!m_processInfo.IsTempoAllowed(static_cast<float>(m_speed) / DVD_PLAYSPEED_NORMAL) &&
          m_syncState == IDVDStreamPlayer::SYNC_INSYNC)
      {
        continue;
      }

      if (!m_pAudioCodec->AddData(*pPacket))
      {
        m_messageQueue.PutBack(pMsg);
        onlyPrioMsgs = true;
        continue;
      }

      m_audioStats.AddSampleBytes(pPacket->iSize);
      UpdatePlayerInfo();

      if (ProcessDecoderOutput(audioframe))
      {
        onlyPrioMsgs = true;
      }
    }
    else if (pMsg->IsType(CDVDMsg::PLAYER_DISPLAY_RESET))
    {
      m_displayReset = true;
      // A display reset re-arms the startup hold without a RESYNC; the next RESYNC must
      // not inherit the startup clock exemption.
      m_audioSink.ConsumeStartupResync();
    }
  }
}

bool CVideoPlayerAudio::ProcessDecoderOutput(DVDAudioFrame &audioframe)
{
  if (audioframe.nb_frames <= audioframe.framesOut)
  {
    m_rendererPending = false;
    m_rendererFailures = 0;
    audioframe.hasDownmix = false;

    m_pAudioCodec->GetData(audioframe);

    if (audioframe.nb_frames == 0)
    {
      return false;
    }

    // LAV: Initialize discontinuity fields for non-passthrough audio
    // (passthrough codec sets these, FFmpeg decoders don't)
    if (m_lavStylePcmSyncEnabled && !audioframe.passthrough)
    {
      audioframe.hasDiscontinuity = false;
      audioframe.discontinuityCorrection = 0.0;
    }

    audioframe.hasTimestamp = true;
    if (audioframe.pts == DVD_NOPTS_VALUE)
    {
      audioframe.pts = m_audioClock;
      audioframe.hasTimestamp = false;
    }
    else
    {
      int algoValue = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_AUDIO_SEAMLESSBRANCH);
      if ((algoValue > 0) && (algoValue < 4))
      {
        auto advancedSettings = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings();

        bool resetSync = advancedSettings->GetResetSync();
        if (resetSync)
        {
          m_audioSink.AbortAddPackets();
          m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_RESYNC));
          m_trueHDStartPending = false;
          m_syncState = IDVDStreamPlayer::SYNC_STARTING;
          advancedSettings->SetResetSync(false);
        }

        bool resetSeek = advancedSettings->GetResetSeek();
        int algoForReset = advancedSettings->GetAlgoForReset();
        if (resetSeek && (algoForReset != 0))
        {
          bool hasAtmos = ((m_streaminfo.profile == AV_PROFILE_EAC3_DDP_ATMOS) ||
                           (m_streaminfo.profile == AV_PROFILE_TRUEHD_ATMOS));

          if ((!hasAtmos) && (algoForReset > 1))
          {
            algoValue = 0;
            algoForReset = 0;
            advancedSettings->SetAlgoForReset(0);
          }

          double iTimeValue = 0.0;
          double offsetValue = 0.0;
          bool performOffset = false;
          switch (algoValue)
          {
            case 1:
              iTimeValue = 2250.0;
              offsetValue = 1500.0;
              performOffset = false;
              break;
            case 2:
              iTimeValue = 5000.0;
              offsetValue = 2000.0;
              performOffset = true;
              break;
            case 3:
              iTimeValue = 2250.0;
              offsetValue = 1500.0;
              performOffset = false;
              break;
            default:
              break;
          }
          bool timeToReset = false;
          double offset = 0;
          double lastResetTime = advancedSettings->GetLastResetTime();
          double currentTime = m_pClock->GetAbsoluteClock() / 1000.0;
          if (lastResetTime == 0.0)
          {
            lastResetTime = currentTime;
            advancedSettings->SetLastResetTime(lastResetTime);
          }
          double iTime = m_pClock->GetClock() / 1000.0;
          switch (algoForReset)
          {
            case 1:
              timeToReset = ((currentTime - lastResetTime) > 2250.0);
              offset = 1500.0;
              performOffset = true;
              break;
            case 2:
              timeToReset = (iTime > iTimeValue);
              offset = offsetValue;
              break;
            case 3:
              timeToReset = (iTime > 45000.0);
              offset = 10000.0;
              performOffset = true;
              break;
            default:
              break;
          }
          if (timeToReset)
          {
            CDVDMsgPlayerSeek::CMode mode;
            mode.time = iTime - offset;
            mode.backward = true;
            mode.accurate = true;
            mode.trickplay = true;
            mode.sync = true;
            mode.restore = false;
            m_messageParent.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));

            if (algoForReset == 3) usleep(250000);

            if (performOffset)
            {
              mode.time = (int)offset;
              mode.relative = true;
              mode.backward = false;
              mode.accurate = false;
              mode.trickplay = true;
              mode.sync = true;
              m_messageParent.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
            }

            advancedSettings->SetResetSeek(false);
            advancedSettings->SetLastResetTime(0.0);
            advancedSettings->SetAlgoForReset(0);
          }
        }
      }

      m_audioClock = audioframe.pts;
      m_hasAudioTimestamp = true;
    }

    //==========================================================================
    // LAV PCM jitter tracking (for non-passthrough audio only)
    // This runs AFTER baseline PTS handling, potentially adjusting audioframe.pts
    //==========================================================================
    if (m_lavStylePcmSyncEnabled && !audioframe.passthrough && audioframe.hasTimestamp)
    {
      double inputPts = audioframe.pts;
      bool inputPtsValid = IsValidPts(inputPts);

      // Handle resync on first valid PTS after discontinuity
      if (m_pcmResyncTimestamp && inputPtsValid)
      {
        m_pcmOutputClock = inputPts;
        m_pcmResyncTimestamp = false;
        m_pcmJitterTracker.Reset();
      }
      else if (IsValidPts(m_pcmOutputClock) && inputPtsValid)
      {
        // Calculate jitter: our running output clock vs demuxer input PTS
        double jitter = m_pcmOutputClock - inputPts;

        // Track jitter in floating average
        m_pcmJitterTracker.Sample(jitter);

        // Get minimum absolute jitter (more stable than average)
        double absMinJitter = m_pcmJitterTracker.AbsMinimum();

        // Convert threshold from microseconds to DVD_TIME_BASE
        double thresholdDvdTime = PCM_JITTER_THRESHOLD * DVD_TIME_BASE / 1000000.0;

        // Check for large jumps (> 1 second) - trigger resync instead of correction
        if (std::abs(jitter) > DVD_TIME_BASE)
        {
          m_pcmOutputClock = inputPts;
          m_pcmJitterTracker.Reset();
          CLog::Log(LOGDEBUG, "CVideoPlayerAudio::ProcessDecoderOutput: LAV PCM resync due to large jump ({:.2f}s)",
                    jitter / DVD_TIME_BASE);
        }
        // Correct when jitter exceeds threshold
        else if (std::abs(absMinJitter) > thresholdDvdTime)
        {
          // Adjust output clock by the jitter amount
          m_pcmOutputClock -= absMinJitter;

          // Offset all tracked values so we continue from new baseline
          m_pcmJitterTracker.OffsetValues(-absMinJitter);

          // Signal discontinuity for potential clock adjustment
          audioframe.hasDiscontinuity = true;
          audioframe.discontinuityCorrection = absMinJitter;

          CLog::Log(LOGDEBUG, "CVideoPlayerAudio::ProcessDecoderOutput: LAV PCM jitter correction, "
                    "adjusting by {:.2f}ms (absMinJitter={:.2f}ms, threshold={:.0f}ms)",
                    absMinJitter / DVD_TIME_BASE * 1000.0,
                    absMinJitter / DVD_TIME_BASE * 1000.0,
                    PCM_JITTER_THRESHOLD / 1000.0);
        }

        // Use output clock as the frame PTS for downstream
        audioframe.pts = m_pcmOutputClock;
      }
    }
    
    m_rendererPending = true;
  }

  // Retry only renderer setup. The frame and its adjusted timestamps still
  // belong to the codec. AE refreshes sink capabilities before it resumes.
  if (m_rendererPending)
  {
    const bool rateChanged = audioframe.format.m_sampleRate &&
                             m_streaminfo.samplerate != static_cast<int>(audioframe.format.m_sampleRate);
    if ((m_displayReset || rateChanged || m_audioSettingsChanged.load()) &&
        CServiceBroker::GetActiveAE()->IsSuspended())
      return true;

    if (rateChanged)
    {
      // The sample rate has changed or we just got it for the first time
      // for this stream. See if we should enable/disable passthrough due
      // to it.
      m_streaminfo.samplerate = audioframe.format.m_sampleRate;
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // Display reset event has occurred
    // See if we should enable passthrough
    if (m_displayReset)
    {
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // Passthrough codec toggles changed mid-playback (override.ini / JSON-RPC /
    // GUI) - re-evaluate the decode-vs-passthrough choice with the new settings
    if (m_audioSettingsChanged.exchange(false))
    {
      if (SwitchCodecIfNeeded())
      {
        audioframe.nb_frames = 0;
        return false;
      }
    }

    // demuxer reads metatags that influence channel layout, but only where the
    // tag still describes what came out of the decoder.
    //
    // The tag names the positions of the channels the file was encoded with,
    // which is worth having when the decoder could not name them. It says
    // nothing about how many channels the decoder produced, and a codec that
    // renders to a different count - the binaural one turns any layout into a
    // stereo pair - was being relabelled with the file's layout while its
    // samples stayed as they were. ActiveAE sizes a frame from the layout, so a
    // mono tag on a stereo render made it read half of every block and take the
    // two ears for successive mono samples, which is audible as distortion for
    // the whole film; a 5.1 tag made it ask for 192 bytes of a 64-byte block.
    if (m_streaminfo.codec == AV_CODEC_ID_FLAC && m_streaminfo.channellayout)
    {
      const CAEChannelInfo tagged = CAEUtil::GetAEChannelLayout(m_streaminfo.channellayout);
      if (tagged.Count() == audioframe.format.m_channelLayout.Count())
        audioframe.format.m_channelLayout = tagged;
    }

    // If we have a stream bits per sample set on the stream info bit depth.
    if (m_streaminfo.bitspersample)   
      audioframe.format.m_streamInfo.m_bitDepth = m_streaminfo.bitspersample;

    // we have successfully decoded an audio frame, setup renderer to match
    if (!m_audioSink.IsValidFormat(audioframe))
    {
      auto* engine = CServiceBroker::GetActiveAE();
      if (engine->IsSuspended())
        return true;

      if (m_speed)
        m_audioSink.Drain();

      m_audioSink.Destroy(false);

      if (!m_audioSink.Create(audioframe, m_streaminfo.codec, m_synctype == SYNC_RESAMPLE))
      {
        // Suspension can race MakeStream. Bound actual creation failures per
        // frame so a rejected format cannot pin the queue behind this frame.
        if (engine->IsSuspended() || ++m_rendererFailures < 3)
          return true;
        CLog::Log(LOGERROR, "{} - failed to create audio renderer, dropping frame", __FUNCTION__);
        audioframe.nb_frames = 0;
        // The codec may still have more frames to drain before EOF.
        return true;
      }

      m_prevsynctype = -1;

      if (m_syncState == IDVDStreamPlayer::SYNC_INSYNC && !m_paused)
        m_audioSink.Resume();
    }

    m_rendererPending = false;
    m_audioSink.SetDynamicRangeCompression(
        static_cast<long>(m_processInfo.GetVideoSettings().m_VolumeAmplification * 100));

    SetSyncType(audioframe.passthrough);

    // downmix
    double clev = audioframe.hasDownmix ? audioframe.centerMixLevel : M_SQRT1_2;
    double curDB = 20 * log10(clev);
    audioframe.centerMixLevel = pow(10, (curDB + m_processInfo.GetVideoSettings().m_CenterMixLevel) / 20);
    if (!audioframe.hasDownmix)
      audioframe.surroundMixLevel = M_SQRT1_2;
    audioframe.hasDownmix = true;
  }

  // A corrupt stream region eats bitstream bytes before the parser can
  // re-lock. The frames in that gap are simply never output, so audio is
  // physically shorter than its timestamps claim - and since the codec then
  // resyncs its internal clock to the demuxer PTS, every label reads correct
  // afterwards and no Kodi-side metric ever shows the offset. Only a seek
  // re-establishes real alignment. The video-side corruption recovery cannot
  // cover this: it fires when the decoder trips, which is before the audio
  // damage has even been consumed. Ask the player for a recovery reseek when
  // the parser reports a fresh mid-stream sync loss, debounced so a burst of
  // losses in one damaged region costs one reseek.
  if (m_pAudioCodec && m_syncState == IDVDStreamPlayer::SYNC_INSYNC &&
      m_speed == DVD_PLAYSPEED_NORMAL)
  {
    const unsigned int syncLost = m_pAudioCodec->GetSyncLostCount();
    // only growth counts - a codec swap brings a fresh parser whose counter
    // restarts at zero
    if (syncLost > m_lastSyncLostCount)
    {
      const bool debounced = !m_syncLostRecovery.IsTimePast();
      m_lastSyncLostCount = syncLost;
      if (!debounced)
      {
        m_syncLostRecovery.Set(SYNC_LOST_RECOVERY_DEBOUNCE_MS);
        m_correctionHold.Set(POST_RESEEK_HOLD_MS);
        m_awaitingReseekResync = true;
        CLog::Log(LOGWARNING,
                  "CVideoPlayerAudio:: bitstream sync lost mid-stream ({} total) - audio was "
                  "physically shortened, requesting recovery reseek",
                  syncLost);
        CDVDMsgPlayerSeek::CMode mode;
        mode.time = 1000;
        mode.relative = true;
        mode.backward = false;
        mode.accurate = true;
        mode.sync = true;
        mode.restore = false;
        mode.trickplay = true;
        m_messageParent.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
      }
    }
    else if (syncLost < m_lastSyncLostCount)
      m_lastSyncLostCount = syncLost; // fresh parser after a codec swap
  }

  //============================================================================
  // A/V Sync Correction (SYNC_DISCON mode)
  // For passthrough with LAV: Apply one-time aggressive
  // correction on first large error to compensate for DV mode switch delays.
  // For all other cases: Use normal gradual correction via ErrorAdjust.
  //============================================================================

  if (m_synctype == SYNC_DISCON)
  {
    double syncerror = m_audioSink.GetSyncError();

    // Anchor epoch. After a resync the AE error average is not yet a
    // measurement: it ramps for several seconds through the mode-switch
    // churn, and correcting on those immature values produced two visible
    // one-frame video jumps at every whitelisted start. So hold clock
    // corrections while the epoch is open and close it once two consecutive
    // averages agree on a substantial value (or the window expires).
    //
    // The epoch used to also shift the audio labels by that settled value,
    // on the theory that a mis-measured anchor delay was the cause. Field
    // testing refuted it (the delay persisted with the shift working
    // perfectly) and showed the shift doing harm: it absorbs real physical
    // offsets - e.g. the audio hole a corrupt stream region leaves behind -
    // into the labels, so the offset becomes permanent and invisible with
    // no correction ever following. The epoch now only gates corrections;
    // the clock handles every error it is given, as before.
    if (!m_anchorTrimDone)
    {
      const unsigned int errorTime = m_audioSink.GetSyncErrorTime();
      if (std::abs(syncerror) > DVD_MSEC_TO_TIME(ANCHOR_EPOCH_ESCAPE_MS))
      {
        // too large to be mode-switch churn - this is real drift and holding
        // it back only lets it grow into a visible lurch when the epoch ends
        CloseAnchorTrimEpoch("error beyond churn range", syncerror / 1000.0);
      }
      else if (m_anchorTrimWindow.IsTimePast())
        CloseAnchorTrimEpoch("window expired", syncerror / 1000.0);
      else if (errorTime != 0 && errorTime != m_anchorTrimErrorTime)
      {
        // fresh AE average since the last one we looked at
        m_anchorTrimErrorTime = errorTime;
        // "settled" must mean settled AFTER the disturbance: two agreeing
        // averages taken before the churn reaches the averaging window closed
        // the epoch early (silently, below the trim floor) and the corrector
        // then stepped on the ramp as if the trim did not exist. The display
        // reset re-arms the epoch when its churn actually starts, and the
        // minimum age keeps pre-churn agreement from counting.
        const bool settled =
            m_anchorTrimMinAge.IsTimePast() && m_anchorTrimHavePrev &&
            std::abs(syncerror - m_anchorTrimPrevError) < DVD_MSEC_TO_TIME(ANCHOR_TRIM_SETTLE_MS);
        m_anchorTrimPrevError = syncerror;
        m_anchorTrimHavePrev = true;

        // A settle below the floor does NOT close the epoch: the ramp can
        // pause on a small-value plateau long enough for two averages to
        // agree and then resume (observed in the field) - keep watching
        // until a substantial value settles or the window expires.
        if (settled && std::abs(syncerror) >= DVD_MSEC_TO_TIME(ANCHOR_TRIM_MIN_MS))
          CloseAnchorTrimEpoch("settled", syncerror / 1000.0);
      }
      // while the epoch is open, averages are still developing - no clock
      // stepping on them (this is what double-stepped every start before)
      syncerror = 0;
    }

    // a reseek we requested is in flight: the average still describes the
    // pre-seek state and the flush is about to invalidate it entirely
    if (m_awaitingReseekResync)
    {
      if (m_correctionHold.IsTimePast())
      {
        CLog::Log(LOGDEBUG,
                  "CVideoPlayerAudio:: no resync within {}ms of the requested reseek, resuming "
                  "clock corrections",
                  std::chrono::milliseconds(POST_RESEEK_HOLD_MS).count());
        m_awaitingReseekResync = false;
      }
      else
        syncerror = 0;
    }

    // With LAV Full smoothing the PTS stream and the vsync reference clock
    // driving CDVDClock, ErrorAdjust quantizes corrections to whole frame
    // times inside its own +20/-27ms window — tighten the outer gate so that
    // window governs steady-state lipsync instead of this coarser one.
    // Baseline (non-LAV) PTS handling can swing transiently past 20ms around
    // seamless branches, so it keeps the wide gate. GetClockInfo() is true
    // only while the vblank clock runs; GetVsyncAdjust() != 0 is the same
    // discriminator ErrorAdjust uses for the quantized path.
    unsigned int adjustTimeMs = m_disconAdjustTimeMs;
    if (m_lavFullSyncEnabled && m_pClock->GetVsyncAdjust() != 0)
    {
      int missedvblanks;
      double clockspeed, refreshrate;
      if (m_pClock->GetClockInfo(missedvblanks, clockspeed, refreshrate))
        adjustTimeMs = std::min(adjustTimeMs, DISCON_VSYNC_ADJUST_TIME_MS);
    }

    // Correction hysteresis. A quantized correction of one frame time lands an
    // error just over the tightened gate near the far edge of ErrorAdjust's
    // +20/-27ms deadband (21ms in -> -20.7ms out), where a few ms of
    // measurement noise tips it back over and the next correction reverses -
    // the player then hunts indefinitely, and every step makes the renderer
    // discard queued frames (field log: 27 frames dropped 14ms after a
    // correction, alternating error signs for a whole playback). After a
    // correction, require a clearly larger error for a short while so noise
    // around the deadband edge cannot retrigger; genuine drift crosses the
    // raised bar quickly and is still corrected.
    if (!m_correctionCooldown.IsTimePast())
      adjustTimeMs += CORRECTION_HYSTERESIS_MS;

    if (std::abs(syncerror) > DVD_MSEC_TO_TIME(adjustTimeMs))
    {
      // Normal gradual correction via ErrorAdjust
      double correction = m_pClock->ErrorAdjust(syncerror, "CVideoPlayerAudio::OutputPacket");
      if (correction != 0)
      {
        m_audioSink.SetSyncErrorCorrection(-correction);
        m_correctionCooldown.Set(CORRECTION_COOLDOWN_MS);
        m_disconAdjustCounter++;
        CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio:: sync error correction:{:.3f}",
                  correction / DVD_TIME_BASE);
      }
    }
  }

  // The frame, or what is left of it, is kept rather than left waiting in
  // AddPackets - see WaitsForResync. Process offers it again once the resync has
  // started the sink.
  if (WaitsForResync(m_syncState, m_audioSink, audioframe))
    return true;

  CLog::Log(LOGDEBUG, LOGAUDIO, "CVideoPlayerAudio::OutputPacket: pts:{:.3f} curr_pts:{:.3f} clock:{:.3f} level:{:d}",
    audioframe.pts / DVD_TIME_BASE, m_info.pts / DVD_TIME_BASE, m_pClock->GetClock() / DVD_TIME_BASE, GetLevel());

  int framesOutput = m_audioSink.AddPackets(audioframe);

  // Published per frame rather than from the SYNC_STARTING block below, because
  // SwitchCodecIfNeeded() swaps the codec without returning the player to
  // SYNC_STARTING: a mid-playback passthrough toggle would otherwise leave the
  // count of whichever codec happened to start the title standing for the rest
  // of it - empty after PCM to TrueHD, stale after TrueHD to PCM. Reading it off
  // the frame means whichever codec produced this frame is the one described.
  //
  // Only the passthrough path runs the stream parser that reads this metadata,
  // so every other path publishes -1 rather than let an earlier stream's figures
  // stand. Both figures are codec agnostic - TrueHD states them in the major
  // sync, DD+ in the object metadata its frames carry, and m_hasAtmos is set by
  // whichever parser found them.
  const CAEStreamInfo& streamInfo = audioframe.format.m_streamInfo;
  // Only output frames describe this stream. A periodic query of the codec's
  // cached format during a reset could republish the previous frame instead.
  m_dataCacheCore.SetAudioDialNorm(audioframe.passthrough && streamInfo.m_hasDialNorm,
                                 streamInfo.m_dialNormOriginal, streamInfo.m_dialNormApplied);
  const bool haveAtmosInfo = audioframe.passthrough && streamInfo.m_hasAtmos;
  const int atmosElements = haveAtmosInfo ? static_cast<int>(streamInfo.m_atmosChannels) : -1;

  // DTS:X arrives by the other route. Its object count is not in anything this
  // parser reads: the alternate-profile syncword states it, ffmpeg reports that
  // syncword's count in the level, and the demuxer's probe has already run by
  // the time a frame reaches here - so the answer is in the hints, for a
  // passthrough stream nothing ever decodes.
  //
  // The element count is the stream's own bed plus the heights above it, rather
  // than anything counted off this frame: the frame carries the bed, and the
  // heights are in the extension the receiver reassembles. How many heights the
  // level says, and where it does not say there is no total to give. The bed
  // comes from the demuxer hints as they arrived, because OpenStream()
  // overwrites m_streaminfo.channels with what the codec reports - which on
  // this path is a count of AE_CH_RAW, not of speakers. m_streaminfoOrig is
  // also the figure VideoPlayer.AudioChannels shows, so a skin's channel row
  // and this one describe the same bed. 5.1.4 and 7.1.4 presentations both
  // exist, so there is no fixed total to assume.
  //
  // Absent it says nothing at all. A DTS:X release that declares no objects is
  // the ordinary case, not a bed-only mix that declared zero, so there is no
  // figure to show and both labels stay empty - unlike Atmos, where zero is an
  // answer the stream gave.
  //
  // The hints describe the source, so the frame has to say whether the source is
  // what is leaving: GetPassthroughStreamType() drops a DTS-HD stream to
  // STREAM_TYPE_DTSHD_CORE when the receiver cannot take the full one, and the
  // parser then emits the core substream alone, without the extension the objects
  // are in. These labels describe what the receiver is being handed, not what the
  // file holds, so the frame must still carry the matching full MA or HRA
  // transport. HRA DTS:X is deliberately not promoted to the lossless MA type.
  const bool dtsxTransport =
      m_streaminfo.profile == AV_PROFILE_DTS_HD_HRA_X
          ? streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD
          : streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
  const bool haveDTSXStream = audioframe.passthrough && dtsxTransport &&
                              StreamUtils::IsDTSXProfile(m_streaminfo.profile);
  const int dtsxBedChannels = m_streaminfoOrig.channels;
  const int dtsxObjects =
      haveDTSXStream ? StreamUtils::GetDTSXObjectCount(m_streaminfo.profile, m_streaminfo.level)
                     : -1;
  const int dtsxHeights =
      haveDTSXStream ? StreamUtils::GetDTSXHeightCount(m_streaminfo.profile, m_streaminfo.level)
                     : -1;
  const bool haveDTSXInfo = dtsxObjects >= 0;

  // Auro-3D arrives by the same route and on the same terms: nothing decodes it
  // on this path either, ffmpeg reports the layout in the level beside the
  // profile, and only a frame still leaving as DTS-HD MA may carry the labels.
  //
  // Its element count is the layout's own channels rather than a bed plus a
  // fixed number of heights, because the layout states them: Auro puts four,
  // five or six heights over a 5.1 or 7.1 floor and the level says which. It
  // declares no objects, so that figure stays empty and the description reads
  // "Auro-3D [12 ch]".
  const bool haveAuro3DStream = audioframe.passthrough &&
                                streamInfo.m_type == CAEStreamInfo::STREAM_TYPE_DTSHD_MA &&
                                StreamUtils::IsAuro3DProfile(m_streaminfo.profile);
  const int auro3DChannels =
      haveAuro3DStream
          ? StreamUtils::GetAuro3DChannelCount(m_streaminfo.profile, m_streaminfo.level)
          : -1;
  const bool haveAuro3DInfo = auro3DChannels > 0;

  if (haveAuro3DInfo)
  {
    m_processInfo.SetAudioObjectCount(-1);
    m_processInfo.SetAudioElementCount(auro3DChannels);
    m_processInfo.SetAudioObjectFormat("Auro-3D");
  }
  else if (haveDTSXInfo)
  {
    m_processInfo.SetAudioObjectCount(dtsxObjects);
    m_processInfo.SetAudioElementCount(
        dtsxBedChannels > 0 && dtsxHeights >= 0 ? dtsxBedChannels + dtsxHeights : -1);
    m_processInfo.SetAudioObjectFormat(m_streaminfo.profile == AV_PROFILE_DTS_HD_MA_X_IMAX
                                           ? "DTS:X IMAX"
                                           : "DTS:X");
  }
  else
  {
    m_processInfo.SetAudioObjectCount(haveAtmosInfo ? streamInfo.m_atmosObjects : -1);
    m_processInfo.SetAudioElementCount(atmosElements);
    m_processInfo.SetAudioObjectFormat(haveAtmosInfo ? "Atmos" : "");
  }

  // The layout answers a different question to the counts, and has an answer in
  // a case where they do not: a DTS:X release declaring no objects is the
  // ordinary one, and it still puts four heights over a bed. So it is published
  // on its own terms rather than alongside the figures - the counts stay empty
  // there, as they were, and the layout speaks.
  //
  // Auro names itself the way the discs do, "Auro 11.1", because that is the
  // room the mix was made for and what a listener is looking for. Counted off
  // the same level as the channels above, so the two rows agree by
  // construction.
  if (haveAuro3DStream)
    m_processInfo.SetAudioObjectLayout(
        StreamUtils::GetAuro3DLayoutName(m_streaminfo.profile, m_streaminfo.level));
  else
    m_processInfo.SetAudioObjectLayout(
        haveDTSXStream
            ? DescribeDTSXLayout(dtsxBedChannels, dtsxHeights, dtsxObjects)
            : DescribeAtmosLayout(atmosElements, haveAtmosInfo ? streamInfo.m_atmosObjects : -1));

  // The speakers per frame too: ActiveAE empties the label whenever its format changes. A
  // passthrough frame names none, only RAW. List the file's instead.
  if (audioframe.passthrough && m_streaminfo.channellayout)
    m_processInfo.SetAudioChannels(DescribeSpeakers(m_streaminfo.channellayout));
  else
    m_processInfo.SetAudioChannels(audioframe.format.m_channelLayout);

  // guess next pts
  m_audioClock += audioframe.duration * ((double)framesOutput / audioframe.nb_frames);

  // LAV: Accumulate output clock by actual duration output
  if (m_lavStylePcmSyncEnabled && !audioframe.passthrough && IsValidPts(m_pcmOutputClock))
  {
    double durationOutput = audioframe.duration * (static_cast<double>(framesOutput) / audioframe.nb_frames);
    m_pcmOutputClock += durationOutput;
  }

  audioframe.framesOut += framesOutput;

  // signal to our parent that we have initialized
  if (m_syncState == IDVDStreamPlayer::SYNC_STARTING)
  {
    double cachetotal = m_audioSink.GetCacheTotal();
    double cachetime = m_audioSink.GetCacheTime();
    if (cachetime >= cachetotal * 0.75)
    {
      m_syncState = IDVDStreamPlayer::SYNC_WAITSYNC;
      m_stalled = false;
      SStartMsg msg;
      msg.epoch = m_syncEpoch;
      msg.player = VideoPlayer_AUDIO;
      msg.cachetotal = m_audioSink.GetMaxDelay() * DVD_TIME_BASE;
      msg.cachetime = m_audioSink.GetDelay();
      msg.timestamp =
          (audioframe.hasTimestamp || m_hasAudioTimestamp) ? audioframe.pts : DVD_NOPTS_VALUE;
      m_messageParent.Put(std::make_shared<CDVDMsgType<SStartMsg>>(CDVDMsg::PLAYER_STARTED, msg));

      m_streaminfo.channels = audioframe.format.m_channelLayout.Count();
      if (audioframe.format.m_streamInfo.m_sampleRate > 0)
        m_processInfo.SetAudioSampleRate(audioframe.format.m_streamInfo.m_sampleRate);
      else
        m_processInfo.SetAudioSampleRate(audioframe.format.m_sampleRate);
      if (audioframe.format.m_streamInfo.m_bitDepth > 0)
        m_processInfo.SetAudioBitsPerSample(audioframe.format.m_streamInfo.m_bitDepth);
      else
        m_processInfo.SetAudioBitsPerSample(audioframe.bits_per_sample);
      m_processInfo.SetAudioDecoderName(m_pAudioCodec->GetName());
      m_messageParent.Put(std::make_shared<CDVDMsg>(CDVDMsg::PLAYER_AVCHANGE));

      double audioLatency = static_cast<double>(
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->GetAudioLatencyTweak(audioframe.format.m_streamInfo.m_type));
      m_renderManager.UpdateAudioLatencyTweak(audioLatency);
    }
  }

  return true;
}

bool CVideoPlayerAudio::IsTrueHDStartupLead(double pts, double delay) const
{
  if (m_paused || m_speed != DVD_PLAYSPEED_NORMAL || m_synctype != SYNC_DISCON ||
      m_processInfo.IsRealtimeStream())
    return false;

  // Only the initial preroll near zero. A sink reopen can leave the coordinated
  // clock far behind the buffered MAT timeline. Require more than twice the
  // TrueHD jitter tolerance before asking AE to check the residual.
  const double lead = m_audioClock - (pts + delay);
  if (!(pts >= -DVD_MSEC_TO_TIME(100) && pts <= 0 && delay > 0 && m_audioClock > 0 &&
        m_audioClock <= DVD_MSEC_TO_TIME(500) && lead > DVD_MSEC_TO_TIME(200)))
    return false;

  // Two 20 ms MAT periods approximate a single clock step only at film rate.
  int missed;
  double speed, refresh;
  return m_pClock->GetClockInfo(missed, speed, refresh) && std::abs(refresh - 24.0) < 0.1 &&
         std::abs(m_processInfo.GetVideoFps() - 24.0f) < 0.1f;
}

void CVideoPlayerAudio::SetSyncType(bool passthrough)
{
  if (passthrough && m_synctype == SYNC_RESAMPLE)
    m_synctype = SYNC_DISCON;

  //if SetMaxSpeedAdjust returns false, it means no video is played and we need to use clock feedback
  double maxspeedadjust = 0.0;
  if (m_synctype == SYNC_RESAMPLE)
    maxspeedadjust = m_maxspeedadjust;

  m_pClock->SetMaxSpeedAdjust(maxspeedadjust);

  if (m_synctype != m_prevsynctype)
  {
    const char *synctypes[] = {"clock feedback", "resample", "invalid"};
    int synctype = (m_synctype >= 0 && m_synctype <= 1) ? m_synctype : 2;
    CLog::Log(LOGDEBUG, "CVideoPlayerAudio:: synctype set to {}: {}", m_synctype,
              synctypes[synctype]);
    m_prevsynctype = m_synctype;
    if (m_synctype == SYNC_RESAMPLE)
      m_audioSink.SetResampleMode(1);
    else
      m_audioSink.SetResampleMode(0);
  }
}

void CVideoPlayerAudio::OnExit()
{
#ifdef TARGET_WINDOWS
  CoUninitialize();
#endif

  CLog::Log(LOGINFO, "thread end: CVideoPlayerAudio::OnExit()");
}

void CVideoPlayerAudio::SetSpeed(int speed)
{
  if(m_messageQueue.IsInited())
    m_messageQueue.Put(std::make_shared<CDVDMsgType<SpeedMsg>>(
                           CDVDMsg::PLAYER_SETSPEED,
                           SpeedMsg{speed, m_audioSink.GetPlayArmSerial()}),
                       1);
  else
    m_speed = speed;

  // Wake the audio thread, exactly as Flush does immediately below.
  //
  // Queueing the message is not enough by itself. The thread spends most of its
  // life inside CAudioSinkAE::AddPackets, which loops until the sink accepts
  // the frame or a deadline expires - the sink's delay, plus the frame
  // duration, plus a two second margin. A paused sink accepts nothing, so that
  // loop always runs the full deadline, and the speed change queued behind it
  // is not read until it does.
  //
  // Measured on the device over five pause/resume cycles: audio restarted 0.78
  // to 2.35 s after the button. Video resumes at once, so ActiveAE then found
  // the picture that far ahead and reported sync errors of -393 to -1958 ms -
  // the delay less a near constant 0.35 to 0.40 s, the part the sink's own
  // buffer already covered. It pays off a negative error by discarding PCM one
  // buffer at a time, and how long that takes grows with the error: the
  // smallest corrected in a single pass, the worst took eight seconds of
  // splicing, which is what was heard as distortion. Seeking never had the
  // problem because Flush already wakes the thread.
  //
  // Aborting mid-frame costs nothing: AddPackets returns the frames it copied,
  // ProcessDecoderOutput keeps the rest in framesOut and offers it again on the
  // next pass. Every speed change gets this, not only resume, because pause and
  // trick play are queued the same way and are late for the same reason.
  m_audioSink.AbortAddPackets();
}

void CVideoPlayerAudio::Flush(bool sync, bool isSeek)
{
  // A queued GENERAL_EOF goes with the rest, and what one already asked the
  // codec for goes in the reset GENERAL_FLUSH makes - see HasData. Flush()
  // on its own takes only demux packets, so the end of stream is named: left
  // in, one the read-ahead reached before a seek back is taken after it.
  // CVideoPlayer sends it from the thread that calls this, so one queued now
  // is stale and one sent later is not.
  m_eofPending = false;
  m_messageQueue.Flush();
  m_messageQueue.Flush(CDVDMsg::GENERAL_EOF);
  m_messageQueue.Put(std::make_shared<CDVDMsgStreamFlush>(sync, ++m_syncRequest, isSeek), 1);

  m_audioSink.AbortAddPackets();
}

bool CVideoPlayerAudio::AcceptsData() const
{
  bool full = m_messageQueue.IsFull();
  return !full;
}

void CVideoPlayerAudio::ArmAnchorTrim(bool fromDisplayReset)
{
  // the reseek we may have been waiting for has landed
  m_awaitingReseekResync = false;

  // Open the anchor epoch: hold clock corrections until the AE error average
  // has settled. Only a display reset opens it - its sink reopen makes the
  // averages ramp for seconds, and stepping the clock on those immature
  // values put two visible frame jumps into every whitelisted start. Ordinary
  // seeks do NOT open it: their averages are trustworthy, and suppressing
  // corrections there let real drift accumulate into a lurch (field report of
  // frame skips and dropouts on a file with genuine ongoing drift).
  m_anchorTrimDone = false;
  if (fromDisplayReset)
    m_anchorTrimFromReset = true;
  m_anchorTrimErrorTime = m_audioSink.GetSyncErrorTime();
  m_anchorTrimHavePrev = false;
  m_anchorTrimWindow.Set(ANCHOR_TRIM_WINDOW_MS);
  m_anchorTrimMinAge.Set(ANCHOR_TRIM_MIN_AGE_MS);
}

void CVideoPlayerAudio::CloseAnchorTrimEpoch(const char* reason, double lastErrorMs)
{
  m_anchorTrimDone = true;
  CLog::Log(LOGDEBUG, "CVideoPlayerAudio:: anchor epoch closed ({}), last error {:.3f}ms", reason,
            lastErrorMs);

  // Optional workaround for receivers/TVs that latch their lip-sync
  // compensation while the HDMI mode switch at playback start is still
  // settling: the resulting offset sits below ALSA where no Kodi metric can
  // see it, and only a seek forces a clean re-lock. Automate that seek once
  // per playback, quietly, after the sync epoch has settled. Opt-in: the
  // offset is invisible from here, so the user's symptom is the trigger.
  // Scoped to streams whose container frame rate the demuxer had to snap:
  // in the field the from-start latch problem tracks exactly those files,
  // and firing on every start regressed healthy content (audible drop +
  // brief blackout for no benefit).
  if (m_anchorTrimFromReset && !m_avrStartResyncDone &&
      m_processInfo.GetVideoFpsSnapped() &&
      CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
          CSettings::SETTING_COREELEC_AMLOGIC_AVR_START_RESYNC))
  {
    m_avrStartResyncDone = true;
    m_anchorTrimFromReset = false;
    m_correctionHold.Set(POST_RESEEK_HOLD_MS);
    m_awaitingReseekResync = true;
    CLog::Log(LOGINFO, "CVideoPlayerAudio:: AVR start re-sync: issuing internal reseek");
    CDVDMsgPlayerSeek::CMode mode;
    mode.time = 100;
    mode.relative = true;
    mode.backward = false;
    mode.accurate = true;
    mode.sync = true;
    mode.restore = false;
    mode.trickplay = true;
    m_messageParent.Put(std::make_shared<CDVDMsgPlayerSeek>(mode));
  }
}

bool CVideoPlayerAudio::SwitchCodecIfNeeded()
{
  const bool wasDisplayReset = m_displayReset;
  if (m_displayReset)
    CLog::Log(LOGINFO, "CVideoPlayerAudio: display reset occurred, checking for passthrough");
  else
    CLog::Log(LOGDEBUG, "CVideoPlayerAudio: stream props changed, checking for passthrough");

  m_displayReset = false;

  bool allowpassthrough = true;
  if (m_synctype == SYNC_RESAMPLE)
    allowpassthrough = false;

  // probe with the pristine demuxer hints, not m_streaminfo: the latter holds
  // the current codec's output (a passthrough codec reports its RAW transport
  // layout, e.g. 8 channels for DTS-HD MA), which makes the ffmpeg decoder
  // fail to open ("[dca] Invalid channel layout") when switching passthrough
  // to decode. Keep the samplerate we learned from the codec - the demuxer
  // value can be missing or wrong (e.g. AAC SBR).
  CDVDStreamInfo probeHints = m_streaminfoOrig;
  probeHints.samplerate = m_streaminfo.samplerate;

  CAEStreamInfo::DataType streamType = m_audioSink.GetPassthroughStreamType(
      probeHints.codec, probeHints.samplerate, probeHints.profile);

  // Whether the factory would hand back a passthrough codec turns on these two
  // and nothing else, so ask them rather than building a codec to look at it.
  // Construction is not free for every codec - the object-audio codec forks a
  // helper process and loads an HRTF engine in its Open() - and on a display
  // reset the answer is nearly always "no change", so the whole thing was built
  // and thrown away mid-playback. Where the answer really has changed we still
  // build below, exactly as before.
  const bool wouldPassthrough = allowpassthrough && streamType != CAEStreamInfo::STREAM_TYPE_NULL;
  if (wouldPassthrough == m_pAudioCodec->NeedPassthrough())
  {
    // the display reset's sink reopen is the disturbance the anchor epoch
    // exists for - restart settle tracking so it measures the post-churn
    // state, not the calm before it (applies to the PCM path as well)
    if (wasDisplayReset)
      ArmAnchorTrim(true);

    return false;
  }

  std::unique_ptr<CDVDAudioCodec> codec = CDVDFactoryCodec::CreateAudioCodec(
      probeHints, m_processInfo, allowpassthrough, m_processInfo.AllowDTSHDDecode(), streamType);

  // Check LAV setting BEFORE the early return
  int algoValue = CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_AUDIO_SEAMLESSBRANCH);
  bool lavFullEnabled = ((algoValue == 3) || (algoValue == 5));
  bool lavSeamlessBranchEnabled = ((algoValue != 0) && (algoValue != 3) && (algoValue != 5));

  if (!codec)
  {
    // No codec created
    return false;
  }

  bool passthroughStateChanged = (codec->NeedPassthrough() != m_pAudioCodec->NeedPassthrough());
  bool isPassthrough = codec->NeedPassthrough();

  // LAV: On display reset, we DON'T need a new codec and we DON'T reset sync state.
  // Display reset is just TV mode switching - the audio stream is continuous.
  // Settling was already done in OpenStream when the file was opened.
  if (!passthroughStateChanged)
  {
    // Passthrough state has not changed - don't create new codec, don't reset state
    if (lavFullEnabled && m_pAudioCodec->NeedPassthrough())
    {
      CLog::Log(LOGDEBUG, "CVideoPlayerAudio::SwitchCodecIfNeeded - LAV Full: keeping existing codec (display reset, passthrough unchanged)");
    }

    // the display reset's sink reopen is the disturbance the anchor epoch
    // exists for - restart settle tracking so it measures the post-churn
    // state, not the calm before it (applies to the PCM path as well)
    if (wasDisplayReset)
      ArmAnchorTrim(true);

    return false;
  }

  // Use the new codec (passthrough state changed)
  m_pAudioCodec = std::move(codec);
  m_hasAudioTimestamp = false;
  m_seekResyncPending = false;
  m_trueHDStartPending = false;
  m_dataCacheCore.SetAudioDialNorm();

  // LAV: Set up sync on the new codec if it's passthrough
  if (isPassthrough)
  {
    m_lavStylePcmSyncEnabled = false;  // Passthrough has its own LAV sync
    m_lavFullSyncEnabled = false;
    CDVDAudioCodecPassthrough* passthroughCodec = dynamic_cast<CDVDAudioCodecPassthrough*>(m_pAudioCodec.get());
    if (passthroughCodec)
    {
      // Full LAV sync, Seamless branch only
      passthroughCodec->SetLavStyleSyncEnabled(lavFullEnabled);
      if (lavSeamlessBranchEnabled && !lavFullEnabled)
        passthroughCodec->SetLavSeamlessBranchEnabled(true);
      m_lavFullSyncEnabled = lavFullEnabled;

      // Reset LAV sync state for fresh codec (clears jitter tracker, PTS cache, etc.)
      if (lavFullEnabled)
        passthroughCodec->ResetLavSyncState();

      CLog::Log(LOGDEBUG, "CVideoPlayerAudio::SwitchCodecIfNeeded - LAV passthrough: {} (state changed)",
                lavFullEnabled ? "FULL" : 
                (lavSeamlessBranchEnabled ? "SEAMLESS BRANCH ONLY" : "disabled"));
    }
  }
  else
  {
    // Switched to PCM/decoded
    m_lavStylePcmSyncEnabled = lavFullEnabled;
    m_lavFullSyncEnabled = lavFullEnabled;
  }

  return true;
}

std::string CVideoPlayerAudio::GetPlayerInfo()
{
  std::unique_lock<CCriticalSection> lock(m_info_section);
  return m_info.info;
}

int CVideoPlayerAudio::GetAudioChannels()
{
  return m_streaminfo.channels;
}

bool CVideoPlayerAudio::IsPassthrough() const
{
  std::unique_lock<CCriticalSection> lock(m_info_section);
  return m_info.passthrough;
}
