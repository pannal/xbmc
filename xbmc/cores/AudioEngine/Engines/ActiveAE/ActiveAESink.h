/*
 *  Copyright (C) 2010-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cores/AudioEngine/AESinkFactory.h"
#include "cores/AudioEngine/Engines/ActiveAE/ActiveAEBuffer.h"
#include "cores/AudioEngine/Interfaces/AE.h"
#include "cores/AudioEngine/Interfaces/AESink.h"
#include "cores/AudioEngine/Utils/AEQueuedAudioTracker.h"
#include "threads/Event.h"
#include "threads/SystemClock.h"
#include "threads/Thread.h"
#include "utils/ActorProtocol.h"

#include <atomic>
#include <memory>
#include <thread>
#include <utility>

class CAEBitstreamPacker;

namespace ActiveAE
{
using namespace Actor;

class CEngineStats;

// Passthrough format and codec silence to start the startup prime before the media opens.
struct EarlyPrimeData
{
  AEAudioFormat format;
  std::string device;
  std::vector<std::vector<uint8_t>> silence;
  std::string source;
  std::string file; //!< cache file it came from, dropped if the stream does not match
  uint64_t generation{0}; //!< playback that requested it, see SetEarlyPrimeKey
};
bool LoadEarlyPrime(const std::string& key, const std::string& defName, EarlyPrimeData& data);
//! Publish the cache key of the playback being opened; returns its generation. Only streams
//! created after this call may save under the key.
uint64_t SetEarlyPrimeKey(const std::string& key, const std::string& defName);
uint64_t EarlyPrimeKeyGeneration();

struct SinkConfig
{
  AEAudioFormat format;
  CEngineStats *stats;
  const std::string *device;
};

struct SinkReply
{
  AEAudioFormat format;
  float cacheTotal;
  float latency;
  bool hasVolume;
};

struct StartupRequest
{
  uint64_t epoch;
  unsigned int streamId;
  double pts;
  uint64_t earlyGen; //!< early prime key generation when the stream was created
  bool dtsX{false}; //!< DTS:X, which a sink kept from an earlier stream may not know
  //! The engine opened the sink for this stream in a format the receiver was not getting.
  bool formatChanged{true};
};

struct StartupCommit
{
  StartupRequest request;
  AEDelayStatus status;
};

class CSinkControlProtocol : public Protocol
{
public:
  CSinkControlProtocol(std::string name, CEvent* inEvent, CEvent* outEvent)
    : Protocol(std::move(name), inEvent, outEvent)
  {
  }
  enum OutSignal
  {
    CONFIGURE,
    UNCONFIGURE,
    STREAMING,
    APPFOCUSED,
    VOLUME,
    FLUSH,
    TIMEOUT,
    SETSILENCETIMEOUT,
    SETNOISETYPE,
    STARTUPDELAY,
    CANCELSTARTUP,
    BRIDGE,
    EARLYPRIME,
    PAUSE,
    PAUSED,
  };
  enum InSignal
  {
    ACC,
    ERR,
    STATS,
    STARTUPCOMMIT,
    STARTUPFAILED,
    STARTUPNOTNEEDED, //!< the receiver is already locked to the output; no prime
  };
};

class CSinkDataProtocol : public Protocol
{
public:
  CSinkDataProtocol(std::string name, CEvent* inEvent, CEvent* outEvent)
    : Protocol(std::move(name), inEvent, outEvent)
  {
  }
  enum OutSignal
  {
    SAMPLE = 0,
    DRAIN,
  };
  enum InSignal
  {
    RETURNSAMPLE,
    ACC,
    PAUSEDSAMPLE,
  };
};

class CActiveAESink : private CThread
{
public:
  explicit CActiveAESink(CEvent *inMsgEvent);
  ~CActiveAESink();

  void EnumerateSinkList(bool force, std::string driver);
  void EnumerateOutputDevices(AEDeviceList &devices, bool passthrough);
  std::string ValidateOuputDevice(const std::string& device, bool passthrough) const;
  void Start();
  void Dispose();
  AEDeviceType GetDeviceType(const std::string &device);
  bool HasPassthroughDevice();
  bool SupportsFormat(const std::string &device, AEAudioFormat &format);
  bool DeviceExist(std::string driver, const std::string& device);
  bool NeedIecPack() const { return m_needIecPack; }
  void SetKeepDtsXOnPause(bool keep) { m_keepDtsXOnPause = keep; }
  CSinkControlProtocol m_controlPort;
  CSinkDataProtocol m_dataPort;

protected:
  void Process() override;
  void StateMachine(int signal, Protocol *port, Message *msg);
  void PrintSinks(std::string& driver);
  void GetDeviceFriendlyName(const std::string& device);
  void OpenSink();
  void ReturnBuffers(bool preserve = false);
  void SetPaused(bool paused);
  void ResetStreamState();
  void SetSilenceTimer();
  bool NeedIECPacking();

  unsigned int OutputSamples(CSampleBuffer* samples, double* delaySeconds = nullptr);
  void SwapInit(CSampleBuffer* samples);

  void GenerateNoise();

  CEvent m_outMsgEvent;
  CEvent *m_inMsgEvent;
  int m_state;
  bool m_bStateMachineSelfTrigger;
  std::chrono::milliseconds m_extTimeout;
  std::chrono::minutes m_silenceTimeOut{std::chrono::minutes::zero()};
  bool m_extError;
  std::chrono::milliseconds m_extSilenceTimeout;
  bool m_extAppFocused;
  bool m_extStreaming;
  bool m_startupHold{false};
  void FailStartupHandoff();
  void PrimePcm();
  StartupRequest m_startupRequest{};
  XbmcThreads::EndTime<> m_startupDeadline;
  bool m_extPaused{false};
  bool m_pauseBridge{false};
  std::atomic<bool> m_keepDtsXOnPause{false};
  CAEQueuedAudioTracker m_queuedAudio;
  XbmcThreads::EndTime<> m_extSilenceTimer;

  CSampleBuffer m_sampleOfSilence;
  enum
  {
    CHECK_SWAP,
    NEED_CONVERT,
    NEED_BYTESWAP,
    SKIP_SWAP,
  } m_swapState;

  std::string m_deviceFriendlyName;
  std::string m_device;
  std::vector<AE::AESinkInfo> m_sinkInfoList;
  std::unique_ptr<IAESink> m_sink;
  AEAudioFormat m_sinkFormat, m_requestedFormat;
  CEngineStats *m_stats;
  float m_volume;
  int m_sinkLatency;
  std::unique_ptr<CAEBitstreamPacker> m_packer;
  struct TrueHDPause;
  std::unique_ptr<TrueHDPause> m_thdPause;
  bool PackTrueHDPauseSilence();
  void InitPauseSilence(bool formatMatched);
  void TrackPausePacket(const uint8_t* data, unsigned int size);
  bool m_needIecPack{false};
  bool m_streamNoise;

  // Codec silence that carries the passthrough sink, reopened after the display mode was
  // set, across the delayed display reset so the receiver sees a bitstream during the wait.
  // It comes from a startup prime cut short by the display loss, or from the first native
  // frame, and is used only for the same stream info. A bridge the reset keeps is credited
  // against the prime of the restarted startup by the silence it wrote after the reset, from
  // the last time the device ran dry;
  // TrueHD and bridges the reset didn't keep get no credit. The bridge runs until the reset, at most
  // max(8 s, videoscreen.delayrefreshchange + 2 s).
  bool StartBridge(unsigned int streamId);
  bool WriteBridgeBurst();
  void CloseUnkeptBridge(const char* reason);
  void StopBridge(const char* reason);
  void ClearBridgeSource()
  {
    m_bridgeSilence.clear();
    m_bridgeFrame.clear();
  }
  SinkReply MakeConfigureReply();
  static bool SameBridgeInfo(const CAEStreamInfo& a, const CAEStreamInfo& b);
  void ReturnKeptBridgeEmpty(Message* msg, CSampleBuffer* samples);
  // OpenSink() fell back to the first device instead of the requested one.
  bool m_sinkFallback{false};
  // Whether a PCM start on the device actually opened (after any fallback) is primed.
  bool m_pcmPrimeOutput{true};
  std::chrono::milliseconds m_bridgeCap{8000};
  bool m_bridgeKept{false};
  uint64_t m_bridgeFramesAtKeep{0};
  unsigned int m_bridgeCreditMs{0};
  // Engine stream whose startup the saved silence and frame came from.
  unsigned int m_bridgeStreamId{0};
  std::vector<std::vector<uint8_t>> m_bridgeSilence;
  CAEStreamInfo m_bridgeInfo;
  std::chrono::steady_clock::time_point m_bridgeSaved;
  std::chrono::steady_clock::time_point m_bridgeStart;
  bool m_bridgeActive{false};
  size_t m_bridgeIndex{0};
  uint64_t m_bridgeFrames{0};
  // First native frame of the last primed start.
  std::vector<uint8_t> m_bridgeFrame;
  CAEStreamInfo m_bridgeFrameInfo;
  std::chrono::steady_clock::time_point m_bridgeFrameSaved;
  std::vector<std::vector<uint8_t>> MakeBridgeSilence(std::string& source);

  // Early prime: codec silence saved by an earlier start carries the passthrough sink from
  // play press until the player configures the stream. A stream with the same codec, rate,
  // channels, DTS period, E-AC-3 repeat and byte order keeps the sink; any other reopens
  // it. The silence it wrote since the device last ran dry is credited against the startup
  // prime, which writes only the rest of the configured length, possibly none; after a library
  // default's silence it still writes its minimum. TrueHD gets no credit.
  bool StartEarlyPrime();
  bool WriteEarlyBurst();
  void StopEarlyPrime(const char* reason);
  void SaveEarlyCache(std::vector<std::vector<uint8_t>> silence);
  static bool SameEarlyInfo(const CAEStreamInfo& a, const CAEStreamInfo& b);
  enum class EarlyCache
  {
    NONE, //!< no key for this stream's playback
    SAVE, //!< save this start's silence under the key
    FRESH, //!< the early prime played the key's own file; keep it
  };
  EarlyCache GetEarlyCacheState() const;
  void DropEarlyFile();
  std::vector<std::vector<uint8_t>> m_earlySilence;
  std::chrono::steady_clock::time_point m_earlyStart;
  bool m_earlyActive{false};
  // Set until a CONFIGURE confirms that the stream matches.
  bool m_earlyUnconfirmed{false};
  size_t m_earlyIndex{0};
  uint64_t m_earlyFrames{0};
  unsigned int m_earlyCreditMs{0};
  // The early prime's own stream info: its cached bursts are packed with it even after a
  // matching stream replaced m_sinkFormat's.
  CAEStreamInfo m_earlyInfo;
  std::string m_earlyFile;
  // Item file a matching early prime played, until this start's cache save.
  std::string m_earlyMatchedFile;
  // Cache writes run off the sink thread; Dispose joins the last one.
  std::thread m_earlySaver;
  std::atomic<bool> m_earlySaving{false};
  AEAudioFormat m_lastConfigFormat;
};

}
