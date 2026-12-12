/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDVideoCodec.h"
#include "AMLReturnOrder.h"
#include "AMLSession.h"
#include "DVDStreamInfo.h"
#include "settings/lib/ISettingCallback.h"
#include "threads/CriticalSection.h"
#include "cores/VideoPlayer/Buffers/VideoBuffer.h"
#include "utils/BitstreamConverter.h"

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

class CAMLCodec;
struct mpeg2_sequence;
struct h264_sequence;
class CBitstreamParser;
class CBitstreamConverter;

class CDVDVideoCodecAmlogic;

class CAMLVideoBuffer : public CVideoBuffer
{
public:
  CAMLVideoBuffer(int id) : CVideoBuffer(id) {};
  void Set(std::shared_ptr<CAMLCodec> codec, int omxPts, int amlDuration,
           uint32_t bufferIndex, uint64_t generation);
  CAMLSession::Permit AcquirePresentation() const;
  void Commit(const CAMLSession::Permit& permit, const CRect& source,
              const CRect& destination, int& previousPts);
  bool Submit(const CAMLSession::Permit& permit, int& previousPts);
  bool WasSubmitted() const { return m_submitted.load(); }
  void ApplyGeometry(const CAMLSession::Permit& permit, const CRect& source,
                     const CRect& destination);
  bool Poll(const CAMLSession::Permit& permit) const;
  bool Drop();
  // Drop through the pool's ordered drain. False, leaving the obligation to
  // Return(), while an older index of the same operation is pending or another
  // drop of this pool is in progress.
  bool DropInOrder();
  bool IsInvalidated() const;
  // False for reserved-but-unused or already consumed slots, whose Drop() is a no-op.
  bool HoldsDriverIndex() const { return m_codec && m_consumption != Consumption::CONSUMED; }
  std::shared_ptr<CAMLCodec> Codec() const { return m_codec; }
  uint64_t OperationEpoch() const { return m_operationEpoch; }

  int m_omxPts{0}, m_amlDuration{0};
  uint32_t m_bufferIndex{0};

private:
  // Immutable while acquired; a pool ID is not reusable before Drop completes.
  std::shared_ptr<CAMLCodec> m_codec;
  uint64_t m_presentationGeneration{0};
  uint64_t m_operationEpoch{0};
  enum class Consumption { PENDING, CLAIMED, CONSUMED };
  std::atomic<Consumption> m_consumption{Consumption::CONSUMED};
  std::atomic<bool> m_submitted{false};

};

class CAMLVideoBufferPool : public IVideoBufferPool
{
public:
  virtual ~CAMLVideoBufferPool();

  virtual CVideoBuffer* Get() override;
  virtual void Return(int id) override;
  bool DropInOrder(CAMLVideoBuffer* buffer);
  static void ProcessReturns();
  static constexpr size_t MAX_BUFFERS = 32; // Renderer slots plus decoder/output reservations.
  // Every acquired or deferred ID holds one token, including old pools. Never
  // take a driver frame without capacity for its eventual return obligation.
  static constexpr size_t MAX_OUTSTANDING_BUFFERS = 128;

private:
  void ProcessPendingReturns();
  void DrainPendingLocked(const AML_RETURN_ORDER::Candidate* direct = nullptr);
  std::vector<AML_RETURN_ORDER::Candidate> PendingCandidates();
  bool HasPendingReturns();
  static void QueueReturns(const std::shared_ptr<CAMLVideoBufferPool>& pool);
  static std::atomic<size_t> s_outstandingBuffers;
  static std::mutex s_returnMutex;
  static bool s_processingReturns;
  static std::vector<std::shared_ptr<CAMLVideoBufferPool>> s_returnPools;
  std::set<int> m_pendingReturns;
  std::mutex m_drainMutex;
  // Bumped by every Return(), so a drainer can tell whether an ID arrived
  // while it held m_drainMutex and the returning thread skipped the drain.
  std::atomic<uint64_t> m_returnSerial{0};
  CCriticalSection m_criticalSection;
  std::vector<CAMLVideoBuffer*> m_videoBuffers;
  std::vector<int> m_freeBuffers;
};

class CSetting;

class CDVDVideoCodecAmlogic : public CDVDVideoCodec, public ISettingCallback
{
public:
  CDVDVideoCodecAmlogic(CProcessInfo &processInfo);
  virtual ~CDVDVideoCodecAmlogic();

  static std::unique_ptr<CDVDVideoCodec> Create(CProcessInfo& processInfo);
  static bool Register();

  // Required overrides
  virtual bool Open(CDVDStreamInfo &hints, CDVDCodecOptions &options) override;
  virtual bool AddData(const DemuxPacket &packet) override;
  virtual void Reset() override;
  bool LifecyclePending() const override;
  bool LifecycleFailed() const override;
  bool ContinueLifecycle() override;
  virtual VCReturn GetPicture(VideoPicture* pVideoPicture) override;
  virtual void SetSpeed(int iSpeed) override;
  virtual void SetCodecControl(int flags) override;
  void SetInputPauseAllowed(bool allowed) override { m_inputPauseAllowed = allowed; }
  void SetPrerollTarget(double target) override;
  virtual void Abort() override;
  virtual const char* GetName(void) override { return (const char*)m_pFormatName; }
  virtual bool SupportsExtention() { return true; }
  int GetDataLevel() const override;

  // ISettingCallback
  void OnSettingChanged(const std::shared_ptr<const CSetting>& setting) override;

protected:
  void            Close(void);
  void            FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts);
  //void            RemoveInfo(CDVDAmlogicInfo* info);

  std::shared_ptr<CAMLCodec> m_Codec;

  const char     *m_pFormatName;
  VideoPicture m_videobuffer;
  bool            m_opened;
  int             m_codecControlFlags;
  CDVDStreamInfo  m_hints;
  double          m_framerate;
  int             m_video_rate;
  float           m_aspect_ratio;
  mpeg2_sequence *m_mpeg2_sequence;
  double          m_mpeg2_sequence_pts;
  h264_sequence  *m_h264_sequence;
  double          m_h264_sequence_pts;
  bool            m_has_keyframe;
  uint64_t        m_hdrPrearm = 0;
  bool            m_countedOpen = false;

  CBitstreamParser *m_bitparser;
  std::unique_ptr<CBitstreamConverter> m_bitstream;
private:
  void ResetDecoder(bool holdVideo);
  void FinishReset();
  bool AddPreparedInput(const DemuxPacket* packet);
  struct PendingInput
  {
    const DemuxPacket* packet; // null for a queued BL submitted on its own
    uint8_t* data;
    uint32_t size;
    bool queuedLayer;
    double dts;
    double pts;
  };
  std::optional<PendingInput> m_pendingInput;
  bool m_inputPauseAllowed{false};
  bool m_resetCleanupPending{false};
  void UpdateAppendCMv40SettingCache();
  int GetCMv40DisplayPeakNits() const;
  void UpdateStripCMv40SettingCache();
  void UpdateLevel5OverrideSettingCache();
  void ApplyDynamicDoViSettings();

  std::shared_ptr<CAMLVideoBufferPool> m_videoBufferPool;
  static std::atomic<bool> m_InstanceGuard;

  struct LayerPacket
  {
    uint8_t* data;
    uint32_t size;
    double pairDts;
    double dts;
    double pts;
    double pairPts{DVD_NOPTS_VALUE};
  };
  std::list<LayerPacket> m_baseLayers;
  std::list<LayerPacket> m_enhancements;
  size_t m_packagesBytes{0};
  double m_layerDtsOffset{0}; // EL minus BL, for matching only

  void PopLayer(bool enhancement);
  bool AddLayer(const DemuxPacket& packet);
  bool SubmitBase(const DemuxPacket* packet = nullptr);
  bool SubmitLayer(const DemuxPacket* packet, double dts, double pts, bool queued);

  std::atomic<StreamHdrType> m_originalSourceHdrType{StreamHdrType::HDR_TYPE_NONE};
  std::atomic<int> m_appendCMv40ModeSetting{static_cast<int>(DOVICMv40Mode::CMV40_NONE)};
  DOVICMv40Mode m_appendCMv40ModeApplied{DOVICMv40Mode::CMV40_NONE};
  std::atomic<bool> m_stripCMv40Setting{false};
  bool m_stripCMv40Applied{false};
  // CMv4 policy inputs cached on the settings thread and applied on the
  // decode thread. Display peak serves Smart and source Auto; headroom
  // serves Smart and trigger selects source Auto's display/fixed threshold.
  std::atomic<int> m_smartDisplayNits{0};
  std::atomic<bool> m_smartUseConfiguredPeak{false};
  std::atomic<int> m_smartThresholdPct{20};
  std::atomic<int> m_cmv40AutoTriggerSetting{0};
  // L5 active-area override. Active is tracked separately from values so
  // "0,0,0,0" (a legitimate override meaning "treat the stream as having no
  // bars") is distinguished from "no override set" (empty string). Values
  // packed: [63:48]=top [47:32]=bottom [31:16]=left [15:0]=right. Two atomics
  // is racy across reads, but the worst case is one frame of mixed state
  // (invisible) — and the alternative of compressing both into one uint64
  // would require sub-16-bit offsets.
  std::atomic<bool> m_level5OverrideActiveSetting{false};
  std::atomic<uint64_t> m_level5OverrideValuesSetting{0};
  bool m_level5OverrideActiveApplied{false};
  uint64_t m_level5OverrideValuesApplied{0};
  bool m_settingsCallbackRegistered{false};
};
