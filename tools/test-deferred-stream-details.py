#!/usr/bin/env python3
"""Exercise playback flag loading with Kodi's job manager and a deterministic worker.

Use the actual loader decision, job and HDR classification code. The worker
clock, database, file I/O and decoded frame are fixtures. No media is needed.
"""
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1] / 'xbmc'


def read(name):
    return (ROOT / name).read_text()


def between(source, start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


def fixture():
    loader = read('video/VideoThumbLoader.cpp')
    dvd = read('cores/VideoPlayer/DVDFileInfo.cpp')
    gui = read('guilib/guiinfo/VideoGUIInfo.cpp')
    assert 'loader.LoadItemForPlayback(*item, m_streamDetailsJobs)' in gui
    assert 'loader.LoadItemForPlayback(*playlistItem, m_streamDetailsJobs)' in gui
    assert 'm_streamDetailsJobs{false, 1, CJob::PRIORITY_LOW_PAUSABLE}' in read(
        'guilib/guiinfo/VideoGUIInfo.h')
    scanner = between(read('video/VideoInfoScanner.cpp'),
                      '    /* As HasStreamDetails() returns true for TV shows',
                      '    CLog::Log(LOGDEBUG, "VideoInfoScanner: Adding new item')
    save = between(read('video/VideoInfoScanner.cpp'),
                   '      lResult = m_database.SetDetailsForMovie(movieDetails, art);',
                   '      movieDetails.m_iDbId = lResult;')
    assert 'return LoadItemLookup(pItem, nullptr);' in loader
    started = between(read('application/Application.cpp'), '  case GUI_MSG_PLAYBACK_STARTED:',
                      '      CServiceBroker::GetGUI()->GetInfoManager().SetCurrentItem(*m_itemCurrentFile);')
    before_load = started.split('m_itemCurrentFile = std::make_shared<CFileItem>(*item);', 1)[1]
    before_load = before_load.split('}', 1)[1].strip()

    manager = read('utils/JobManager.h') + '\n' + read('utils/JobManager.cpp')
    manager = '\n'.join(line for line in manager.splitlines()
                        if not line.startswith(('#include "', '#pragma once')))
    job = between(loader, 'bool ExtractStreamDetails(', 'std::vector<std::string> GetSettingList')
    playback = between(loader, 'void CVideoThumbLoader::LoadItemForPlayback(',
                       'bool CVideoThumbLoader::LoadItemCached(')
    flags = between(loader, '    if (settings->GetBool(CSettings::SETTING_MYVIDEOS_EXTRACTFLAGS)',
                    '\n  }\n  DetectAndAddMissingItemData')
    hdr = between(dvd, '      p->m_strHdrType = CStreamDetails::HdrTypeToString',
                  '      // stack handling')
    frame = between(dvd, '  if (!picture.strDVELType.empty()', '  picture.Reset();')
    return (PRELUDE + manager + DATABASE + FRAME.replace('@FRAME@', frame).replace('@HDR@', hdr)
            + SCAN.replace('@DECISION@', scanner).replace('@SAVE@', save)
            + job + LOADER.replace('@FLAGS@', flags) + playback
            + TESTS.replace('@BEFORE_LOAD@', before_load))


PRELUDE = r"""
#include "utils/Job.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using CCriticalSection = std::recursive_mutex;
enum class ThreadPriority { LOWEST };
struct CEvent {
  void Set() {}
  bool Wait(std::chrono::milliseconds) { return false; }
};
struct CThread {
  static inline std::vector<CThread*> ready;
  explicit CThread(const char*) {}
  virtual ~CThread() = default;
  virtual void Process() = 0;
  void Create(bool) { ready.push_back(this); }
  bool IsAutoDelete() { return true; }
  void StopThread() {}
  void SetPriority(ThreadPriority) {}
  static void Drain() {
    while (!ready.empty()) {
      std::unique_ptr<CThread> worker(ready.back());
      ready.pop_back();
      worker->Process();
    }
  }
};
enum { LOGERROR, LOGDEBUG };
struct CLog {
  template<typename... Args> static void Log(int level, Args...) { assert(level == LOGDEBUG); }
  template<typename... Args> static void LogF(Args...) {}
};
struct CURL { static std::string GetRedacted(const std::string& path) { return path; } };
struct CSettings {
  enum { SETTING_MYVIDEOS_EXTRACTFLAGS, SETTING_MYVIDEOS_EXTRACTHDR10PLUS };
  bool flags = true, hdr10plus = true, writable = true;
  int profile = 1;
  bool GetBool(int setting) { return setting == SETTING_MYVIDEOS_EXTRACTFLAGS ? flags : hdr10plus; }
  int GetCurrentProfileId() { return profile; }
  const CSettings& GetCurrentProfile() { return *this; }
  int getId() const { return profile; }
  bool canWriteDatabases() const { return writable; }
  CSettings* GetProfileManager() { return this; }
  CSettings* GetSettings() { return this; }
} config;
class CJobManager;
struct CServiceBroker {
  static std::shared_ptr<CJobManager> GetJobManager();
  static CSettings* GetSettingsComponent() { return &config; }
};
"""

DATABASE = r"""
std::shared_ptr<CJobManager> CServiceBroker::GetJobManager() {
  static auto manager = std::make_shared<CJobManager>();
  return manager;
}
struct CStreamDetailVideo {
  std::string codec;
  int height = 0, width = 0, duration = 0;
  std::string GetVideoCodec(int) const { return codec; }
  int GetVideoHeight(int) const { return height; }
  int GetVideoWidth(int) const { return width; }
  int GetVideoDuration(int) const { return duration; }
  std::string m_strHdrType, m_strHdrTypeAlt, m_strDvProfile;
};
struct CVideoInfoTag {
  int m_iFileId = -1, m_iDbId = -1;
  std::string m_strFileNameAndPath, m_type;
  CStreamDetailVideo m_streamDetails;
  bool HasStreamDetails() const { return !m_streamDetails.m_strHdrType.empty(); }
  int GetStaticDuration() { return 0; }
  int GetDuration() { return 0; }
  void SetDuration(int) {}
};
struct CFileItem {
  std::string path;
  CVideoInfoTag info;
  bool eligible = true;
  explicit CFileItem(std::string path, bool = false) : path(path) {}
  const std::string& GetPath() const { return path; }
  bool IsVideo() const { return true; }
  bool HasVideoInfoTag() const { return true; }
  const CVideoInfoTag* GetVideoInfoTag() const { return &info; }
  CVideoInfoTag* GetVideoInfoTag() { return &info; }
  int GetArt() { return 0; }
};
std::map<std::string, CStreamDetailVideo> rows;
std::map<std::string, int> ids;
int writes = 0;
struct CVideoDatabase {
  bool Open() { return true; }
  bool GetStreamDetails(CFileItem& item) {
    if (ids.count(item.path)) item.info.m_iFileId = ids.at(item.path);
    if (!rows.count(item.path)) return false;
    item.info.m_streamDetails = rows.at(item.path);
    return true;
  }
  long SetDetailsForMovie(const CVideoInfoTag& tag, int) {
    rows[tag.m_strFileNameAndPath] = tag.m_streamDetails;
    return 1;
  }
  void BeginTransaction() {}
  bool CommitTransaction() { return true; }
  void SetStreamDetailsForFile(const CStreamDetailVideo& v, std::string path) {
    ++writes;
    rows[path] = v;
  }
  void SetStreamDetailsForFileId(const CStreamDetailVideo&, int) { assert(false); }
  void SetDetailsForItem(int, std::string, CVideoInfoTag&, int) { assert(false); }
};
"""

FRAME = r"""
enum class StreamHdrType { HDR_TYPE_DOLBYVISION, HDR_TYPE_HDR10, HDR_TYPE_HDR10PLUS, HDR_TYPE_HLG };
struct CStreamDetails {
  static std::string HdrTypeToString(StreamHdrType hdr) {
    return hdr == StreamHdrType::HDR_TYPE_DOLBYVISION ? "dolbyvision" :
           hdr == StreamHdrType::HDR_TYPE_HDR10 ? "hdr10" :
           hdr == StreamHdrType::HDR_TYPE_HLG ? "hlg" : "hdr10plus";
  }
};
struct Video {
  StreamHdrType hdr_type = StreamHdrType::HDR_TYPE_DOLBYVISION;
  struct { int dv_profile = 7, dv_bl_signal_compatibility_id = 6; bool el_present_flag = true; } dovi;
} video;
struct { std::string strDVELType = "FEL"; bool hasHdr10Plus = false; } picture;
int probes = 0, decodes = 0;
std::function<void()> duringProbe;
bool GetHdrDetailsFromFrame(Video*, int, CStreamDetailVideo& vDetail) {
  ++decodes;
  @FRAME@
  return true;
}
struct CDVDFileInfo {
  static bool CanExtract(CFileItem& item) { return item.eligible; }
  static bool GetFileStreamDetails(CFileItem* item) {
    ++probes;
    if (item->path == "missing") return false;
    if (duringProbe) duringProbe();
    auto* p = &item->info.m_streamDetails;
    auto* vstream = &video;
    int pDemux = 0;
    @HDR@
    return true;
  }
};
"""

SCAN = r"""
// Run the scanner's flag check and movie persistence call. Bypass scraping,
// trailer lookup and set assignment, which need a complete media library.
void ScanMovie(CFileItem* pItem) {
  CVideoDatabase m_database;
  auto& movieDetails = *pItem->GetVideoInfoTag();
  movieDetails.m_strFileNameAndPath = pItem->GetPath();
  int art = 0;
  long lResult = -1;
  @DECISION@
  @SAVE@
  assert(lResult > 0);
}
"""

LOADER = r"""
struct CVideoThumbLoader {
  CVideoDatabase db;
  CVideoDatabase* m_videoDatabase = &db;
  void LoadItemCached(CFileItem* item) { db.GetStreamDetails(*item); }
  void LoadItemForPlayback(CFileItem& item, CJobQueue& jobs);
  void LoadItemLookup(CFileItem* pItem, CJobQueue* jobs) {
    auto* settings = &config;
    @FLAGS@
  }
};
"""

TESTS = r"""
int main() {
  auto manager = CServiceBroker::GetJobManager();
  CJobQueue queue(false, 1, CJob::PRIORITY_LOW_PAUSABLE);
  auto resume = [&] {
    manager->UnPauseJobs();
    CThread::Drain();
    assert(!queue.IsProcessing());
  };
  auto play = [&](CFileItem& item) {
    CVideoThumbLoader loader;
    loader.LoadItemForPlayback(item, queue);
  };

  // Repeated GUI requests, then replacement. Both items and loaders go away.
  manager->PauseJobs();   // OnPlayBackStarted posts a GUI message.
  manager->UnPauseJobs(); // ProcessSlow still sees the previous idle item.
  {
    CFileItem first("first"), second("second");
    auto* m_itemCurrentFile = &first;
    @BEFORE_LOAD@
    play(*m_itemCurrentFile);
    play(first);
    assert(!queue.AddJob(new CStreamDetailsJob(first)));
    first.path = "changed";
    play(second);
    assert(!first.info.HasStreamDetails());
  }
  assert(probes == 0 && writes == 0 && queue.IsProcessing());
  CThread::Drain(); // Any worker already awake would time out during playback.
  assert(probes == 0);
  resume(); // No unrelated submission to start a worker.
  assert(probes == 2 && writes == 2 && rows.size() == 2);
  assert(rows.at("first").m_strDvProfile == "7.6 FEL" && rows.count("second"));

  manager->PauseJobs();
  CFileItem cached("first"), disabled("off"), blocked("blocked");
  play(cached);
  assert(cached.info.HasStreamDetails());
  config.flags = false;
  play(disabled);
  config.flags = true;
  blocked.eligible = false;
  play(blocked);
  assert(!queue.IsProcessing());

  // A normal lookup and a library scan still probe immediately, even while
  // playback jobs are paused. The winner's HDR fields survive the queued job.
  CFileItem queued("scan"), scan("scan"), regular("regular");
  play(queued);
  picture = {"MEL", true};
  CVideoThumbLoader loader;
  loader.LoadItemLookup(&regular, nullptr);
  assert(rows.at("regular").m_strDvProfile == "7.6 MEL");
  assert(rows.at("regular").m_strHdrTypeAlt == "hdr10plus");
  const int beforeScan = probes;
  ScanMovie(&scan);
  assert(probes == beforeScan + 1);
  assert(rows.at("scan").m_strHdrType == "dolbyvision");
  assert(rows.at("scan").m_strHdrTypeAlt == "hdr10plus");
  assert(rows.at("scan").m_strDvProfile == "7.6 MEL");
  CFileItem off("off-scan"), complete("nfo");
  config.flags = false;
  ScanMovie(&off);
  config.flags = true;
  complete.info.m_streamDetails.codec = "hevc";
  complete.info.m_streamDetails.width = 3840;
  complete.info.m_streamDetails.height = 2160;
  complete.info.m_streamDetails.duration = 90;
  ScanMovie(&complete);
  assert(probes == beforeScan + 1);
  assert(rows.at("nfo").m_strHdrType.empty() && rows.at("off-scan").m_strHdrType.empty());
  const int before = probes;
  resume();
  assert(probes == before && rows.at("scan").m_strDvProfile == "7.6 MEL");

  manager->PauseJobs();
  CFileItem race("race"), missing("missing"), removed("removed");
  ids["removed"] = 42;
  play(removed);
  ids["removed"] = 43;
  play(missing);
  play(race);
  picture = {"FEL", false};
  duringProbe = [&] { rows["race"] = rows.at("scan"); };
  resume();
  duringProbe = {};
  assert(probes == before + 2 && writes == 3 && !rows.count("missing"));
  assert(rows.at("race").m_strDvProfile == "7.6 MEL");

  manager->PauseJobs();
  play(disabled);
  config.flags = false;
  resume();
  config.flags = true;
  manager->PauseJobs();
  play(disabled);
  ++config.profile;
  resume();
  manager->PauseJobs();
  play(disabled);
  config.writable = false;
  resume();
  config.writable = true;
  assert(probes == before + 2);

  // Keep the database identity separate from the transient playback URL.
  manager->PauseJobs();
  CFileItem resolved("resolved");
  resolved.info.m_strFileNameAndPath = "library";
  ids["library"] = resolved.info.m_iFileId = 57;
  play(resolved);
  resume();
  assert(rows.at("library").m_strDvProfile == "7.6 FEL" && !rows.count("resolved"));

  manager->PauseJobs();
  CFileItem cancelled("cancelled");
  play(cancelled);
  duringProbe = [&] { queue.CancelJobs(); };
  resume();
  duringProbe = {};
  assert(!rows.count("cancelled"));

  const int frames = decodes;
  video.hdr_type = StreamHdrType::HDR_TYPE_HDR10;
  config.hdr10plus = false;
  CFileItem hdr("hdr"), plus("plus"), p5("p5");
  CDVDFileInfo::GetFileStreamDetails(&hdr);
  assert(decodes == frames && hdr.info.m_streamDetails.m_strHdrType == "hdr10");
  config.hdr10plus = true;
  picture = {"", true};
  ScanMovie(&plus);
  assert(decodes == frames + 1 && rows.at("plus").m_strHdrType == "hdr10plus");
  video = {StreamHdrType::HDR_TYPE_DOLBYVISION, {5, 0, false}};
  CDVDFileInfo::GetFileStreamDetails(&p5);
  assert(decodes == frames + 1 && p5.info.m_streamDetails.m_strDvProfile == "5.0");
  manager->CancelJobs();
}
"""


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        binary = Path(tmp) / 'deferred'
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++17', '-pthread', '-I', str(ROOT),
                        '-x', 'c++', '-', '-o', str(binary)], input=fixture(), text=True, check=True)
        subprocess.run([binary], check=True, timeout=10)
    print('Deferred playback, queue resume and synchronous HDR scan checks passed')
