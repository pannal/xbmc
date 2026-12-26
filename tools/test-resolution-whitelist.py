#!/usr/bin/env python3
"""Empty whitelist keeps the exact refresh rate (FindResolutionFromWhitelist).

The change has two claims, and this test checks only those:
1. the only choices that differ from the base commit are exact rates that an
   empty whitelist without the double refresh rate setting now keeps instead of
   doubling;
2. in the closest-resolution search, which the change touches, an empty
   whitelist chooses what a user whitelist holding the same modes chooses
   whenever that one finds the exact rate. The search for the source's exact
   resolution comes first and is unchanged: there an empty whitelist still
   falls back to double and 3:2 rates without their settings (720p50 for 720p25
   on a 720p desktop, where a user whitelist goes on to 1080p25), so the
   comparison covers only choices that reach the closest-resolution search.
plus the reported cases: 720x480 at 25 and 29.97 fps on a 2160p desktop.

Compiles the real CResolutionUtils::ChooseBestResolution and
FindResolutionFromWhitelist from the working tree, and the same two functions
from a base commit, against one fake display (mode list, desktop, current video
mode, whitelist and its two settings). Refresh rate overrides from
advancedsettings.xml are stubbed out (none set).

The matrix (mode lists and orders, TVs with and without 4096-wide or 50 Hz
modes, 720p, 1080p and 2160p desktops, source sizes, frame rates, user lists and the
two whitelist settings) only varies the inputs of these two claims; it adds no
requirements of its own.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

PRELUDE = r'''
#include "utils/MathUtils.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

#define D3DPRESENTFLAG_INTERLACED 1
#define D3DPRESENTFLAG_WIDESCREEN 2
#define D3DPRESENTFLAG_PROGRESSIVE 4
#define D3DPRESENTFLAG_MODE3DSBS 8
#define D3DPRESENTFLAG_MODE3DTB 16
#define D3DPRESENTFLAG_MODE3DFP 32

enum RENDER_STEREO_MODE
{
  RENDER_STEREO_MODE_OFF,
  RENDER_STEREO_MODE_SPLIT_HORIZONTAL,
  RENDER_STEREO_MODE_SPLIT_VERTICAL,
  RENDER_STEREO_MODE_HARDWAREBASED = 8,
};
using RESOLUTION = int;
enum { LOGDEBUG, LOGINFO };
struct CLog
{
  template<typename... Args>
  static void Log(int, Args&&...) {}
};
struct RESOLUTION_INFO
{
  int iWidth = 0, iHeight = 0, iScreenWidth = 0, iScreenHeight = 0;
  uint32_t dwFlags = D3DPRESENTFLAG_PROGRESSIVE;
  float fRefreshRate = 0;
  std::string strMode;
};
struct CVariant
{
  explicit CVariant(std::string value) : s(std::move(value)) {}
  const std::string& asString() const { return s; }
  std::string s;
};
struct World
{
  std::vector<RESOLUTION_INFO> modes;
  RESOLUTION desktop = 0;
  RESOLUTION video = 0;
  std::vector<std::string> whitelist;
  bool doubleRate = false;
  bool preferNative = false;
  bool pulldown = false;
  RENDER_STEREO_MODE stereo = RENDER_STEREO_MODE_OFF;
} W;
struct CSettings
{
  static constexpr int SETTING_VIDEOSCREEN_WHITELIST = 1;
};
struct Settings
{
  std::vector<CVariant> GetList(int)
  {
    std::vector<CVariant> list;
    for (const auto& mode : W.whitelist)
      list.emplace_back(mode);
    return list;
  }
  bool GetBool(const char* id)
  {
    const std::string setting(id);
    if (setting == "videoscreen.whitelistdoublerefreshrate")
      return W.doubleRate;
    if (setting == "videoscreen.whitelistprefernative")
      return W.preferNative;
    if (setting == "videoscreen.whitelistpulldown")
      return W.pulldown;
    std::abort();
  }
};
struct SettingsComponent
{
  Settings settings;
  Settings* GetSettings() { return &settings; }
};
struct Gfx
{
  RESOLUTION_INFO GetResInfo(RESOLUTION res) { return W.modes.at(res); }
  RENDER_STEREO_MODE GetRequestedStereoMode() { return W.stereo; }
  void GetAllowedResolutions(std::vector<RESOLUTION>& list)
  {
    list.clear();
    for (size_t i = 0; i < W.modes.size(); ++i)
      list.push_back(static_cast<RESOLUTION>(i));
  }
  RESOLUTION GetVideoResolution() { return W.video; }
};
struct WinSystem
{
  Gfx gfx;
  Gfx& GetGfxContext() { return gfx; }
};
struct CServiceBroker
{
  static WinSystem* GetWinSystem()
  {
    static WinSystem window;
    return &window;
  }
  static SettingsComponent* GetSettingsComponent()
  {
    static SettingsComponent component;
    return &component;
  }
};
struct CDisplaySettings
{
  static CDisplaySettings& GetInstance()
  {
    static CDisplaySettings settings;
    return settings;
  }
  auto GetWhitelist() { return CServiceBroker::GetSettingsComponent()->GetSettings()->GetList(CSettings::SETTING_VIDEOSCREEN_WHITELIST); }
  RESOLUTION GetCurrentResolution() { return W.desktop; }
  std::string GetStringFromRes(RESOLUTION res) { return std::to_string(res); }
  RESOLUTION GetResFromString(const std::string& mode) { return std::stoi(mode); }
};
namespace
{
const char* SETTING_VIDEOSCREEN_WHITELIST_PULLDOWN{"videoscreen.whitelistpulldown"};
const char* SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE{
    "videoscreen.whitelistdoublerefreshrate"};
const char* SETTING_VIDEOSCREEN_WHITELIST_PREFERNATIVE{"videoscreen.whitelistprefernative"};
} // namespace

#define UTILS(NAME) \
  namespace NAME \
  { \
  struct CResolutionUtils \
  { \
    static RESOLUTION ChooseBestResolution(float fps, int width, int height, bool is3D); \
    static void FindResolutionFromWhitelist( \
        float fps, int width, int height, bool is3D, RESOLUTION& resolution); \
    static bool FindResolutionFromOverride(float, int, bool, RESOLUTION&, float&, bool) \
    { \
      return false; \
    } \
  }; \
  }
UTILS(base)
UTILS(work)
namespace base
{
@BASE@
} // namespace base
namespace work
{
@WORK@
} // namespace work
'''

TESTS = r'''
constexpr float R23976 = 24000.0f / 1001.0f;
constexpr float R2997 = 30000.0f / 1001.0f;
constexpr float R5994 = 60000.0f / 1001.0f;

void Add(std::vector<RESOLUTION_INFO>& modes, int w, int h, float rate)
{
  RESOLUTION_INFO info;
  info.iWidth = info.iScreenWidth = w;
  info.iHeight = info.iScreenHeight = h;
  info.fRefreshRate = rate;
  info.strMode = std::to_string(w) + "x" + std::to_string(h) + "@" + std::to_string(rate);
  modes.push_back(info);
}

// A TV as the AML mode list offers it: 1080p or 2160p, with or without
// 4096-wide modes, and one that has 25 Hz but no 50 Hz modes.
std::vector<RESOLUTION_INFO> TvModes(bool uhd, bool smpte, bool no50 = false)
{
  std::vector<RESOLUTION_INFO> modes;
  Add(modes, 720, 480, R5994);
  Add(modes, 720, 576, 50);
  for (float rate : {50.0f, R5994, 60.0f})
    Add(modes, 1280, 720, rate);
  for (float rate : {R23976, 24.0f, 25.0f, R2997, 30.0f, 50.0f, R5994, 60.0f})
    Add(modes, 1920, 1080, rate);
  if (uhd)
    for (float rate : {R23976, 24.0f, 25.0f, R2997, 30.0f, 50.0f, R5994, 60.0f})
      Add(modes, 3840, 2160, rate);
  if (smpte)
    for (float rate : {24.0f, 25.0f, 30.0f, 50.0f, 60.0f})
      Add(modes, 4096, 2160, rate);
  if (no50)
    modes.erase(std::remove_if(modes.begin(), modes.end(),
                               [](const RESOLUTION_INFO& info)
                               { return MathUtils::FloatEquals(info.fRefreshRate, 50.0f, 0.01f); }),
                modes.end());
  return modes;
}

RESOLUTION Find(int w, int h, float rate)
{
  for (size_t i = 0; i < W.modes.size(); ++i)
    if (W.modes[i].iScreenWidth == w && W.modes[i].iScreenHeight == h &&
        MathUtils::FloatEquals(W.modes[i].fRefreshRate, rate, 0.01f))
      return static_cast<RESOLUTION>(i);
  std::abort();
}

RESOLUTION Base(float fps, int w, int h)
{
  W.video = W.desktop;
  return base::CResolutionUtils::ChooseBestResolution(fps, w, h, false);
}

RESOLUTION Work(float fps, int w, int h)
{
  W.video = W.desktop;
  return work::CResolutionUtils::ChooseBestResolution(fps, w, h, false);
}

float Rate(RESOLUTION res) { return W.modes.at(res).fRefreshRate; }
bool Same(float a, float b) { return MathUtils::FloatEquals(a, b, 0.01f); }

// The modes the default whitelist takes at the desktop, in the same order.
std::vector<std::string> DefaultList()
{
  const RESOLUTION_INFO desktop = W.modes.at(W.desktop);
  std::vector<std::string> list;
  for (size_t i = 0; i < W.modes.size(); ++i)
    if (W.modes[i].iScreenWidth >= desktop.iScreenWidth)
      list.push_back(std::to_string(i));
  return list;
}

// Whether the choice reaches the closest-resolution search: no mode of the
// default list matches the source's size (as the exact-resolution search does)
// at the exact rate, double the rate or 3:2 pulldown rate. Before that search an
// empty whitelist differs from a user one on purpose: it falls back to double
// and 3:2 rates without their settings (e.g. 720p50 for 720p25 on a 720p desktop).
bool ReachesClosestSearch(float fps, int w, int h)
{
  for (const auto& mode : DefaultList())
  {
    const RESOLUTION_INFO& info = W.modes.at(std::stoi(mode));
    const bool size = (h == info.iScreenHeight && w <= info.iScreenWidth + 8) ||
                      (w == info.iScreenWidth && h <= info.iScreenHeight + 8);
    if (size && (Same(info.fRefreshRate, fps) || Same(info.fRefreshRate, fps * 2) ||
                 Same(info.fRefreshRate, fps * 2.5f)))
      return false;
  }
  return true;
}

int cases = 0, changed = 0, compared = 0;

void Check(float fps, int w, int h)
{
  const RESOLUTION old = Base(fps, w, h);
  const RESOLUTION now = Work(fps, w, h);
  W.preferNative = true;
  const RESOLUTION preferred = Work(fps, w, h);
  W.preferNative = false;
  if (preferred != now)
  {
    assert(W.doubleRate && Same(Rate(preferred), fps) && Same(Rate(now), fps * 2));
    const auto penalty = [&](RESOLUTION id) {
      const auto& mode = W.modes.at(id);
      return abs(mode.iScreenWidth - w) + abs(mode.iScreenHeight - h);
    };
    assert(penalty(preferred) == penalty(now));
  }
  ++cases;
  if (now != old)
  {
    ++changed;
    assert(W.whitelist.empty() && !W.doubleRate);
    assert(Same(Rate(now), fps) && Same(Rate(old), fps * 2));
  }
  if (W.whitelist.empty() && ReachesClosestSearch(fps, w, h))
  {
    // A user whitelist holding the default list's modes.
    W.whitelist = DefaultList();
    const RESOLUTION filled = Work(fps, w, h);
    W.whitelist.clear();
    if (Same(Rate(filled), fps))
    {
      ++compared;
      assert(now == filled);
    }
  }
}

void Matrix()
{
  const std::vector<std::pair<int, int>> sizes{
      {640, 360},   {720, 480},   {704, 576},   {720, 576},   {1280, 720},  {1440, 1080},
      {1600, 900},  {1920, 800},  {1920, 1080}, {1920, 1088}, {2560, 1440}, {3840, 1600},
      {3840, 2160}, {4096, 1716}, {4096, 2160}};
  const std::vector<float> rates{12.5f, 15.0f, R23976, 24.0f, 25.0f, 25.01f,
                                 R2997, 29.985f, 30.0f, 48.0f, 50.0f, R5994, 60.0f};
  for (int tv = 0; tv < 4; ++tv)
    for (int order = 0; order < 4; ++order)
    {
      std::vector<RESOLUTION_INFO> modes = TvModes(tv > 0, tv == 2, tv == 3);
      if (order == 1)
        std::reverse(modes.begin(), modes.end());
      else if (order > 1)
        std::shuffle(modes.begin(), modes.end(), std::mt19937(order));
      W.modes = modes;
      for (int desktopHeight : {720, 1080, 2160})
      {
        if (desktopHeight == 2160 && tv == 0)
          continue;
        W.desktop = Find(desktopHeight * 16 / 9, desktopHeight, 60);
        std::vector<std::vector<std::string>> lists{{}};
        std::vector<std::string> all, uhdOnly, noHalf;
        for (size_t i = 0; i < W.modes.size(); ++i)
        {
          all.push_back(std::to_string(i));
          if (W.modes[i].iScreenHeight == 2160)
            uhdOnly.push_back(std::to_string(i));
          if (W.modes[i].fRefreshRate > 31 || W.modes[i].fRefreshRate < 24.5f)
            noHalf.push_back(std::to_string(i));
        }
        lists.push_back(all);
        lists.push_back(noHalf);
        if (!uhdOnly.empty())
          lists.push_back(uhdOnly);
        for (const auto& list : lists)
          for (int flags = 0; flags < 4; ++flags)
          {
            W.whitelist = list;
            W.doubleRate = flags & 1;
            W.pulldown = flags & 2;
            for (const auto& [w, h] : sizes)
              for (float fps : rates)
                Check(fps, w, h);
          }
      }
    }
}

void Reported()
{
  // 2160p desktop, refresh rate switching, empty whitelist, no double rate.
  W.modes = TvModes(true, false);
  W.desktop = Find(3840, 2160, 60);
  W.whitelist.clear();
  W.doubleRate = W.pulldown = false;
  assert(Base(25, 720, 480) == Find(3840, 2160, 50)); // the reported bug
  assert(Base(R2997, 720, 480) == Find(3840, 2160, R5994));
  assert(Work(25, 720, 480) == Find(3840, 2160, 25));
  assert(Work(R2997, 720, 480) == Find(3840, 2160, R2997));
  assert(Work(25, 1920, 1080) == Find(3840, 2160, 25));
  assert(Work(25, 3840, 2160) == Find(3840, 2160, 25));
  assert(Work(R23976, 1920, 1080) == Find(3840, 2160, R23976));
  assert(Work(50, 720, 576) == Find(3840, 2160, 50));
  // The double refresh rate setting still prefers double rates.
  W.doubleRate = true;
  assert(Work(25, 720, 480) == Find(3840, 2160, 50));
  assert(Work(25, 3840, 2160) == Find(3840, 2160, 50));
  W.preferNative = true;
  assert(Work(25, 720, 480) == Find(3840, 2160, 25));
  assert(Work(25, 3840, 2160) == Find(3840, 2160, 25));
  for (int order = 0; order < 2; ++order)
  {
    W.whitelist = {std::to_string(Find(3840, 2160, R2997)),
                   std::to_string(Find(3840, 2160, R5994)),
                   std::to_string(Find(1920, 1080, R5994))};
    if (order)
      std::reverse(W.whitelist.begin(), W.whitelist.end());
    assert(Work(R2997, 3840, 1600) == Find(3840, 2160, R2997));
    assert(Work(R2997, 1920, 1080) == Find(1920, 1080, R5994));
    W.preferNative = false;
    assert(Work(R2997, 3840, 1600) == Find(3840, 2160, R5994));
    W.preferNative = true;
  }
  W.whitelist.clear();
  W.preferNative = false;
  W.doubleRate = false;
  // A user whitelist with all 2160p modes: the same.
  for (size_t i = 0; i < W.modes.size(); ++i)
    if (W.modes[i].iScreenHeight == 2160)
      W.whitelist.push_back(std::to_string(i));
  assert(Work(25, 720, 480) == Find(3840, 2160, 25));
  assert(Work(R2997, 720, 480) == Find(3840, 2160, R2997));
  // Unchanged and out of scope: before the closest-resolution search, an empty
  // whitelist falls back to double the rate at the source's exact size, while
  // a user whitelist without the setting goes on to the closest exact rate.
  W.whitelist.clear();
  W.desktop = Find(1280, 720, 60);
  assert(Base(25, 1280, 720) == Find(1280, 720, 50));
  assert(Work(25, 1280, 720) == Find(1280, 720, 50));
  assert(!ReachesClosestSearch(25, 1280, 720));
  W.whitelist = DefaultList();
  assert(Base(25, 1280, 720) == Find(1920, 1080, 25));
  assert(Work(25, 1280, 720) == Find(1920, 1080, 25));
  // An empty whitelist on a TV without 25 Hz falls back to double the rate.
  W.whitelist.clear();
  W.modes.erase(W.modes.begin() + Find(3840, 2160, 25));
  W.modes.erase(W.modes.begin() + Find(1920, 1080, 25));
  W.desktop = Find(3840, 2160, 60);
  assert(Work(25, 720, 480) == Find(3840, 2160, 50));
}

int main()
{
  Reported();
  Matrix();
  std::printf("PASS: %d choices, %d changed from the base commit, %d compared with a user "
              "whitelist of the same modes\n",
              cases, changed, compared);
  return 0;
}
'''


def source(base):
    work_text = (ROOT / 'xbmc/windowing/Resolution.cpp').read_text()
    base_text = subprocess.run(['git', '-C', str(ROOT), 'show', f'{base}:xbmc/windowing/Resolution.cpp'],
                               check=True, capture_output=True, text=True).stdout
    names = ['RESOLUTION CResolutionUtils::ChooseBestResolution(',
             'void CResolutionUtils::FindResolutionFromWhitelist(']
    pick = lambda text: '\n'.join(function(text, name) for name in names)
    return PRELUDE.replace('@BASE@', pick(base_text)).replace('@WORK@', pick(work_text)) + TESTS


def run(text, expect_failure=False):
    with tempfile.TemporaryDirectory(prefix='resolution-whitelist-') as temporary:
        out = Path(temporary)
        (out / 'test.cpp').write_text(text)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-Wno-unused-function', '-g', '-O1',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-I', str(ROOT / 'xbmc'), str(out / 'test.cpp'), '-o', str(out / 'test')],
                       check=True)
        result = subprocess.run([str(out / 'test')], capture_output=True, text=True, timeout=120)
        if expect_failure:
            assert result.returncode != 0 and 'Assertion' in result.stderr, result.stdout + result.stderr
        else:
            assert result.returncode == 0, result.stdout + result.stderr
            print(result.stdout.strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--base', default='7d692339ad',
                        help='commit whose functions the working tree is compared with')
    parser.add_argument('--negative-controls', action='store_true',
                        help='also check that the test fails when the change or its '
                             'comparison is broken')
    args = parser.parse_args()
    text = source(args.base)
    run(text)
    if args.negative_controls:
        guard = ('  if (found && !CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(\n'
                 '                   SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE))\n'
                 '    return;\n\n'
                 '  if (noWhiteList || CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(\n'
                 '          SETTING_VIDEOSCREEN_WHITELIST_DOUBLEREFRESHRATE))\n'
                 '  {\n'
                 '    CLog::Log(LOGDEBUG, "[WHITELIST] Searching for a closest')
        controls = [
            ('closest pass doubles again', guard,
             guard[guard.index('  if (noWhiteList'):]),
            ('exact rate returned even with the double setting', guard,
             guard.replace('  if (found && !CServiceBroker', '  if (found && true ? true : !CServiceBroker', 1)),
            ('user whitelist no longer returns its exact match', guard,
             guard.replace('  if (found && !CServiceBroker', '  if (found && noWhiteList && !CServiceBroker', 1)),
            # The comparison itself: before the closest-resolution search an
            # empty whitelist differs on purpose, so comparing there must fail.
            ('comparison before the closest-resolution search',
             'if (W.whitelist.empty() && ReachesClosestSearch(fps, w, h))',
             'if (W.whitelist.empty())'),
        ]
        for name, old, new in controls:
            assert text.count(old) == 1, name
            run(text.replace(old, new), expect_failure=True)
            print(f'negative control fails as expected: {name}')


if __name__ == '__main__':
    main()
