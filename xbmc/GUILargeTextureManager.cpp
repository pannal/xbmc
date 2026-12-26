/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "GUILargeTextureManager.h"

#include "ServiceBroker.h"
#include "TextureCache.h"
#include "TextureDatabase.h"
#include "commons/ilog.h"
#include "guilib/GUIComponent.h"
#include "guilib/Texture.h"
#include "settings/AdvancedSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/JobManager.h"
#include "utils/MemUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"
#include "windowing/WinSystem.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <exception>
#include <functional>
#include <mutex>

CImageLoader::CImageLoader(const std::string& path,
                           bool useCache,
                           std::shared_ptr<std::atomic_bool> cancelled,
                           std::shared_ptr<PERFORMANCE_CORES::CDecodePlacement> placement,
                           bool download)
  : m_path(path),
    m_texture(nullptr),
    m_download(download),
    m_cancelled(std::move(cancelled)),
    m_placement(std::move(placement))
{
  m_use_cache = useCache;
}

CImageLoader::~CImageLoader() = default;

namespace
{
class CTextureUploadJob : public CJob
{
public:
  CTextureUploadJob(std::shared_ptr<CTexture> texture, std::shared_ptr<std::atomic_bool> cancelled)
    : m_texture(std::move(texture)), m_cancelled(std::move(cancelled))
  {
  }

  bool DoWork() override
  {
    // Never call the job manager while holding the upload context lease.
    if (ShouldCancel(0, 0) || m_cancelled->load(std::memory_order_acquire))
      return false;
    m_texture->LoadToGPUAsync(m_cancelled.get());
    return !m_cancelled->load(std::memory_order_acquire);
  }

private:
  // In particular, failed uploads retain ownership until job deletion outside
  // the callback and job-manager locks (GL deletion takes the graphics lock).
  std::shared_ptr<CTexture> m_texture;
  std::shared_ptr<std::atomic_bool> m_cancelled;
};
} // namespace

bool CImageLoader::DoWork()
{
  if (ShouldCancel(0, 0))
    return false;
  if (m_start)
  {
    // A worker can pop this job just before the manager drops it.
    auto queued = DownloadStart::QUEUED;
    if (!m_start->compare_exchange_strong(queued, DownloadStart::STARTED))
      return false;
  }
  // Until a foreground control draws this image, decode it off the render
  // thread's CPUs. The worker's CPUs are restored when the decode returns.
  PERFORMANCE_CORES::CDecodePlacement::Scope placement(m_placement);

  bool needsChecking = false;
  std::string loadPath;

  std::string texturePath = CServiceBroker::GetGUI()->GetTextureManager().GetTexturePath(m_path);
  if (texturePath.empty())
    return false;

  // A decode job never waits on a server that a download job can stop waiting on; it
  // leaves the image to one. Other network reads (generated thumbnails, VFS add-ons)
  // stay on the decode workers.
  const bool internet = CTextureCacheJob::IsInterruptibleDownload(texturePath);
  // A download stops reading when the manager stops it (its token is the
  // download's stop flag, see CDownload), or at shutdown.
  std::function<bool()> interrupt;
  if (m_download)
  {
    interrupt = [this]
    { return (m_cancelled && m_cancelled->load(std::memory_order_acquire)) || ShouldCancel(0, 0); };
    // Stopped while it waited for a worker: not even a request to the server.
    if (interrupt())
      return false;
  }

  // Before the cache check: the manager compares the reports since (see CachedSince).
  if (internet && !m_download && m_cachedGeneration)
    m_checkedGeneration = m_cachedGeneration->load();
  if (m_use_cache)
    loadPath = CServiceBroker::GetTextureCache()->CheckCachedImage(texturePath, needsChecking);
  else if (!internet || m_download)
    loadPath = texturePath;

  if (!loadPath.empty())
  {
    // direct route - load the image
    auto start = std::chrono::steady_clock::now();
    m_texture =
        CTexture::LoadFromFile(loadPath, CServiceBroker::GetWinSystem()->GetGfxContext().GetWidth(),
                               CServiceBroker::GetWinSystem()->GetGfxContext().GetHeight(), false,
                               "", interrupt);

    auto end = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(end - start);

    if (duration.count() > 100)
      CLog::Log(LOGDEBUG, "{} - took {} ms to load {}", __FUNCTION__, duration.count(), loadPath);

    if (ShouldCancel(0, 0))
      return false;

    if (m_texture)
    {
      if (needsChecking)
        CServiceBroker::GetTextureCache()->BackgroundCacheImage(texturePath);

      return true;
    }

    // Fallthrough on failure:
    if (!interrupt || !interrupt())
      CLog::Log(LOGERROR, "{} - Direct texture file loading failed for {}", __FUNCTION__, loadPath);
  }

  if (internet && !m_download)
  {
    m_needsDownload = true;
    // The texture cache reports this URL when any request caches the image.
    if (m_use_cache)
      m_cacheURL = CTextureUtils::UnwrapImageURL(texturePath);
    return false;
  }

  if (!m_use_cache)
    return false; // We're done

  // not in our texture cache or it failed to load from it, so try and load directly and then cache the result
  CServiceBroker::GetTextureCache()->CacheImage(texturePath, &m_texture, nullptr, interrupt);

  if (!m_texture)
    return false;

  if (ShouldCancel(0, 0))
    return false;

  return true;
}

CGUILargeTextureManager::CLargeTexture::CLargeTexture(const std::string &path):
  m_path(path)
{
  m_refCount = 1;
}

CGUILargeTextureManager::CLargeTexture::~CLargeTexture()
{
  assert(m_refCount == 0);
  // The job retains this token if it is still waiting for the upload context.
  m_cancelled->store(true, std::memory_order_release);
  m_texture.Free();
}

void CGUILargeTextureManager::CLargeTexture::AddRef()
{
  m_refCount++;
}

bool CGUILargeTextureManager::CLargeTexture::DecrRef(bool deleteImmediately)
{
  assert(m_refCount);
  m_refCount--;
  if (m_refCount == 0)
  {
    if (deleteImmediately)
      delete this;
    else
      m_releasedAt = CTimeUtils::GetFrameTime();
    return true;
  }
  return false;
}

bool CGUILargeTextureManager::CLargeTexture::DeleteIfRequired(bool deleteImmediately,
                                                              unsigned int keep)
{
  if (m_refCount == 0 && (deleteImmediately || CTimeUtils::GetFrameTime() - m_releasedAt > keep))
  {
    delete this;
    return true;
  }
  return false;
}

void CGUILargeTextureManager::CLargeTexture::SetTexture(std::shared_ptr<CTexture> texture)
{
  assert(!m_texture.size());
  m_memoryUsage = texture ? texture->GetMemoryUsage() : 0;
  if (texture)
  {
    const auto width = texture->GetWidth();
    const auto height = texture->GetHeight();
    m_texture.Set(std::move(texture), width, height);
  }
}

CGUILargeTextureManager::CGUILargeTextureManager() = default;

CGUILargeTextureManager::~CGUILargeTextureManager()
{
  if (m_cachedLink)
  {
    std::unique_lock<CCriticalSection> lock(m_cachedLink->section);
    m_cachedLink->manager = nullptr;
  }
}

void CGUILargeTextureManager::CleanupUnusedImages(bool immediately, bool shortDelay)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);
  const unsigned int keep = shortDelay ? CLargeTexture::TIME_TO_DELETE : CLargeTexture::KEEP_UNUSED;
  // check for items to remove from allocated list, and remove
  listIterator it = m_allocated.begin();
  while (it != m_allocated.end())
  {
    CLargeTexture *image = *it;
    // Save path before potential deletion to avoid use-after-free
    const std::string path = image->GetPath();
    if (image->m_refCount == 0)
      RemoveUpload(image);
    if (image->DeleteIfRequired(immediately, keep))
    {
      m_allocatedLookup.erase(path);
      it = m_allocated.erase(it);
    }
    else
      ++it;
  }
  LimitUnusedImages();
}

uint64_t CGUILargeTextureManager::UnusedImagesBudget()
{
  // 1 GiB, or 512 MiB with 2 GiB of RAM or less. The kernel keeps some, so a box with 2 GB
  // reports less than 2 GiB.
  static const uint64_t budget = []
  {
    KODI::MEMORY::MemoryStatus status{};
    KODI::MEMORY::GetMemoryStatus(&status);
    return status.totalPhys > (uint64_t{2} << 30) ? uint64_t{1} << 30 : uint64_t{512} << 20;
  }();
  return budget;
}

void CGUILargeTextureManager::LimitUnusedImages()
{
  uint64_t unused = 0;
  for (const CLargeTexture* image : m_allocated)
    if (image->m_refCount == 0)
      unused += image->GetMemoryUsage();

  const unsigned int now = CTimeUtils::GetFrameTime();
  while (unused > UnusedImagesBudget())
  {
    auto oldest = m_allocated.end();
    for (auto it = m_allocated.begin(); it != m_allocated.end(); ++it)
    {
      if ((*it)->m_refCount != 0)
        continue;
      if (oldest == m_allocated.end() || now - (*it)->m_releasedAt > now - (*oldest)->m_releasedAt)
        oldest = it;
    }
    CLargeTexture* image = *oldest;
    unused -= image->GetMemoryUsage();
    RemoveUpload(image);
    m_allocatedLookup.erase(image->GetPath());
    m_allocated.erase(oldest);
    image->DeleteIfRequired(true, 0);
  }
}

// if available, increment reference count, and return the image.
// else, add to the queue list if appropriate.
bool CGUILargeTextureManager::GetImage(const std::string& path,
                                      CTextureArray& texture,
                                      bool firstRequest,
                                      const bool useCache,
                                      bool background,
                                      bool direct)
{
  const bool defer = firstRequest && background && DeferBackgrounds();
  std::unique_lock<CCriticalSection> lock(m_listSection);

  // O(1) lookup in allocated textures
  auto it = m_allocatedLookup.find(path);
  if (it != m_allocatedLookup.end())
  {
    CLargeTexture *image = it->second;
    if (firstRequest)
    {
      image->AddRef();
      if (direct)
      {
        image->m_directRefs++;
        image->m_directFrame = m_processFrame;
      }
      if (defer)
      {
        // The image may still be loaded after a recent release, or because
        // another consumer, such as a hidden view's image, keeps it. Showing it
        // now would start this consumer's fade during this frame's motion, like
        // a new decode would.
        if (!image->m_held)
        {
          image->m_held = true;
          image->m_deferredSince = CTimeUtils::GetFrameTime();
        }
        m_hasDeferred = true;
      }
    }
    // A hold only delays background consumers.
    if (image->m_held && background)
      return true;
    texture = image->GetTexture();
    return texture.size() > 0 || image->m_pendingTexture != nullptr;
  }

  if (firstRequest)
    QueueImage(path, useCache, defer, background, direct);

  return true;
}

bool CGUILargeTextureManager::HasDirectConsumer(const std::string& path)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);
  CLargeTexture* image = nullptr;
  if (auto allocated = m_allocatedLookup.find(path); allocated != m_allocatedLookup.end())
    image = allocated->second;
  else if (auto queued = m_queuedLookup.find(path); queued != m_queuedLookup.end())
    image = queued->second;
  // A consumer processed before or after the asking control in the same frame
  // has stamped this frame or the previous one.
  return image && image->m_directRefs > 0 && m_processFrame - image->m_directFrame <= 1;
}

void CGUILargeTextureManager::DirectConsumerActive(const std::string& path)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);
  if (auto allocated = m_allocatedLookup.find(path); allocated != m_allocatedLookup.end())
    allocated->second->m_directFrame = m_processFrame;
  else if (auto queued = m_queuedLookup.find(path); queued != m_queuedLookup.end())
    queued->second->m_directFrame = m_processFrame;
}

void CGUILargeTextureManager::RequestImageUpload(const std::string& path,
                                                 bool background,
                                                 bool prefetch,
                                                 std::optional<unsigned int> requestFrame)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);
  CLargeTexture* image = nullptr;
  auto allocated = m_allocatedLookup.find(path);
  if (allocated != m_allocatedLookup.end())
    image = allocated->second;
  else
  {
    auto queued = m_queuedLookup.find(path);
    if (queued != m_queuedLookup.end())
      image = queued->second;
  }
  if (!image || !image->m_refCount)
    return;
  // A foreground control is drawing it now: a running decode must not wait on
  // the slow cluster. Background (fanart) and look-ahead requests can.
  if (!background && !prefetch)
    image->m_decodePlacement->NeededNow();

  if (requestFrame)
    m_uploadFrame = *requestFrame;
  if (image->m_lastUploadRequest != m_uploadFrame)
  {
    image->m_uploadPriority = 0;
    image->m_foregroundDemand = false;
  }
  image->m_lastUploadRequest = m_uploadFrame;
  image->m_uploadPriority = std::max(image->m_uploadPriority, prefetch ? 1u : background ? 2u : 3u);
  image->m_uploadVisible |= !prefetch;
  image->m_gpuDemand = true;
  image->m_foregroundDemand |= !background;
  QueueUpload(image);
  // Speculative callers only enqueue; the frame pump and completion callbacks
  // select work. A visible request can start without waiting for that pump.
  if (!prefetch)
    StartNextUpload();
}

void CGUILargeTextureManager::QueueUpload(CLargeTexture* image)
{
  if (!image->m_refCount || !image->m_gpuDemand || !image->m_pendingTexture ||
      image->m_uploadJobID != 0 || image->m_uploadQueued ||
      (image->m_held && !image->m_foregroundDemand))
    return;
  if (image->m_uploadPriority == 1)
  {
    const auto speculative =
        std::count_if(m_uploadQueue.begin(), m_uploadQueue.end(),
                      [](const CLargeTexture* entry) { return entry->m_uploadPriority == 1; });
    if (speculative >= MAX_PREFETCH_UPLOADS)
    {
      // Do not let retained visible-cache work consume the speculative budget,
      // or let predictions from an older frame exclude newly approaching rows.
      const auto stale = std::find_if(
          m_uploadQueue.begin(), m_uploadQueue.end(), [this](const CLargeTexture* entry)
          { return entry->m_uploadPriority == 1 && entry->m_lastUploadRequest != m_uploadFrame; });
      if (stale == m_uploadQueue.end())
        return;
      RemoveUpload(*stale);
    }
  }
  m_uploadQueue.push_back(image);
  image->m_uploadQueued = true;
}

void CGUILargeTextureManager::RemoveUpload(CLargeTexture* image)
{
  if (image->m_uploadQueued)
  {
    m_uploadQueue.erase(std::remove(m_uploadQueue.begin(), m_uploadQueue.end(), image),
                        m_uploadQueue.end());
    image->m_uploadQueued = false;
  }
}

void CGUILargeTextureManager::StartNextUpload()
{
  if (m_activeUploadJobID != 0)
    return;

  while (!m_uploadQueue.empty())
  {
    CLargeTexture* next = nullptr;
    int priority = -1;
    for (auto it = m_uploadQueue.begin(); it != m_uploadQueue.end();)
    {
      CLargeTexture* image = *it;
      const unsigned int age = m_uploadFrame - image->m_lastUploadRequest;
      if (!image->m_refCount || !image->m_pendingTexture ||
          (!image->m_uploadVisible && age > PREFETCH_MAX_AGE))
      {
        image->m_uploadQueued = false;
        it = m_uploadQueue.erase(it);
        continue;
      }
      ++it;
      if (image->m_held && !image->m_foregroundDemand)
        continue;
      // Current visible posters precede fanart and speculative work. Previously
      // visible retained images may finish warming the cache only after them.
      const int rank = image->m_lastUploadRequest == m_uploadFrame
                           ? static_cast<int>(image->m_uploadPriority)
                           : 0;
      if (rank > priority)
      {
        next = image;
        priority = rank;
      }
    }
    if (!next)
      return;
    RemoveUpload(next);
    // There is one upload context. Waiting images stay in this queue instead
    // of consuming decoder workers while blocked on its lease or glFinish.
    next->m_uploadJobID = CServiceBroker::GetJobManager()->AddJob(
        new CTextureUploadJob(next->m_pendingTexture, next->m_cancelled), this,
        CJob::PRIORITY_HIGH);
    m_activeUploadJobID = next->m_uploadJobID;
    if (m_activeUploadJobID != 0)
      return;
    // Queue rejection has not touched the texture; preserve main-thread fallback.
    next->SetTexture(std::move(next->m_pendingTexture));
  }
}

void CGUILargeTextureManager::ReleaseImage(const std::string& path, bool immediately, bool direct)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);

  // O(1) lookup in allocated textures
  auto allocIt = m_allocatedLookup.find(path);
  if (allocIt != m_allocatedLookup.end())
  {
    CLargeTexture *image = allocIt->second;
    if (direct && image->m_directRefs)
      image->m_directRefs--;
    if (image->m_refCount == 1)
    {
      RemoveUpload(image);
      image->m_gpuDemand = image->m_foregroundDemand = image->m_uploadVisible = false;
      image->m_uploadPriority = 0;
    }
    if (image->DecrRef(immediately) && immediately)
    {
      // Keep the single admitted job's callback: even a deleted entry must
      // release its scheduler reservation. Its lifetime token cancels work.
      m_allocatedLookup.erase(allocIt);
      // Also remove from vector
      for (listIterator it = m_allocated.begin(); it != m_allocated.end(); ++it)
      {
        if (*it == image)
        {
          m_allocated.erase(it);
          break;
        }
      }
    }
    return;
  }

  // O(1) lookup in queued textures
  auto queueIt = m_queuedLookup.find(path);
  if (queueIt != m_queuedLookup.end())
  {
    CLargeTexture *image = queueIt->second;
    if (direct && image->m_directRefs)
      image->m_directRefs--;
    bool released = false;
    if (image->m_refCount == 1)
    {
      // Find and cancel the job, remove from queue vector
      for (queueIterator it = m_queued.begin(); it != m_queued.end(); ++it)
      {
        if (it->second == image)
        {
          if (image->m_downloadState == CLargeTexture::Download::RUNNING)
          {
            // The download goes on to fill the disk cache and keeps its
            // callback, which returns its slot (see MAX_DOWNLOADS). Without
            // the cache nothing would use it: drop it, or stop it if it runs.
            for (auto download = m_downloadJobs.begin(); download != m_downloadJobs.end();
                 ++download)
            {
              if (download->jobID != it->first)
                continue;
              download->wanted = false;
              if (!download->useCache)
              {
                auto queued = DownloadStart::QUEUED;
                if (download->start->compare_exchange_strong(queued, DownloadStart::DROPPED))
                {
                  CServiceBroker::GetJobManager()->CancelJob(download->jobID);
                  m_downloadJobs.erase(download);
                }
                else
                  download->stop->store(true, std::memory_order_release);
              }
              break;
            }
            released = true;
          }
          else if (it->first != 0)
            CServiceBroker::GetJobManager()->CancelJob(it->first);
          m_queued.erase(it);
          break;
        }
      }
      m_downloadQueue.erase(std::remove(m_downloadQueue.begin(), m_downloadQueue.end(), image),
                            m_downloadQueue.end());
      m_queuedLookup.erase(queueIt);
    }
    image->DecrRef(true);
    // A waiting image may now take this download's slot.
    if (released)
      StartNextDownload();
  }
}

// queue the image, and start the background loader if necessary
void CGUILargeTextureManager::QueueImage(const std::string& path,
                                         bool useCache,
                                         bool defer,
                                         bool backgroundTexture,
                                         bool direct)
{
  if (path.empty())
    return;

  std::unique_lock<CCriticalSection> lock(m_listSection);

  // O(1) lookup to check if already queued
  auto it = m_queuedLookup.find(path);
  if (it != m_queuedLookup.end())
  {
    it->second->m_backgroundTexture |= backgroundTexture;
    it->second->AddRef();
    if (direct)
    {
      it->second->m_directRefs++;
      it->second->m_directFrame = m_processFrame;
    }
    if (defer && !it->second->m_background)
    {
      // Joining a foreground decode. The completion hold applies to this
      // consumer and times out from its request.
      it->second->m_background = true;
      it->second->m_deferredSince = CTimeUtils::GetFrameTime();
    }
    else if (!defer)
    {
      // A foreground consumer must not inherit another consumer's background
      // deferral. Preserve the original request's cache policy and token.
      for (auto queued = m_queued.begin(); queued != m_queued.end(); ++queued)
      {
        if (queued->second == it->second)
        {
          if (queued->first == 0)
            StartQueuedImage(queued);
          break;
        }
      }
    }
    return; // already queued
  }

  // Before the image's first cache check (see CachedSince).
  WatchCachedImages();

  // queue the item
  CLargeTexture *image = new CLargeTexture(path);
  image->m_asyncUpload =
      CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_guiAsyncTextureUpload;
  image->m_useCache = useCache;
  image->m_backgroundTexture = backgroundTexture;
  image->m_background = defer;
  image->m_directRefs = direct ? 1 : 0;
  image->m_directFrame = m_processFrame;
  image->m_deferredSince = CTimeUtils::GetFrameTime();
  // Register before admission; a callback cannot enter until this lock releases.
  m_queued.emplace_back(0, image);
  m_queuedLookup[path] = image;
  if (defer)
    m_hasDeferred = true;
  else
    StartQueuedImage(m_queued.end() - 1);
}

CGUILargeTextureManager::queueIterator CGUILargeTextureManager::StartQueuedImage(queueIterator it)
{
  CLargeTexture* image = it->second;
  // Its decode job already ran; the download queue starts the rest.
  if (image->m_downloadState != CLargeTexture::Download::NONE)
    return ++it;
  auto* loader = new CImageLoader(image->GetPath(), image->m_useCache,
                                  image->GetCancellationToken(), image->m_decodePlacement);
  loader->m_cachedGeneration = m_cachedGeneration;
  it->first = CServiceBroker::GetJobManager()->AddJob(loader, this, CJob::PRIORITY_NORMAL);
  if (it->first == 0)
  {
    // A stopped job manager cannot complete this request. Expose a load failure
    // instead of leaving a permanently queued image.
    m_allocated.push_back(image);
    m_allocatedLookup[image->GetPath()] = image;
    m_queuedLookup.erase(image->GetPath());
    return m_queued.erase(it);
  }
  return ++it;
}

void CGUILargeTextureManager::SetScrolling()
{
  m_scrolling = true;
}

void CGUILargeTextureManager::ProcessDeferred()
{
  const bool scrolling = m_scrolling.exchange(false);
  m_moved = scrolling;
  std::unique_lock<CCriticalSection> lock(m_listSection);
  ++m_processFrame;
  m_uploadFrame = CTimeUtils::GetFrameTime();
  if (!m_hasDeferred)
  {
    StartNextUpload();
    return;
  }

  const unsigned int now = CTimeUtils::GetFrameTime();
  const auto waits = [scrolling, now](const CLargeTexture* image)
  { return scrolling && now - image->m_deferredSince < MAX_DEFER_TIME; };
  bool deferred = false;
  for (auto it = m_queued.begin(); it != m_queued.end();)
  {
    if (it->first != 0)
      ++it;
    else if (waits(it->second))
    {
      deferred = true;
      ++it;
    }
    else
      it = StartQueuedImage(it);
  }
  for (CLargeTexture* image : m_allocated)
  {
    if (!image->m_held)
      continue;
    if (waits(image))
      deferred = true;
    else
    {
      image->m_held = false;
      QueueUpload(image);
    }
  }
  m_hasDeferred = deferred;
  StartNextUpload();
}

bool CGUILargeTextureManager::IsBackgroundMotion() const
{
  return (m_scrolling || m_moved) && DeferBackgrounds();
}

bool CGUILargeTextureManager::DelaysSelectionImages()
{
  return DeferBackgrounds() &&
         CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
             CSettings::SETTING_LOOKANDFEEL_DELAYSELECTIONIMAGES);
}

bool CGUILargeTextureManager::DeferBackgrounds()
{
  return CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_LOOKANDFEEL_DELAYBACKGROUNDIMAGES);
}

void CGUILargeTextureManager::OnJobComplete(unsigned int jobID, bool success, CJob *job)
{
  // see if we still have this job id
  std::unique_lock<CCriticalSection> lock(m_listSection);
  // Entries and their job IDs are protected by m_listSection. Searching here
  // avoids allocating tracking storage after a job has already been admitted.
  // A copied callback after release cannot match a replacement path's new ID.
  if (jobID == m_activeUploadJobID && jobID != 0)
  {
    m_activeUploadJobID = 0;
    for (CLargeTexture* image : m_allocated)
    {
      if (image->m_uploadJobID != jobID)
        continue;
      image->m_uploadJobID = 0;
      if (success)
        image->SetTexture(std::move(image->m_pendingTexture));
      else
      {
        image->m_pendingTexture.reset(); // The job still owns any partially uploaded texture.
        image->m_memoryUsage = 0;
      }
      break;
    }
    StartNextUpload();
    return;
  }
  // A download returns its slot whether or not its image is still queued.
  const auto download =
      std::find_if(m_downloadJobs.begin(), m_downloadJobs.end(),
                   [jobID](const CDownload& running) { return running.jobID == jobID; });
  const bool downloadEnded = jobID != 0 && download != m_downloadJobs.end();
  if (downloadEnded)
    m_downloadJobs.erase(download);
  for (queueIterator it = m_queued.begin(); it != m_queued.end(); ++it)
  {
    if (it->first == jobID)
    { // found our job
      CImageLoader *loader = static_cast<CImageLoader*>(job);
      CLargeTexture *image = it->second;
      if (!success && loader->m_needsDownload)
      {
        // The decode job found an internet image that is not cached.
        it->first = 0;
        image->m_cacheURL = loader->m_cacheURL;
        if (CachedSince(loader->m_checkedGeneration, image->m_cacheURL))
        {
          // Cached by another request after the job's check: decode it from the cache,
          // also rather than take over a download that may already have failed.
          StartQueuedImage(it);
          return;
        }
        // A download of it that was left running for the disk cache is taken over.
        const auto running = std::find_if(
            m_downloadJobs.begin(), m_downloadJobs.end(),
            [image](const CDownload& d)
            {
              return !d.wanted && !d.stop->load() && d.path == image->GetPath() &&
                     d.useCache == image->m_useCache;
            });
        if (running != m_downloadJobs.end())
        {
          running->wanted = true;
          it->first = running->jobID;
          image->m_downloadState = CLargeTexture::Download::RUNNING;
          // A foreground request, before or after this, widens the running job's decode.
          if (image->m_decodePlacement->IsNeededNow())
            running->placement->NeededNow();
          image->m_decodePlacement = running->placement;
          return;
        }
        image->m_downloadState = CLargeTexture::Download::WAITING;
        m_downloadQueue.push_back(image);
        StartNextDownload();
        return;
      }
      image->m_downloadState = CLargeTexture::Download::NONE;
      if (success)
      {
        loader->m_texture->SetBackgroundTexture(image->m_backgroundTexture);
        if (image->m_asyncUpload)
        {
          image->m_memoryUsage = loader->m_texture->GetMemoryUsage();
          image->m_pendingTexture = std::move(loader->m_texture);
        }
        else
          image->SetTexture(std::move(loader->m_texture));
      }
      // Failed jobs retain their texture until job deletion outside this lock.
      // Its GL deletion queue takes the graphics lock; rendering takes that
      // lock before m_listSection. Successful moves already empty the loader.

      // Move from queued to allocated - update both containers and lookup maps
      const std::string& path = image->GetPath();
      m_queuedLookup.erase(path);
      m_queued.erase(it);
      m_allocated.push_back(image);
      m_allocatedLookup[path] = image;
      if (success && image->m_background)
      {
        // Motion may have started again while decoding. The hold keeps the
        // request's original timeout.
        image->m_held = true;
        m_hasDeferred = true;
      }
      QueueUpload(image);
      StartNextUpload();
      break;
    }
  }
  if (downloadEnded)
    StartNextDownload();
}

void CGUILargeTextureManager::WatchCachedImages()
{
  if (m_cachedLink)
    return;
  auto cache = CServiceBroker::GetTextureCache();
  if (!cache)
    return;
  m_cachedLink = std::make_shared<CCachedLink>();
  m_cachedLink->manager = this;
  cache->SetCachedObserver(
      [link = m_cachedLink](const std::string& url)
      {
        std::unique_lock<CCriticalSection> lock(link->section);
        if (link->manager)
          link->manager->OnImageCached(url);
      });
}

bool CGUILargeTextureManager::CachedSince(uint64_t generation, const std::string& url) const
{
  if (url.empty() || m_recentCached.empty())
    return false;
  // Reports after the check were dropped: the cache may have it.
  if (m_recentCached.front().first > generation + 1)
    return true;
  return std::any_of(m_recentCached.begin(), m_recentCached.end(),
                     [generation, &url](const auto& report)
                     { return report.first > generation && report.second == url; });
}

void CGUILargeTextureManager::OnImageCached(const std::string& url)
{
  std::unique_lock<CCriticalSection> lock(m_listSection);
  m_recentCached.emplace_back(++*m_cachedGeneration, url);
  if (m_recentCached.size() > MAX_RECENT_CACHED)
    m_recentCached.pop_front();

  for (auto waiting = m_downloadQueue.begin(); waiting != m_downloadQueue.end();)
  {
    CLargeTexture* image = *waiting;
    if (image->m_cacheURL.empty() || image->m_cacheURL != url)
    {
      ++waiting;
      continue;
    }
    // Cached by another request: a decode job reads it from the cache.
    waiting = m_downloadQueue.erase(waiting);
    image->m_downloadState = CLargeTexture::Download::NONE;
    auto it = std::find_if(m_queued.begin(), m_queued.end(),
                           [image](const auto& entry) { return entry.second == image; });
    if (it != m_queued.end() && it->first == 0)
      StartQueuedImage(it);
  }

  // A download job that has not started would only read the cache, at low priority.
  bool freed = false;
  for (auto download = m_downloadJobs.begin(); download != m_downloadJobs.end();)
  {
    auto queued = DownloadStart::QUEUED;
    if (download->cacheURL.empty() || download->cacheURL != url ||
        !download->start->compare_exchange_strong(queued, DownloadStart::DROPPED))
    {
      ++download;
      continue;
    }
    // Remove the queued job. A worker that already popped it will see DROPPED.
    CServiceBroker::GetJobManager()->CancelJob(download->jobID);
    if (download->wanted)
    {
      const unsigned int jobID = download->jobID;
      auto it = std::find_if(m_queued.begin(), m_queued.end(),
                             [jobID](const auto& entry) { return entry.first == jobID; });
      if (it != m_queued.end())
      {
        it->first = 0;
        it->second->m_downloadState = CLargeTexture::Download::NONE;
        StartQueuedImage(it);
      }
    }
    download = m_downloadJobs.erase(download);
    freed = true;
  }
  if (freed)
    StartNextDownload();
}

void CGUILargeTextureManager::StartNextDownload()
{
  while (!m_downloadQueue.empty())
  {
    if (m_downloadJobs.size() >= MAX_DOWNLOADS)
    {
      // Stop downloads whose images are released, one per waiting image, the
      // most recently started (least far along) first. Their slots return when
      // their jobs end.
      auto stopping = static_cast<std::size_t>(
          std::count_if(m_downloadJobs.begin(), m_downloadJobs.end(),
                        [](const CDownload& d) { return d.stop->load(); }));
      for (auto d = m_downloadJobs.rbegin();
           d != m_downloadJobs.rend() && stopping < m_downloadQueue.size(); ++d)
      {
        if (!d->wanted && !d->stop->load())
        {
          d->stop->store(true, std::memory_order_release);
          ++stopping;
        }
      }
      return;
    }
    CLargeTexture* image = m_downloadQueue.front();
    m_downloadQueue.erase(m_downloadQueue.begin());
    auto it = std::find_if(m_queued.begin(), m_queued.end(),
                           [image](const auto& entry) { return entry.second == image; });
    if (it == m_queued.end())
      continue;
    CDownload download;
    download.path = image->GetPath();
    download.useCache = image->m_useCache;
    download.cacheURL = image->m_cacheURL;
    download.placement = image->m_decodePlacement;
    auto* loader = new CImageLoader(image->GetPath(), image->m_useCache, download.stop,
                                    image->m_decodePlacement, true);
    loader->m_start = download.start;
    // Low priority: a download starts only while fewer than three jobs run, so
    // decodes of cached images go first.
    it->first = CServiceBroker::GetJobManager()->AddJob(loader, this, CJob::PRIORITY_LOW);
    if (it->first == 0)
    {
      // A stopped job manager cannot complete this request; fail it like StartQueuedImage.
      image->m_downloadState = CLargeTexture::Download::NONE;
      m_allocated.push_back(image);
      m_allocatedLookup[image->GetPath()] = image;
      m_queuedLookup.erase(image->GetPath());
      m_queued.erase(it);
      continue;
    }
    image->m_downloadState = CLargeTexture::Download::RUNNING;
    download.jobID = it->first;
    m_downloadJobs.push_back(std::move(download));
  }
}
