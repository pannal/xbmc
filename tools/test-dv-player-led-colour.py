#!/usr/bin/env python3
"""Check the colour format Kodi forces for Dolby Vision player-led output.

Runs the production aml_kodi_set_cd_cs, aml_display_support_12bit and
aml_kodi_reset_cd_cs with recorded settings and sysfs. The matrix varies only
the inputs of the player-led override: DV type, video processor, HDR or VS10 SDR
output, the display's dc_cap, frame rate, the user's Force settings and the
kernel 4:2:2 flag before playback. HDMI timing and the 2160p50/60 bandwidth
fallback are not modelled; the kernel tests the fallback in
tools/testing/test-hdmitx-tmds-budget.py.

The player-led and HDR10+ overrides share one copy of the user's settings. A
second matrix runs every order of DV start with HDR or SDR output, HDR10+ packet,
live bypass and a change of either setting by the user, up to four events. It
requires the user's latest settings back after each stop. A third one starts DV
in the GUI, which must keep the user's settings and set the kernel 4:2:2 flag
only for the 4:2:2 outputs, and closes HDR10 playback with DV mode On, where the
close starts DV again.

--baseline REF runs the matrix on REF's AMLUtils.cpp and requires it to differ
only where "DV as HDR10 444 12 Bit" now sends 4:4:4 12-bit, which is never for
SDR output.
"""
import argparse
import itertools
import os
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']
AML = 'xbmc/utils/AMLUtils.cpp'

# What each DV type and video processor option sends, from their labels.
TYPE_FORMAT = {
    'DV_TYPE_DISPLAY_LED': None,         # DV-Std tunnel, colour set by the kernel
    'DV_TYPE_PLAYER_LED_LLDV': '422',    # DV-LL 422 12 Bit
    'DV_TYPE_PLAYER_LED_HDR': '444',     # HDR10 444 12 Bit
    'DV_TYPE_VS10_ONLY': None,
    'DV_TYPE_PLAYER_LED_HDR2': '422',    # HDR10 422 12 Bit
}
# A video processor option overrides the DV type. 4 is the LLDV 4:4:4 tunnel.
VP_FORMAT = {0: None, 1: '444', 2: '422', 3: '422', 4: None, 5: None}
FORCED = {'422': (3, 3), '444': (4, 3)}  # FORCE_CS 3 = 4:2:2, 4 = 4:4:4; LIMIT_CD 3 = 12-bit

DC_CAPS = [
    None,  # no dc_cap node
    '444,8bit\n422,12bit\n422,10bit\n422,8bit\nrgb,8bit\n',
    '420,8bit\n444,10bit\n444,8bit\n422,12bit\n422,10bit\n422,8bit\nrgb,10bit\nrgb,8bit\n',
    '420,12bit\n420,10bit\n420,8bit\n444,12bit\n444,10bit\n444,8bit\n422,12bit\n422,10bit\n'
    '422,8bit\nrgb,12bit\nrgb,10bit\nrgb,8bit\n',
]
FPS = [23.976, 59.94]
USERS = [(0, 0), (4, 3), (3, 2), (1, 1), (2, 0), (4, 4)]  # (FORCE_CS, LIMIT_CD)
# D: DV start, S: DV start with VS10 SDR output, P: HDR10+ packet, B: live VS10 bypass,
# C / L: the user picks FORCE_CS 1 (RGB) / LIMIT_CD 2 (10-bit), which no override writes.
EVENTS = [''.join(e) for n in range(1, 5) for e in itertools.product('DSPBCL', repeat=n)]

PROGRAM = r'''
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
@ENUMS@
enum class StreamHdrType { HDR_TYPE_NONE, HDR_TYPE_HDR10, HDR_TYPE_HDR10PLUS, HDR_TYPE_HLG, HDR_TYPE_DOLBYVISION };
const std::string DC_CAP = "/sys/class/amhdmitx/amhdmitx0/dc_cap";
const std::string FORCE_422 = "/sys/module/amdolby_vision/parameters/xbmc_aml_linux_force_422";
std::optional<std::string> dcCap;
std::map<std::string, std::string> written;
struct CSysfsPath {
  std::string path;
  explicit CSysfsPath(std::string p) : path(std::move(p)) {}
  template <class T> CSysfsPath(std::string p, T value) : path(std::move(p)) {
    std::ostringstream out;
    out << value;
    written[path] = out.str();
  }
  bool Exists() const { return path != DC_CAP || dcCap.has_value(); }
  template <class T> std::optional<T> Get() const {
    if (path != DC_CAP || !dcCap) std::abort();
    return *dcCap;
  }
};
struct CSettings {
  static constexpr auto SETTING_COREELEC_AMLOGIC_DV_TYPE = "dv.type";
  static constexpr auto SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR = "dv.video.processor";
  static constexpr auto SETTING_COREELEC_AMLOGIC_FORCE_CS = "forcecs";
  static constexpr auto SETTING_COREELEC_AMLOGIC_LIMIT_CD = "limitcd";
  std::map<std::string, int> values;
  int GetInt(const std::string& key) const { return values.at(key); }
  void SetInt(const std::string& key, int value) { values[key] = value; }
};
std::shared_ptr<CSettings> settings() { static auto s = std::make_shared<CSettings>(); return s; }
struct CAdvancedSettings {
  bool forceCS = false, limitCD = false;
  int forceCSPrev = 0, limitCDPrev = 0;
  void SetForceCS(bool value) { forceCS = value; }
  bool GetForceCS() const { return forceCS; }
  void SetLimitCD(bool value) { limitCD = value; }
  bool GetLimitCD() const { return limitCD; }
  void SetForceCSPrevVal(int value) { forceCSPrev = value; }
  int GetForceCSPrevVal() const { return forceCSPrev; }
  void SetLimitCDPrevVal(int value) { limitCDPrev = value; }
  int GetLimitCDPrevVal() const { return limitCDPrev; }
} advanced;
struct CSettingsComponent {
  CAdvancedSettings* GetAdvancedSettings() { return &advanced; }
} component;
float videoFps = 0;
StreamHdrType videoHdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
struct CDataCacheCore {
  float GetVideoFps() const { return videoFps; }
  StreamHdrType GetVideoHdrType() const { return videoHdrType; }
} dataCache;
struct CServiceBroker {
  static CSettingsComponent* GetSettingsComponent() { return &component; }
  static CDataCacheCore& GetDataCacheCore() { return dataCache; }
};
struct RESOLUTION_INFO {};
struct CDisplaySettings {
  static CDisplaySettings& GetInstance() { static CDisplaySettings s; return s; }
  int GetCurrentResolution() const { return 0; }
  RESOLUTION_INFO GetResolutionInfo(int) const { return {}; }
};
// FORCE_CS and LIMIT_CD at each attr and resolution.ini write.
std::vector<std::pair<int, int>> staged;
bool write_resolution_ini(RESOLUTION_INFO) {
  staged.emplace_back(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS),
                      settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD));
  return true;
}
static bool aml_linux_force_422 = false;
static bool vs10_conversion_reset_hdr10 = false;
bool playbackActive = true;
bool aml_dv_playback_active() { return playbackActive; }
enum DV_MODE dvMode = DV_MODE_ON_DEMAND;
enum DV_MODE aml_dv_mode() { return dvMode; }
void SetCdCs(int type, unsigned int mode);
int dvStarts = 0;
unsigned int aml_dv_on(unsigned int mode, bool = false, int colour_mode = -1) {
  ++dvStarts;
  SetCdCs(1, colour_mode < 0 ? mode : colour_mode);
  return mode;
}
@KODI@
void SetCdCs(int type, unsigned int mode) { @SET_CD_CS@ }
int main() {
  const std::vector<std::optional<std::string>> dcCaps = {@DC_CAPS@};
  const float fps[] = {@FPS@};
  const std::pair<int, int> users[] = {@USERS@};
  for (int type = 0; type < @TYPES@; ++type)
  for (int vp = 0; vp < @VPS@; ++vp)
  for (size_t dc = 0; dc < dcCaps.size(); ++dc)
  for (size_t f = 0; f < sizeof(fps) / sizeof(fps[0]); ++f)
  for (size_t u = 0; u < sizeof(users) / sizeof(users[0]); ++u)
  for (int prior = 0; prior < 2; ++prior)
  for (int sdr = 0; sdr < 2; ++sdr) {
    settings()->values = {{CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type},
                          {CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, vp},
                          {CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, users[u].first},
                          {CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, users[u].second}};
    dcCap = dcCaps[dc];
    videoFps = fps[f];
    advanced = {};
    aml_linux_force_422 = prior;
    written.clear();
    staged.clear();
    // A DV start, then a second one in the same playback (VS10 mode change).
    const unsigned int mode = sdr ? DOLBY_VISION_OUTPUT_MODE_SDR10 : DOLBY_VISION_OUTPUT_MODE_HDR10;
    SetCdCs(1, mode);
    SetCdCs(1, mode);
    std::printf("%d %d %zu %zu %zu %d %d | %d %d %d %d %d %d %s", type, vp, dc, f, u, prior, sdr,
                settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS),
                settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD),
                advanced.forceCS, advanced.forceCSPrev, advanced.limitCDPrev,
                aml_linux_force_422, written[FORCE_422].c_str());
    for (const auto& s : staged)
      std::printf(" %d,%d", s.first, s.second);
    aml_kodi_reset_cd_cs();
    std::printf(" | %d %d %d %d %d %s\n",
                settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS),
                settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD),
                advanced.forceCS, advanced.limitCD, aml_linux_force_422,
                written[FORCE_422].c_str());
  }
@ORDERS@}
'''

# Not in the --baseline run: that AMLUtils.cpp loses the user's settings here.
ORDERS = r'''
  const auto now = [] {
    return std::to_string(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS)) + "," +
           std::to_string(settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD));
  };
  const std::string events[] = {@EVENTS@};
  videoFps = 23.976f;
  for (int type = 0; type < @TYPES@; ++type)
  for (size_t dc = 0; dc < dcCaps.size(); ++dc)
  for (const auto& user : users)
  for (int plus = 0; plus < 2; ++plus)
  for (const auto& order : events) {
    settings()->values = {{CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type},
                          {CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, 0},
                          {CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, user.first},
                          {CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, user.second}};
    dcCap = dcCaps[dc];
    videoHdrType = plus ? StreamHdrType::HDR_TYPE_HDR10PLUS : StreamHdrType::HDR_TYPE_HDR10;
    advanced = {};
    std::printf("order %d %zu %d,%d %d %s", type, dc, user.first, user.second, plus, order.c_str());
    for (char event : order) {
      staged.clear();
      const std::string before = now();
      if (event == 'C')
        settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, 1);
      else if (event == 'L')
        settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, 2);
      else if (event == 'B')
        aml_restore_cd_cs(true);
      else
        SetCdCs(event == 'P' ? 2 : 1, event == 'S' ? DOLBY_VISION_OUTPUT_MODE_SDR8 : DOLBY_VISION_OUTPUT_MODE_IPT);
      std::printf(" %s", now().c_str());
      // A DV start or HDR10+ packet that changes the colour stages it.
      if ((event == 'D' || event == 'S' || event == 'P') && now() != before && staged.empty())
        std::abort();
      // What reaches attr is what the settings say.
      for (const auto& s : staged)
        if (std::to_string(s.first) + "," + std::to_string(s.second) != now())
          std::abort();
    }
    aml_kodi_reset_cd_cs();
    std::printf(" | %s %d %d\n", now().c_str(), advanced.forceCS, advanced.limitCD);
  }
  for (int type = 0; type < @TYPES@; ++type)
  for (int vp = 0; vp < @VPS@; ++vp)
  for (size_t dc = 0; dc < dcCaps.size(); ++dc)
  for (const auto& user : users)
  for (float rate : fps) { // the title before the GUI start, and the one that closes
    videoFps = rate;
    aml_linux_force_422 = false;
    settings()->values = {{CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE, type},
                          {CSettings::SETTING_COREELEC_AMLOGIC_DV_VIDEO_PROCESSOR, vp},
                          {CSettings::SETTING_COREELEC_AMLOGIC_FORCE_CS, user.first},
                          {CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, user.second}};
    dcCap = dcCaps[dc];
    videoHdrType = StreamHdrType::HDR_TYPE_HDR10;
    advanced = {};
    playbackActive = false;
    written.clear();
    staged.clear();
    SetCdCs(1, DOLBY_VISION_OUTPUT_MODE_IPT);
    std::printf("gui %d %d %zu %d,%d %s,%s,%d,%zu", type, vp, dc, user.first, user.second,
                now().c_str(), written[FORCE_422].c_str(), advanced.forceCS, staged.size());
    // HDR10 playback, live VS10 bypass, then the codec close with DV mode On.
    playbackActive = true;
    SetCdCs(1, DOLBY_VISION_OUTPUT_MODE_HDR10);
    std::printf(" %s", now().c_str());
    aml_restore_cd_cs(true);
    dvMode = DV_MODE_ON;
    vs10_conversion_reset_hdr10 = true;
    dvStarts = 0;
    staged.clear(); // the bypass staged the user's colour; the close must not stage another
    aml_kodi_reset_cd_cs();
    std::printf(" %s %d %d %zu %s\n", now().c_str(), advanced.forceCS, dvStarts, staged.size(),
                written[FORCE_422].c_str());
    dvMode = DV_MODE_ON_DEMAND;
  }
'''


def enum_names(enum):
    body = enum[enum.index('{') + 1:enum.rindex('}')]
    names = [part.split('=')[0].strip() for part in body.split(',') if part.strip()]
    assert enum.count('=') == 1 and '= 0' in enum, 'DV_TYPE must count up from 0'
    return names


def c_string(value):
    if value is None:
        return 'std::nullopt'
    return '"' + value.replace('\n', '\\n') + '"'


def expected(type_name, vp, dc, fps, user, prior, sdr):
    fmt = VP_FORMAT[vp] if vp else TYPE_FORMAT[type_name]
    if fmt == '444' and (sdr or '444,12bit' not in (DC_CAPS[dc] or '')):
        fmt = None  # SDR, or the display does not list 4:4:4 12-bit: keep the user's settings
    forced = FORCED.get(fmt)
    # 4:2:2 sets the kernel flag below 41 fps and otherwise leaves it as it was.
    force_422 = (fps < 41 or prior) if fmt == '422' else False
    playing = ((forced or user) + (forced is not None,) + (user if forced else (0, 0)) +
               (force_422, '1' if force_422 else '0') + ((forced, forced) if forced else ()))
    stopped = user + (False, False, False, '0')
    return playing, stopped


def parse(line):
    key, playing, stopped = (part.split() for part in line.split('|'))
    key = tuple(int(x) for x in key)
    values = [int(x) for x in playing[:6]]
    staged = tuple(tuple(int(x) for x in s.split(',')) for s in playing[7:])
    playing = (values[0], values[1], bool(values[2]), values[3], values[4], bool(values[5]),
               playing[6]) + staged
    stopped = (int(stopped[0]), int(stopped[1]), bool(int(stopped[2])), bool(int(stopped[3])),
               bool(int(stopped[4])), stopped[5])
    return key, playing, stopped


def expected_order(type_name, dc, user, plus, order):
    fmt = TYPE_FORMAT[type_name]
    if fmt == '444' and '444,12bit' not in (DC_CAPS[dc] or ''):
        fmt = None
    player_led, hdr10plus, shown, colours = False, False, user, []
    for event in order:
        before = player_led, hdr10plus
        if event == 'C':
            user, shown = (1, user[1]), (1, shown[1])
        elif event == 'L':
            user, shown = (user[0], 2), (shown[0], 2)
        elif event == 'D':
            player_led = fmt is not None
        elif event == 'S':
            player_led = fmt == '422'
        elif event == 'P':
            hdr10plus = hdr10plus or plus
        else:
            player_led = False
        # The player-led colour first, then the HDR10+ 4:2:2 12-bit, then the user's. A change
        # by the user shows until the next DV start or override change.
        if (event in 'DS' and player_led) or (player_led, hdr10plus) != before:
            if event != 'P' or not player_led:
                shown = FORCED[fmt] if player_led else FORCED['422'] if hdr10plus else user
        colours.append(shown)
    return colours, user


def check_orders(lines, types):
    wrong = []
    for line in lines:
        head, stopped = line.split(' | ')
        _, type_id, dc, user, plus, order, *colours = head.split()
        user = tuple(int(x) for x in user.split(','))
        colours = [tuple(int(x) for x in c.split(',')) for c in colours]
        want, user = expected_order(types[int(type_id)], int(dc), user, plus == '1', order)
        if colours != want or stopped != '%d,%d 0 0' % user:
            wrong.append((line, want))
    assert len(lines) == order_count(types), 'every order ran'
    return wrong


def check_gui(lines, types):
    wrong = []
    for line in lines:
        (_, type_id, vp, dc, user, gui, playing, stopped, force, starts, restaged,
         flag) = line.split()
        fmt = VP_FORMAT[int(vp)] if int(vp) else TYPE_FORMAT[types[int(type_id)]]
        if fmt == '444' and '444,12bit' not in (DC_CAPS[int(dc)] or ''):
            fmt = None
        forced = '%d,%d' % FORCED[fmt] if fmt else user
        if (gui, playing, stopped, force, starts, restaged, flag) != (
                '%s,%d,0,0' % (user, fmt == '422'), forced, user, '0', '1', '0',
                str(int(fmt == '422'))):
            wrong.append(line)
    assert len(lines) == gui_count(types), 'every GUI start ran'
    return wrong


def gui_count(types):
    return len(types) * len(VP_FORMAT) * len(DC_CAPS) * len(USERS) * len(FPS)


def order_count(types):
    return len(types) * len(DC_CAPS) * len(USERS) * 2 * len(EVENTS)


def run(aml, header, orders=True):
    enums = '\n'.join(re.findall(r'^#define DOLBY_VISION_OUTPUT_MODE_.*$', header, re.M) +
                      [function(header, name) + ';' for name in ['enum DV_MODE : int',
                                                                 'enum DV_TYPE : int']])
    signatures = ['bool aml_display_support_12bit(int force_cs)',
                  'static void aml_restore_cd_cs(', 'void aml_kodi_set_cd_cs(int cd_cs_type',
                  'void aml_kodi_reset_cd_cs()']
    if orders:  # the baseline has no shared override
        signatures.insert(1, 'static void aml_override_cd_cs(')
    kodi = '\n'.join(['static int s_cd_cs_override = 0;' if orders else ''] +
                     [function(aml, sig) for sig in signatures])
    types = enum_names(function(header, 'enum DV_TYPE : int'))
    source = (PROGRAM.replace('@ENUMS@', enums).replace('@KODI@', kodi)
              .replace('@SET_CD_CS@', 'aml_kodi_set_cd_cs(type, mode);' if orders else
                       '(void)mode; aml_kodi_set_cd_cs(type);')
              .replace('@ORDERS@', ORDERS if orders else '')
              .replace('@EVENTS@', ', '.join(f'"{e}"' for e in EVENTS))
              .replace('@DC_CAPS@', ', '.join(c_string(d) for d in DC_CAPS))
              .replace('@FPS@', ', '.join(f'{f}f' for f in FPS))
              .replace('@USERS@', ', '.join(f'{{{cs}, {cd}}}' for cs, cd in USERS))
              .replace('@TYPES@', str(len(types))).replace('@VPS@', str(len(VP_FORMAT))))
    with tempfile.TemporaryDirectory(prefix='dv-player-led-colour-') as tmp:
        d = Path(tmp)
        (d / 'test.cpp').write_text(source)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', str(d / 'test.cpp'), '-o', str(d / 'test')],
                       check=True)
        r = subprocess.run([str(d / 'test')], capture_output=True, text=True, timeout=60,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    assert r.returncode == 0, r.stdout[-2000:] + r.stderr
    lines = r.stdout.splitlines()
    order_lines = [line for line in lines if line.startswith('order ')]
    gui_lines = [line for line in lines if line.startswith('gui ')]
    results = dict((key, (playing, stopped)) for key, playing, stopped in
                   map(parse, lines[:len(lines) - len(order_lines) - len(gui_lines)]))
    cases = list(itertools.product(range(len(types)), VP_FORMAT, range(len(DC_CAPS)),
                                   range(len(FPS)), range(len(USERS)), (0, 1), (0, 1)))
    assert sorted(results) == sorted(cases), 'every case ran once'
    wrong = {}
    for case in cases:
        type_id, vp, dc, f, u, prior, sdr = case
        want = expected(types[type_id], vp, dc, FPS[f], USERS[u], bool(prior), sdr)
        if results[case] != want:
            wrong[case] = (types[type_id], vp, dc, FPS[f], USERS[u], (prior, sdr), results[case],
                           want)
    if orders:
        wrong.update(enumerate(check_orders(order_lines, types) + check_gui(gui_lines, types)))
    return types, cases, wrong


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--baseline', help='git ref whose AMLUtils.cpp predates the 4:4:4 request')
    p.add_argument('--negative-controls', action='store_true')
    args = p.parse_args()
    header = (ROOT / 'xbmc/utils/AMLUtils.h').read_text()
    if args.baseline:
        aml = subprocess.check_output(['git', 'show', f'{args.baseline}:{AML}'], cwd=ROOT,
                                      text=True)
        types, cases, wrong = run(aml, header, orders=False)
        hdr444 = {c for c in cases
                  if (VP_FORMAT[c[1]] if c[1] else TYPE_FORMAT[types[c[0]]]) == '444' and
                  '444,12bit' in (DC_CAPS[c[2]] or '') and not c[6]}
        assert hdr444 and set(wrong) == hdr444, 'baseline differs only for HDR10 4:4:4'
        for case in hdr444:
            user = USERS[case[4]]
            playing, stopped = wrong[case][6]
            assert playing == user + (False, 0, 0, False, '0'), 'baseline kept the user settings'
        print(f'BASELINE: {len(cases)} cases; only the {len(hdr444)} HDR10 4:4:4 cases differ')
        return
    aml = (ROOT / AML).read_text()
    types, cases, wrong = run(aml, header)
    assert not wrong, '\n'.join(map(str, list(wrong.values())[:10]))
    forced = sum(1 for c in cases
                 if (VP_FORMAT[c[1]] if c[1] else TYPE_FORMAT[types[c[0]]]) is not None)
    print(f'PASS: {len(cases)} player-led colour cases ({forced} with a player-led format), '
          f'{order_count(types)} orders of DV start, HDR10+, bypass and user change, '
          f'{gui_count(types)} GUI starts and DV mode On closes')
    if args.negative_controls:
        for name, old, new in [
            ('4:4:4 without dc_cap 444,12bit', ' && aml_display_support_12bit(4))', ')'),
            ('VS10 SDR output sends HDR10 4:4:4', 'hdr10_444 && !sdr_output &&', 'hdr10_444 &&'),
            ('live switch to SDR keeps 4:4:4', 'hdr10_444 && sdr_output && advSettings->GetForceCS()',
             'false'),
            ('live switch to SDR drops the HDR10+ colour',
             "ends the player-led colour.\n        aml_restore_cd_cs(/*keep_hdr10plus_override=*/true);",
             "ends the player-led colour.\n        aml_restore_cd_cs(/*keep_hdr10plus_override=*/false);"),
            ('DV start in the GUI changes the settings', ' && aml_dv_playback_active();', ';'),
            ('DV start in the GUI without the 4:2:2 flag', '      if (force_cs == 3)\n',
             '      if (force_cs == 3 && aml_dv_playback_active())\n'),
            ('GUI 4:2:2 flag depends on the last title', '(!playback || ', '('),
            ('DV mode On close leaves the player-led colour',
             'output_mode != DOLBY_VISION_OUTPUT_MODE_BYPASS && ', ''),
            ('DV mode On close starts DV with the playback colour',
             '/*colour_mode=*/DOLBY_VISION_OUTPUT_MODE_BYPASS', '/*colour_mode=*/-1'),
            ('4:4:4 at the user depth',
             '  settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_LIMIT_CD, 3); // 12bit\n',
             ''),
            ('kernel 4:2:2 flag for 4:4:4', '      if (force_cs == 3)\n', '      if (force_cs != 0)\n'),
            ('LLDV 4:4:4 tunnel forced to HDR10 4:4:4', 'hdr10_444 = (dv_vp == 1) ||',
             'hdr10_444 = (dv_vp == 1) || (dv_vp == 4) ||'),
            ('second start saves the forced values',
             'active = advSettings->GetLimitCD() || advSettings->GetForceCS()',
             'active = advSettings->GetLimitCD()'),
            ('DV start saves the HDR10+ values',
             'active = advSettings->GetLimitCD() || advSettings->GetForceCS()',
             'active = advSettings->GetForceCS()'),
            ('HDR10+ packet takes the player-led colour',
             '        if (advSettings->GetForceCS())\n        {',
             '        if (false)\n        {'),
            ('stop loses a colour changed during playback',
             '_FORCE_CS) == s_cd_cs_override)', '_FORCE_CS) >= 0)'),
            ('stop loses a depth changed during playback', '_LIMIT_CD) == 3)', '_LIMIT_CD) >= 0)'),
            ('second start loses a colour changed during playback',
             '!active || user_cs != s_cd_cs_override', '!active'),
            ('second start loses a depth changed during playback', '!active || user_cd != 3',
             '!active'),
            ('bypass keeps the player-led colour for HDR10+',
             '    if (advSettings->GetForceCS())\n    {', '    if (false)\n    {'),
        ]:
            assert aml.count(old) == 1, name
            _, _, wrong = run(aml.replace(old, new), header)
            assert wrong, name
            print('REJECTED:', name)


if __name__ == '__main__':
    main()
