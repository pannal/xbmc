#!/usr/bin/env python3
"""Execute the production CGUIWindowManager::SwitchToFullScreen method with a stub manager.

Extracts SwitchToFullScreen, GetTopmostDialog, IsDialogTopmost, and IsModalDialogTopmost
from GUIWindowManager.cpp and runs them against representative modal dialog stacks.
Scenarios cover playback start from DialogVideoInfo, DialogMusicInfo, and DialogSongInfo
with and without DialogBusy / DialogBusyNoCancel on top, modeless overlays, unrelated
blocking modal dialogs, non-forced switches, slideshow active, and fullscreen re-entry.
The baseline source must fail the busy-above-info scenarios, proving this harness catches
the regression. No real skin, rendering, or device run.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = 'xbmc/guilib/GUIWindowManager.cpp'
BASELINE = 'fe8ec06b89c'
SIGNATURES = [
    'bool CGUIWindowManager::SwitchToFullScreen(',
    'int CGUIWindowManager::GetTopmostDialog(bool modal, bool ignoreClosing) const',
    'bool CGUIWindowManager::IsModalDialogTopmost(int id) const',
    'bool CGUIWindowManager::IsDialogTopmost(int id, bool modal',
]


def extract_method(source, signature):
    start = source.index(signature)
    masked = re.sub(
        r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"',
        lambda match: ' ' * len(match.group()),
        source,
    )
    brace = masked.index('{', start)
    end = brace + 1
    depth = 1
    while depth:
        depth += (masked[end] == '{') - (masked[end] == '}')
        end += 1
    return source[start:end]


FIXTURE = r'''
#include <algorithm>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

static unsigned checks = 0;
static void Check(bool value, const std::string& what)
{
  ++checks;
  if (!value)
    throw std::runtime_error(what);
}

enum ANIMATION_TYPE
{
  ANIM_TYPE_WINDOW_CLOSE = -1,
};

constexpr int WINDOW_INVALID = 9999;
constexpr int WINDOW_ID_MASK = 0xffff;
constexpr int WINDOW_HOME = 10000;
constexpr int WINDOW_VIDEO_NAV = 10025;
constexpr int WINDOW_DIALOG_SONG_INFO = 10135;
constexpr int WINDOW_DIALOG_BUSY = 10138;
constexpr int WINDOW_DIALOG_BUSY_NOCANCEL = 10160;
constexpr int WINDOW_DIALOG_NOTIFICATION = 10107;
constexpr int WINDOW_DIALOG_SELECT = 12000;
constexpr int WINDOW_DIALOG_MUSIC_INFO = 12001;
constexpr int WINDOW_DIALOG_VIDEO_INFO = 12003;
constexpr int WINDOW_FULLSCREEN_VIDEO = 12005;
constexpr int WINDOW_VISUALISATION = 12006;
constexpr int WINDOW_SLIDESHOW = 12007;
constexpr int WINDOW_FULLSCREEN_GAME = 12911;

using CCriticalSection = std::recursive_mutex;

struct CWinSystem
{
  CCriticalSection ctx;
  CCriticalSection& GetGfxContext() { return ctx; }
};

struct CApplicationPlayer
{
  bool playingVideo = false;
  bool playingAudio = false;
  bool playingGame = false;
  bool IsPlayingVideo() const { return playingVideo; }
  bool IsPlayingAudio() const { return playingAudio; }
  bool IsPlayingGame() const { return playingGame; }
};

struct CAppComponents
{
  std::shared_ptr<CApplicationPlayer> player = std::make_shared<CApplicationPlayer>();
  template<typename T>
  std::shared_ptr<T> GetComponent() const
  {
    return player;
  }
};

struct CServiceBroker
{
  static CWinSystem* GetWinSystem()
  {
    static CWinSystem w;
    return &w;
  }
  static CAppComponents& GetAppComponents()
  {
    static CAppComponents c;
    return c;
  }
};

static unsigned g_resetAudioCalls = 0;
static void aml_reset_audio_from_window_home()
{
  ++g_resetAudioCalls;
}

class CGUIWindowManager;

class CGUIWindow
{
public:
  CGUIWindow(int id, bool modal) : m_id(id), m_modal(modal) {}
  virtual ~CGUIWindow() = default;

  int GetID() const { return m_id; }
  bool IsModalDialog() const { return m_modal; }
  bool IsAnimating(ANIMATION_TYPE) const { return m_closing; }

  void Close(bool forceClose = false)
  {
    ++m_closeCalls;
    m_lastForceClose = forceClose;
    m_active = false;
    if (m_onClose)
      m_onClose(m_id);
  }

  int m_id;
  bool m_modal;
  bool m_closing = false;
  bool m_active = true;
  unsigned m_closeCalls = 0;
  bool m_lastForceClose = false;
  void (*m_onClose)(int) = nullptr;
};

class CGUIDialog : public CGUIWindow
{
public:
  using CGUIWindow::CGUIWindow;
};

class CGUIDialogVideoInfo : public CGUIDialog
{
public:
  explicit CGUIDialogVideoInfo(int id = WINDOW_DIALOG_VIDEO_INFO) : CGUIDialog(id, true) {}
};

class CGUIDialogMusicInfo : public CGUIDialog
{
public:
  explicit CGUIDialogMusicInfo(int id = WINDOW_DIALOG_MUSIC_INFO) : CGUIDialog(id, true) {}
};

class CGUIDialogSongInfo : public CGUIDialog
{
public:
  explicit CGUIDialogSongInfo(int id = WINDOW_DIALOG_SONG_INFO) : CGUIDialog(id, true) {}
};

class CGUIWindowManager
{
public:
  int m_activeWindow = WINDOW_VIDEO_NAV;
  int m_lastActivatedWindow = WINDOW_INVALID;
  bool m_lastActivatedForced = false;
  unsigned m_activateCalls = 0;
  std::unordered_map<int, std::shared_ptr<CGUIWindow>> m_mapWindows;
  std::vector<std::shared_ptr<CGUIWindow>> m_activeDialogs;

  void Reset(int activeWindow = WINDOW_VIDEO_NAV)
  {
    m_activeWindow = activeWindow;
    m_lastActivatedWindow = WINDOW_INVALID;
    m_lastActivatedForced = false;
    m_activateCalls = 0;
    m_mapWindows.clear();
    m_activeDialogs.clear();
    auto& player = *CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();
    player.playingVideo = false;
    player.playingAudio = false;
    player.playingGame = false;
    g_resetAudioCalls = 0;
  }

  std::shared_ptr<CGUIWindow> PushDialog(std::shared_ptr<CGUIWindow> dlg)
  {
    m_mapWindows[dlg->GetID()] = dlg;
    m_activeDialogs.push_back(dlg);
    return dlg;
  }

  int GetActiveWindow() const { return m_activeWindow; }
  bool IsWindowActive(int id) const { return m_activeWindow == id; }

  CGUIWindow* GetWindow(int id) const
  {
    auto it = m_mapWindows.find(id);
    return it != m_mapWindows.end() ? it->second.get() : nullptr;
  }

  template<typename T,
           typename std::enable_if<std::is_base_of<CGUIWindow, T>::value>::type* = nullptr>
  T* GetWindow(int id) const
  {
    return dynamic_cast<T*>(GetWindow(id));
  }

  CGUIDialog* GetDialog(int id) const { return GetWindow<CGUIDialog>(id); }

  void ActivateWindow(int id)
  {
    ++m_activateCalls;
    m_lastActivatedWindow = id;
    m_lastActivatedForced = false;
    m_activeWindow = id;
  }

  void ForceActivateWindow(int id)
  {
    ++m_activateCalls;
    m_lastActivatedWindow = id;
    m_lastActivatedForced = true;
    m_activeWindow = id;
  }

  bool SwitchToFullScreen(bool force = false);
  int GetTopmostDialog(bool modal, bool ignoreClosing) const;
  bool IsModalDialogTopmost(int id) const;
  bool IsDialogTopmost(int id, bool modal = false) const;
};

// --- Extracted production methods ---
__METHODS__

int main()
{
  CGUIWindowManager wm;
  auto& player = *CServiceBroker::GetAppComponents().GetComponent<CApplicationPlayer>();

  // 1. Forced switch with DialogBusy above DialogVideoInfo closes DialogVideoInfo only.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  auto info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  auto busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(wm.SwitchToFullScreen(true), "forced switch with DialogBusy above DialogVideoInfo returns true");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose, "DialogVideoInfo force-closed beneath DialogBusy");
  Check(busy->m_closeCalls == 0, "DialogBusy stays open for WaitOnEvent cleanup");
  Check(wm.m_lastActivatedWindow == WINDOW_FULLSCREEN_VIDEO && wm.m_lastActivatedForced,
        "FullscreenVideo force-activated");

  // 2. Forced switch with DialogBusyNoCancel above DialogVideoInfo closes DialogVideoInfo.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  auto busyNoCancel = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY_NOCANCEL, true));
  Check(wm.SwitchToFullScreen(true), "forced switch with DialogBusyNoCancel returns true");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose, "DialogVideoInfo force-closed beneath DialogBusyNoCancel");
  Check(busyNoCancel->m_closeCalls == 0, "DialogBusyNoCancel stays untouched");

  // 3. Modeless overlay above DialogBusy above DialogVideoInfo still closes DialogVideoInfo.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  auto toast = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_NOTIFICATION, false));
  Check(wm.SwitchToFullScreen(true), "forced switch with modeless toast returns true");
  Check(info->m_closeCalls == 1, "DialogVideoInfo closed beneath busy and modeless overlay");
  Check(busy->m_closeCalls == 0 && toast->m_closeCalls == 0, "busy and toast untouched");

  // 4. DialogMusicInfo and DialogSongInfo close both alone and beneath DialogBusy.
  wm.Reset(WINDOW_HOME);
  player.playingAudio = true;
  auto musicInfo = wm.PushDialog(std::make_shared<CGUIDialogMusicInfo>());
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(wm.SwitchToFullScreen(true), "forced switch from DialogMusicInfo beneath DialogBusy");
  Check(musicInfo->m_closeCalls == 1 && musicInfo->m_lastForceClose, "DialogMusicInfo force-closed");
  Check(wm.m_lastActivatedWindow == WINDOW_VISUALISATION, "Visualisation activated");

  wm.Reset(WINDOW_HOME);
  player.playingAudio = true;
  auto songInfo = wm.PushDialog(std::make_shared<CGUIDialogSongInfo>());
  Check(wm.SwitchToFullScreen(false), "non-forced switch from DialogSongInfo alone");
  Check(songInfo->m_closeCalls == 1 && songInfo->m_lastForceClose, "DialogSongInfo force-closed");
  Check(wm.m_lastActivatedWindow == WINDOW_VISUALISATION && !wm.m_lastActivatedForced,
        "Visualisation activated without force");

  // 5. Fast start (no busy dialog) closes topmost DialogVideoInfo on forced and non-forced switches.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  Check(wm.SwitchToFullScreen(true), "fast-start forced switch returns true");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose, "fast-start DialogVideoInfo closed");

  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  Check(wm.SwitchToFullScreen(false), "fast-start non-forced switch returns true");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose, "non-forced DialogVideoInfo closed");

  // 6. Unrelated modal dialog above DialogVideoInfo blocks closing DialogVideoInfo.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  auto selectDlg = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_SELECT, true));
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(wm.SwitchToFullScreen(true), "forced switch with DialogSelect above DialogVideoInfo still activates");
  Check(info->m_closeCalls == 0, "DialogVideoInfo stays open beneath DialogSelect");
  Check(selectDlg->m_closeCalls == 0, "DialogSelect stays untouched");

  // 7. Non-forced switch with DialogBusy above DialogVideoInfo does not close DialogVideoInfo.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(wm.SwitchToFullScreen(false), "non-forced switch delegates refusal to ActivateWindow");
  Check(info->m_closeCalls == 0, "non-forced switch preserves DialogVideoInfo beneath DialogBusy");

  // 8. Slideshow active refuses switch and closes nothing.
  wm.Reset(WINDOW_SLIDESHOW);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(!wm.SwitchToFullScreen(true), "slideshow blocks SwitchToFullScreen");
  Check(info->m_closeCalls == 0 && wm.m_activateCalls == 0, "slideshow leaves dialogs and window untouched");

  // 9. Already in FullscreenVideo with DialogVideoInfo beneath DialogBusy still closes DialogVideoInfo.
  wm.Reset(WINDOW_FULLSCREEN_VIDEO);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>());
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY, true));
  Check(!wm.SwitchToFullScreen(true), "already in FullscreenVideo returns false");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose,
        "DialogVideoInfo closes when replacing playback from fullscreen");

  // 10. Masked window ID matches IsDialogTopmost semantics.
  wm.Reset(WINDOW_VIDEO_NAV);
  player.playingVideo = true;
  info = wm.PushDialog(std::make_shared<CGUIDialogVideoInfo>(WINDOW_DIALOG_VIDEO_INFO | 0x10000));
  busy = wm.PushDialog(std::make_shared<CGUIDialog>(WINDOW_DIALOG_BUSY | 0x10000, true));
  Check(wm.SwitchToFullScreen(true), "masked IDs switch returns true");
  Check(info->m_closeCalls == 1 && info->m_lastForceClose, "masked DialogVideoInfo force-closed");

  std::cout << "PASS: " << checks << " checks\n";
  return 0;
}
'''


def read_source(rev):
    if rev is None:
        return (ROOT / SOURCE).read_text(encoding='utf-8')
    return subprocess.check_output(
        ['git', '-C', str(ROOT), 'show', f'{rev}:{SOURCE}'],
        text=True,
    )


def run_for(rev):
    source = read_source(rev)
    methods = '\n\n'.join(extract_method(source, sig) for sig in SIGNATURES)
    cpp = FIXTURE.replace('__METHODS__', methods)
    with tempfile.TemporaryDirectory(prefix='kodi-fullscreen-info-test-') as tmp:
        src = Path(tmp) / 'test.cpp'
        exe = Path(tmp) / 'test'
        src.write_text(cpp, encoding='utf-8')
        subprocess.run(
            [
                'g++',
                '-std=c++17',
                '-O1',
                '-g',
                '-Wall',
                '-Wextra',
                '-fsanitize=address,undefined',
                str(src),
                '-o',
                str(exe),
            ],
            check=True,
        )
        return subprocess.run([str(exe)], capture_output=True, text=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--baseline', action='store_true')
    args = parser.parse_args()
    if args.baseline:
        res = run_for(BASELINE)
        if res.returncode == 0:
            raise SystemExit('ERROR: baseline unexpectedly passed')
        print(f'Baseline failed as expected: {res.stderr.strip() or res.stdout.strip()}')
        return
    res = run_for(None)
    print(res.stdout, end='')
    if res.stderr:
        print(res.stderr, end='')
    if res.returncode != 0:
        raise SystemExit(res.returncode)


if __name__ == '__main__':
    main()
