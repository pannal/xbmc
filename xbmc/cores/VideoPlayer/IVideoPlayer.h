/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDClock.h"
#include "Interface/TimingConstants.h"
#include "ServiceBroker.h"
#include "cores/DataCacheCore.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#define VideoPlayer_AUDIO    1
#define VideoPlayer_VIDEO    2
#define VideoPlayer_SUBTITLE 3
#define VideoPlayer_TELETEXT 4
#define VideoPlayer_RDS      5
#define VideoPlayer_ID3 6

class CDVDMsg;
struct CVideoFlushRequest;
class CDVDStreamInfo;
class CProcessInfo;

class IVideoPlayer
{
public:
  virtual int OnDiscNavResult(void* pData, int iMessage) = 0;
  virtual void GetVideoResolution(unsigned int &width, unsigned int &height) = 0;
  virtual ~IVideoPlayer() = default;
};

class IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayer(CProcessInfo& processInfo) : m_processInfo(processInfo)
                                                       , m_dataCacheCore(CServiceBroker::GetDataCacheCore()) {}
  virtual ~IDVDStreamPlayer() = default;
  virtual bool OpenStream(CDVDStreamInfo hint) = 0;
  virtual void CloseStream(bool bWaitForBuffers) = 0;
  virtual void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) = 0;
  virtual void FlushMessages() = 0;
  virtual bool IsInited() const = 0;
  virtual bool AcceptsData() const = 0;
  virtual bool IsStalled() const = 0;
  uint64_t GetSyncEpoch() const { return m_syncRequest.load(); }

  enum ESyncState
  {
    SYNC_STARTING,
    SYNC_WAITSYNC,
    SYNC_INSYNC
  };
protected:
  // Request identity is published before flushing queued work. Reports carry
  // the epoch actually applied by the decoder, so late starts cannot re-anchor
  // the clock after a newer flush or closed stream.
  std::atomic<uint64_t> m_syncRequest{0};
  uint64_t m_syncEpoch{0}; // decoder-owned; initialized before thread startup
  CProcessInfo &m_processInfo;
  CDataCacheCore &m_dataCacheCore;
};

struct SStartMsg
{
  uint64_t epoch{0};
  double timestamp;
  int player;
  double cachetime;
  double cachetotal;
  // Video: the active-area selection of the stream whose picture started.
  std::shared_ptr<const void> subtitleProbeSource;
  bool lateVideoPts{false};
};

struct SStateMsg
{
  uint64_t epoch{0};
  IDVDStreamPlayer::ESyncState syncState;
  int player;
};

class CDVDVideoCodec;

class IDVDStreamPlayerVideo : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerVideo(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerVideo() override = default;
  bool OpenStream(CDVDStreamInfo hint) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void Flush(bool sync) = 0;
  virtual bool IsFlushPending() const { return false; }
  virtual bool FlushFailed() const { return false; }
  virtual std::shared_ptr<CVideoFlushRequest> GetFlushRequest() const { return {}; }
  virtual void SetRecoveryGeneration(uint64_t generation) = 0;
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  virtual void SetMaxTimeSize(double seconds, bool timeBound = false) {}
  virtual double GetQueueTimeSize() const { return 0.0; }
  virtual int  GetLevel() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  virtual void EnableSubtitle(bool bEnable) = 0;
  virtual bool IsSubtitleEnabled() = 0;
  virtual double GetSubtitleDelay() = 0;
  virtual void SetSubtitleDelay(double delay) = 0;
  bool IsStalled() const override = 0;
  virtual bool IsInputExhausted() const = 0;
  virtual bool IsRewindStalled() const { return false; }
  virtual double GetCurrentPts() = 0;
  virtual double GetCurrentFramePts() = 0;
  virtual double GetOutputDelay() = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetVideoBitrate() = 0;
  virtual void SetSpeed(int iSpeed) = 0;
  virtual bool IsEOS() { return false; };
  virtual bool SupportsExtention() const = 0;
};

class CDVDAudioCodec;
class IDVDStreamPlayerAudio : public IDVDStreamPlayer
{
public:
  explicit IDVDStreamPlayerAudio(CProcessInfo& processInfo) : IDVDStreamPlayer(processInfo) {}
  ~IDVDStreamPlayerAudio() override = default;
  bool OpenStream(CDVDStreamInfo hints) override = 0;
  void CloseStream(bool bWaitForBuffers) override = 0;
  virtual void SetSpeed(int speed) = 0;
  virtual void Flush(bool sync, bool isSeek) = 0;
  bool AcceptsData() const override = 0;
  virtual bool HasData() const = 0;
  virtual void SetMaxTimeSize(double seconds, bool timeBound = false) {}
  virtual double GetQueueTimeSize() const { return 0.0; }
  virtual int  GetLevel() const = 0;
  bool IsInited() const override = 0;
  void SendMessage(std::shared_ptr<CDVDMsg> pMsg, int priority = 0) override = 0;
  virtual void SetVolume(float fVolume) {}
  virtual void SetMute(bool bOnOff) {}
  virtual void SetDynamicRangeCompression(long drc) = 0;
  virtual std::string GetPlayerInfo() = 0;
  virtual int GetAudioChannels() = 0;
  virtual double GetCurrentPts() = 0;
  virtual double GetCurrentFramePts() = 0;
  bool IsStalled() const override = 0;
  virtual double GetSinkDelay() { return 0.0; }
  virtual bool IsPassthrough() const = 0;
  // forPlay: armed by the player thread, which then queues normal speed.
  virtual bool ArmStartupSync(bool forPlay) { return false; }
  virtual void NoteDisplayPause() {}
  // Wakes the audio thread from a blocking sink write so it reads queued messages now.
  virtual void WakeForMessages() {}
  virtual double GetFirstSourcePts() const { return DVD_NOPTS_VALUE; }
  virtual float GetDynamicRangeAmplification() const = 0;
  virtual bool IsEOS() { return false; }
};
