#!/usr/bin/env python3
"""Check when Kodi skips Information for TV source folders and their episodes."""
from pathlib import Path
import subprocess
import tempfile

VIDEO = Path(__file__).resolve().parents[1] / "xbmc/video"
database = (VIDEO / "VideoDatabase.cpp").read_text()
window = (VIDEO / "windows/GUIWindowVideoBase.cpp").read_text()

# Exercise the TV scraper decision at the end of GetScraperForPath. iFound
# counts directories visited, starting at one for the item's own directory.
lookup = database.index("bool& foundDirectly)", database.index("ScraperPtr CVideoDatabase::GetScraperForPath("))
start = database.index("if (scraper->Content() == CONTENT_TVSHOWS)", lookup)
stop = database.index("else if (scraper->Content() == CONTENT_MOVIES)", start)
direct = database.index("foundDirectly = ", stop)
flags = database[start:stop] + database[direct:database.index("return scraper;", direct)]
# The shared Information action returns early between closing the database
# and preparing the selected item for ShowInfoAndRefresh.
action = window.index("bool CGUIWindowVideoBase::OnItemInfo(const CFileItem&")
end = window.index("CFileItem item(fileItem);", action)
close = "m_database.Close();"
guard = window[window.rindex(close, action, end) + len(close):end]

source = r"""
#include <cassert>
enum { CONTENT_TVSHOWS, CONTENT_MOVIES, CONTENT_MUSICVIDEOS };
struct Scraper { int Content() const { return CONTENT_TVSHOWS; } };
struct Settings { bool parent_name, parent_name_root; int recurse; };
enum { MediaTypeEpisode, MediaTypeMovie };
struct Tag { int m_type, m_iDbId; };
struct Item {
  bool m_bIsFolder;
  const Tag* tag;
  const Tag* GetVideoInfoTag() const { return tag; }
};
bool skipsInfo(bool folder, int depth, bool singleShow, int id=1, int type=MediaTypeEpisode) {
  Tag tag{type,id};
  const Item fileItem{folder, id == -2 ? nullptr : &tag};
  (void)fileItem;
  Settings settings{singleShow,false,0};
  Scraper tv;
  Scraper* scraper=&tv;
  bool foundDirectly=false;
  int iFound=depth;
  @FLAGS@
  @GUARD@
  return false;
}
int main() {
  // Two copies of the same episode, one inheriting the scraper from the
  // library root and one under a season with a directly assigned scraper.
  assert(!skipsInfo(false,3,false,101));
  assert(!skipsInfo(false,1,false,102));
  assert(!skipsInfo(false,1,true));
  assert(skipsInfo(true,1,false));
  assert(!skipsInfo(true,1,true));
  assert(!skipsInfo(true,2,false));
  assert(skipsInfo(false,1,false,-1)); // unindexed
  assert(skipsInfo(false,1,false,-2)); // no video tag
  assert(skipsInfo(false,1,false,103,MediaTypeMovie));
}
""".replace("@FLAGS@", flags).replace("@GUARD@", guard)

with tempfile.TemporaryDirectory() as work:
    binary = Path(work) / "episode-info"
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-x", "c++",
                    "-", "-o", binary], input=source, text=True, check=True)
    subprocess.run([binary], check=True)
print("Episode Information and TV source folder handling: PASS")
