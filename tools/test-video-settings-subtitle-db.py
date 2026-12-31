#!/usr/bin/env python3
"""Run the video database subtitle-identity read/write and migration SQL in SQLite.

Also rewrites the stream details of a file, with the speaker layout column and without it.

Requires Python 3, a C++17 compiler and SQLite 3.35+ development files.
"""
import pathlib
import re
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]


def method(source, signature):
    start = source.index(signature)
    end = source.index('\n}', start) + 2
    return source[start:end]


def fixture_source():
    db = (ROOT / 'xbmc/video/VideoDatabase.cpp').read_text()
    settings = (ROOT / 'xbmc/cores/VideoSettings.h').read_text()
    sqlite = (ROOT / 'xbmc/dbwrappers/sqlitedataset.cpp').read_text()
    create = re.search(r'm_pDS->exec\("CREATE TABLE settings .*?\);', db, re.S)[0]
    additions = '\n'.join(re.findall(r'  AddMissingColumn\("settings", .*?\);', db))
    fields = method(settings, 'class CVideoSettings\n').replace('CVideoSettings();',
                                                               'CVideoSettings() = default;')
    identity = method(settings, 'struct SubtitleIdentity')
    streams = re.search(r'm_pDS->exec\("CREATE TABLE streamdetails .*?\);', db, re.S)[0]
    rows = (ROOT / 'xbmc/video/StoredStreamDetails.cpp').read_text()
    columns = db.index('namespace\n{\n//! \\brief Every column this build writes to streamdetails')
    return (PREAMBLE + identity + ';\n' + fields + ';\n' +
            method(sqlite, 'std::string SqliteDatabase::vprepare(') + '\n' +
            DATABASE + method(db, 'static bool HasSubtitleIdentityColumns(') + '\n' +
            method(db, 'bool CVideoDatabase::GetVideoSettings(int') + '\n' +
            method(db, 'void CVideoDatabase::SetVideoSettings(int') + '\n' +
            method(db, 'bool CVideoDatabase::HasColumn(') + '\n' +
            method(db, 'void CVideoDatabase::AddMissingColumn(') + '\n' +
            rows[rows.index('namespace VIDEO'):] + 'using namespace VIDEO;\n' +
            db[columns:db.index('void CVideoDatabase::SetStreamDetailsForFile(', columns)] +
            method(db, 'void CVideoDatabase::SetStreamDetailsForFileId(') + '\n' +
            'void CVideoDatabase::CreateStreamDetails() {' + streams + '}\n' +
            'void CVideoDatabase::Create() {' + create + '}\n' +
            'void CVideoDatabase::Migrate() {' + additions + '}\n' + CASES)


PREAMBLE = r'''
#include <sqlite3.h>
#include <strings.h>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>
#include "video/StoredStreamDetails.h"
using EINTERLACEMETHOD = int;
using ESCALINGMETHOD = int;
using ETONEMAPMETHOD = int;

struct Dataset;
struct SqliteDatabase {
  sqlite3* db;
  static std::string vprepare(const char*, va_list);
  Dataset* CreateDataset();
};
enum { LOGERROR, LOGINFO };
struct CLog { template<class... Args> static void Log(Args&&...) {} };
struct StringUtils {
  static bool EqualsNoCase(const std::string& a, const std::string& b) {
    return strcasecmp(a.c_str(), b.c_str()) == 0;
  }
  static std::string Join(const std::vector<std::string>& parts, const char* delimiter) {
    std::string joined;
    for (const auto& part : parts) joined += (joined.empty() ? "" : delimiter) + part;
    return joined;
  }
  static std::string Format(const char*, double value) { return std::to_string(value); }
};
struct CStreamDetail { enum StreamType { VIDEO, AUDIO, SUBTITLE }; };
// A film with two audio streams, the second of which names no speakers, and a subtitle.
struct CStreamDetails {
  int GetVideoStreamCount() const { return 1; }
  std::string GetVideoCodec(int) const { return "hevc"; }
  float GetVideoAspect(int) const { return 1.78f; }
  int GetVideoWidth(int) const { return 3840; }
  int GetVideoHeight(int) const { return 2160; }
  int GetVideoDuration(int = 0) const { return 0; }
  std::string GetStereoMode(int) const { return ""; }
  std::string GetVideoLanguage(int) const { return ""; }
  std::string GetVideoHdrType(int) const { return "hdr10"; }
  std::string GetVideoHdrTypeAlt(int) const { return ""; }
  std::string GetVideoDvProfile(int) const { return ""; }
  int GetAudioStreamCount() const { return 2; }
  std::string GetAudioCodec(int i) const { return i == 1 ? "dtshd_ma" : "pcm"; }
  int GetAudioChannels(int) const { return 6; }
  std::string GetAudioLanguage(int) const { return "eng"; }
  std::string GetAudioLayout(int i) const { return i == 1 ? "6.0" : ""; }
  int GetSubtitleStreamCount() const { return 1; }
  std::string GetSubtitleLanguage(int) const { return "dut"; }
};
enum { VIDEODB_ID_RUNTIME, VIDEODB_ID_EPISODE_RUNTIME, VIDEODB_ID_MUSICVIDEO_RUNTIME };
'''


DATABASE = r'''
enum fType { ft_String, ft_Float, ft_Double, ft_LongDouble };
struct Value {
  sqlite3_stmt* s;
  int i;
  int get_asInt() const { return sqlite3_column_int(s, i); }
  bool get_asBool() const { return get_asInt() != 0; }
  double get_asDouble() const { return sqlite3_column_double(s, i); }
  float get_asFloat() const { return static_cast<float>(get_asDouble()); }
  fType get_fType() const { return sqlite3_column_type(s, i) == SQLITE_FLOAT ? ft_Double : ft_String; }
  bool get_isNull() const { return sqlite3_column_type(s, i) == SQLITE_NULL; }
  std::string get_asString() const {
    const auto* text = sqlite3_column_text(s, i);
    return text ? reinterpret_cast<const char*>(text) : "";
  }
};
using field_value = Value;
struct Dataset {
  sqlite3* db = nullptr;
  bool shared = false;
  sqlite3_stmt* stmt = nullptr;
  int result = SQLITE_DONE;
  int prepareErrors = 0;
  Dataset() { assert(sqlite3_open(":memory:", &db) == SQLITE_OK); }
  explicit Dataset(sqlite3* other) : db(other), shared(true) {}
  ~Dataset() { close(); if (!shared) sqlite3_close(db); }
  void exec(const std::string& sql) {
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
      throw std::runtime_error(sqlite3_errmsg(db));
  }
  void query(const std::string& sql) {
    close();
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK)
    {
      ++prepareErrors;
      throw std::runtime_error(sqlite3_errmsg(db));
    }
    result = sqlite3_step(stmt);
    assert(result == SQLITE_ROW || result == SQLITE_DONE);
  }
  int num_rows() const { return result == SQLITE_ROW; }
  bool eof() const { return result != SQLITE_ROW; }
  void next() { result = sqlite3_step(stmt); }
  int fieldCount() const { return sqlite3_column_count(stmt); }
  const char* fieldName(int i) const { return sqlite3_column_name(stmt, i); }
  void close() { sqlite3_finalize(stmt); stmt = nullptr; }
  int fieldIndex(const char* name) const {
    for (int i = 0; i < sqlite3_column_count(stmt); ++i)
      if (std::string(sqlite3_column_name(stmt, i)) == name) return i;
    return -1;
  }
  Value fv(int i) const { return {stmt, i}; }
  Value fv(const char* name) const {
    const int i = fieldIndex(name);
    assert(i >= 0);
    return {stmt, i};
  }
};
Dataset* SqliteDatabase::CreateDataset() { return new Dataset(db); }
struct CVideoDatabase {
  bool m_sqlite = true;
  Dataset dataset;
  Dataset* m_pDS = &dataset;
  SqliteDatabase sqlite{dataset.db};
  SqliteDatabase* m_pDB = &sqlite;
  std::string PrepareSQL(const char* format, ...) const {
    va_list args;
    va_start(args, format);
    auto sql = sqlite.vprepare(format, args);
    va_end(args);
    return sql;
  }
  bool GetVideoSettings(int, CVideoSettings&);
  void SetVideoSettings(int, const CVideoSettings&);
  bool HasColumn(const std::string&, const std::string&);
  void AddMissingColumn(const std::string&, const std::string&, const std::string&);
  void SetStreamDetailsForFileId(const CStreamDetails&, int, bool = false);
  void CreateStreamDetails();
  void Create();
  void Migrate();
};
'''


CASES = r'''
void rewriteStreamDetails() {
  CVideoDatabase db;
  db.CreateStreamDetails();
  const auto rewritten = [&db](const std::string& layout) {
    db.SetStreamDetailsForFileId({}, 7);
    db.dataset.query("SELECT group_concat(iStreamType || coalesce(strVideoCodec, '') || "
                     "coalesce(strAudioCodec || iAudioChannels || ' ' || " + layout + ", '') || "
                     "coalesce(strSubtitleLanguage, ''), ', ') AS details FROM streamdetails");
    const std::string details = db.dataset.fv("details").get_asString();
    db.dataset.close();
    return details;
  };
  // First a file without any rows, then the same file again.
  for (int i = 0; i < 2; ++i)
    assert(rewritten("strAudioLayout") == "0hevc, 1dtshd_ma6 6.0, 1pcm6 , 2dut");

  // A library that takes rows but no new column, like a server where Kodi may not alter tables.
  db.dataset.exec("ALTER TABLE streamdetails DROP COLUMN strAudioLayout");
  sqlite3_set_authorizer(db.dataset.db, [](void*, int action, const char*, const char*, const char*,
                         const char*) { return action == SQLITE_ALTER_TABLE ? SQLITE_DENY : SQLITE_OK; },
                         nullptr);
  db.AddMissingColumn("streamdetails", "strAudioLayout", "text");
  assert(!db.HasColumn("streamdetails", "strAudioLayout"));
  for (int i = 0; i < 2; ++i) {
    assert(rewritten("'-'") == "0hevc, 1dtshd_ma6 -, 1pcm6 -, 2dut");
    if (i == 0) db.dataset.exec("DELETE FROM streamdetails");
  }
}

int main() {
  rewriteStreamDetails();
  CVideoDatabase db;
  db.Create();

  // A missing optional column must not cause an SQL error, even one HasColumn catches.
  db.dataset.exec("CREATE TABLE streamdetails (strAudioCodec text)");
  assert(!db.HasColumn("streamdetails", "strAudioProfile"));
  assert(db.dataset.prepareErrors == 0);
  db.dataset.exec("ALTER TABLE streamdetails ADD straudioprofile text");
  assert(db.HasColumn("streamdetails", "strAudioProfile"));

  CVideoSettings chosen{}, loaded{};
  chosen.m_SubtitleStream = 1;
  chosen.m_SubtitleOn = true;
  chosen.m_subtitleIdentity = SubtitleIdentity{false, "eng", "", false};
  db.SetVideoSettings(4, chosen);
  assert(db.GetVideoSettings(4, loaded) && loaded.m_SubtitleStream == -1);
  assert(loaded.m_subtitleIdentity == chosen.m_subtitleIdentity);

  // A previous p3i database still supports the original identity columns.
  db.dataset.exec("ALTER TABLE settings DROP COLUMN SubtitleForced");
  chosen.m_subtitleIdentity->forced = true;
  db.SetVideoSettings(4, chosen);
  assert(db.GetVideoSettings(4, loaded) && loaded.m_subtitleIdentity);
  assert(!loaded.m_subtitleIdentity->forced.has_value() && loaded.m_SubtitleStream == -1);
  db.Migrate();
  assert(db.GetVideoSettings(4, loaded) && loaded.m_subtitleIdentity);
  assert(!loaded.m_subtitleIdentity->forced.has_value() && loaded.m_subtitleIdentity->language == "eng");
  db.SetVideoSettings(4, loaded);
  db.dataset.query("SELECT SubtitleForced FROM settings WHERE idFile=4");
  assert(db.dataset.fv("SubtitleForced").get_isNull());
  db.dataset.close();

  // Simulate a pre-extension table, preserving all its original columns.
  db.dataset.exec("ALTER TABLE settings DROP COLUMN SubtitleForced");
  db.dataset.exec("ALTER TABLE settings DROP COLUMN SubtitleExternal");
  db.dataset.exec("ALTER TABLE settings DROP COLUMN SubtitleLanguage");
  db.dataset.exec("ALTER TABLE settings DROP COLUMN SubtitleFilename");
  chosen.m_SubtitleStream = 3;
  chosen.m_subtitleIdentity = SubtitleIdentity{true, "dut", "L'été 100% (v2).srt"};
  db.SetVideoSettings(1, chosen);
  assert(db.GetVideoSettings(1, loaded));
  assert(!loaded.m_subtitleIdentity && loaded.m_SubtitleStream == 3 && loaded.m_SubtitleOn);
  db.dataset.exec("ALTER TABLE settings ADD SubtitleLanguage text");
  chosen.m_SubtitleStream = 4;
  db.SetVideoSettings(1, chosen);
  assert(db.GetVideoSettings(1, loaded) && loaded.m_SubtitleStream == 4);
  db.Migrate();
  db.Migrate();
  assert(db.GetVideoSettings(1, loaded) && !loaded.m_subtitleIdentity && loaded.m_SubtitleStream == 4);
  db.dataset.exec("UPDATE settings SET SubtitleStream=-1 WHERE idFile=1");
  assert(db.GetVideoSettings(1, loaded) && !loaded.m_subtitleIdentity && loaded.m_SubtitleStream == -1);

  db.SetVideoSettings(1, chosen); // UPDATE an existing row
  db.SetVideoSettings(2, chosen); // INSERT a new row
  for (int id : {1, 2}) {
    assert(db.GetVideoSettings(id, loaded));
    assert(loaded.m_SubtitleOn && loaded.m_SubtitleStream == -1 && loaded.m_subtitleIdentity);
    assert(loaded.m_subtitleIdentity->external && loaded.m_subtitleIdentity->language == "dut");
    assert(loaded.m_subtitleIdentity->filename == chosen.m_subtitleIdentity->filename);
  }
  db.dataset.exec("UPDATE settings SET SubtitleStream=2 WHERE idFile=1");
  assert(db.GetVideoSettings(1, loaded) && loaded.m_SubtitleStream == 2 && !loaded.m_subtitleIdentity);
  chosen.m_subtitleIdentity = SubtitleIdentity{false, "eng", ""};
  db.SetVideoSettings(1, chosen);
  assert(db.GetVideoSettings(1, loaded) && loaded.m_subtitleIdentity && !loaded.m_subtitleIdentity->external);
  assert(loaded.m_subtitleIdentity->language == "eng" && loaded.m_subtitleIdentity->filename.empty());
  assert(!loaded.m_subtitleIdentity->forced.has_value());
  for (bool forced : {true, false}) {
    chosen.m_subtitleIdentity->forced = forced;
    for (int id : {1, 5}) {
      db.SetVideoSettings(id, chosen);
      assert(db.GetVideoSettings(id, loaded) && loaded.m_SubtitleStream == -1);
      assert(loaded.m_subtitleIdentity == chosen.m_subtitleIdentity);
    }
  }
  db.dataset.exec("UPDATE settings SET SubtitleStream=2 WHERE idFile=5");
  assert(db.GetVideoSettings(5, loaded) && loaded.m_SubtitleStream == 2 && !loaded.m_subtitleIdentity);
  chosen.m_subtitleIdentity.reset();
  chosen.m_SubtitleOn = false;
  for (int id : {1, 3}) {
    db.SetVideoSettings(id, chosen);
    assert(db.GetVideoSettings(id, loaded));
    assert(!loaded.m_SubtitleOn && !loaded.m_subtitleIdentity && loaded.m_SubtitleStream == 4);
    db.dataset.query("SELECT * FROM settings WHERE idFile=" + std::to_string(id));
    assert(db.dataset.fv("SubtitleExternal").get_isNull());
    assert(db.dataset.fv("SubtitleForced").get_isNull());
    db.dataset.close();
  }
  assert(!db.GetVideoSettings(9, loaded));
  assert(db.dataset.prepareErrors == 0);
  std::puts("SQLite subtitle identity: forced/full replay, migration, partial schema, reset and numeric override passed");
  std::puts("SQLite stream details: rewrite with and without the layout column passed");
}
'''


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(prefix='subtitle-settings-db-') as directory:
        path = pathlib.Path(directory)
        source = path / 'test.cpp'
        binary = path / 'test'
        source.write_text(fixture_source())
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', str(source),
                        '-I', str(ROOT / 'xbmc'), '-lsqlite3', '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
