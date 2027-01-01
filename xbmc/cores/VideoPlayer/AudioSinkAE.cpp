/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AudioSinkAE.h"

#include "DVDClock.h"
#include "DVDCodecs/Audio/DVDAudioCodec.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Utils/AEAudioFormat.h"
#include "cores/AudioEngine/Utils/AEStreamData.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "settings/AdvancedSettings.h"
#include "settings/SettingsComponent.h"
#include "utils/StreamUtils.h"
#include "utils/XTimeUtils.h"
#include "utils/log.h"

#include <mutex>
#include <cmath>

extern "C"
{
#include <libavcodec/defs.h>
}

using namespace std::chrono_literals;

CAudioSinkAE::CAudioSinkAE(CDVDClock *clock) : m_pClock(clock)
{
  if (clock)
    m_syncTrace = clock->GetSyncTrace();
  m_bPassthrough = false;
  m_iBitsPerSample = 0;
  m_sampleRate = 0;
  m_bPaused = true;
  m_playingPts = DVD_NOPTS_VALUE; //silence coverity uninitialized warning, is set elsewhere
  m_playingFramePts = DVD_NOPTS_VALUE; 
  m_timeOfPts = 0.0; //silence coverity uninitialized warning, is set elsewhere
  m_syncError = 0.0;
  m_syncErrorTime = 0;
  m_firstSourcePts = DVD_NOPTS_VALUE;
  m_addPacketUnlockTime = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_audioAddPacketUnlockTime;
}

CAudioSinkAE::~CAudioSinkAE()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
}

bool CAudioSinkAE::Create(const DVDAudioFrame &audioframe, AVCodecID codec, bool needresampler)
{
  CancelStartupSync();
  m_firstSourcePts = DVD_NOPTS_VALUE;
  CLog::Log(LOGINFO, "Creating audio stream (codec id: {}, channels: {}, sample rate: {}, {})",
            codec, audioframe.format.m_channelLayout.Count(), audioframe.format.m_sampleRate,
            audioframe.passthrough ? "pass-through" : "no pass-through");

  // if passthrough isset do something else
  std::unique_lock<CCriticalSection> lock(m_critSection);
  unsigned int options = needresampler && !audioframe.passthrough ? AESTREAM_FORCE_RESAMPLE : 0;
  options |= AESTREAM_PAUSED;

  AEAudioFormat format = audioframe.format;
  m_pAudioStream = CServiceBroker::GetActiveAE()->MakeStream(
    format,
    options,
    this
  );
  if (!m_pAudioStream)
    return false;

  m_bPaused = true; // AESTREAM_PAUSED
  m_dataFormat = audioframe.format.m_dataFormat;
  m_sampleRate = audioframe.format.m_sampleRate;
  m_iBitsPerSample = audioframe.bits_per_sample;
  m_bPassthrough = audioframe.passthrough;
  m_channelLayout = audioframe.format.m_channelLayout;
  m_dataType = audioframe.format.m_streamInfo.m_type;

  return true;
}

void CAudioSinkAE::Destroy(bool finish)
{
  CancelStartupSync();
  m_firstSourcePts = DVD_NOPTS_VALUE;
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (m_pAudioStream)
  {
    m_pAudioStream.get_deleter().setFinish(finish);
    m_pAudioStream.reset();
  }

  m_pAudioStream = NULL;
  m_sampleRate = 0;
  m_iBitsPerSample = 0;
  m_bPassthrough = false;
  m_bPaused = true;
  m_playingPts = DVD_NOPTS_VALUE;
  m_playingFramePts = DVD_NOPTS_VALUE; 
}

unsigned int CAudioSinkAE::AddPackets(const DVDAudioFrame &audioframe)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  if (!m_pAudioStream)
    return 0;

  CAESyncInfo info = m_pAudioStream->GetSyncInfo();
  if (info.state == CAESyncInfo::SYNC_INSYNC)
  {
    unsigned int newTime = info.errortime;
    if (newTime != m_syncErrorTime)
    {
      m_syncErrorTime = info.errortime;
      m_syncError = info.error / 1000 * DVD_TIME_BASE;
      m_resampleRatio = info.rr;
    }
  }
  else
  {
    m_syncErrorTime = 0;
    m_syncError = 0.0;
  }

  // Use wall-clock deadline independent of playback speed (fixes dimensional error
  // where multiplying an absolute timestamp by ClockSpeed caused immediate false
  // timeouts when speed dropped below 1.0 during sync adjustments or buffering).
  // Safety margin accounts for I/O latency and audio engine processing on slow hardware.
  constexpr double SAFETY_MARGIN_SECS = 2.0;
  auto deadline =
      std::chrono::steady_clock::now() +
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::duration<double>(
          m_pAudioStream->GetDelay() + audioframe.duration / DVD_TIME_BASE + SAFETY_MARGIN_SECS));

  unsigned int total = audioframe.nb_frames - audioframe.framesOut;
  unsigned int frames = total;
  unsigned int offset = audioframe.framesOut;
  // Consume each wake once, including one queued between frame submissions.
  while (frames && !m_bAbort.exchange(false))
  {
    IAEStream::ExtData ext;
    if (offset == 0)
    {
      ext.pts = audioframe.pts / DVD_TIME_BASE * 1000;
    }
    if (audioframe.hasDownmix)
    {
      ext.hasDownmix = true;
      ext.centerMixLevel = audioframe.centerMixLevel;
      ext.surroundMixLevel = audioframe.surroundMixLevel;
    }
    unsigned int copied = m_pAudioStream->AddData(audioframe.data, offset, frames, &ext);
    if (copied > 0 && audioframe.hasTimestamp)
    {
      double unset = DVD_NOPTS_VALUE;
      m_firstSourcePts.compare_exchange_strong(unset, audioframe.pts);
    }
    offset += copied;
    frames -= copied;
    if (frames <= 0)
      break;

    if (copied == 0 && std::chrono::steady_clock::now() >= deadline)
    {
      // The sink takes no data while it sends its startup prime, which may run longer
      // than the margin. The clock's startup hold bounds that wait instead.
      lock.unlock();
      const bool startupHeld = WantsStartupSync();
      lock.lock();
      if (!startupHeld)
      {
        if (!m_bAbort.exchange(false))
          CLog::Log(LOGERROR, "CDVDAudio::AddPacketsRenderer - timeout adding data to renderer");
        break;
      }
    }

    lock.unlock();
    usleep(m_addPacketUnlockTime);
    lock.lock();
  }

  if (offset > audioframe.framesOut)
  {
    // A resumed write starts at framesOut. Only timestamp the accepted prefix.
    const double fraction = static_cast<double>(offset) / audioframe.nb_frames;
    m_playingFramePts = audioframe.pts + audioframe.duration * fraction;
    m_playingPts = m_playingFramePts - GetDelay();
    m_timeOfPts = m_pClock->GetAbsoluteClock();
  }

  return total - frames;
}

void CAudioSinkAE::Drain()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_pAudioStream)
  {
    m_pAudioStream->Drain(true);
    m_bPaused = false; // a waiting drain resumes the stream
  }
}

void CAudioSinkAE::SetVolume(float volume)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_pAudioStream)
    m_pAudioStream->SetVolume(volume);
}

void CAudioSinkAE::SetDynamicRangeCompression(long drc)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_pAudioStream)
    m_pAudioStream->SetAmplification(powf(10.0f, (float)drc / 2000.0f));
}

void CAudioSinkAE::Pause()
{
  CancelStartupSync();
  PauseStream();
}

void CAudioSinkAE::NoteDisplayPause()
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  m_displayPauseArmSerial = m_startupArmSerial;
}

void CAudioSinkAE::PauseForDisplay()
{
  {
    std::lock_guard<std::mutex> lock(m_startupMutex);
    // The display pause can be handled after the display reset has already re-armed
    // the hold; only a hold armed before the display was lost is cancelled here.
    if (m_startupArmSerial <= m_displayPauseArmSerial)
      CancelStartupSyncLocked();
  }
  PauseStream();
}

uint64_t CAudioSinkAE::GetPlayArmSerial() const
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  return m_playArmSerial;
}

bool CAudioSinkAE::PauseForSpeed(uint64_t queuedArmSerial)
{
  {
    std::lock_guard<std::mutex> lock(m_startupMutex);
    // A caching pause queued just before Sync armed the hold reaches the audio
    // thread after the arm. Pausing the stream would end the hold and the AE
    // startup, so the start would lose its prime.
    if (m_playArmSerial > queuedArmSerial && IsStartupSyncPending())
      return false;
    CancelStartupSyncLocked();
  }
  PauseStream();
  return true;
}

void CAudioSinkAE::PauseStream()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_pAudioStream)
    m_pAudioStream->Pause();
  m_bPaused = true;
  CLog::Log(LOGDEBUG,"CDVDAudio::Pause - pausing audio stream");
  m_playingPts = DVD_NOPTS_VALUE;
  m_playingFramePts = DVD_NOPTS_VALUE;
}

void CAudioSinkAE::Resume(AEStreamResume reason)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (m_pAudioStream)
  {
    m_pAudioStream->Resume(reason);
    m_bPaused = false;
  }
  CLog::Log(LOGDEBUG,"CDVDAudio::Resume - resume audio stream");
}

bool CAudioSinkAE::IsPaused()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  return m_pAudioStream && m_bPaused;
}

double CAudioSinkAE::GetDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);

  double delay = 0.3;
  if(m_pAudioStream)
    delay = m_pAudioStream->GetDelay();

  return delay * DVD_TIME_BASE;
}

void CAudioSinkAE::Flush()
{
  CancelStartupSync();
  m_firstSourcePts = DVD_NOPTS_VALUE;

  std::unique_lock<CCriticalSection> lock(m_critSection);
  // Flush runs on the audio thread, the only caller of AddPackets, so no write is
  // waiting to be woken. A wake left set would be taken by the first write after the
  // flush, which would then add nothing. Drop any pending one instead.
  m_bAbort = false;
  if (m_pAudioStream)
  {
    m_pAudioStream->Flush();
    CLog::Log(LOGDEBUG,"CDVDAudio::Flush - flush audio stream");
  }
  m_playingPts = DVD_NOPTS_VALUE;
  m_playingFramePts = DVD_NOPTS_VALUE;
  m_syncError = 0.0;
  m_syncErrorTime = 0;
}

void CAudioSinkAE::AbortAddPackets()
{
  m_bAbort = true;
}

bool CAudioSinkAE::IsValidFormat(const DVDAudioFrame &audioframe)
{
  if (!m_pAudioStream)
    return false;

  if (audioframe.passthrough != m_bPassthrough)
    return false;

  if (m_dataFormat != audioframe.format.m_dataFormat ||
      m_sampleRate != audioframe.format.m_sampleRate ||
      m_iBitsPerSample != audioframe.bits_per_sample ||
      m_channelLayout != audioframe.format.m_channelLayout)
    return false;

  if (m_bPassthrough &&
      m_dataType != audioframe.format.m_streamInfo.m_type)
    return false;

  return true;
}

double CAudioSinkAE::GetCacheTime()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_pAudioStream)
    return 0.0;

  return m_pAudioStream->GetCacheTime();
}

double CAudioSinkAE::GetCacheTotal()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_pAudioStream)
    return 0.0;
  return m_pAudioStream->GetCacheTotal();
}

double CAudioSinkAE::GetMaxDelay()
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if (!m_pAudioStream)
    return 0.0;
  return m_pAudioStream->GetMaxDelay();
}

double CAudioSinkAE::GetPlayingPts()
{
  if (m_playingPts == DVD_NOPTS_VALUE)
    return 0.0;

  double now = m_pClock->GetAbsoluteClock();
  double diff = now - m_timeOfPts;
  double cache = GetCacheTime();
  double played = 0.0;

  if (diff < cache)
    played = diff;
  else
    played = cache;

  m_timeOfPts = now;
  m_playingPts += played;
  return m_playingPts;
}

double CAudioSinkAE::GetPlayingFramePts()
{
  if (m_playingFramePts == DVD_NOPTS_VALUE)
    return 0.0;

  return m_playingFramePts;
}

double CAudioSinkAE::GetSyncError()
{
  return m_syncError;
}

void CAudioSinkAE::SetSyncErrorCorrection(double correction)
{
  m_syncError += correction;
}

double CAudioSinkAE::GetResampleRatio()
{
  return m_resampleRatio;
}

void CAudioSinkAE::SetResampleMode(int mode)
{
  std::unique_lock<CCriticalSection> lock(m_critSection);
  if(m_pAudioStream)
  {
    m_pAudioStream->SetResampleMode(mode);
  }
}

bool CAudioSinkAE::ArmStartupSync(bool forPlay)
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  ++m_startupArmSerial;
  if (forPlay)
    ++m_playArmSerial;
  // AE startup delay acknowledgement and the sink payload deadline are each
  // bounded at 2s; the hold must outlast both so failure is reported first.
  if (!m_pClock || !m_pClock->StartupHold(5.0, m_startupHoldGeneration))
  {
    m_startupSync = false;
    m_startupResync = false;
    return false;
  }
  m_startupSync = true;
  m_startupResync = true;
  return true;
}

bool CAudioSinkAE::IsStartupSyncPending() const
{
  // Called under m_startupMutex; never acquire it from a DVDClock callback.
  if (!m_startupSync)
    return false;
  if (m_pClock && m_pClock->IsStartupHeld(m_startupHoldGeneration))
    return true;
  m_startupSync = false;
  m_startupResync = false;
  return false;
}

bool CAudioSinkAE::WantsStartupSync() const
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  return IsStartupSyncPending();
}

bool CAudioSinkAE::ConsumeStartupResync()
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  IsStartupSyncPending();
  return m_startupResync.exchange(false);
}

void CAudioSinkAE::CancelStartupSync()
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  CancelStartupSyncLocked();
}

void CAudioSinkAE::CancelStartupSyncLocked()
{
  const bool armed = m_startupSync.exchange(false);
  m_startupResync = false;
  if (armed && m_pClock)
    m_pClock->CancelStartupHold(m_startupHoldGeneration);
}

bool CAudioSinkAE::SyncStartupClock(double pts, const AEDelayStatus& status)
{
  std::lock_guard<std::mutex> lock(m_startupMutex);
  if (!IsStartupSyncPending())
    return false;
  m_startupSync = false;
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - status.startTime).count();
  const double remaining = status.delay - elapsed;
  if (!std::isfinite(pts) || !std::isfinite(remaining))
  {
    CLog::Log(LOGERROR, "AudioSinkAE - invalid startup presentation anchor");
    m_startupResync = false;
    m_pClock->CancelStartupHold(m_startupHoldGeneration);
    return false;
  }
  const double absolute = m_pClock->GetAbsoluteClock();
  if (!m_pClock->StartupDiscontinuity(pts / 1000 * DVD_TIME_BASE,
                                     absolute + remaining * DVD_TIME_BASE,
                                     m_startupHoldGeneration))
  {
    m_startupResync = false;
    CLog::Log(LOGDEBUG, "AudioSinkAE - startup clock hold no longer owned");
    return false;
  }
  CLog::Log(LOGINFO, "AudioSinkAE - startup clock pts={:.3f} remaining_ms={:.3f}",
            pts, remaining * 1000);
  return true;
}

double CAudioSinkAE::GetClock()
{
  if (m_pClock)
    return (m_pClock->GetClock() + m_pClock->GetVsyncAdjust()) / DVD_TIME_BASE * 1000;
  else
    return 0.0;
}

double CAudioSinkAE::GetPlaySpeed()
{
  if (m_pClock)
    return m_pClock->GetPlaySpeed();
  else
    return 1.0;
}

double CAudioSinkAE::GetClockSpeed()
{
  if (m_pClock)
    return m_pClock->GetClockSpeed();
  else
    return 1.0;
}

CAEStreamInfo::DataType CAudioSinkAE::GetPassthroughStreamType(AVCodecID codecId,
                                                               int samplerate,
                                                               int profile)
{
  AEAudioFormat format;
  format.m_dataFormat = AE_FMT_RAW;
  format.m_sampleRate = samplerate;
  format.m_streamInfo.m_type = CAEStreamInfo::DataType::STREAM_TYPE_NULL;
  switch (codecId)
  {
    case AV_CODEC_ID_AC3:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_AC3;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_EAC3:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_EAC3;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_DTS:
      if (profile == AV_PROFILE_DTS_HD_HRA || profile == AV_PROFILE_DTS_HD_HRA_X)
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD;
      else if (profile == AV_PROFILE_DTS_HD_MA || profile == AV_PROFILE_DTS_HD_MA_X ||
               profile == AV_PROFILE_DTS_HD_MA_X_IMAX || profile == AV_PROFILE_DTS_HD_MA_AURO3D)
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_MA;
      else
        format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    case AV_CODEC_ID_TRUEHD:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_TRUEHD;
      format.m_streamInfo.m_sampleRate = samplerate;
      break;

    default:
      format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_NULL;
  }

  bool supports = CServiceBroker::GetActiveAE()->SupportsRaw(format);

  if (!supports && codecId == AV_CODEC_ID_DTS &&
      format.m_streamInfo.m_type != CAEStreamInfo::STREAM_TYPE_DTSHD_CORE &&
      CServiceBroker::GetActiveAE()->UsesDtsCoreFallback())
  {
    format.m_streamInfo.m_type = CAEStreamInfo::STREAM_TYPE_DTSHD_CORE;
    supports = CServiceBroker::GetActiveAE()->SupportsRaw(format);
  }

  if (supports)
    return format.m_streamInfo.m_type;
  else
    return CAEStreamInfo::DataType::STREAM_TYPE_NULL;
}
