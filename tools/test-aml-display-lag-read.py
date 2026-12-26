#!/usr/bin/env python3
"""The display lag check must see a picture when it reaches the screen.

The production read runs once a millisecond on files as the kernel writes them.
vframe_states has the time of the picture on screen only while the next one
waits, pts_video always has it. Run with --negative-control to see the read from
vframe_states fail.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "xbmc/cores/VideoPlayer/VideoRenderers/HwDecRender/AMLPresenterSession.h"

OLD = r'''
static bool ReadDisplayedVpts(uint32_t& vpts)
{
  FILE* f = std::fopen("/sys/class/video/vframe_states", "r");
  if (!f)
    return false;
  char buf[1024];
  const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
  std::fclose(f);
  buf[n] = 0;
  const char* p = std::strstr(buf, "cur vpts=");
  if (!p)
    return false;
  vpts = static_cast<uint32_t>(std::strtoul(p + 9, nullptr, 10));
  return true;
}
'''

HARNESS = r'''
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
@READ@
static void Write(const char* path, const char* text)
{
  FILE* f = std::fopen(path, "w");
  std::fputs(text, f);
  std::fclose(f);
}
// 2 s of pictures that stay up for `hold` refreshes and are handed over one refresh before, plus
// `wake` ms. Returns the median lag that the check would read, in ms. They are shown when due.
static double Lag(int refreshMs, int hold, int wake, uint32_t base)
{
  std::vector<double> lags;
  uint32_t last = 0;
  bool haveLast = false;
  const int period = refreshMs * hold;
  for (int ms = 0; ms < 2000; ++ms)
  {
    const uint32_t shown = base + ms / period * period * 90;
    const bool waiting = ms % period >= period - refreshMs + wake;
    char text[256];
    std::snprintf(text, sizeof(text), "0x%x\n", shown);
    Write("@DIR@/pts_video", text);
    if (waiting)
      std::snprintf(text, sizeof(text), "vframe_pool_size=64\nvf->pts=%d\ncur vpts=%d\nvf type=36864\n",
                    static_cast<int>(shown + period * 90), static_cast<int>(shown));
    else
      std::snprintf(text, sizeof(text), "vframe_pool_size=64\n");
    Write("@DIR@/vframe_states", text);
    uint32_t vpts;
    if (!ReadDisplayedVpts(vpts))
      continue;
    if (haveLast && vpts != last)
      lags.push_back(ms - static_cast<uint32_t>(vpts - base) / 90.0);
    last = vpts;
    haveLast = true;
  }
  if (lags.size() < 20)
    return NAN;
  std::sort(lags.begin(), lags.end());
  return lags[lags.size() / 2];
}
int main()
{
  int bad = 0;
  const struct { const char* name; int refresh, hold, wake; uint32_t base; } cases[] = {
      {"25 fps at 50 Hz", 20, 2, 2, 90000},
      {"50 fps at 50 Hz", 20, 1, 2, 90000},
      {"fields at 50 Hz, handed over 6 ms in", 20, 1, 6, 90000},
      {"25 fps at 50 Hz, high pts", 20, 2, 2, 0xf0000000u}};
  for (const auto& c : cases)
  {
    const double lag = Lag(c.refresh, c.hold, c.wake, c.base);
    const bool ok = std::abs(lag) <= 1;
    bad += !ok;
    std::printf("%-40s reads %+.1f ms %s\n", c.name, lag, ok ? "ok" : "WRONG");
  }
  return bad;
}
'''


def main():
    source = SOURCE.read_text()
    match = re.search(r"  static bool ReadDisplayedVpts\(uint32_t& vpts\)\n  \{\n.*?\n  \}\n", source, re.S)
    assert match, "ReadDisplayedVpts() not found"
    control = "--negative-control" in sys.argv
    with tempfile.TemporaryDirectory(prefix="aml-lag-read-") as tmp:
        code = HARNESS.replace("@READ@", OLD if control else match[0])
        for path in ("/sys/class/tsync", "/sys/class/video", "@DIR@"):
            code = code.replace(path, tmp)
        file = Path(tmp) / "test.cpp"
        file.write_text(code)
        subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-O1", "-o", f"{tmp}/test", str(file)], check=True)
        bad = subprocess.run([f"{tmp}/test"]).returncode
    if control:
        assert bad, "negative control passed"
        print("PASS (negative control fails as it should)")
    else:
        assert not bad
        print("PASS")


if __name__ == "__main__":
    main()
