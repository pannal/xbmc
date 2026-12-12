/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <math.h>
#include <thread>

#include "DVDCodecs/DVDFactoryCodec.h"
#include "utils/MemUtils.h"
#include "DVDVideoCodecAmlogic.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "DVDStreamInfo.h"
#include "AMLCodec.h"
#include "ServiceBroker.h"
#include "utils/AMLDisplayPeak.h"
#include "utils/AMLUtils.h"
#include "utils/log.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "settings/lib/Setting.h"
#include "settings/lib/SettingsManager.h"
#include "threads/Thread.h"
#include "windowing/GraphicContext.h"
#include "windowing/Resolution.h"
#include "windowing/WinSystem.h"

#define __MODULE_NAME__ "DVDVideoCodecAmlogic"

// Opened codec instances; another one is still open during an in-stream codec change.
static std::atomic<int> s_openCodecs{0};

// HDR10+ displays skip pre-arm. An unreadable capability skips it too.
static bool prearm_hdr10plus_display()
{
  try
  {
    return aml_display_support_hdr10plus();
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGWARNING, "{}: hdr_cap unreadable, no HDR10 pre-arm: {}", __MODULE_NAME__,
              e.what());
    return true;
  }
}

// Whether playback is expected to keep the current output mode. A later refresh-rate or
// resolution switch cancels a pre-arm, so skip it when the target is different or unknown.
static bool prearm_output_mode_kept(const CDVDStreamInfo& hints)
{
  if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
          CSettings::SETTING_VIDEOPLAYER_ADJUSTREFRESHRATE) == ADJUST_REFRESHRATE_OFF)
    return true;
  if (hints.fpsrate <= 0 || hints.fpsscale <= 0 || hints.width <= 0 || hints.height <= 0)
    return false;
  const auto winSystem = CServiceBroker::GetWinSystem();
  if (!winSystem)
    return false;
  const RESOLUTION current = winSystem->GetGfxContext().GetVideoResolution();
  if (current == RES_INVALID)
    return false;
  const float fps = static_cast<float>(hints.fpsrate) / static_cast<float>(hints.fpsscale);
  return CResolutionUtils::ChooseBestResolution(fps, hints.width, hints.height,
                                                !hints.stereo_mode.empty()) == current;
}

CAMLVideoBufferPool::~CAMLVideoBufferPool()
{
  CLog::Log(LOGDEBUG, "CAMLVideoBufferPool::~CAMLVideoBufferPool: Deleting {:d} buffers", static_cast<unsigned int>(m_videoBuffers.size()) );
  for (auto buffer : m_videoBuffers)
    delete buffer;
}

CVideoBuffer* CAMLVideoBufferPool::Get()
{
  size_t outstanding = s_outstandingBuffers.load();
  do
  {
    if (outstanding >= MAX_OUTSTANDING_BUFFERS)
      return nullptr;
  } while (!s_outstandingBuffers.compare_exchange_weak(outstanding, outstanding + 1));

  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  if (m_freeBuffers.empty())
  {
    if (m_videoBuffers.size() >= MAX_BUFFERS)
    {
      --s_outstandingBuffers;
      return nullptr;
    }
    m_freeBuffers.push_back(m_videoBuffers.size());
    m_videoBuffers.push_back(new CAMLVideoBuffer(static_cast<int>(m_videoBuffers.size())));
  }
  int bufferIdx(m_freeBuffers.back());
  m_freeBuffers.pop_back();

  m_videoBuffers[bufferIdx]->Acquire(shared_from_this());

  return m_videoBuffers[bufferIdx];
}

void CAMLVideoBuffer::Set(std::shared_ptr<CAMLCodec> codec, int omxPts, int amlDuration,
                          uint32_t bufferIndex, uint64_t generation)
{
  m_codec = std::move(codec);
  m_omxPts = omxPts;
  m_amlDuration = amlDuration;
  m_bufferIndex = bufferIndex;
  m_presentationGeneration = generation;
  m_operationEpoch = m_codec->GetOperationEpoch();
  m_submitted = false;
  m_consumption = Consumption::PENDING;
}

CAMLSession::Permit CAMLVideoBuffer::AcquirePresentation() const
{
  return m_codec ? m_codec->AcquirePresentation(m_operationEpoch) : CAMLSession::Permit{};
}

void CAMLVideoBuffer::Commit(const CAMLSession::Permit& permit, const CRect& source,
                            const CRect& destination, int& previousPts)
{
  // Duplicate PTS deliberately leaves the return pending for a later discard.
  // The permit was acquired before claim and remains alive through caller Poll.
  if (!m_codec || !m_codec->IsPresentationPermit(permit, m_operationEpoch) ||
      permit.IsRetirement() || permit.IsControl() || previousPts == m_omxPts)
    return;
  Consumption expected = Consumption::PENDING;
  if (!m_consumption.compare_exchange_strong(expected, Consumption::CLAIMED))
    return;
  m_codec->ReleaseFrame(m_bufferIndex, m_presentationGeneration, permit);
  m_codec->SetVideoRect(source, destination, m_presentationGeneration, permit);
  m_submitted = true;
  m_consumption = Consumption::CONSUMED;
  previousPts = m_omxPts; // Consume even if QBUF failed, as before.
}

bool CAMLVideoBuffer::Submit(const CAMLSession::Permit& permit, int& previousPts)
{
  // A duplicate stays pending for discard. An attempted QBUF, even a failed
  // one, consumes the return obligation before a main-control continuation.
  if (!m_codec || !m_codec->IsPresentationPermit(permit, m_operationEpoch) ||
      permit.IsRetirement() || permit.IsControl() || previousPts == m_omxPts)
    return false;
  Consumption expected = Consumption::PENDING;
  if (!m_consumption.compare_exchange_strong(expected, Consumption::CLAIMED))
    return false;
  m_codec->ReleaseFrame(m_bufferIndex, m_presentationGeneration, permit);
  m_submitted = true;
  m_consumption = Consumption::CONSUMED;
  previousPts = m_omxPts;
  return true;
}

void CAMLVideoBuffer::ApplyGeometry(const CAMLSession::Permit& permit, const CRect& source,
                                   const CRect& destination)
{
  if (m_codec && WasSubmitted() && !permit.IsRetirement() &&
      m_codec->IsPresentationPermit(permit, m_operationEpoch))
    m_codec->SetVideoRect(source, destination, m_presentationGeneration, permit);
}

bool CAMLVideoBuffer::Poll(const CAMLSession::Permit& permit) const
{
  return m_codec && m_codec->PollFrame(permit) != 0;
}

bool CAMLVideoBuffer::Drop()
{
  if (!m_codec || m_consumption == Consumption::CONSUMED)
    return true;
  auto permit = m_codec->AcquirePresentation(m_operationEpoch, true);
  if (permit)
  {
    Consumption expected = Consumption::PENDING;
    if (m_consumption.compare_exchange_strong(expected, Consumption::CLAIMED))
    {
      m_codec->ReleaseFrame(m_bufferIndex, m_presentationGeneration, permit, true);
      m_consumption = Consumption::CONSUMED;
      return true;
    }
    return expected == Consumption::CONSUMED;
  }
  if (m_codec->IsOperationInvalidated(m_operationEpoch))
  {
    // Only decoder mutation owns tombstoning an old driver index. A display
    // fence preserves both the index and the pool capacity until valid return.
    m_consumption = Consumption::CONSUMED;
    return true;
  }
  return false;
}

bool CAMLVideoBuffer::DropInOrder()
{
  if (const auto pool = std::static_pointer_cast<CAMLVideoBufferPool>(m_pool))
    return pool->DropInOrder(this);
  return Drop();
}

bool CAMLVideoBuffer::IsInvalidated() const
{
  return m_codec && m_codec->IsOperationInvalidated(m_operationEpoch);
}

std::atomic<size_t> CAMLVideoBufferPool::s_outstandingBuffers{0};
std::mutex CAMLVideoBufferPool::s_returnMutex;
bool CAMLVideoBufferPool::s_processingReturns{false};
std::vector<std::shared_ptr<CAMLVideoBufferPool>> CAMLVideoBufferPool::s_returnPools;

/*
 * amlvideo publishes every older pending V4L index of the decoder when a newer
 * one is queued, so dropping out of order shows those frames. Every drop QBUF
 * of this pool (Return, the return pump, renderer release and presenter
 * retirement) runs under m_drainMutex and picks the oldest pending index of
 * its decoder operation. Indices still held by the renderer or presenter are
 * not pending here, and presentation QBUFs are not ordered against drops.
 */
void CAMLVideoBufferPool::Return(int id)
{
  {
    std::unique_lock<CCriticalSection> lock(m_criticalSection);
    m_pendingReturns.insert(id);
  }
  ++m_returnSerial;
  ProcessPendingReturns();
  if (HasPendingReturns())
    QueueReturns(std::static_pointer_cast<CAMLVideoBufferPool>(shared_from_this()));
}

bool CAMLVideoBufferPool::DropInOrder(CAMLVideoBuffer* buffer)
{
  // Wait for a concurrent drain rather than refusing: a refusal would let the
  // presenter drop a newer frame first. A drainer only waits for the codec
  // session and presentation locks inside Drop(); the callers (renderer
  // release, presenter retirement) never hold those while dropping.
  bool dropped;
  uint64_t serial;
  {
    std::unique_lock<std::mutex> drain(m_drainMutex);
    serial = m_returnSerial;
    const bool ordered = buffer->HoldsDriverIndex() && !buffer->IsInvalidated();
    const AML_RETURN_ORDER::Candidate direct{AML_RETURN_ORDER::DIRECT_DROP,
                                             {buffer->Codec().get(), buffer->OperationEpoch()},
                                             buffer->m_bufferIndex,
                                             false};
    // Settle older pending returns now instead of waiting for the app-loop
    // pump; newer ones of this operation wait for this drop. Only a fenced or
    // blocked older return still holds this one back.
    DrainPendingLocked(ordered ? &direct : nullptr);
    if (ordered &&
        AML_RETURN_ORDER::HasOlderPending(PendingCandidates(), direct.group, direct.bufferIndex))
      dropped = false;
    else
      dropped = buffer->Drop();
  }
  // Newer returns held back for this drop may go now.
  if (dropped || m_returnSerial != serial)
    ProcessPendingReturns();
  return dropped;
}

void CAMLVideoBufferPool::QueueReturns(const std::shared_ptr<CAMLVideoBufferPool>& pool)
{
  // One retained entry per bounded pool. It is external to the codec/session,
  // avoiding a session -> callback -> pool -> codec ownership cycle.
  std::lock_guard<std::mutex> lock(s_returnMutex);
  // A concurrent pump may have settled the ID before this enqueue. Do not
  // enqueue an empty pool. Settled entries in the active pump are pruned below.
  if (pool->HasPendingReturns() &&
      std::find(s_returnPools.begin(), s_returnPools.end(), pool) == s_returnPools.end())
    s_returnPools.push_back(pool);
}

bool CAMLVideoBufferPool::HasPendingReturns()
{
  std::unique_lock<CCriticalSection> lock(m_criticalSection);
  return !m_pendingReturns.empty();
}

std::vector<AML_RETURN_ORDER::Candidate> CAMLVideoBufferPool::PendingCandidates()
{
  // Caller holds m_drainMutex: only a drainer erases pending IDs, so the
  // buffers stay acquired and their fields immutable outside the pool lock.
  std::vector<std::pair<int, CAMLVideoBuffer*>> pending;
  {
    std::unique_lock<CCriticalSection> lock(m_criticalSection);
    pending.reserve(m_pendingReturns.size());
    for (int id : m_pendingReturns)
      pending.emplace_back(id, m_videoBuffers[id]);
  }
  std::vector<AML_RETURN_ORDER::Candidate> candidates;
  candidates.reserve(pending.size());
  for (const auto& [id, buffer] : pending)
  {
    const bool settled = !buffer->HoldsDriverIndex() || buffer->IsInvalidated();
    candidates.push_back({id,
                          {buffer->Codec().get(), buffer->OperationEpoch()},
                          buffer->m_bufferIndex,
                          settled});
  }
  return candidates;
}

void CAMLVideoBufferPool::ProcessPendingReturns()
{
  // Return() can run on any thread, so don't wait for a concurrent drain. The
  // holder retries after unlocking if an ID arrived meanwhile; only IDs held
  // back by a fence are left for the app-loop pump.
  while (true)
  {
    const uint64_t serial = m_returnSerial;
    {
      std::unique_lock<std::mutex> drain(m_drainMutex, std::try_to_lock);
      if (!drain.owns_lock())
        return;
      DrainPendingLocked();
    }
    if (m_returnSerial == serial)
      return;
  }
}

void CAMLVideoBufferPool::DrainPendingLocked(const AML_RETURN_ORDER::Candidate* direct)
{
  // Caller holds m_drainMutex. Pool slot IDs are recycled and unrelated to decode order. Select afresh
  // each time, since returns may arrive during the drain.
  std::vector<AML_RETURN_ORDER::Group> blocked;
  while (true)
  {
    auto candidates = PendingCandidates();
    if (direct)
      candidates.push_back(*direct);
    const int next = AML_RETURN_ORDER::SelectNext(candidates, blocked);
    if (next < 0)
      return;
    const AML_RETURN_ORDER::Candidate& candidate = candidates[next];
    if (candidate.id == AML_RETURN_ORDER::DIRECT_DROP)
    {
      blocked.push_back(candidate.group);
      continue;
    }
    CAMLVideoBuffer* buffer;
    {
      std::unique_lock<CCriticalSection> lock(m_criticalSection);
      buffer = m_videoBuffers[candidate.id];
    }
    // Capacity cannot be republished until QBUF or actual epoch invalidation.
    // Newer indices of the same operation wait; other operations continue.
    if (!buffer->Drop())
    {
      blocked.push_back(candidate.group);
      continue;
    }
    std::unique_lock<CCriticalSection> lock(m_criticalSection);
    if (m_pendingReturns.erase(candidate.id))
    {
      m_freeBuffers.push_back(candidate.id);
      --s_outstandingBuffers;
    }
  }
}

void CAMLVideoBufferPool::ProcessReturns()
{
  std::vector<std::shared_ptr<CAMLVideoBufferPool>> pools;
  {
    std::lock_guard<std::mutex> lock(s_returnMutex);
    if (s_processingReturns)
      return;
    s_processingReturns = true;
    pools = s_returnPools;
  }
  for (const auto& pool : pools)
    pool->ProcessPendingReturns();
  std::lock_guard<std::mutex> lock(s_returnMutex);
  s_returnPools.erase(std::remove_if(s_returnPools.begin(), s_returnPools.end(),
                                     [](const auto& pool) { return !pool->HasPendingReturns(); }),
                      s_returnPools.end());
  s_processingReturns = false;
}

CDVDVideoCodecAmlogic::CDVDVideoCodecAmlogic(CProcessInfo &processInfo)
  : CDVDVideoCodec(processInfo)
  , m_pFormatName("amcodec")
  , m_opened(false)
  , m_codecControlFlags(0)
  , m_framerate(0.0)
  , m_video_rate(0)
  , m_mpeg2_sequence(NULL)
  , m_h264_sequence(NULL)
  , m_has_keyframe(false)
  , m_bitparser(NULL)
{
  if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
  {
    if (const auto settings = settingsComponent->GetSettings())
    {
      settings->RegisterCallback(this, {
        CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_SMART_THRESHOLD,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_STRIP,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_OVERRIDE,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT,
        CSettings::SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID
      });
      m_settingsCallbackRegistered = true;
    }
  }
  UpdateAppendCMv40SettingCache();
  UpdateStripCMv40SettingCache();
  UpdateLevel5OverrideSettingCache();
}

CDVDVideoCodecAmlogic::~CDVDVideoCodecAmlogic()
{
  if (m_settingsCallbackRegistered)
  {
    if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
    {
      if (const auto settings = settingsComponent->GetSettings())
      {
        auto receipt = settings->GetSettingsManager()->RevokeCallback(this);
        // Before native admission and outside setting/decoder/pool locks: the
        // cache callbacks read settings and publish atomics without needing the
        // closing thread to make progress.
        while (receipt && !receipt->Drained())
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    }
  }
  Close();
}

void CDVDVideoCodecAmlogic::UpdateAppendCMv40SettingCache()
{
  if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
  {
    if (const auto settings = settingsComponent->GetSettings())
    {
      // Native player-led CMv4 requires the cached new-backend capability. Read settings
      // here and publish inputs before the mode; converter calls stay on the
      // decode thread, outside the settings callback and its locks.
      int cmv40 = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND);
      const int type = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
      const bool playerLed = type == DV_TYPE_PLAYER_LED_LLDV ||
                             type == DV_TYPE_PLAYER_LED_HDR || type == DV_TYPE_PLAYER_LED_HDR2;
      const int output = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
      const bool sdrNewBackend =
          (output == DOLBY_VISION_OUTPUT_MODE_SDR10 || output == DOLBY_VISION_OUTPUT_MODE_SDR8) &&
          settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
          aml_dv_sdr_new_backend_type_ok(type) && aml_dv_new_sdr_route_available();
      const bool nativeOutput = output == DOLBY_VISION_OUTPUT_MODE_IPT ||
                                output == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL || sdrNewBackend;
      const bool metadataOutput = type == DV_TYPE_DISPLAY_LED ||
                                  (playerLed && nativeOutput && aml_dv_new_backend_available());
      if (!metadataOutput || m_originalSourceHdrType.load() != StreamHdrType::HDR_TYPE_DOLBYVISION ||
          settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE) == DV_MODE_OFF ||
          settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) != 0)
        cmv40 = 0;
      // The SDR route tone maps to the VS10 SDR target (100 nits), not to the sink's VSVDB.
      m_smartDisplayNits.store(
          sdrNewBackend ? 100 : settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM));
      m_smartUseConfiguredPeak.store(
          sdrNewBackend || settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT) ||
          settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID));
      m_smartThresholdPct.store(settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_SMART_THRESHOLD));
      m_cmv40AutoTriggerSetting.store(settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER));
      m_appendCMv40ModeSetting.store(cmv40);
    }
  }
}

void CDVDVideoCodecAmlogic::UpdateStripCMv40SettingCache()
{
  if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
  {
    if (const auto settings = settingsComponent->GetSettings())
    {
      // Strip has the same native-output gate as append. On supported
      // player-led paths the newer local engine consumes this metadata.
      bool strip = settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_STRIP);
      const int type = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE);
      const bool playerLed = type == DV_TYPE_PLAYER_LED_LLDV ||
                             type == DV_TYPE_PLAYER_LED_HDR || type == DV_TYPE_PLAYER_LED_HDR2;
      const int output = settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV);
      const bool sdrNewBackend =
          (output == DOLBY_VISION_OUTPUT_MODE_SDR10 || output == DOLBY_VISION_OUTPUT_MODE_SDR8) &&
          settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND) &&
          aml_dv_sdr_new_backend_type_ok(type) && aml_dv_new_sdr_route_available();
      const bool nativeOutput = output == DOLBY_VISION_OUTPUT_MODE_IPT ||
                                output == DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL || sdrNewBackend;
      const bool metadataOutput = type == DV_TYPE_DISPLAY_LED ||
                                  (playerLed && nativeOutput && aml_dv_new_backend_available());
      if (!metadataOutput || m_originalSourceHdrType.load() != StreamHdrType::HDR_TYPE_DOLBYVISION ||
          settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE) == DV_MODE_OFF ||
          settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR) != 0)
        strip = false;
      m_stripCMv40Setting.store(strip);
    }
  }
}

void CDVDVideoCodecAmlogic::UpdateLevel5OverrideSettingCache()
{
  bool active = false;
  uint64_t packed = 0;
  if (const auto settingsComponent = CServiceBroker::GetSettingsComponent())
  {
    if (const auto settings = settingsComponent->GetSettings())
    {
      const std::string value =
          settings->GetString(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_OVERRIDE);
      if (!value.empty())
      {
        // Format: "top,bottom,left,right" — unsigned ints, RPU active-area
        // space. Any successful parse counts as "active" (including 0,0,0,0
        // which is the legitimate "treat stream as having no bars" override).
        // Malformed / out-of-range silently dropped — the helper addon is
        // the only writer and validates input there.
        unsigned int t = 0, b = 0, l = 0, r = 0;
        if (std::sscanf(value.c_str(), "%u,%u,%u,%u", &t, &b, &l, &r) == 4 &&
            t <= 0xFFFF && b <= 0xFFFF && l <= 0xFFFF && r <= 0xFFFF)
        {
          active = true;
          packed = (static_cast<uint64_t>(t) << 48) |
                   (static_cast<uint64_t>(b) << 32) |
                   (static_cast<uint64_t>(l) << 16) |
                   static_cast<uint64_t>(r);
        }
      }
    }
  }
  m_level5OverrideActiveSetting.store(active);
  m_level5OverrideValuesSetting.store(packed);
}

void CDVDVideoCodecAmlogic::OnSettingChanged(const std::shared_ptr<const CSetting>& setting)
{
  const auto& id = setting->GetId();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_APPEND ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_SMART_THRESHOLD ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_AUTO_TRIGGER ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_MAX_LUM ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VSVDB_INJECT ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID)
    UpdateAppendCMv40SettingCache();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_CMV40_STRIP ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_SDR_NEW_BACKEND ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_MODE ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_DV ||
      id == CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)
    UpdateStripCMv40SettingCache();
  if (id == CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5_OVERRIDE)
    UpdateLevel5OverrideSettingCache();
}

int CDVDVideoCodecAmlogic::GetCMv40DisplayPeakNits() const
{
  // Auto (source peak) retains its configured VSVDB target. Only Smart uses
  // current sink capabilities, unless the user explicitly overrides the target.
  const int configuredNits = m_smartDisplayNits.load();
  if (m_appendCMv40ModeSetting.load() == CMV40_SMART)
    return AML::DisplayPeak::Resolve(m_smartUseConfiguredPeak.load(), configuredNits);
  return configuredNits;
}

void CDVDVideoCodecAmlogic::ApplyDynamicDoViSettings()
{
  if (!m_bitstream) return;
  const auto mode = static_cast<DOVICMv40Mode>(m_appendCMv40ModeSetting.load());
  // Inputs can change while the mode stays the same. The setters invalidate
  // the identical-RPU cache only on changes, without steady-state logging.
  m_bitstream->SetSmartBypassDisplayNits(GetCMv40DisplayPeakNits());
  m_bitstream->SetSmartBypassThresholdPct(m_smartThresholdPct.load());
  m_bitstream->SetCMv40AutoTrigger(m_cmv40AutoTriggerSetting.load());
  if (mode != m_appendCMv40ModeApplied)
  {
    m_bitstream->SetAppendCMv40(mode);
    m_appendCMv40ModeApplied = mode;
    CLog::Log(LOGINFO, "{}::{} - CMv4.0 append mode changed to {}", __MODULE_NAME__, __FUNCTION__, static_cast<int>(mode));
  }

  const bool strip = m_stripCMv40Setting.load();
  if (strip != m_stripCMv40Applied)
  {
    m_bitstream->SetStripCMv40(strip);
    m_stripCMv40Applied = strip;
    CLog::Log(LOGINFO, "{}::{} - CMv4.0 strip-to-CMv2.9 changed to {}", __MODULE_NAME__, __FUNCTION__, strip);
  }

  const bool active = m_level5OverrideActiveSetting.load();
  const uint64_t packed = m_level5OverrideValuesSetting.load();
  if (active != m_level5OverrideActiveApplied || packed != m_level5OverrideValuesApplied)
  {
    const uint16_t top    = static_cast<uint16_t>((packed >> 48) & 0xFFFF);
    const uint16_t bottom = static_cast<uint16_t>((packed >> 32) & 0xFFFF);
    const uint16_t left   = static_cast<uint16_t>((packed >> 16) & 0xFFFF);
    const uint16_t right  = static_cast<uint16_t>(packed & 0xFFFF);
    m_bitstream->SetLevel5Override(active, top, bottom, left, right);
    m_level5OverrideActiveApplied = active;
    m_level5OverrideValuesApplied = packed;
    CLog::Log(LOGINFO, "{}::{} - L5 override changed to active={} t={} b={} l={} r={}",
              __MODULE_NAME__, __FUNCTION__, active, top, bottom, left, right);
  }
}

std::unique_ptr<CDVDVideoCodec> CDVDVideoCodecAmlogic::Create(CProcessInfo& processInfo)
{
  return std::make_unique<CDVDVideoCodecAmlogic>(processInfo);
}

bool CDVDVideoCodecAmlogic::Register()
{
  CDVDFactoryCodec::RegisterHWVideoCodec("amlogic_dec", CDVDVideoCodecAmlogic::Create);
  return true;
}

bool CDVDVideoCodecAmlogic::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)
{
  if (!CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(CSettings::SETTING_VIDEOPLAYER_USEAMCODEC))
    return false;
  if ((hints.stills && hints.fpsrate == 0) || hints.width == 0)
    return false;

  // close open decoder if necessary
  if (m_opened)
    Close();

  m_hints = hints;
  m_hints.pClock = hints.pClock;
  m_originalSourceHdrType.store(hints.hdrType);
  DOVIMode convertDovi = DOVIMode::MODE_NONE;
  UpdateAppendCMv40SettingCache();
  UpdateStripCMv40SettingCache();

  CLog::Log(LOGDEBUG, "{}::{} - codec {:d} profile:{:d} extra_size:{:d} fps:{:d}/{:d}",
    __MODULE_NAME__, __FUNCTION__, m_hints.codec, m_hints.profile, m_hints.extradata.GetSize(), m_hints.fpsrate, m_hints.fpsscale);

  switch(m_hints.codec)
  {
    case AV_CODEC_ID_MJPEG:
      m_pFormatName = "am-mjpeg";
      break;
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG2))
        goto FAIL;

      switch(m_hints.profile)
      {
        case AV_PROFILE_MPEG2_422:
          CLog::Log(LOGDEBUG, "{}: MPEG2 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 720 || m_hints.width == 544 || m_hints.width == 480) && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      m_mpeg2_sequence_pts = 0;
      m_mpeg2_sequence = new mpeg2_sequence;
      m_mpeg2_sequence->width  = m_hints.width;
      m_mpeg2_sequence->height = m_hints.height;
      m_mpeg2_sequence->ratio  = m_hints.aspect;
      m_mpeg2_sequence->fps_rate  = m_hints.fpsrate;
      m_mpeg2_sequence->fps_scale  = m_hints.fpsscale;
      m_pFormatName = "am-mpeg2";
      break;
    case AV_CODEC_ID_H264:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::h264 size check failed {:d}",CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECH264));
        goto FAIL;
      }
      switch(hints.profile)
      {
        case AV_PROFILE_H264_HIGH_10:
        case AV_PROFILE_H264_HIGH_10_INTRA:
        case AV_PROFILE_H264_HIGH_422:
        case AV_PROFILE_H264_HIGH_422_INTRA:
        case AV_PROFILE_H264_HIGH_444_PREDICTIVE:
        case AV_PROFILE_H264_HIGH_444_INTRA:
        case AV_PROFILE_H264_CAVLC_444:
          CLog::Log(LOGDEBUG, "{}: H264 unsupported hints.profile({:d})", __MODULE_NAME__, m_hints.profile);
          goto FAIL;
      }
      if ((aml_support_h264_4k2k() == AML_NO_H264_4K2K) && ((m_hints.width > 1920) || (m_hints.height > 1088)))
      {
        CLog::Log(LOGDEBUG, "{}::{} - 4K H264 is supported only on Amlogic S802 and S812 chips or newer", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }

      if (m_hints.aspect == 0.0)
      {
        m_h264_sequence_pts = 0;
        m_h264_sequence = new h264_sequence;
        m_h264_sequence->width  = m_hints.width;
        m_h264_sequence->height = m_hints.height;
        m_h264_sequence->ratio  = m_hints.aspect;
      }

      if (m_hints.codec_tag == MKTAG('M', 'V', 'C', '1'))
        m_pFormatName = "am-h264mvc";
      else
        m_pFormatName = "am-h264";
      // convert h264-avcC to h264-annex-b as h264-avcC
      // under streamers can have issues when seeking.
      if (m_hints.extradata && m_hints.extradata.GetData()[0] == 1)
      {
        m_bitstream = std::make_unique<CBitstreamConverter>(m_hints);
        m_bitstream->Open(true);
        m_bitstream->ResetStartDecode();
        // make sure we do not leak the existing m_hints.extradata
        m_hints.extradata = {};
        m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
        memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      }
      else
      {
        m_bitparser = new CBitstreamParser();
        m_bitparser->Open();
      }

      // if we have SD PAL content assume it is widescreen
      // correct aspect ratio will be detected later anyway
      if (m_hints.width == 720 && m_hints.height == 576 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;

      // assume widescreen for "HD Lite" channels
      // correct aspect ratio will be detected later anyway
      if ((m_hints.width == 1440 || m_hints.width ==1280) && m_hints.height == 1080 && m_hints.aspect == 0.0)
          m_hints.aspect = 16.0 / 9.0;;

      break;
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(CSettings::SETTING_VIDEOPLAYER_USEAMCODECMPEG4))
        goto FAIL;
      m_pFormatName = "am-mpeg4";
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
      // amcodec can't handle h263
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support H263", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
//    case AV_CODEC_ID_FLV1:
//      m_pFormatName = "am-flv1";
//      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      // m_pFormatName = "am-rv";
      // rmvb is not handled well by amcodec
      CLog::Log(LOGDEBUG, "{}::{} - amcodec does not support RMVB", __MODULE_NAME__, __FUNCTION__);
      goto FAIL;
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      if (m_hints.width <= CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
        CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1))
      {
        if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
          CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1) != 9998)
        {
          CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::vc1 {:d} disabled by user",
            CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
            CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1));
          goto FAIL;
        }
        else if (m_hints.fpsrate <= 24000)
        {
          CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::vc1 {:d} disabled by user",
            CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
            CSettings::SETTING_VIDEOPLAYER_USEAMCODECVC1));
          goto FAIL;
        }
      }

      switch(m_hints.codec)
      {
        case AV_CODEC_ID_VC1:
          m_pFormatName = "am-vc1";
          break;
        case AV_CODEC_ID_WMV3:
          m_pFormatName = "am-wmv3";
          break;
        default:
          goto FAIL;
      }
      break;
    case AV_CODEC_ID_AVS:
    case AV_CODEC_ID_CAVS:
      m_pFormatName = "am-avs";
      break;
    case AV_CODEC_ID_VP9:
      if (!aml_support_vp9())
      {
        CLog::Log(LOGDEBUG, "{}::{} - VP9 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-vp9";
      break;
    case AV_CODEC_ID_AV1:
      if (!aml_support_av1())
      {
        CLog::Log(LOGDEBUG, "{}::{} - AV1 hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-av1";
      break;
    case AV_CODEC_ID_HEVC:
      if (aml_support_hevc()) {
        if (!aml_support_hevc_8k4k() && ((m_hints.width > 4096) || (m_hints.height > 2176)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 8K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        } else if (!aml_support_hevc_4k2k() && ((m_hints.width > 1920) || (m_hints.height > 1088)))
        {
          CLog::Log(LOGDEBUG, "{}::{} - 4K HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
          goto FAIL;
        }
      } else {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      if ((hints.profile == AV_PROFILE_HEVC_MAIN_10) && !aml_support_hevc_10bit())
      {
        CLog::Log(LOGDEBUG, "{}::{} - HEVC 10-bit hardward decoder is not supported on current platform", __MODULE_NAME__, __FUNCTION__);
        goto FAIL;
      }
      m_pFormatName = "am-h265";
      m_bitstream = std::make_unique<CBitstreamConverter>(m_hints);
      m_bitstream->Open(true);

      // check for hevc-hvcC and convert to h265-annex-b - and DV is on.
      if (m_hints.extradata && !m_hints.cryptoSession && m_bitstream && (aml_dv_mode() != DV_MODE_OFF))
      {
        auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
        
        bool dualPriorityHdr10Plus = (settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_DUAL_PRIORITY) == 1);
        
        if (m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
        {
          auto cmv40Mode = static_cast<DOVICMv40Mode>(m_appendCMv40ModeSetting.load());
          if (cmv40Mode != DOVICMv40Mode::CMV40_NONE)
          {
            CLog::Log(LOGINFO, "{}::{} - DV HEVC bitstream - CMv4.0 append mode: {}",
                      __MODULE_NAME__, __FUNCTION__, static_cast<int>(cmv40Mode));
            m_bitstream->SetSmartBypassDisplayNits(GetCMv40DisplayPeakNits());
            m_bitstream->SetSmartBypassThresholdPct(m_smartThresholdPct.load());
            m_bitstream->SetCMv40AutoTrigger(m_cmv40AutoTriggerSetting.load());
            m_bitstream->SetAppendCMv40(cmv40Mode);
          }
          m_appendCMv40ModeApplied = cmv40Mode;

          const bool stripCMv40 = m_stripCMv40Setting.load();
          if (stripCMv40)
          {
            CLog::Log(LOGINFO, "{}::{} - DV HEVC bitstream - CMv4.0 strip-to-CMv2.9 enabled",
                      __MODULE_NAME__, __FUNCTION__);
            m_bitstream->SetStripCMv40(true);
          }
          m_stripCMv40Applied = stripCMv40;

          if (dualPriorityHdr10Plus)
          {
            CLog::Log(LOGINFO, "{}::{} - DV HEVC bitstream - if stream also contains HDR10+, native HDR10+ has priority.",
                      __MODULE_NAME__, __FUNCTION__);
            m_bitstream->SetDualPriorityHdr10Plus(true);
          } 
          else if (settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT)) 
          {
            bool preferConvertHdr10Plus = settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PREFER_CONVERT);
            m_bitstream->SetPreferCovertHdr10Plus(preferConvertHdr10Plus);

            if (preferConvertHdr10Plus) 
              CLog::Log(LOGINFO, "{}::{} - DV HEVC bitstream - if stream also contains HDR10+, conversion will be prefered over original Dolby Vision.",
                        __MODULE_NAME__, __FUNCTION__);
          }

          if (m_hints.dovi.dv_profile == 7) 
          {
            convertDovi = static_cast<DOVIMode>(settings->GetInt(CSettings::SETTING_VIDEOPLAYER_CONVERTDOVI));
            if (convertDovi)
            {
              CLog::Log(LOGINFO, "{}::{} - DV HEVC bitstream - user chooses to convert to mode [{:d}]",
                        __MODULE_NAME__, __FUNCTION__, convertDovi);
              m_bitstream->SetConvertDovi(convertDovi);
            }
            else if (!m_hints.is_dual_track && m_hints.dovi.bl_present_flag &&
                     m_hints.dovi.rpu_present_flag)
              m_bitstream->SetMissingElRepair(true);
          }
        }

        // Potential HDR10+ (Cannot tell at this point)
        if (settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_CONVERT))
        {
          PeakBrightnessSource peakBrightnessSource = static_cast<PeakBrightnessSource>(settings->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_HDR10PLUS_PEAK_BRIGHTNESS_SOURCE));
          CLog::Log(LOGINFO, "{}::{} - HEVC bitstream - if also HDR10+ then will be considered for conversion to Dolby Vision P8.1 with brightness source [{:d}]",
            __MODULE_NAME__, __FUNCTION__, peakBrightnessSource);
          m_bitstream->SetConvertHdr10Plus(true);
          m_bitstream->SetConvertHdr10PlusPeakBrightnessSource(peakBrightnessSource);
        }

        // If HDR10 or Dual Priority HDR10+ and doing VS10 - remove the HDR10+ and DV if present to avoid conflict with VS10.
        if ((m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10) || dualPriorityHdr10Plus)
        {
          unsigned int mode(aml_vs10_by_setting(CSettings::SETTING_COREELEC_AMLOGIC_DV_VS10_HDR10PLUS));
          if (mode < DOLBY_VISION_OUTPUT_MODE_BYPASS)
          {
            // for VS10 conversion need to remove the HDR10plus metadata.
            CLog::Log(LOGINFO, "{}::{} - HDR10 HEVC bitstream - if HDR10+ then metadata will be removed to allow correct VS10 processing",
              __MODULE_NAME__, __FUNCTION__);
            m_bitstream->SetRemoveHdr10Plus(true);
            m_bitstream->SetRemoveDovi(true);
          }
        }
      }

      // make sure we do not leak the existing m_hints.extradata
      m_hints.extradata = {};
      m_hints.extradata = FFmpegExtraData(m_bitstream->GetExtraSize());
      memcpy(m_hints.extradata.GetData(), m_bitstream->GetExtraData(), m_hints.extradata.GetSize());
      break;
    default:
      CLog::Log(LOGDEBUG, "{}: Unknown hints.codec({:d})", __MODULE_NAME__, m_hints.codec);
      goto FAIL;
  }

  m_aspect_ratio = m_hints.aspect;

  m_Codec = std::shared_ptr<CAMLCodec>(new CAMLCodec(
      m_processInfo, m_hints, m_originalSourceHdrType.load(), convertDovi != DOVIMode::MODE_NONE));
  if (!m_Codec)
  {
    CLog::Log(LOGERROR, "{}: Failed to create Amlogic Codec", __MODULE_NAME__);
    goto FAIL;
  }

  // allocate a dummy VideoPicture buffer.
  m_videobuffer.Reset();

  m_videobuffer.iWidth  = m_hints.width;
  m_videobuffer.iHeight = m_hints.height;

  m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
  m_videobuffer.iDisplayHeight = m_videobuffer.iHeight;
  if (m_hints.aspect > 0.0 && !m_hints.forced_aspect)
  {
    m_videobuffer.iDisplayWidth  = ((int)lrint(m_videobuffer.iHeight * m_hints.aspect)) & ~3;
    if (m_videobuffer.iDisplayWidth > m_videobuffer.iWidth)
    {
      m_videobuffer.iDisplayWidth  = m_videobuffer.iWidth;
      m_videobuffer.iDisplayHeight = ((int)lrint(m_videobuffer.iWidth / m_hints.aspect)) & ~3;
    }
  }

  m_videobuffer.hdrType = m_hints.hdrType;
  m_videobuffer.color_space = m_hints.colorSpace;
  m_videobuffer.color_primaries = m_hints.colorPrimaries;
  m_videobuffer.color_transfer = m_hints.colorTransferCharacteristic;

  m_processInfo.SetVideoDecoderName(m_pFormatName, true);
  m_processInfo.SetVideoDimensions(m_hints.width, m_hints.height);
  m_processInfo.SetVideoDeintMethod("hardware");
  m_processInfo.SetVideoDAR(m_hints.aspect);

  m_has_keyframe = false;

  // Signal plain HDR10 (including a DV base layer played without DV) while the stream loads,
  // so the display finishes its HDR switch behind black instead of over the first frames.
  // Skipped while another codec is open (in-stream change: its frames are still shown; also
  // a new video started during playback, as the player opens it before closing the old one),
  // on HDR10+ displays (HDR10+ is only detected in the stream later) and when the output mode
  // will change.
  if (m_hints.colorTransferCharacteristic == AVCOL_TRC_SMPTE2084 &&
      m_hints.colorPrimaries == AVCOL_PRI_BT2020 &&
      (m_hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 ||
       m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) &&
      aml_hdr10_prearm_enabled() && s_openCodecs.load() == 0 &&
      !prearm_hdr10plus_display() && prearm_output_mode_kept(m_hints) &&
      aml_hdr10_prearm_plain_route(m_hints.hdrType))
    m_hdrPrearm = aml_hdr10_prearm();

  if (!m_countedOpen)
  {
    ++s_openCodecs;
    m_countedOpen = true;
  }

  CLog::Log(LOGINFO, "{}: Opened Amlogic Codec", __MODULE_NAME__);
  return true;
FAIL:
  Close();
  return false;
}

void CDVDVideoCodecAmlogic::Close(void)
{
  CLog::Log(LOGINFO, "{}::{}", __MODULE_NAME__, __FUNCTION__);

  if (m_countedOpen)
  {
    --s_openCodecs;
    m_countedOpen = false;
  }

  // A pre-arm that never saw video returns the output to SDR; a released one ignores this.
  if (m_hdrPrearm)
  {
    aml_hdr10_prearm_cancel(m_hdrPrearm);
    m_hdrPrearm = 0;
  }

  auto restore = [this] {
    // Keep the original order under admission, including synchronous settings
    // callbacks: restore CD/CS and kernel/DV state, release pool, close decoder.
    aml_kodi_reset_cd_cs();
    m_videoBufferPool = nullptr;
  };
  if (m_Codec)
  {
    m_Codec->CloseDecoder(std::move(restore));
    // Close retains this wrapper and its exact codec through the continuation.
    m_Codec->WaitForLifecycle();
    m_Codec = nullptr;
  }
  else
  {
    // Failed startup can require restoration before a core codec exists.
    // The original close caller owns both the request and every effect; no
    // timeout permits bypass. There is no nested core acquisition on this path.
    std::shared_ptr<CAMLSession::NativeRequest> request;
    for (;;)
    {
      if (!request)
        request = CAMLSession::FenceNative();
      if (CAMLSession::TryBeginNative(request))
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    try
    {
      restore();
    }
    catch (...)
    {
      CAMLSession::EndNative(request);
      throw;
    }
    CAMLSession::EndNative(request);
  }
  // Teardown also owns cleanup deferred by a pending or failed reset.
  FinishReset();
  m_resetCleanupPending = false;

  m_videobuffer.iFlags = 0;

  if (m_mpeg2_sequence)
    delete m_mpeg2_sequence, m_mpeg2_sequence = NULL;
  if (m_h264_sequence)
    delete m_h264_sequence, m_h264_sequence = NULL;

  if (m_bitparser)
    delete m_bitparser, m_bitparser = NULL;

  m_opened = false;
}

void CDVDVideoCodecAmlogic::PopLayer(bool enhancement)
{
  auto& layers = enhancement ? m_enhancements : m_baseLayers;
  const auto& layer = layers.front();
  m_packagesBytes -= layer.size;
  KODI::MEMORY::AlignedFree(layer.data);
  layers.pop_front();
}

bool CDVDVideoCodecAmlogic::SubmitLayer(const DemuxPacket* packet,
                                        double dts,
                                        double pts,
                                        bool queued)
{
  // A null packet submits the queued base alone. Its storage (which may also
  // be the converter output) stays alive until the native write completes.
  if (!m_bitstream->CanStartDecode())
  {
    if (queued)
      PopLayer(packet && !packet->isELPackage);
    return true;
  }
  auto* data = m_bitstream->GetConvertBuffer();
  const auto size = static_cast<uint32_t>(m_bitstream->GetConvertSize());
  if (m_bitstream->Hdr10PlusConverted())
    m_Codec->SetSourceConverted();
  FrameRateTracking(data, size, dts, pts);
  m_pendingInput = PendingInput{packet, data, size, queued, dts, pts};
  return AddPreparedInput(packet);
}

bool CDVDVideoCodecAmlogic::SubmitBase(const DemuxPacket* packet)
{
  if (m_pendingInput)
    return AddPreparedInput(packet);

  // The incoming packet is consumed only for a rejected pair or an oversized
  // base. For a gap or drain, retry the queued BL before processing more input.
  const bool queued = !packet || packet->isELPackage;
  auto* data = queued ? m_baseLayers.front().data : packet->pData;
  const auto size = queued ? m_baseLayers.front().size : packet->iSize;
  const double pts = queued ? m_baseLayers.front().pts : packet->pts;
  const double dts = queued ? m_baseLayers.front().dts : packet->dts;
  if (!m_bitstream->Convert(data, size, pts))
  {
    CLog::Log(LOGWARNING, "DV: failed to convert unpaired base at PTS {:.3f}", pts / DVD_TIME_BASE);
    if (queued)
      PopLayer(false);
    return true;
  }
  return SubmitLayer(packet, dts, pts, queued);
}

bool CDVDVideoCodecAmlogic::AddLayer(const DemuxPacket& packet)
{
  if (packet.iSize <= 0)
    return true;

  const bool el = packet.isELPackage;
  auto& same = el ? m_enhancements : m_baseLayers;
  auto& other = el ? m_baseLayers : m_enhancements;
  constexpr double tolerance = DVD_MSEC_TO_TIME(10);
  constexpr double staleLead = 2 * DVD_TIME_BASE;
  const double dts = packet.dvPairDts;
  const double pts = packet.dvPairPts;

  // Discard the previous playitem, never submit its pictures on a restarted
  // timeline. A normal seek clears both queues in FinishReset.
  if (dts != DVD_NOPTS_VALUE &&
      ((!same.empty() && same.back().pairDts != DVD_NOPTS_VALUE &&
        same.back().pairDts - dts > staleLead) ||
       (!other.empty() && other.front().pairDts != DVD_NOPTS_VALUE &&
        other.front().pairDts - dts > staleLead)))
  {
    while (!m_baseLayers.empty())
      PopLayer(false);
    while (!m_enhancements.empty())
      PopLayer(true);
    m_layerDtsOffset = 0;
  }

  // Compare only unmodified demux timestamps. Equal picture times identify
  // partners even if one track has no DTS or a different decode lead. Never
  // order by PTS: B pictures can run backwards several times within a GOP.
  constexpr double ptsTolerance = DVD_MSEC_TO_TIME(1);
  constexpr double maxDecodeOffset = DVD_MSEC_TO_TIME(250);
  auto partner = other.end();
  double matchedOffset = m_layerDtsOffset;
  for (auto it = other.begin(); it != other.end(); ++it)
  {
    const bool timed = dts != DVD_NOPTS_VALUE && it->pairDts != DVD_NOPTS_VALUE;
    const bool presented = pts != DVD_NOPTS_VALUE && it->pairPts != DVD_NOPTS_VALUE;
    const double offset = el ? dts - it->pairDts : it->pairDts - dts;
    if (presented && std::abs(pts - it->pairPts) <= ptsTolerance &&
        (!timed || std::abs(offset) <= maxDecodeOffset))
    {
      partner = it;
      if (timed)
        matchedOffset = std::abs(offset) <= tolerance ? 0 : offset;
      break;
    }
    // Preserve the original DTS path when the PTS clocks disagree. With
    // missing DTS, use FIFO only if there are no comparable PTS either.
    if (partner == other.end() &&
        (timed ? std::abs(offset - m_layerDtsOffset) <= tolerance : !presented))
      partner = it;
  }

  if (partner != other.end())
  {
    // The match anchors both decode orders. Earlier BLs have no partner.
    // Send them first and retry this same incoming packet on backpressure.
    const auto baseEnd = el ? partner : m_baseLayers.end();
    const auto enhancementEnd = el ? m_enhancements.end() : partner;
    while (m_baseLayers.begin() != baseEnd)
    {
      if (!SubmitBase())
        return false;
    }
    while (m_enhancements.begin() != enhancementEnd)
      PopLayer(true);

    // Only a PTS match can change the offset. It never shifts the BL clock.
    m_layerDtsOffset = matchedOffset;
    const double basePts = el ? partner->pts : packet.pts;
    const double baseDts = el ? partner->dts : packet.dts;
    const bool converted =
        el ? m_bitstream->Convert(partner->data, partner->size, packet.pData, packet.iSize, basePts)
           : m_bitstream->Convert(packet.pData, packet.iSize, partner->data, partner->size, basePts);
    if (!converted)
    {
      if (!el)
        PopLayer(true);
      return SubmitBase(&packet);
    }
    return SubmitLayer(&packet, baseDts, basePts, true);
  }

  // Don't guess which track has a hole. Keep both candidates until a
  // subsequent match, queue pressure or drain resolves the ambiguity.
  constexpr size_t maxBytes = 64 * 1024 * 1024;
  constexpr size_t maxPackets = 512;
  const auto size = static_cast<uint32_t>(packet.iSize);
  if (el && size > maxBytes)
    return true;
  while (m_packagesBytes + size > maxBytes ||
         m_baseLayers.size() + m_enhancements.size() >= maxPackets)
  {
    if (!m_enhancements.empty())
      PopLayer(true);
    else if (!m_baseLayers.empty())
    {
      if (!SubmitBase())
        return false;
    }
    else
      break;
  }
  if (size > maxBytes)
    return SubmitBase(&packet);

  auto* copy = static_cast<uint8_t*>(
      KODI::MEMORY::AlignedMalloc(size + AV_INPUT_BUFFER_PADDING_SIZE, 16));
  if (!copy)
    return false;
  memcpy(copy, packet.pData, size);
  memset(copy + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
  same.push_back({copy, size, dts, packet.dts, packet.pts, pts});
  m_packagesBytes += size;
  return true;
}

bool CDVDVideoCodecAmlogic::AddData(const DemuxPacket &packet)
{
  if (!ContinueLifecycle())
    return false;

  // The requeued message owns the raw data. Preserve converter output while
  // waiting for the first open or resuming a partially written packet.
  if (m_pendingInput && !m_pendingInput->packet && !AddPreparedInput(nullptr))
    return false;
  if (m_pendingInput && m_Codec &&
      (packet.isDualStream || !m_opened || m_Codec->HasPendingInput()))
    return AddPreparedInput(&packet);
  m_pendingInput.reset();

  // More input after the end of the input (a growing file). The decoder ended
  // the stream and decodes again only after a reset, from the next key frame.
  // The shown picture stays until the next picture.
  if (m_Codec && m_Codec->InputEnded())
  {
    CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: input after the end of the input, reset the decoder",
              __FUNCTION__);
    ResetDecoder(false);
    if (!ContinueLifecycle())
      return false;
  }

  // Handle Input, add demuxer packet to input queue. Returning false requeues
  // the packet in VideoPlayerVideo (SendMessageBack) for a later retry;
  // returning true reports it consumed and it will not be seen again.

  ApplyDynamicDoViSettings();

  uint8_t *pData(packet.pData);
  uint32_t iSize(packet.iSize);
  double dts = packet.dts;
  double pts = packet.pts;
  if (pData)
  {
    if (m_bitstream)
    {
      if (packet.isDualStream)
        m_bitstream->SetMissingElRepair(false);
      if (packet.isDualStream && aml_dolby_vision_enabled())
        return AddLayer(packet);
      else
      {
        // Block Addition FEL: EL may be in AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL side data
        bool ba_el_found = false;
        if (packet.pSideData && packet.iSideDataElems > 0)
        {
          const auto* sd = static_cast<const AVPacketSideData*>(packet.pSideData);
          for (int i = 0; i < packet.iSideDataElems; i++)
          {
            if (sd[i].type == AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL && sd[i].size > 8)
            {
              // Side data can carry EL before the first RPU identifies the stream as FEL.
              m_bitstream->SetMissingElRepair(false);
              if (m_hints.dovi_el_type != DOVIELType::TYPE_FEL || !aml_dolby_vision_enabled())
                break;

              uint8_t* el_data = sd[i].data + 8; // skip 8-byte BlockAddID prefix
              int el_size = static_cast<int>(sd[i].size) - 8;

              if (!m_bitstream->Convert(pData, iSize, el_data, el_size, packet.pts))
                return true;
              ba_el_found = true;
              break;
            }
          }
        }
        if (!ba_el_found)
        {
          if (!m_bitstream->Convert(pData, iSize, packet.pts))
            return true;
        }
      }

      if (!m_bitstream->CanStartDecode())
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitstream)", __FUNCTION__);
        return true;
      }
      pData = m_bitstream->GetConvertBuffer();
      iSize = m_bitstream->GetConvertSize();
      // Before the decoder opens or gets this packet, whichever packet is the first one.
      if (m_bitstream->Hdr10PlusConverted())
        m_Codec->SetSourceConverted();
    }
    else if (!m_has_keyframe && m_bitparser)
    {
      if (!m_bitparser->CanStartDecode(pData, iSize))
      {
        CLog::Log(LOGDEBUG, "CDVDVideoCodecAmlogic::{}: waiting for keyframe (bitparser)", __FUNCTION__);
        return true;
      }
      else
        m_has_keyframe = true;
    }
    FrameRateTracking(pData, iSize, dts, pts);
  }

  m_pendingInput = PendingInput{&packet, pData, iSize, false, dts, pts};
  return AddPreparedInput(&packet);
}

bool CDVDVideoCodecAmlogic::AddPreparedInput(const DemuxPacket* packet)
{
  if (m_pendingInput->packet != packet)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::AddData - pending packet was replaced");
    ResetDecoder(true);
    return false;
  }
  const auto pending = *m_pendingInput;
  if (!m_Codec)
  {
    CLog::Log(LOGERROR, "CDVDVideoCodecAmlogic::{}: No decoder", __FUNCTION__);
    return false;
  }

  const bool opening = pending.data && !m_opened;
  if (opening)
  {
    // Continuity checks can suppress just the first BL timestamp. Preserve
    // any stream-level invalid flag, but allow later pairs to supply PTS.
    if (packet && !packet->isDualStream && pending.pts == DVD_NOPTS_VALUE)
      m_hints.ptsinvalid = true;

    // False also means admission is pending. ContinueLifecycle reports any
    // terminal failure, including when completion happens between retries.
    if (!m_Codec->OpenDecoder())
      return false;

    CLog::Log(LOGINFO, "CDVDVideoCodecAmlogic::{}: Open decoder: fps:{:d}/{:d}", __FUNCTION__,
              m_hints.fpsrate, m_hints.fpsscale);
    m_videoBufferPool = std::make_shared<CAMLVideoBufferPool>();
    CAMLCodec::SetCaptureSource(m_Codec);
    m_opened = true;
  }

  const bool added = m_Codec->AddData(pending.data, pending.size, pending.dts,
                                    m_hints.ptsinvalid ? DVD_NOPTS_VALUE : pending.pts,
                                    m_inputPauseAllowed);
  if (added && pending.queuedLayer)
    PopLayer(packet && !packet->isELPackage);
  // Pin queued layer data and its conversion until the write succeeds.
  if (added || (packet && !packet->isDualStream && !m_Codec->HasPendingInput()))
    m_pendingInput.reset();
  // Delay luminance changes until after the first packet submission.
  if (opening && aml_dv_mode() == DV_MODE_ON)
    aml_dv_set_osd_max(0);
  return added;
}

void CDVDVideoCodecAmlogic::Reset(void)
{
  ResetDecoder(true);
}

void CDVDVideoCodecAmlogic::ResetDecoder(bool holdVideo)
{
  if ((aml_get_cpufamily_id() != AML_G12B) && (m_hints.dovi_el_type == DOVIELType::TYPE_FEL) && (m_dataCacheCore.GetSpeed() == 1.0f))
  {
    m_Codec->ReopenDecoder();
  }
  else
  {
    m_Codec->Reset(holdVideo);
  }

  m_resetCleanupPending = true;
  ContinueLifecycle();
}

bool CDVDVideoCodecAmlogic::LifecyclePending() const
{
  return m_resetCleanupPending || (m_Codec && m_Codec->LifecyclePending());
}

bool CDVDVideoCodecAmlogic::LifecycleFailed() const
{
  return m_Codec && m_Codec->LifecycleFailed();
}

bool CDVDVideoCodecAmlogic::ContinueLifecycle()
{
  if (LifecycleFailed())
    return false;
  if (m_Codec && !m_Codec->ContinueLifecycle())
    return false;
  if (m_resetCleanupPending)
  {
    FinishReset();
    m_resetCleanupPending = false;
  }
  return true;
}

void CDVDVideoCodecAmlogic::FinishReset()
{
  m_pendingInput.reset();
  m_layerDtsOffset = 0;
  while (!m_baseLayers.empty())
    PopLayer(false);
  while (!m_enhancements.empty())
    PopLayer(true);

  m_mpeg2_sequence_pts = 0;
  m_has_keyframe = false;
  if (m_bitstream && m_hints.codec == AV_CODEC_ID_H264)
    m_bitstream->ResetStartDecode();
}

void CDVDVideoCodecAmlogic::Abort()
{
  if (m_Codec)
    m_Codec->Abort();
}

CDVDVideoCodec::VCReturn CDVDVideoCodecAmlogic::GetPicture(VideoPicture* pVideoPicture)
{
  if (!ContinueLifecycle())
    return VC_NONE;

  if (!m_Codec)
    return VC_ERROR;

  const bool feedingTail = (m_codecControlFlags & DVD_CODEC_CTRL_DRAIN) && !m_baseLayers.empty() &&
                           (!m_pendingInput || !m_pendingInput->packet);
  if (!m_videoBufferPool)
    return feedingTail ? VC_NONE : VC_BUFFER;
  auto* reserved = static_cast<CAMLVideoBuffer*>(m_videoBufferPool->Get());
  if (!reserved)
    return VC_NONE;

  VCReturn retVal = m_Codec->GetPicture(m_videobuffer);

  if (retVal == VC_PICTURE)
  {
    // The player keeps its last picture (still-frame output) and passes it
    // back here: release its reference, or every decoded frame leaks one
    // buffer and the bounded pool runs dry after MAX_BUFFERS frames.
    if (pVideoPicture->videoBuffer)
      pVideoPicture->videoBuffer->Release();
    pVideoPicture->videoBuffer = nullptr;
    pVideoPicture->SetParams(m_videobuffer);

    pVideoPicture->videoBuffer = reserved;
    static_cast<CAMLVideoBuffer*>(pVideoPicture->videoBuffer)->Set(m_Codec,
     m_Codec->GetOMXPts(), m_Codec->GetAmlDuration(), m_Codec->GetBufferIndex(),
     m_Codec->GetPresentationGeneration());
  }

  if (retVal != VC_PICTURE)
    reserved->Release();

  // check for mpeg2 aspect ratio changes
  if (m_mpeg2_sequence && pVideoPicture->pts >= m_mpeg2_sequence_pts)
    m_aspect_ratio = m_mpeg2_sequence->ratio;

  // check for h264 aspect ratio changes
  if (m_h264_sequence && pVideoPicture->pts >= m_h264_sequence_pts)
    m_aspect_ratio = m_h264_sequence->ratio;

  pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
  pVideoPicture->iDisplayHeight = pVideoPicture->iHeight;
  if (m_aspect_ratio > 1.0f && !m_hints.forced_aspect)
  {
    pVideoPicture->iDisplayWidth  = ((int)lrint(pVideoPicture->iHeight * m_aspect_ratio)) & ~3;
    if (pVideoPicture->iDisplayWidth > pVideoPicture->iWidth)
    {
      pVideoPicture->iDisplayWidth  = pVideoPicture->iWidth;
      pVideoPicture->iDisplayHeight = ((int)lrint(pVideoPicture->iWidth / m_aspect_ratio)) & ~3;
    }
  }

  // ContinueDrain calls SetCodecControl again unless VC_BUFFER ends the drain.
  return feedingTail && retVal == VC_BUFFER ? VC_NONE : retVal;
}

int CDVDVideoCodecAmlogic::GetDataLevel() const
{
  return m_Codec ? static_cast<int>(m_Codec->GetDataLevel()) : 0;
}

void CDVDVideoCodecAmlogic::SetCodecControl(int flags)
{
  if (m_codecControlFlags != flags)
  {
    CLog::Log(LOGDEBUG, LOGVIDEO, "{} {:x}->{:x}",  __func__, m_codecControlFlags, flags);
    m_codecControlFlags = flags;

    if (flags & DVD_CODEC_CTRL_DROP)
      m_videobuffer.iFlags |= DVP_FLAG_DROPPED;
    else
      m_videobuffer.iFlags &= ~DVP_FLAG_DROPPED;

    if (m_Codec && !(flags & DVD_CODEC_CTRL_DRAIN))
      m_Codec->SetDrain(false);
  }

  if ((flags & DVD_CODEC_CTRL_DRAIN) && m_Codec)
  {
    // ContinueDrain repeats this call between output polls. Never end input
    // while a BL-only write is blocked or its decoder open is pending.
    if (!m_baseLayers.empty() || !m_enhancements.empty())
    {
      if (!ContinueLifecycle() || (m_pendingInput && m_pendingInput->packet))
        return;
      while (!m_enhancements.empty())
        PopLayer(true);
      while (!m_baseLayers.empty())
      {
        if (!SubmitBase())
          return;
      }
      m_Codec->SetStreamEOF(true);
    }
    m_Codec->SetDrain(true);
    if (flags & DVD_CODEC_CTRL_END_OF_INPUT)
      m_Codec->SetInputEnded();
  }
}

void CDVDVideoCodecAmlogic::SetSpeed(int iSpeed)
{
  if (m_Codec)
    m_Codec->SetSpeed(iSpeed);
}

void CDVDVideoCodecAmlogic::SetPrerollTarget(double target)
{
  if (m_Codec)
    m_Codec->SetPrerollTarget(target);
}

void CDVDVideoCodecAmlogic::FrameRateTracking(uint8_t *pData, int iSize, double dts, double pts)
{
  // mpeg2 handling
  if (m_mpeg2_sequence)
  {
    // probe demux for sequence_header_code NAL and
    // decode aspect ratio and frame rate.
    if (CBitstreamConverter::mpeg2_sequence_header(pData, iSize, m_mpeg2_sequence) &&
       (m_mpeg2_sequence->fps_rate > 0) && (m_mpeg2_sequence->fps_scale > 0))
    {
      if (!m_mpeg2_sequence->fps_scale || !m_mpeg2_sequence->fps_scale)
        return;

      m_mpeg2_sequence_pts = pts;
      if (m_mpeg2_sequence_pts == DVD_NOPTS_VALUE)
        m_mpeg2_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}::{} fps:{:d}/{:d} mpeg2_fps:{:d}/{:d} options:0x{:2x}", __MODULE_NAME__, __FUNCTION__,
              m_hints.fpsrate, m_hints.fpsscale, m_mpeg2_sequence->fps_rate, m_mpeg2_sequence->fps_scale, m_hints.codecOptions);
      if  (!(m_hints.codecOptions & CODEC_INTERLACED))
      {
        m_hints.fpsrate = m_mpeg2_sequence->fps_rate;
        m_hints.fpsscale = m_mpeg2_sequence->fps_scale;
      }
      if (m_hints.fpsrate && m_hints.fpsscale)
      {
        m_framerate = static_cast<float>(m_hints.fpsrate) / m_hints.fpsscale;
        if (m_hints.codecOptions & CODEC_UNKNOWN_I_P)
          if (std::abs(m_framerate - 25.0) < 0.02 || std::abs(m_framerate - 29.97) < 0.02)
          {
            m_framerate += m_framerate;
            m_hints.fpsrate += m_hints.fpsrate;
          }
        m_video_rate = (int)(0.5 + (96000.0 / m_framerate));
      }
      m_hints.width    = m_mpeg2_sequence->width;
      m_hints.height   = m_mpeg2_sequence->height;
      m_hints.aspect   = m_mpeg2_sequence->ratio;

      m_processInfo.SetVideoFps(m_framerate);
//      m_processInfo.SetVideoDAR(m_hints.aspect);
    }
    return;
  }

  // h264 aspect ratio handling
  if (m_h264_sequence)
  {
    // probe demux for SPS NAL and decode aspect ratio
    if (CBitstreamConverter::h264_sequence_header(pData, iSize, m_h264_sequence))
    {
      m_h264_sequence_pts = pts;
      if (m_h264_sequence_pts == DVD_NOPTS_VALUE)
          m_h264_sequence_pts = dts;

      CLog::Log(LOGDEBUG, "{}: detected h264 aspect ratio({:f})",
        __MODULE_NAME__, m_h264_sequence->ratio);
      m_hints.width    = m_h264_sequence->width;
      m_hints.height   = m_h264_sequence->height;
      m_hints.aspect   = m_h264_sequence->ratio;
    }
  }
}
