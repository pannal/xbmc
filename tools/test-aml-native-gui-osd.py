#!/usr/bin/env python3
"""Native 4K GUI OSD setup across output modes, Kodi restarts and boots.

Runs the production aml_handle_scale, aml_handle_native_gui_osd and their helpers
from AMLUtils.cpp against a fake fb0 sysfs directory and a temporary /run/kodi,
built with ASan/UBSan. Every event sequence up to --depth is checked: a boot
(sysfs back to its boot values, /run emptied, writable or read-only), a Kodi
start (a new process, so the function statics start fresh) and a resolution
change to a native 4K or 4096 GUI, a 1:1 1080p or 720p output, or a 1080p GUI
scaled to 2160p. After each change:
- 1:1 output: free_scale_axis and window_axis are the output size, and the four
  boot-value nodes are the boot values;
- scaled output: the axes are the GUI and output sizes, the nodes the boot values;
- native GUI: the native OSD setup;
- a second non-native mode in a row leaves the boot-value nodes unwritten;
- window_axis is written once per change (in hwc mode a write updates the blend).
With a read-only /run, the boot values after a native setup earlier in the same
boot are not checked: the code logs that it cannot keep them.
The matrix only varies these events. The OSD driver's own behaviour (hwc mode
re-enabling the scaler, mode-change notifiers) is not modelled; the device tests
cover it. No real display or driver is involved.
"""
import argparse
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

STUBS = r'''
// Host stubs for the native GUI OSD code of xbmc/utils/AMLUtils.cpp
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>
#define LINUX_VERSION_CODE 0x040914
enum { LOGDEBUG, LOGINFO, LOGWARNING, LOGERROR };
extern std::string g_sysfs;  // fake sysfs root, replaces /sys
extern int g_nodeWrites;     // writes to the four boot-value nodes
extern int g_axisWrites;     // writes to window_axis
extern int g_warnings;
struct CLog {
  template <typename... A> static void Log(int level, std::format_string<A...> f, A&&... a) {
    if (level >= LOGWARNING) g_warnings++;
    if (getenv("HOSTLOG")) fprintf(stderr, "  log: %s\n", std::format(f, std::forward<A>(a)...).c_str());
  }
};
struct StringUtils {
  template <typename... A> static std::string Format(std::format_string<A...> f, A&&... a) { return std::format(f, std::forward<A>(a)...); }
  static std::string& Trim(std::string& s) {
    s.erase(0, s.find_first_not_of(" \t\r\n")); s.erase(s.find_last_not_of(" \t\r\n") + 1); return s;
  }
};
inline std::string fake(const std::string& p) { return g_sysfs + p.substr(4); }  // "/sys/..." -> root/...
inline bool bootNode(const std::string& p) {
  for (const char* n : {"osd_background_size", "fix_target_size", "osd_display_fb", "osd_hwc_enable"})
    if (p.size() >= strlen(n) && p.compare(p.size() - strlen(n), strlen(n), n) == 0) return true;
  return false;
}
class CSysfsPath {
 public:
  explicit CSysfsPath(const std::string& p) : m_p(fake(p)) {}
  template <typename T> CSysfsPath(const std::string& p, const T& v) : m_p(fake(p)) {
    std::ofstream f(m_p, std::ios::trunc);
    f << v;
    if (bootNode(p)) g_nodeWrites++;
    if (p.size() >= 11 && p.compare(p.size() - 11, 11, "window_axis") == 0) g_axisWrites++;
  }
  bool Exists() const { return std::ifstream(m_p).good(); }
  template <typename T> std::optional<T> Get() const {
    std::ifstream f(m_p); std::string s((std::istreambuf_iterator<char>(f)), {}); return s;
  }
 private:
  std::string m_p;
};
struct RESOLUTION_INFO { int iWidth, iHeight, iScreenWidth, iScreenHeight; };
void aml_enable_freeScale(const RESOLUTION_INFO& res);
void aml_disable_freeScale();
'''

HARNESS = r'''
// Exhaustive host check of the native GUI OSD handling in AMLUtils.cpp (real functions, fake
// sysfs). A sequence of events: boot (sysfs back to boot values, /run emptied, writable or
// read-only), Kodi start (a new process: fresh statics) and resolution changes. After every
// resolution change the OSD nodes and axes must be those of the mode. The matrix only varies
// these events, nothing else of Kodi or the OSD driver is modelled.
#include <cstdlib>
#include <map>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

std::string g_sysfs; int g_nodeWrites = 0; int g_axisWrites = 0; int g_warnings = 0;
static std::string g_run;
static const char* BOOT[] = {"1920 1080 1920 1080 0 0 1920 0", "1920 1080", "0", "0"};
static const char* NODES[] = {"osd_background_size", "fix_target_size", "osd_display_fb", "osd_hwc_enable"};

static std::string rd(const std::string& n) { std::ifstream f(g_sysfs + "/class/graphics/fb0/" + n); std::string s((std::istreambuf_iterator<char>(f)), {}); StringUtils::Trim(s); return s; }
static void wr(const std::string& n, const std::string& v) { std::ofstream(g_sysfs + "/class/graphics/fb0/" + n) << v; }

static void boot(bool writable)
{
  for (int i = 0; i < 4; i++) wr(NODES[i], BOOT[i]);
  wr("free_scale", "0"); wr("free_scale_axis", "0 0 1919 1079"); wr("window_axis", "0 0 1919 1079");
  wr("blank", "0");
  chmod(g_run.c_str(), 0755);
  std::remove((g_run + "/aml-native-gui-boot-osd").c_str());
  std::remove((g_run + "/aml-native-gui-boot-osd.tmp").c_str());
  chmod(g_run.c_str(), writable ? 0755 : 0555);
}

struct Mode { char id; int w, h, sw, sh; };
static const Mode MODES[] = {{'N', 3840, 2160, 3840, 2160}, {'X', 4096, 2160, 4096, 2160},
                             {'F', 1920, 1080, 1920, 1080}, {'S', 1280, 720, 1280, 720},
                             {'C', 1920, 1080, 3840, 2160}};

// one Kodi instance: runs its modes, returns the number of failed checks
static int instance(const std::string& modes, bool roRun, bool nativeEarlierThisBoot, std::string& why)
{
  int fails = 0;
  bool prevNonNative = false;
  for (char m : modes)
  {
    const Mode* md = nullptr;
    for (const Mode& x : MODES) if (x.id == m) md = &x;
    RESOLUTION_INFO res{md->w, md->h, md->sw, md->sh};
    const int writesBefore = g_nodeWrites, axisBefore = g_axisWrites;
    aml_handle_scale(res);
    const bool native = md->w == md->sw && md->w > 1920;
    auto bad = [&](const std::string& s) { fails++; why += std::string(1, m) + ":" + s + " "; };
    const std::string full = std::format("0 0 {} {}", md->sw - 1, md->sh - 1);
    const std::string gui = std::format("0 0 {} {}", md->w - 1, md->h - 1);
    if (native)
    {
      if (rd("osd_hwc_enable") != "1" || rd("osd_display_fb") != "1" ||
          rd("fix_target_size") != std::format("{} {}", md->w, md->h)) bad("native nodes");
      if (rd("free_scale_axis") != full || rd("window_axis") != full) bad("native axes");
    }
    else
    {
      // read-only /run after a native setup earlier in this boot: the boot values are lost (logged)
      const bool known = !(roRun && nativeEarlierThisBoot);
      if (known)
        for (int i = 0; i < 4; i++) if (rd(NODES[i]) != BOOT[i]) { bad(std::string("node ") + NODES[i] + "=" + rd(NODES[i])); break; }
      if (rd("free_scale_axis") != gui) bad("fsa=" + rd("free_scale_axis"));
      if (rd("window_axis") != full) bad("wa=" + rd("window_axis"));
      // efficiency: a second non-native mode in a row leaves the boot nodes alone
      if (prevNonNative && g_nodeWrites != writesBefore) bad("rewrote boot nodes");
    }
    if (g_axisWrites - axisBefore != 1) bad(std::format("window_axis written {}x", g_axisWrites - axisBefore));
    prevNonNative = !native;
  }
  return fails;
}

// run one event sequence: b/r = boot with /run writable/read-only, k = Kodi start, modes
static int run(const std::string& seq, std::string& why)
{
  int fails = 0; bool roRun = false, nativeThisBoot = false;
  size_t i = 0;
  while (i < seq.size())
  {
    char e = seq[i];
    if (e == 'b' || e == 'r') { boot(e == 'b'); roRun = e == 'r'; nativeThisBoot = false; i++; continue; }
    if (e != 'k') { why += "bad seq"; return 1; }
    size_t j = i + 1; while (j < seq.size() && strchr("NXFSC", seq[j])) j++;
    const std::string modes = seq.substr(i + 1, j - i - 1);
    int fd[2]; if (pipe(fd)) abort();
    pid_t p = fork();
    if (p == 0)
    {
      close(fd[0]); std::string w; int f = instance(modes, roRun, nativeThisBoot, w);
      if (write(fd[1], w.data(), w.size()) < 0) {} _exit(f > 100 ? 100 : f);
    }
    close(fd[1]); char buf[4096]; ssize_t n; while ((n = read(fd[0], buf, sizeof buf)) > 0) why.append(buf, n); close(fd[0]);
    int st; waitpid(p, &st, 0); fails += WIFEXITED(st) ? WEXITSTATUS(st) : 100;
    if (modes.find_first_of("NX") != std::string::npos) nativeThisBoot = true;
    i = j;
  }
  return fails;
}

int main(int argc, char** argv)
{
  char t1[] = "/tmp/osdhostXXXXXX"; g_sysfs = mkdtemp(t1);
  std::string fb = g_sysfs + "/class/graphics/fb0"; system(("mkdir -p " + fb).c_str());
  g_run = std::string(RUNDIR); system(("mkdir -p " + g_run).c_str());
  if (argc > 1) { std::string why; int f = run(argv[1], why); printf("%s: %d fails %s\n", argv[1], f, why.c_str()); return f != 0; }
  // all sequences: b k, then DEPTH events over k, the modes and both kinds of boot (a boot must
  // be followed by k, a mode needs a running Kodi)
  const std::string alpha = "kNXFSCbr";
  const int DEPTH = atoi(getenv("DEPTH") ? getenv("DEPTH") : "6");
  long total = 0, failed = 0; std::map<std::string, long> kinds;
  std::vector<int> idx(DEPTH, 0);
  for (;;)
  {
    std::string seq = "bk"; bool okSeq = true;
    for (int d = 0; d < DEPTH; d++)
    {
      char c = alpha[idx[d]];
      if ((seq.back() == 'b' || seq.back() == 'r') && c != 'k') { okSeq = false; break; }
      seq += c;
    }
    if (okSeq && seq.back() != 'b' && seq.back() != 'r')
    {
      total++; std::string why;
      if (run(seq, why)) { if (failed++ < 8) printf("FAIL %s: %s\n", seq.c_str(), why.c_str()); kinds[why.substr(0, why.find(' '))]++; }
    }
    int d = DEPTH - 1; while (d >= 0 && ++idx[d] == (int)alpha.size()) idx[d--] = 0;
    if (d < 0) break;
  }
  printf("sequences %ld, failed %ld\n", total, failed);
  for (auto& [k, v] : kinds) printf("  %ld x %s\n", v, k.c_str());
  system(("rm -rf " + g_sysfs).c_str());
  return failed != 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--utils-source', type=Path, help='AMLUtils.cpp to test (default: this tree)')
    parser.add_argument('--depth', type=int, default=4, help='events after the first boot and start')
    args = parser.parse_args()
    source = (args.utils_source or ROOT / 'xbmc/utils/AMLUtils.cpp').read_text()
    start = source.index('// native GUI size currently set up by aml_handle_native_gui_osd')
    scale = function(source, 'void aml_handle_scale(const RESOLUTION_INFO &res)')
    end = source.index(scale, start) + len(scale)
    production = '\n'.join([source[start:end], function(source, 'void aml_enable_freeScale('),
                            function(source, 'void aml_disable_freeScale()')])
    with tempfile.TemporaryDirectory() as tmp:
        run = Path(tmp) / 'run'
        run.mkdir()
        production = production.replace('/run/kodi/', f'{run}/')
        (Path(tmp) / 'test.cpp').write_text(STUBS + production + HARNESS)
        exe = Path(tmp) / 'test'
        subprocess.run(['g++', '-std=c++20', '-O1', '-g', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-Wall', '-Wextra', '-Wno-unused-parameter',
                        '-Wno-unused-function', '-Wno-unused-result', f'-DRUNDIR="{run}"',
                        str(Path(tmp) / 'test.cpp'), '-o', str(exe)], check=True)
        env = dict(os.environ, DEPTH=str(args.depth), ASAN_OPTIONS='detect_leaks=0')
        result = subprocess.run([str(exe)], env=env)
    print('Native GUI OSD:', 'PASS' if result.returncode == 0 else 'FAIL',
          f'(production functions, depth {args.depth}; ASan/UBSan; fake sysfs, no driver)')
    return result.returncode


if __name__ == '__main__':
    raise SystemExit(main())
