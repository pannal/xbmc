#!/usr/bin/env python3
"""Check the Always-On Dolby Vision GUI restore after playback and its codec-pending guard.

Extracted Kodi functions run against stubs; this proves Kodi policy only, not device HDMI output.
"""
import argparse
import xml.etree.ElementTree as ET
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']

GUI_RESTORE = r'''
#include <cassert>
#include <iostream>
#include <mutex>
enum {LOGDEBUG,LOGINFO};
struct CLog {template<typename... A> static void Log(int, const char*, A&&...){}};
struct CDVCoreGuard {explicit CDVCoreGuard(const char*){}};
enum {DV_MODE_ON,DV_MODE_ON_DEMAND,DV_MODE_OFF};
#define DOLBY_VISION_OUTPUT_MODE_IPT (unsigned int)(0)
#define DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL (unsigned int)(1)
int kodiMode=DV_MODE_ON;bool playing=false,dvOn=false;unsigned coreMode=5;int starts=0;
static int s_dvCodecsPending = 0;
static bool s_dvGuiSdrHold = false;
enum DV_GUI_AFTER_SDR {DV_GUI_AFTER_SDR_STAY_SDR=0,DV_GUI_AFTER_SDR_RETURN_TO_DV=1};
struct CSettings {static constexpr auto SETTING_COREELEC_AMLOGIC_DV_GUI_AFTER_SDR="g";
 static constexpr auto SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID="o";
 int after=DV_GUI_AFTER_SDR_STAY_SDR;bool override=false,locked=false;
 int GetInt(const char*) const {assert(!locked);return after;}
 bool GetBool(const char*) const {assert(!locked);return override;}};
static CSettings s_settings;
static CSettings* settings(){return &s_settings;}
struct StartMutex {void lock(){s_settings.locked=true;} void unlock(){s_settings.locked=false;}};
static StartMutex s_dvStartMutex;
int aml_dv_mode(){return kodiMode;}
bool aml_dv_playback_active(){return playing;}
bool aml_is_dv_enable(){return dvOn;}
bool sinkDv=true;
bool aml_display_support_dv(){assert(!s_settings.locked);return sinkDv;}
unsigned int aml_dv_dolby_vision_mode(){return coreMode;}
const char* aml_dv_output_mode_to_string(unsigned){return "";}
void _dv_start_locked(){s_dvGuiSdrHold=false;starts++;}
@METHOD@
@PENDING@
int main(){
 for(int m:{DV_MODE_ON,DV_MODE_ON_DEMAND,DV_MODE_OFF})for(bool p:{false,true})for(bool e:{false,true})for(unsigned c:{0u,1u,2u,5u})for(int q:{0,1})for(bool hold:{false,true})
 for(int after:{DV_GUI_AFTER_SDR_STAY_SDR,DV_GUI_AFTER_SDR_RETURN_TO_DV})for(bool sink:{false,true})for(bool ovr:{false,true}){
  kodiMode=m;playing=p;dvOn=e;coreMode=c;starts=0;s_dvCodecsPending=q;s_dvGuiSdrHold=hold;s_settings.after=after;
  sinkDv=sink;s_settings.override=ovr;
  const bool sticky=hold&&!e&&!(after==DV_GUI_AFTER_SDR_RETURN_TO_DV&&(sink||ovr));
  const bool restore=m==DV_MODE_ON&&!p&&!q&&!sticky;
  const bool switched=aml_dv_restore_gui_ipt("t");
  assert(starts==(restore?1:0));
  assert(switched==(restore&&(!e||c>1u)));
  assert(s_dvGuiSdrHold==(restore?false:hold));
 }
 std::cout<<"PASS: after SDR playback the always-on GUI stays SDR by default and returns to DV when chosen "
            "and the display supports DV (or Override EDID is on); "
            "playback/codec-pending and Off/On-demand guards retained; setting read outside the DV locks\n";
 // Stream change: B opens before A's decoder starts; one release must not unblock restores.
 kodiMode=DV_MODE_ON;playing=false;dvOn=false;s_dvCodecsPending=0;s_dvGuiSdrHold=false;sinkDv=true;
 aml_dv_codec_pending(true);aml_dv_codec_pending(true);aml_dv_codec_pending(false);
 starts=0;aml_dv_restore_gui_ipt("t");assert(starts==0);
 aml_dv_codec_pending(false);aml_dv_restore_gui_ipt("t");assert(starts==1);
 aml_dv_codec_pending(false);assert(s_dvCodecsPending==0);
 std::cout<<"PASS: GUI restore waits for every opened codec's decoder start; release never underflows\n";
}
'''


def gui_restore_code():
    source = (ROOT / 'xbmc/utils/AMLUtils.cpp').read_text()
    close = function(source, 'void aml_dv_close()')
    hold = 's_dvGuiSdrHold = !aml_is_dv_enable();'
    assert source.count(hold) == 1 and re.search(
        r'if \(aml_dv_mode\(\) == DV_MODE_ON\)\s*\{\s*' + re.escape(hold), close), 'hold set only by always-on close'
    start = function(source, 'static void _dv_start_locked()')
    assert start.index('s_dvGuiSdrHold = false;') < start.index('if (aml_is_dv_enable())'), \
        'DV start clears the hold before choosing a route'
    print('PASS: always-on close records SDR-ended playback; any DV start clears it')
    method = function(source, 'bool aml_dv_restore_gui_ipt(const char* reason)')
    guard = 'std::lock_guard<std::mutex> lock(s_dvStartMutex);'
    assert method.count(guard) == 1
    method = method.replace(guard, 'std::lock_guard<StartMutex> lock(s_dvStartMutex);')
    return GUI_RESTORE.replace('@METHOD@', method).replace(
        '@PENDING@', function(source, 'void aml_dv_codec_pending(bool pending)'))


def run(code, negative=False):
    with tempfile.TemporaryDirectory(prefix='dv-gui-restore-') as directory:
        path = Path(directory)
        (path / 'test.cpp').write_text(code)
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        str(path / 'test.cpp'), '-o', str(path / 'test')], check=True)
        result = subprocess.run([str(path / 'test')], text=True, capture_output=True, timeout=20)
        if negative:
            assert result.returncode and 'Assertion' in result.stderr, result.stdout + result.stderr
        else:
            assert result.returncode == 0, result.stdout + result.stderr
            print(result.stdout.strip())


def codec_check(source):
    open_ = function(source, 'bool CDVDVideoCodecAmlogic::Open(CDVDStreamInfo &hints, CDVDCodecOptions &options)\n{')
    tail = open_[open_.rindex('m_processInfo.SetVideoDAR(m_hints.aspect);'):open_.index('return true;\nFAIL:')]
    assert re.search(r'if \(!m_dvCodecPending\)\s*\{\s*aml_dv_codec_pending\(true\);\s*m_dvCodecPending = true;\s*\}', tail), \
        'successful open marks a codec pending'
    release = re.compile(r'if \(m_dvCodecPending\)\s*\{\s*aml_dv_codec_pending\(false\);\s*m_dvCodecPending = false;\s*\}')
    close = function(source, 'void CDVDVideoCodecAmlogic::Close(void)\n{')
    assert release.search(close) and release.search(close).start() < close.index('m_Codec->CloseDecoder('), \
        'close releases pending before teardown'
    add = function(source, 'bool CDVDVideoCodecAmlogic::AddData(const DemuxPacket &packet)\n{')
    started = add[add.index('m_Codec->OpenDecoder()'):]
    started = started[started.index('m_opened = true;'):]
    assert release.match(started[len('m_opened = true;'):].lstrip()), 'decoder start releases pending'
    print('PASS: codec holds GUI restores pending from open to decoder start or close')


def settings_check():
    root = ET.parse(ROOT / 'system/settings/settings.xml').getroot()
    node = root.find('.//setting[@id="coreelec.amlogic.dolbyvision.gui.after.sdr"]')
    assert node is not None and node.get('type') == 'integer'
    assert node.get('parent') == 'coreelec.amlogic.dolbyvision.mode'
    assert node.findtext('default') == '0', 'default stays in SDR'
    assert node.findtext('requirement') == 'HAVE_AMCODEC' and node.findtext('visible') == 'false'
    dep = node.find('dependencies/dependency')
    assert (dep.get('type'), dep.get('setting'), dep.get('operator'), dep.text) == \
        ('visible', 'coreelec.amlogic.dolbyvision.mode', 'is', '0'), 'visible only in DV On mode'
    assert [o.text for o in node.findall('constraints/options/option')] == ['0', '1']
    po = (ROOT / 'addons/resource.language.en_gb/resources/strings.po').read_text()
    labels = [node.get('label'), node.get('help')] + [o.get('label') for o in node.findall('constraints/options/option')]
    for label in labels:
        assert re.search(r'msgctxt "#' + label + r'"\nmsgid "[^"]+"', po), label
    header = (ROOT / 'xbmc/utils/AMLUtils.h').read_text()
    assert 'DV_GUI_AFTER_SDR_STAY_SDR = 0' in header and 'DV_GUI_AFTER_SDR_RETURN_TO_DV = 1' in header
    dv = (ROOT / 'xbmc/windowing/amlogic/DolbyVisionAML.cpp').read_text()
    assert 'set_visible(CSettings::SETTING_COREELEC_AMLOGIC_DV_GUI_AFTER_SDR, show);' in \
        function(dv, 'static void set_dv_settings_visible(bool show)'), 'shown with the other DV settings'
    print('PASS: GUI-after-SDR setting defaults to Stay in SDR, child of DV mode, visible only in On mode, EN strings')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    codec = (ROOT / 'xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.cpp').read_text()
    restore = gui_restore_code()
    run(restore)
    codec_check(codec)
    settings_check()
    if not args.negative_controls:
        return
    for label, old, new in [
        ('GUI restore skips DV-disabled', '(aml_dv_mode() != DV_MODE_ON || aml_dv_playback_active()',
         '(aml_dv_mode() != DV_MODE_ON || !aml_is_dv_enable() || aml_dv_playback_active()'),
        ('GUI restore during playback', ' || aml_dv_playback_active() ||', ' ||'),
        ('GUI restore while codec pending', ' || s_dvCodecsPending > 0)', ')'),
        ('pending release underflows', '  else if (s_dvCodecsPending > 0)\n', '  else\n'),
        ('pending not counted', '    ++s_dvCodecsPending;', '    s_dvCodecsPending = 1;'),
        ('DV-disabled not reported as switch', 'needs_mode_switch = !dv_enabled ||', 'needs_mode_switch = '),
        ('sticky SDR ignored', 'if (s_dvGuiSdrHold && !dv_enabled && !displayDv)', 'if (displayDv && false)'),
        ('sticky hold suppresses enabled DV', 'if (s_dvGuiSdrHold && !dv_enabled && !displayDv)', 'if (s_dvGuiSdrHold && !displayDv)'),
        ('return-to-DV ignored', 'const bool displayDv =\n      returnToDv &&', 'const bool displayDv =\n      false && returnToDv &&'),
        ('display DV support ignored', 'returnToDv && (aml_display_support_dv() ||', 'returnToDv && (true ||'),
        ('Override EDID ignored', 'settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_OVERRIDE_EDID));', 'false);'),
        ('DV support gates already-enabled DV', 'if (s_dvGuiSdrHold && !dv_enabled && !displayDv)', 'if ((s_dvGuiSdrHold || returnToDv) && !displayDv)'),
        ('DV support read under DV locks', '  std::lock_guard<StartMutex> lock(s_dvStartMutex);\n',
         '  std::lock_guard<StartMutex> lock(s_dvStartMutex);\n  if (aml_display_support_dv() && returnToDv && displayDv) CLog::Log(LOGDEBUG, "x");\n'),
        ('setting read under DV locks', "{\n  // Read the user's choice before taking the DV locks.\n",
         '{\n  std::lock_guard<StartMutex> early(s_dvStartMutex);\n'),
    ]:
        assert old in restore, label
        run(restore.replace(old, new), negative=True)
        print('REJECTED:', label)
    for label, old, new in [
        ('open not pending', '    aml_dv_codec_pending(true);\n', '\n'),
        ('decoder start keeps pending', '      m_opened = true;\n      if (m_dvCodecPending)', '      m_opened = true;\n      if (false)'),
        ('close keeps pending', '  };\n\n  if (m_dvCodecPending)', '  };\n\n  if (false)'),
    ]:
        assert old in codec, label
        try:
            codec_check(codec.replace(old, new, 1))
        except AssertionError:
            print('REJECTED:', label)
        else:
            raise AssertionError('mutant passed: ' + label)


if __name__ == '__main__':
    main()