#!/usr/bin/env python3
"""Exercise Kodi's external audio selection after directory and database lookup.

Compile the production selection branch with a directory listing double. The
normal filename matcher is a spy. No Kodi database or media files are needed.
"""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

HARNESS = r'''
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using Paths = std::vector<std::string>;
struct Item
{
  std::string path;
  bool m_bIsFolder;
  const std::string& GetPath() const { return path; }
};

struct Listing
{
  std::vector<std::shared_ptr<Item>> entries;
  const auto& GetList() const { return entries; }
  void Add(Item item) { entries.push_back(std::make_shared<Item>(item)); }
};

void ScanPathsForAssociatedItems(const std::string&, const Listing&, const Paths&, Paths& out)
{
  out.push_back("filename matcher called");
}

void Scan(bool useAllExternalAudio, const Listing& items, Paths& vecAudio)
{
  const std::string strAudio = "movie";
  const Paths exts = {".ac3", ".mka"};
  // SELECTION
}

int main()
{
  // The factory seeds the list with the video. Even one bogus extra entry
  // selects multi-source input before Kodi knows if that entry can open.
  int failures = 0;
  auto check = [&](std::string video, Listing items, Paths expected, bool all = true) {
    Paths actual{video};
    Scan(all, items, actual);
    expected.insert(expected.begin(), video);
    if (actual != expected)
    {
      std::cerr << video << " unexpected selection";
      for (const auto& path : actual)
        std::cerr << " [" << path << "]";
      std::cerr << '\n';
      ++failures;
    }
  };

  Listing iso;
  iso.Add({"@eaDir/", true});
  check("movie.iso", iso, {});

  Listing disc;
  for (const auto* folder : {"MAKEMKV/", "CERTIFICATE/", "BDMV/"})
    disc.Add({folder, true});
  check("BDMV/index.bdmv", disc, {});

  Listing mixed;
  mixed.Add({"audio/", true});
  mixed.Add({"commentary.ac3", false});
  mixed.Add({"tracks/", true});
  mixed.Add({"directory.mka", true});
  mixed.Add({"audio/other.mka", false});
  mixed.Add({"tracks/movie.de.ac3", false});
  check("movie.mkv", mixed, {"commentary.ac3", "audio/other.mka", "tracks/movie.de.ac3"});
  check("movie.mkv", mixed, {"filename matcher called"}, false);
  return failures != 0;
}
'''


def main():
    source = (ROOT / 'xbmc/Util.cpp').read_text()
    scan = function(source, 'void CUtil::ScanForExternalAudio(')
    selection = scan[scan.index('if (useAllExternalAudio)'):scan.rindex('}')]
    with tempfile.TemporaryDirectory() as work:
        cpp = Path(work) / 'scan.cpp'
        binary = Path(work) / 'scan'
        cpp.write_text(HARNESS.replace('// SELECTION', selection))
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        str(cpp), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
    print('External audio checks passed for ISO, BDMV, mixed tracks and matcher dispatch')


if __name__ == '__main__':
    main()
