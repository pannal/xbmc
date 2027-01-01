#!/usr/bin/env python3
"""Exercise BD navigation/overlay logic with ASan and UBSan.

Uses source-extracted production functions with real Kodi image and geometry
classes. Supply the include directory from the paired libbluray 1.5 installation:
  python3 tools/test-bd-menu-navigation.py --libbluray-include /path/usr/include
This is a host behavioral check; it does not emulate libbluray or a device.
"""
import argparse
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

import re

def masked(s):
    return re.sub(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'',lambda m:re.sub(r'[^\n]',' ',m.group()),s)

def balance(s,start,opening='{',closing='}'):
    m=masked(s);depth=0
    for i in range(start,len(s)):
        if m[i]==opening:depth+=1
        elif m[i]==closing:
            depth-=1
            if depth==0:return i+1
    raise ValueError('unbalanced')

def span(s,name):
    hit=re.search(r'(?m)^[^\n;{}]*\b'+re.escape(name)+r'\s*\(',s)
    if not hit:raise ValueError('missing '+name)
    start=hit.start();body=masked(s).find('{',hit.end());return start,balance(s,body)

def get(s,name):
    a,b=span(s,name);return s[a:b]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--libbluray-include", type=Path, required=True)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
workspace = tempfile.TemporaryDirectory(prefix="kodi-bd-menu-test-")
out = Path(workspace.name)
s = (root / "xbmc/cores/VideoPlayer/DVDInputStreams/DVDInputStreamBluray.cpp").read_text()
(out / "test-include").mkdir()
(out / "test-include/PlatformDefs.h").write_text("#pragma once\n#define PIXEL_ASHIFT 24\n#define PIXEL_RSHIFT 16\n#define PIXEL_GSHIFT 8\n#define PIXEL_BSHIFT 0\n")
preamble=r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <list>
#include <limits>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <utility>
#include <vector>
#include <iostream>
#include <libbluray/bluray.h>
#include <libbluray/keys.h>
#include <libbluray/overlay.h>
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "utils/Geometry.h"
#include "cores/VideoPlayer/DVDInputStreams/BlurayIsoCache.h"
#define HAVE_LIBBLURAY_BDJ 1
constexpr int LOGDEBUG=0, LOGWARNING=1, BD_EVENT_MENU_OVERLAY=1000, BD_EVENT_MENU_OVERLAY_REPOST=1001;
struct CLog {template<class...T>static void Log(T&&...) {}};
@@END_TIMEOUT@@
constexpr uint32_t MAX_PLAYLIST_ID=99999;
#define EMPTY_QUEUE(x) { while(!x.empty()) x.pop(); }
// Title tables are heap objects here, so ASan reports a double free or a leak.
static int liveTitles=0;
static BLURAY_TITLE_INFO* NewTitle(uint32_t playlist,uint32_t clips) {
 auto* t=new BLURAY_TITLE_INFO{};t->playlist=playlist;t->clip_count=clips;t->clips=new BLURAY_CLIP_INFO[clips]{};
 auto* v=new BLURAY_STREAM_INFO[clips]{};auto* a=new BLURAY_STREAM_INFO[clips]{};
 for(uint32_t i=0;i<clips;++i){t->clips[i].video_stream_count=1;t->clips[i].video_streams=&v[i];t->clips[i].audio_stream_count=1;t->clips[i].audio_streams=&a[i];t->clips[i].in_time=i*1000;t->clips[i].out_time=i*1000+900;a[i].pid=0x1100+playlist%16;v[i].coding_type=playlist>=900?0x24:0x1b;}
 ++liveTitles;return t;
}
void bd_free_title_info(BLURAY_TITLE_INFO* t) {delete[] t->clips[0].video_streams;delete[] t->clips[0].audio_streams;delete[] t->clips;delete t;--liveTitles;}
static std::queue<BD_EVENT> queuedEvents;
int bd_get_event(BLURAY*,BD_EVENT* e) {if(queuedEvents.empty())return 0;*e=queuedEvents.front();queuedEvents.pop();return 1;}
using namespace std::chrono_literals;
static auto readNow=std::chrono::steady_clock::time_point{}+1s;
static std::function<int(BD_EVENT&)> readEvent;
static std::function<void()> onSleep;
namespace KODI::TIME {
void Sleep(std::chrono::milliseconds delay) {
 assert(delay==5ms);readNow+=delay;if(onSleep)onSleep();
}
}
uint64_t bd_tell_time(BLURAY*) {return 0;}
int bd_read(BLURAY*,unsigned char*,int) {std::abort();}
int bd_read_ext(BLURAY*,unsigned char*,int,BD_EVENT* e) {return readEvent(*e);}
struct CDVDInputStream {enum ENextStream {NEXTSTREAM_NONE,NEXTSTREAM_OPEN,NEXTSTREAM_RETRY};};
static uint32_t build_rgba(const BD_PG_PALETTE_ENTRY& e,bool bt2020) { return uint32_t(e.T)<<24|(e.Y+(bt2020?1000u:0u)); }
bool g_pgsHdrToSdr=true;
int g_discMenuHdr=0;
namespace real {
@@REAL_PALETTE@@
}
struct Player {
 std::shared_ptr<CDVDOverlay> last;
 int lastEvent=0;
 void OnDiscNavResult(void* p,int e) {
  if(e==BD_EVENT_MENU_OVERLAY||e==BD_EVENT_MENU_OVERLAY_REPOST)
   last=*static_cast<std::shared_ptr<CDVDOverlay>*>(p);
  lastEvent=e;
 }
};
static BLURAY_DISC_INFO discInfo{};
const BLURAY_DISC_INFO* bd_get_disc_info(BLURAY*) {return &discInfo;}
static int popupResult=0,popupCalls=0,rootCalls=0;
static bool allowBdj=true;
static std::function<void()> paintPopup;
int bd_user_input(BLURAY*,int64_t,uint32_t key) {
 if(key==BD_VK_ENTER){if(paintPopup)paintPopup();return popupResult;}
 if(key==BD_VK_DOWN)return 0;
 if(key==BD_VK_POPUP){++popupCalls;if(paintPopup)paintPopup();return popupResult;}
 assert(key==BD_VK_ROOT_MENU);++rootCalls;return 1;
}
int bd_menu_call(BLURAY*,int64_t){return 1;}
struct CGUIDialogKaiToast {enum {Warning};static void QueueNotification(int,const char*,int){}};
struct Localize {int Get(int n){return n;}} g_localizeStrings;
struct FakeStream {
 std::vector<int> reads;size_t pos=0;bool clamp=false;
 int64_t Seek(int64_t v,int) {return clamp ? 0:v;}
 int Read(uint8_t* p,int size){int n=pos<reads.size()?reads[pos++]:0;if(n>0&&n<=size)memset(p,7,n);return n;}
};
// Real session read functions below use a positioned storage substitute. Keep
// the real cache in direct mode here; its page/prefetch cases have their own suite.
class CBlurayDiscSession {
public:
 std::atomic_bool m_cancelled=false;std::mutex m_ioMutex;
 std::unique_ptr<FakeStream> m_stream;std::shared_ptr<CBlurayIsoCache> m_cache;
 int64_t ReadAt(int64_t,uint8_t*,size_t);
 int ReadBlocks(uint8_t*,int,int);
};
class CDVDInputStreamBluray : public CDVDInputStream {
public:
 using SOverlay=std::shared_ptr<CDVDOverlayImage>;
 using SOverlays=std::list<SOverlay>;
 struct SPlane {SOverlays o;int w=0,h=0;bool argb=false;size_t prePopupImages=0;};
 mutable std::recursive_mutex m_overlayLock;
 SPlane m_planes[2];Player* m_player;
 std::atomic_bool m_atTitleEnd=false;bool m_menu=false,m_naturalChainBoundary=false,m_crossPlaylistPending=false,m_bMVCPlayback=false;
 bool m_hasMenuOverlay=false,m_hasOverlay=false,m_overlayCloseDeferred=false;
 bool m_bdjMenuOpening=false;
 std::atomic_bool m_pqAuthoredGraphics=false;
 bool TagGraphicsAsPq() const;
 int DiscMenuHdrMode() const;
 int m_discMenuHdrMode=0;
 void UpdateGraphicsRegime();
 std::shared_ptr<CDVDOverlay> m_pendingOverlayGroup;int64_t m_pendingOverlayPts=-1;static constexpr int64_t REPOST_PTS=-2;
 std::atomic<std::thread::id> m_readingThread{};
 BD_EVENT m_lastReadEvent{};
 enum EHold {HOLD_NONE,HOLD_HELD,HOLD_DATA,HOLD_STILL,HOLD_ERROR,HOLD_EXIT};int m_hold=HOLD_NONE;
 // Clip-table ownership across title, playlist and reopen boundaries.
 BLURAY* m_bd=nullptr;std::atomic_bool m_navmode=true;std::mutex m_clipTableMutex;
 BLURAY_TITLE_INFO* m_titleInfo=nullptr;BLURAY_CLIP_INFO* m_clip=nullptr;BLURAY_CLIP_INFO* m_nMVCClip=nullptr; // header types
 uint64_t m_titleGeneration=0;std::queue<int> m_clipQueue;uint32_t m_playlist=MAX_PLAYLIST_ID+1,m_angle=0,m_titleNumber=0;
 BLURAY_TITLE_INFO* m_prevTitleInfo=nullptr;const BLURAY_CLIP_INFO* m_prevClip=nullptr;uint32_t m_prevPlaylist=MAX_PLAYLIST_ID+1;
 int m_restoredBoundaryClip=-1;bool m_prevWasMVC=false,m_prevFlipEyes=false,m_prevTitleOnly=false,m_wrapSeekExempt=false,m_videoCompatBoundary=false;
 std::atomic_bool m_bFlipEyes=false,m_discontinuityFlush=false;BD_EVENT m_event{};
 void ReplaceTitleInfo(BLURAY_TITLE_INFO*);void FreePrevTitleInfo();void StashBoundaryClip(bool titleOnly=false);bool RestoreTitleOnlyStash();void RestoreTitleOnlyStashForEvent();int lastAudioPid=0;
 ENextStream NextStream();int HoldGate(int result);void DataRead();
 int Read(uint8_t*,int);
 int m_dispTimeBeforeRead=0;
 std::atomic_bool m_repostMenuOverlay=false;
 std::chrono::steady_clock::time_point m_endOfTitleSpinStart{};
 // Stand-in for ProcessEvent(): each case repeats what the production case does to the
 // clip table (the script checks those cases in the source).
 void ProcessEvent() {
  RestoreTitleOnlyStashForEvent(); // production helper, called first as in the real ProcessEvent()
  const uint32_t v=m_event.param;
  switch(m_event.event){
   case BD_EVENT_AUDIO_STREAM:{std::lock_guard l(m_clipTableMutex);lastAudioPid=(m_titleInfo&&m_clip&&m_clip->audio_stream_count>v-1)?m_clip->audio_streams[v-1].pid:-1;break;}
   case BD_EVENT_TITLE:m_titleNumber=v;break;
   case BD_EVENT_PLAYLIST:{bool re;{std::lock_guard l(m_clipTableMutex);re=v==m_playlist&&m_titleInfo;}if(!re){m_playlist=v;ReplaceTitleInfo(NewTitle(v,4));}break;}
   case BD_EVENT_PLAYLIST_STOP:ReplaceTitleInfo(nullptr);break;
   case BD_EVENT_ANGLE:{bool re;{std::lock_guard l(m_clipTableMutex);re=v==m_angle&&m_titleInfo;}m_angle=v;if(!re&&m_playlist<=MAX_PLAYLIST_ID)ReplaceTitleInfo(NewTitle(m_playlist,4));break;}
   case BD_EVENT_PLAYITEM:{std::lock_guard l(m_clipTableMutex);m_clip=(m_titleInfo&&v<m_titleInfo->clip_count)?&m_titleInfo->clips[v]:nullptr;break;}
   default:break;
  }
  m_event.event=BD_EVENT_NONE;
 }
 std::atomic_bool m_isInMainMenu=false,m_currentTitleIsBdj=false;
 std::atomic<uint32_t> m_uoMask{0};
 uint32_t m_menuRestorePlaylist=MAX_PLAYLIST_ID+1;
 bool IsInMenu();
 bool HasBdjStillMenu() const;
 void EndBdjMenuStill();
 bool IsReadInDataPhase() const {return m_hold==HOLD_NONE || m_hold==HOLD_DATA;}
 bool IsBdjFeaturePopup() const;
 bool PollPausedPopup();
 BD_EVENT m_pausedBoundary{};
 enum class MenuCall {Auto,Popup,Top};
 bool OnMenu(MenuCall);
 bool m_topMenuIsBdj=true;
 std::atomic_bool m_bdjPopupVisible=false;
 std::atomic_bool m_bdjPlaylistStopped=false;
 std::atomic_bool m_bdjMenuStill=false;
 std::chrono::steady_clock::time_point m_bdjPopupUntil{};
 std::chrono::steady_clock::time_point m_bdjRedrawUntil{};
 void UserInput(bd_vk_key_e);
 void ResetBdjPopup();
 bool TogglePopup(bool);
 bool m_bdStillActive=false,m_stillDrainPending=false;
 enum class ResumeMenu { None, Inherited, Playlist, Seek, Prompt };
 ResumeMenu m_resumeMenu{};
 bool ConsumeTerminalMenuStill();
 bool CanSeek();
 void MenuEvent(uint32_t event,uint32_t param);
 void UpdateLibblurayDebugMask(){}
 void ApplyUHDCapabilities(){}
 void ProcessItem(uint32_t playlist){ReplaceTitleInfo(NewTitle(playlist,4));}
 bool IsNaturalChainBoundaryInFlight()const{return !m_bMVCPlayback&&(m_naturalChainBoundary||m_crossPlaylistPending||m_atTitleEnd);}
 void OverlayClose(bool deferrable=false,int closingPlane=-1);
 static void OverlayInit(SPlane&,int,int);
 static void OverlayClear(SPlane&,int,int,int,int);
 void OverlayFlush(int64_t);
 void DeliverParkedOverlayIfDue();
 void DeliverMenuComposition(std::shared_ptr<CDVDOverlay>,int64_t);
 void OverlayCallback(const BD_OVERLAY*);
 void OverlayCallbackARGB(const BD_ARGB_OVERLAY*);
 std::mutex m_seamOffsetMutex;int m_seamGeneration=0;double m_seamTimeOffset=0,m_seamTimeOffsetPrev=0;bool m_seamlessPlayItem=false;
 void UpdateSeamTimeOffset(uint64_t,uint64_t);void ResetSeamTimeOffset(const char*);
 static bool AreClipVideoStreamsCompatible(const BLURAY_CLIP_INFO*,const BLURAY_CLIP_INFO*);
 static bool AreClipPgStreamsEqual(const BLURAY_CLIP_INFO*,const BLURAY_CLIP_INFO*);
 bool IsClipCodecCompatible(const BLURAY_CLIP_INFO*,const BLURAY_CLIP_INFO*)const;
 void Reenter(uint64_t previousOut,uint64_t nextIn);
 std::atomic_bool m_aborted=false;std::shared_ptr<CBlurayDiscSession> m_session;
 int ReadBlocks(uint8_t*,int,int);
};
'''
real_palette=get(s,'clamp')+'\n'+get(s,'build_rgba')
tag=get(s,'CDVDInputStreamBluray::TagGraphicsAsPq')
tag=re.sub(r'CServiceBroker::GetSettingsComponent\(\)->GetSettings\(\)->GetBool\(\s*CSettings::SETTING_SUBTITLES_PGSHDRTOSDR\)','g_pgsHdrToSdr',tag)
assert 'g_pgsHdrToSdr' in tag
menuMode=get(s,'CDVDInputStreamBluray::DiscMenuHdrMode')
menuMode=re.sub(r'CServiceBroker::GetSettingsComponent\(\)->GetSettings\(\)->GetInt\(\s*CSettings::SETTING_SUBTITLES_DISCMENUHDR\)','g_discMenuHdr',menuMode)
assert 'g_discMenuHdr' in menuMode
tag+='\n'+menuMode
# Kodi-side BD event IDs share OnDiscNavResult's switch: they must be distinct.
import re as _re
header=(root/'xbmc/cores/VideoPlayer/DVDInputStreams/DVDInputStreamBluray.h').read_text()
ids=_re.findall(r'#define (BD_EVENT_\w+)\s+(-?\d+)',header)
assert ids and len({v for _,v in ids})==len(ids),f'duplicate BD event ids: {ids}'
read=get(s,'CDVDInputStreamBluray::Read')
repost=read[read.index('reposting retained menu overlay'):]
assert repost.index('OverlayFlush(REPOST_PTS);')<repost.index('}'),'the repost must keep the queued composition time'
functions=[tag,get(s,'EndOfTitleReadStalled')]+[get(s,'CDVDInputStreamBluray::'+name) for name in ['OverlayClose','OverlayInit','OverlayClear','OverlayFlush','DeliverParkedOverlayIfDue','DeliverMenuComposition','OverlayCallback','OverlayCallbackARGB','ReadBlocks','UpdateSeamTimeOffset','ResetSeamTimeOffset','AreClipVideoStreamsCompatible','AreClipPgStreamsEqual','IsClipCodecCompatible']]
session=(root/'xbmc/cores/VideoPlayer/DVDInputStreams/BlurayDiscSession.cpp').read_text()
functions += [get(session,'CBlurayDiscSession::'+name) for name in ['ReadAt','ReadBlocks']]
a=s.index('if (m_atTitleEnd.exchange(false))');b=balance(s,s.index('{',a))
functions.append('void CDVDInputStreamBluray::Reenter(uint64_t previousOut,uint64_t nextIn) {'+s[a:b]+'}')
functions+=[get(s,'CDVDInputStreamBluray::'+name) for name in ['ReplaceTitleInfo','UpdateGraphicsRegime','FreePrevTitleInfo','StashBoundaryClip','RestoreTitleOnlyStash','RestoreTitleOnlyStashForEvent','NextStream']]
# Run the full navigation loop with a deterministic clock and scripted libbluray events.
preamble=preamble.replace('@@END_TIMEOUT@@',next(line for line in s.splitlines()
    if line.startswith('constexpr int64_t END_OF_TITLE_SPIN_TIMEOUT_MS')))
functions.append(read.replace('std::chrono::steady_clock::now()', 'readNow'))
# The hold gate and the data-received step of Read(), verbatim.
a=s.index('      /* Check for holding events */');g=s.index('switch(m_event.event)',a);g=s[g:balance(s,s.index('{',g))]
functions.append('int CDVDInputStreamBluray::HoldGate(int result) {'+g+'\n return -1000;}')
a=s.index('      if(result > 0)',a);functions.append('void CDVDInputStreamBluray::DataRead() {int result=1;'+s[a:balance(s,s.index('{',a))]+'}')
# The ProcessEvent() stand-in must match what each production case does to the clip table.
pe=get(s,'CDVDInputStreamBluray::ProcessEvent')
def case(name):
    i=pe.index('  case '+name+':');j=pe.index('\n  case ',i+1);return pe[i:j]
# Exercise the actual navigation cases together, independently of the clip-table stand-in.
functions += [get(s,'CDVDInputStreamBluray::'+name) for name in
              ('IsInMenu','HasBdjStillMenu','EndBdjMenuStill','CanSeek','ConsumeTerminalMenuStill',
               'IsBdjFeaturePopup','PollPausedPopup','UserInput')]
onmenu=get(s,'CDVDInputStreamBluray::OnMenu')
onmenu=re.sub(r'CServiceBroker::GetSettingsComponent\(\)->GetSettings\(\)->GetBool\(\s*CSettings::SETTING_DISC_ALLOW_BDJ_TOP_MENU\)','allowBdj',onmenu)
assert 'allowBdj' in onmenu
functions += [onmenu,get(s,'CDVDInputStreamBluray::TogglePopup'),get(s,'CDVDInputStreamBluray::ResetBdjPopup')]
functions.append('void CDVDInputStreamBluray::MenuEvent(uint32_t event,uint32_t param) {'
                 'int pid=-1;m_event={event,param};switch(event){\n' +
                 '\n'.join(case('BD_EVENT_'+name) for name in
                           ('TITLE','PLAYLIST','PLAYLIST_STOP','MENU','UO_MASK_CHANGED','STILL','STILL_TIME','SEEK')) + '\n}}')
for name,must,never in [('BD_EVENT_TITLE',[],['ReplaceTitleInfo','StashBoundaryClip','FreePrevTitleInfo','m_titleInfo =']),
                        ('BD_EVENT_SEEK',[],['ReplaceTitleInfo','StashBoundaryClip','FreePrevTitleInfo']),
                        ('BD_EVENT_PLAYLIST_STOP',['ReplaceTitleInfo(nullptr)'],[]),
                        ('BD_EVENT_ANGLE',['angleReannounce = m_event.param == m_angle && m_titleInfo','ReplaceTitleInfo(bd_get_playlist_info(m_bd, m_playlist, m_angle))'],[]),
                        ('BD_EVENT_PLAYLIST',['playlistReannounce = m_event.param == m_playlist && m_titleInfo','m_playlist = m_event.param;','ProcessItem(m_playlist)'],[])]:
    body=case(name)
    for m in must: assert m in body,(name,m)
    for m in never: assert m not in body,(name,m)
assert 'ReplaceTitleInfo(bd_get_playlist_info(m_bd, playitem, m_angle))' in get(s,'CDVDInputStreamBluray::ProcessItem')
# The restore trigger runs before the event switch, and the stream cases read the table.
assert re.search(r'ProcessEvent\(\) \{\s*RestoreTitleOnlyStashForEvent\(\);\s*int pid = -1, ret;\s*switch \(m_event.event\)',pe)
assert 'pid = m_clip->audio_streams[m_event.param - 1].pid;' in case('BD_EVENT_AUDIO_STREAM')
assert 'pid = m_clip->pg_streams[m_event.param - 1].pid;' in case('BD_EVENT_PG_TEXTST_STREAM')
assert 'm_clip = (m_titleInfo && m_event.param < m_titleInfo->clip_count)' in case('BD_EVENT_PLAYITEM')
tests=r'''
int main(){
 for(bool announced:{false,true}){ // MENU 1 can arrive before or after the first Java draw.
  Player player;CDVDInputStreamBluray m;m.m_player=&player;
  BD_ARGB_OVERLAY page{};page.plane=BD_OVERLAY_IG;page.w=page.h=page.stride=1;
  page.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&page);
  uint32_t pixel=0xffffffff;
  auto draw=[&]{
   page.pts=-1;page.cmd=BD_ARGB_OVERLAY_DRAW;page.argb=&pixel;m.OverlayCallbackARGB(&page);
   page.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&page);
  };
  m.m_readingThread=std::this_thread::get_id();
  m.m_atTitleEnd=true;m.m_crossPlaylistPending=true;
  if(announced)m.MenuEvent(BD_EVENT_MENU,1);
  std::thread first(draw);first.join();
  if(!announced)m.MenuEvent(BD_EVENT_MENU,1);
  assert(!player.last&&m.m_pendingOverlayGroup);
  m.m_crossPlaylistPending=false;m.m_naturalChainBoundary=true;
  m.DeliverParkedOverlayIfDue();assert(!player.last);
  m.m_naturalChainBoundary=false; // consumed before draining the outgoing video
  auto firstPage=m.m_pendingOverlayGroup;pixel=0xff0000ff;
  std::thread redraw(draw);redraw.join();
  assert(!player.last&&firstPage!=m.m_pendingOverlayGroup);
  m.OverlayFlush(m.REPOST_PTS);m.DeliverParkedOverlayIfDue();assert(!player.last);
  m.DataRead();m.DeliverParkedOverlayIfDue();
  assert(player.last&&player.lastEvent==BD_EVENT_MENU_OVERLAY&&!m.m_pendingOverlayGroup);
  auto last=player.last;
  m.m_hold=CDVDInputStreamBluray::HOLD_STILL;
  std::thread key(draw);key.join();assert(player.last!=last);
  m.m_hold=CDVDInputStreamBluray::HOLD_NONE;m.m_atTitleEnd=true;
  std::thread next(draw);next.join();assert(m.m_pendingOverlayGroup);
  m.m_lastReadEvent={BD_EVENT_IDLE,1};m.m_event={BD_EVENT_NONE,0};
  m.DeliverParkedOverlayIfDue();assert(m.m_pendingOverlayGroup);
  m.m_lastReadEvent.param=0;m.DeliverParkedOverlayIfDue();assert(!m.m_pendingOverlayGroup);
  std::thread old(draw);old.join();assert(m.m_pendingOverlayGroup);
  m.OverlayClose();assert(!m.m_pendingOverlayGroup&&!m.m_hasOverlay);
 }
 // Java can initialize and draw the first page while the player drains
 // the intro. STOP and a different playlist can precede the queued MENU 1.
 for(int mode=0;mode<8;++mode){
  Player player;CDVDInputStreamBluray m;m.m_player=&player;
  m.m_playlist=244;m.m_currentTitleIsBdj=true;m.m_isInMainMenu=mode!=1;
  m.m_atTitleEnd=true;m.m_readingThread=std::this_thread::get_id();
  BD_ARGB_OVERLAY page{};page.plane=BD_OVERLAY_IG;page.w=page.h=page.stride=1;
  page.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&page);
  if(mode==2)m.MenuEvent(BD_EVENT_MENU,1); // already announced outgoing menu
  uint32_t pixel=0xff112233;page.argb=&pixel;page.pts=-1;
  page.cmd=BD_ARGB_OVERLAY_DRAW;m.OverlayCallbackARGB(&page);
  page.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&page);
  assert(!player.last&&m.m_pendingOverlayGroup);
  if(mode==3)m.MenuEvent(BD_EVENT_MENU,0);
  if(mode==4)m.OverlayClose(false,BD_OVERLAY_IG);
  if(mode==5){page.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&page);}
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,5);
  if(mode==6)m.MenuEvent(BD_EVENT_MENU,0);
  if(mode==7){m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,6);}
  if(mode==0){
   assert(m.m_pendingOverlayGroup&&m.m_hasMenuOverlay);
   m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,5);
   m.MenuEvent(BD_EVENT_MENU,1);m.DeliverParkedOverlayIfDue();
   assert(!player.last&&m.m_pendingOverlayGroup);
   m.DataRead();m.DeliverParkedOverlayIfDue();
   assert(player.last&&m.IsInMenu()&&m.m_hasMenuOverlay&&!m.m_pendingOverlayGroup);
  }else assert(!m.m_hasMenuOverlay);
  m.ReplaceTitleInfo(nullptr);
 }
 { // Only a terminal infinite menu still can end input. No STILL 1 required.
  Player player;CDVDInputStreamBluray m;m.m_player=&player;
  m.m_currentTitleIsBdj=m.m_menu=true;
  m.ReplaceTitleInfo(NewTitle(0,2));m.m_clip=m.m_titleInfo->clips;
  m.m_clip->still_mode=BLURAY_STILL_INFINITE;
  auto still=[&](int seconds){
   m.m_hold=CDVDInputStreamBluray::HOLD_HELD;
   m.MenuEvent(BD_EVENT_STILL_TIME,seconds);
   assert(!m.m_bdStillActive); // timed skip can continue without STILL 0
   return m.ConsumeTerminalMenuStill();
  };
  assert(!still(0)); // another playitem follows
  ++m.m_clip;assert(!still(0)); // no authored infinite hold
  m.m_clip->still_mode=BLURAY_STILL_INFINITE;assert(!still(3));
  m.m_currentTitleIsBdj=false;assert(!still(0));m.m_currentTitleIsBdj=true;
  m.m_menu=false;assert(!still(0));m.m_menu=true;
  m.m_bMVCPlayback=true;assert(!still(0));m.m_bMVCPlayback=false;
  assert(still(0));assert(!m.ConsumeTerminalMenuStill());
  m.MenuEvent(BD_EVENT_STILL_TIME,0);assert(!m.ConsumeTerminalMenuStill());
  m.MenuEvent(BD_EVENT_STILL,0);assert(!m.m_bdStillActive&&player.lastEvent==BD_EVENT_STILL);
  m.ReplaceTitleInfo(nullptr);
 }
 { // CoreELEC #184: First Play opens Java graphics before jumping to the
   // saved position. Rate changes use STILL, without an authored STILL_TIME.
  Player p;
  BLURAY_TITLE first{},feature{};first.bdj=feature.bdj=1;
  const BLURAY_TITLE* titles[]={&first,&feature,nullptr,&feature};
  discInfo.first_play=&first;discInfo.num_titles=3;discInfo.titles=titles;
  enum Scenario { Resume, Decline, NoSeek, FreshMenu, Blocked, OtherTitle, OtherPlaylist,
                  Popup, Timed, Hdmv, NoPause, Restart, AnotherDisc };
  for(auto mode:{Resume,Decline,NoSeek,FreshMenu,Blocked,OtherTitle,OtherPlaylist,Popup,
                 Timed,Hdmv,NoPause,Restart,AnotherDisc}){
   CDVDInputStreamBluray m;m.m_player=&p;
   feature.bdj=mode!=Hdmv;
   m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_FIRST_PLAY);
   m.MenuEvent(BD_EVENT_MENU,1);
   m.MenuEvent(BD_EVENT_TITLE,mode==AnotherDisc?3:1);
   const auto playlist=mode==AnotherDisc?75:800;
   m.MenuEvent(BD_EVENT_PLAYLIST,playlist);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,mode==Blocked?BLURAY_UO_TIME_SEARCH_MASK:0x3e100802);
   if(mode!=NoSeek)m.MenuEvent(BD_EVENT_SEEK,0);
   if(mode!=NoPause){
    m.MenuEvent(BD_EVENT_STILL,1);m.MenuEvent(BD_EVENT_STILL,1);
    assert(m.IsInMenu()&&m.m_bdStillActive&&!m.HasBdjStillMenu());
   }
   if(mode==FreshMenu)m.MenuEvent(BD_EVENT_MENU,1);
   if(mode==OtherTitle)m.MenuEvent(BD_EVENT_TITLE,3);
   if(mode==OtherPlaylist)m.MenuEvent(BD_EVENT_PLAYLIST,801);
   if(mode==Popup)m.m_bdjPopupVisible=true;
   if(mode==Timed)m.MenuEvent(BD_EVENT_STILL_TIME,5);
   if(mode==Restart){
    m.m_hasMenuOverlay=true;
    m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,playlist);
   }
   m.MenuEvent(BD_EVENT_STILL,0);
   if(mode==Decline){
    assert(!m.IsInMenu());
    m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_TITLE,3);
    m.MenuEvent(BD_EVENT_PLAYLIST,12);m.MenuEvent(BD_EVENT_STILL,0);
    assert(!m.IsInMenu());
    m.MenuEvent(BD_EVENT_PLAYLIST,13);
    m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_TIME_SEARCH_MASK);
    m.m_hasMenuOverlay=true;
    m.MenuEvent(BD_EVENT_STILL_TIME,0);
   }
   if(mode==Resume||mode==AnotherDisc){
    assert(!m.IsInMenu()&&m.CanSeek()&&!m.m_bdStillActive);
    m.MenuEvent(BD_EVENT_MENU,1);m.MenuEvent(BD_EVENT_STILL,0);
   }
   assert(m.IsInMenu());
   m.ReplaceTitleInfo(nullptr);m.FreePrevTitleInfo();
  }
  // CoreELEC #184: the Xlet can start the saved playlist twice before seeking.
  // Its first menu survives the restart, but only until the prompt is dismissed.
  feature.bdj=1;
  enum RestartCase { BeforeSeek, SeekWhileStopped, AfterSeek, DuringStill, NoOverlay,
                     NewMenu, NewTitle, NewPlaylist, TimeSearchBlocked, VisiblePopup };
  for(auto mode:{BeforeSeek,SeekWhileStopped,AfterSeek,DuringStill,NoOverlay,
                 NewMenu,NewTitle,NewPlaylist,TimeSearchBlocked,VisiblePopup}){
   CDVDInputStreamBluray m;m.m_player=&p;
   m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_FIRST_PLAY);
   m.MenuEvent(BD_EVENT_MENU,1);
   m.m_hasMenuOverlay=mode!=NoOverlay;
   m.MenuEvent(BD_EVENT_TITLE,1);
   m.MenuEvent(BD_EVENT_PLAYLIST,800);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,0x3e100802);
   m.MenuEvent(BD_EVENT_TITLE,1);
   if(mode==AfterSeek)m.MenuEvent(BD_EVENT_SEEK,0);
   if(mode==DuringStill)m.MenuEvent(BD_EVENT_STILL,1);
   m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,2);
   assert(!m.IsInMenu());
   if(mode==SeekWhileStopped)m.MenuEvent(BD_EVENT_SEEK,0);
   if(mode==NewTitle)m.MenuEvent(BD_EVENT_TITLE,3);
   m.MenuEvent(BD_EVENT_PLAYLIST,mode==NewPlaylist?801:800);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,0x3e100802);
   if(mode==NewPlaylist||mode==NoOverlay){
    assert(!m.IsInMenu()&&m.m_resumeMenu==CDVDInputStreamBluray::ResumeMenu::None);
    m.ReplaceTitleInfo(nullptr);m.FreePrevTitleInfo();
    continue;
   }
   if(mode==NewMenu)m.MenuEvent(BD_EVENT_MENU,1);
   if(mode!=SeekWhileStopped&&mode!=AfterSeek)m.MenuEvent(BD_EVENT_SEEK,0);
   m.MenuEvent(BD_EVENT_STILL,1);m.MenuEvent(BD_EVENT_STILL,1);
   assert(m.IsInMenu()&&m.m_bdStillActive);
   if(mode==TimeSearchBlocked)m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_TIME_SEARCH_MASK);
   if(mode==VisiblePopup)m.m_bdjPopupVisible=true;
   m.MenuEvent(BD_EVENT_STILL,0);
   assert(!m.m_bdStillActive);
   assert(m.m_menu==(mode!=BeforeSeek));
   assert(m.IsInMenu()==(mode!=BeforeSeek));
   if(mode==BeforeSeek)assert(m.CanSeek());
   m.ReplaceTitleInfo(nullptr);m.FreePrevTitleInfo();
  }
  discInfo.first_play=nullptr;
 }
 { // Avatar UHD keeps the BD-J plane open across playlists. Only INIT sends MENU 1.
  Player player;CDVDInputStreamBluray m;m.m_player=&player;
  BLURAY_TITLE top{},movie{};top.bdj=movie.bdj=1;
  const BLURAY_TITLE* titles[]={&top,&movie,nullptr,&movie};
  discInfo.top_menu=&top;discInfo.num_titles=3;discInfo.titles=titles;
  BD_ARGB_OVERLAY page{};page.plane=BD_OVERLAY_IG;page.w=page.h=page.stride=1;
  page.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&page);
  uint32_t pixel=0xffffffff;
  auto draw=[&]{
   page.cmd=BD_ARGB_OVERLAY_DRAW;page.argb=&pixel;m.OverlayCallbackARGB(&page);
   page.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&page);
   assert(m.m_hasMenuOverlay);
  };
  m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);
  m.MenuEvent(BD_EVENT_PLAYLIST,15);
  m.MenuEvent(BD_EVENT_MENU,1);draw();assert(m.IsInMenu());
  for(auto from:{15u,800u}){
   assert(m.m_playlist==from);
   m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,3); // Menu call blocked, time search allowed.
   m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);
   m.MenuEvent(BD_EVENT_PLAYLIST,20);
   assert(!m.IsInMenu());
   draw();
   assert(m.IsInMenu()&&!m.CanSeek());
   m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
   m.MenuEvent(BD_EVENT_TITLE,1);
   m.MenuEvent(BD_EVENT_PLAYLIST,800);
   draw();assert(!m.IsInMenu()&&m.CanSeek());
  }
  // The resume Xlet reuses the plane initialized just before leaving
  // the top menu. It waits on a different title, with time search allowed.
  m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);
  m.MenuEvent(BD_EVENT_PLAYLIST,3);
  m.MenuEvent(BD_EVENT_MENU,1);
  m.MenuEvent(BD_EVENT_TITLE,3);
  m.MenuEvent(BD_EVENT_PLAYLIST,15);
  m.MenuEvent(BD_EVENT_STILL,0);
  m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,3);
  draw();assert(!m.m_menu&&!m.IsInMenu());
  m.m_clip=&m.m_titleInfo->clips[m.m_titleInfo->clip_count-1];
  m.m_clip->still_mode=BLURAY_STILL_INFINITE;
  m.MenuEvent(BD_EVENT_STILL_TIME,0);
  assert(m.HasBdjStillMenu()&&!m.IsInMenu()&&!m.IsBdjFeaturePopup());
  assert(!m.ConsumeTerminalMenuStill());
  pixel=0;draw();assert(!m.HasBdjStillMenu());
  pixel=0xffffffff;draw();assert(m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_STILL,0);assert(!m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_STILL_TIME,3);assert(!m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_STILL_TIME,0);assert(m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_MENU,0);assert(!m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_STILL_TIME,0);assert(m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,16);assert(!m.HasBdjStillMenu()&&player.lastEvent==BD_EVENT_STILL);
  m.MenuEvent(BD_EVENT_STILL_TIME,0);assert(m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_TITLE,1);assert(!m.HasBdjStillMenu()&&player.lastEvent==BD_EVENT_STILL);
  m.MenuEvent(BD_EVENT_TITLE,3);m.MenuEvent(BD_EVENT_PLAYLIST,15);
  m.MenuEvent(BD_EVENT_STILL_TIME,0);assert(m.HasBdjStillMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);assert(!m.HasBdjStillMenu()&&!m.IsInMenu());
  m.MenuEvent(BD_EVENT_TITLE,1);
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  draw();assert(!m.HasBdjStillMenu()&&!m.IsInMenu()&&m.CanSeek());m.DataRead();
  // Feature popup on the retained Java plane. The key alone and stale
  // graphics cannot take over input. A visible response on that plane can.
  m.m_bd=reinterpret_cast<BLURAY*>(&m);
  using Call=CDVDInputStreamBluray::MenuCall;
  m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_POPUP_ON_MASK);
  assert(!m.OnMenu(Call::Popup)&&!popupCalls);
  m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,0);allowBdj=false;
  assert(!m.OnMenu(Call::Popup)&&!popupCalls);allowBdj=true;
  popupResult=-1;assert(!m.OnMenu(Call::Popup));draw();assert(!m.IsInMenu());
  popupResult=0;
  assert(!m.IsBdjFeaturePopup());assert(m.OnMenu(Call::Popup));draw();
  assert(m.IsBdjFeaturePopup()&&m.PollPausedPopup());
  m.m_hold=m.HOLD_STILL;assert(!m.IsBdjFeaturePopup()&&!m.PollPausedPopup());
  m.m_hold=m.HOLD_NONE;
  m.m_atTitleEnd=true;assert(!m.IsBdjFeaturePopup());m.m_atTitleEnd=false;
  m.m_currentTitleIsBdj=false;assert(!m.IsBdjFeaturePopup());m.m_currentTitleIsBdj=true;
  for(auto event:{BD_EVENT_SEEK,BD_EVENT_PLAYLIST,BD_EVENT_PLAYITEM,BD_EVENT_PLAYLIST_STOP,
                  BD_EVENT_STILL_TIME,BD_EVENT_TITLE,BD_EVENT_END_OF_TITLE}){
   queuedEvents.push({BD_EVENT_CHAPTER,2});queuedEvents.push({event,5});
   queuedEvents.push({BD_EVENT_PLAYMARK,1});
   assert(m.PollPausedPopup()&&queuedEvents.size()==2);
   assert(!m.PollPausedPopup()&&m.m_pausedBoundary.event==event&&m.m_pausedBoundary.param==5);
   assert(!m.PollPausedPopup()&&queuedEvents.size()==1);
   m.m_pausedBoundary={};assert(m.PollPausedPopup()&&queuedEvents.empty());
  }
  pixel=0;draw();assert(!m.IsBdjFeaturePopup()&&!m.PollPausedPopup());pixel=0xffffffff;
  // The Xlet can flush a blank frame between popup pages. Enter can
  // authorize one more visible page, never navigation on the blank frame.
  auto clear=[&]{pixel=0;draw();pixel=0xffffffff;assert(!m.IsInMenu());};
  auto select=[&]{assert(m.OnMenu(Call::Popup));draw();assert(m.IsInMenu());m.UserInput(BD_VK_ENTER);};
  select();draw();clear();draw();assert(m.IsInMenu()&&m.CanSeek());
  clear();draw();assert(!m.IsInMenu());
  select();clear();auto deadline=m.m_bdjRedrawUntil;
  m.MenuEvent(BD_EVENT_STILL,1);
  assert(m.IsBdjFeaturePopup()&&!m.IsInMenu()&&m.PollPausedPopup());
  clear();assert(deadline==m.m_bdjRedrawUntil);
  m.m_bdjRedrawUntil=std::chrono::steady_clock::now()-std::chrono::seconds(1);
  assert(!m.PollPausedPopup());draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_STILL,0);
  assert(m.OnMenu(Call::Popup));draw();m.MenuEvent(BD_EVENT_STILL,1);
  paintPopup=[&]{clear();queuedEvents.push({BD_EVENT_SEEK,0});};
  m.UserInput(BD_VK_ENTER);assert(queuedEvents.size()==1);
  assert(!m.PollPausedPopup()&&m.m_pausedBoundary.event==BD_EVENT_SEEK);
  m.m_pausedBoundary={};m.MenuEvent(BD_EVENT_SEEK,0);draw();assert(!m.IsInMenu());
  paintPopup={};m.MenuEvent(BD_EVENT_STILL,0);
  select();m.UserInput(BD_VK_DOWN);clear();draw();assert(!m.IsInMenu());
  select();m.m_bdjRedrawUntil=std::chrono::steady_clock::now()-std::chrono::seconds(1);
  clear();draw();assert(!m.IsInMenu());
  select();assert(m.OnMenu(Call::Auto));clear();draw();assert(!m.IsInMenu());
  select();clear();m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,800);
  draw();assert(!m.IsInMenu());
  select();clear();m.MenuEvent(BD_EVENT_PLAYLIST,801);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  select();clear();page.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&page);
  draw();assert(!m.IsInMenu());
  select();clear();m.MenuEvent(BD_EVENT_MENU,0);draw();assert(!m.IsInMenu());
  assert(m.OnMenu(Call::Popup));draw();
  popupResult=-1;m.UserInput(BD_VK_ENTER);assert(m.IsInMenu());
  clear();draw();assert(!m.IsInMenu());popupResult=0;
  assert(m.OnMenu(Call::Popup));draw();
  paintPopup=[&]{std::thread java([&]{clear();draw();});java.join();};
  m.UserInput(BD_VK_ENTER);assert(m.IsInMenu());
  popupResult=-1;m.UserInput(BD_VK_ENTER);assert(!m.IsInMenu());
  paintPopup={};popupResult=0;
  m.UserInput(BD_VK_ENTER);draw();assert(!m.IsInMenu());
  // A Java popup request can race STOP/PLAYLIST for the very same feature.
  // Rendering can finish on either side of the restart, even between events.
  for(int paintAt=0;paintAt<3;++paintAt){
   assert(m.OnMenu(Call::Popup));
   if(paintAt==0)draw();
   m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
   if(paintAt==1)draw();
   assert(!m.IsInMenu());
   m.MenuEvent(BD_EVENT_PLAYLIST,800);
   if(paintAt==2)draw();
   assert(m.IsInMenu()&&m.CanSeek());
   pixel=0;draw();assert(!m.IsInMenu());pixel=0xffffffff;
  }
  assert(m.OnMenu(Call::Popup));draw();
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
  pixel=0;draw();pixel=0xffffffff;
  m.MenuEvent(BD_EVENT_PLAYLIST,800);draw();assert(!m.IsInMenu());
  assert(m.OnMenu(Call::Popup));
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
  m.MenuEvent(BD_EVENT_PLAYLIST,801);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  m.OverlayClose();
  assert(!m.m_hasMenuOverlay);
  assert(m.OnMenu(Call::Popup));
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
  m.MenuEvent(BD_EVENT_PLAYLIST,800);draw();assert(m.IsInMenu());
  pixel=0;draw();pixel=0xffffffff;
  assert(m.OnMenu(Call::Popup));
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
  m.m_bdjPopupUntil=std::chrono::steady_clock::now()-std::chrono::seconds(1);
  m.MenuEvent(BD_EVENT_PLAYLIST,800);draw();assert(!m.IsInMenu());
  assert(m.OnMenu(Call::Popup));draw();
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);
  m.MenuEvent(BD_EVENT_PLAYLIST,801);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  // A restored top-menu flag must not follow the Java plane into the movie.
  m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);m.MenuEvent(BD_EVENT_MENU,1);
  draw();m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_PLAYLIST,800);
  assert(m.m_menu&&m.IsInMenu());
  m.MenuEvent(BD_EVENT_TITLE,1);m.MenuEvent(BD_EVENT_PLAYLIST,801);
  draw();assert(!m.IsInMenu()&&m.CanSeek());
  m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);m.MenuEvent(BD_EVENT_MENU,1);
  draw();m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);m.MenuEvent(BD_EVENT_TITLE,1);
  m.MenuEvent(BD_EVENT_PLAYLIST,801);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  for(auto call:{Call::Popup,Call::Auto}){
   assert(m.OnMenu(call)&&!m.IsInMenu());
   pixel=0;draw();assert(!m.IsInMenu());
   pixel=0xffffffff;draw();assert(m.IsInMenu()&&m.CanSeek()&&!m.m_menu);
   pixel=0;draw();assert(!m.IsInMenu());
   pixel=0xffffffff;draw();assert(!m.IsInMenu());
   assert(m.OnMenu(call));draw();assert(m.IsInMenu());
   popupResult=-1;assert(!m.OnMenu(Call::Popup)&&m.IsInMenu());popupResult=0;
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_POPUP_OFF_MASK);
   const auto before=popupCalls;
   assert(!m.OnMenu(call)&&m.IsInMenu()&&popupCalls==before&&!rootCalls);
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_POPUP_ON_MASK);
   assert(m.OnMenu(call)&&m.IsInMenu()&&popupCalls==before+1&&!rootCalls);
   pixel=0;draw();assert(!m.IsInMenu());pixel=0xffffffff;
   m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,0);
   assert(m.OnMenu(call));m.m_bdjPopupUntil=std::chrono::steady_clock::now()-std::chrono::seconds(1);
   draw();assert(!m.IsInMenu());
  }
  assert(m.OnMenu(Call::Popup));draw();assert(m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);assert(m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST_STOP,0);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_PLAYLIST,800);
  page.cmd=BD_ARGB_OVERLAY_INIT;page.w=2;m.OverlayCallbackARGB(&page);page.w=1;
  m.m_pqAuthoredGraphics=true;
  paintPopup=[&]{std::thread java(draw);java.join();};
  popupResult=-1;assert(!m.OnMenu(Call::Popup)&&!m.IsInMenu());
  popupResult=0;assert(m.OnMenu(Call::Popup)&&m.IsInMenu());
  paintPopup={};
  page.x=1;draw();pixel=0;draw();assert(m.IsInMenu());
  page.x=0;draw();assert(!m.IsInMenu());
  pixel=0xffffffff;
  draw();page.x=1; // unrelated artwork at x=0 must not retain popup input
  assert(m.OnMenu(Call::Popup));draw();assert(m.IsInMenu());
  pixel=0;draw();assert(!m.IsInMenu());
  pixel=0xffffffff;
  assert(m.OnMenu(Call::Popup));draw();assert(m.IsInMenu());
  m.OverlayClose(false,BD_OVERLAY_PG);assert(m.IsInMenu());
  m.OverlayClose(false,BD_OVERLAY_IG);assert(!m.IsInMenu());
  page.x=0;page.cmd=BD_ARGB_OVERLAY_INIT;page.w=page.stride=3;m.OverlayCallbackARGB(&page);
  uint32_t logo[]={pixel,pixel,pixel};
  page.cmd=BD_ARGB_OVERLAY_DRAW;page.argb=logo;m.OverlayCallbackARGB(&page);
  page.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&page);assert(!m.IsInMenu());
  page.x=1;page.w=page.stride=1;
  assert(m.OnMenu(Call::Popup));draw();assert(m.IsInMenu());
  pixel=0;draw();assert(!m.IsInMenu()); // only the two cutouts of the logo survive
  pixel=0xffffffff;
  assert(m.OnMenu(Call::Popup));m.MenuEvent(BD_EVENT_PLAYLIST,801);draw();assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,BLURAY_UO_TIME_SEARCH_MASK);
  assert(m.IsInMenu()&&!m.CanSeek());
  m.MenuEvent(BD_EVENT_UO_MASK_CHANGED,0);
  top.bdj=0;m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);
  assert(!m.IsInMenu()); // HDMV graphics alone do not take control.
  top.bdj=1;m.MenuEvent(BD_EVENT_TITLE,BLURAY_TITLE_TOP_MENU);
  assert(m.IsInMenu());
  m.MenuEvent(BD_EVENT_MENU,0);assert(!m.IsInMenu());
  m.MenuEvent(BD_EVENT_MENU,1);assert(m.IsInMenu());
  m.m_navmode=false;assert(!m.IsInMenu());
  m.ReplaceTitleInfo(nullptr);discInfo={};assert(liveTitles==0);
 }
 { // Real palette conversion: the SDR matrix is unchanged; BT.2020 matches ffmpeg-003's PGS path.
   auto px=[](uint32_t v,int shift){return int((v>>shift)&0xff);};
   BD_PG_PALETTE_ENTRY white{235,128,128,255},black{16,128,128,255},red{};red.Y=64;red.Cb=100;red.Cr=200;red.T=128;
   for(bool bt2020:{false,true}){
     assert(real::build_rgba(white,bt2020)==0xffffffffu&&real::build_rgba(black,bt2020)==0xff000000u);
   }
   uint32_t sdr=real::build_rgba(red,false),hdr=real::build_rgba(red,true);
   assert(px(sdr,24)==128&&px(sdr,16)==171&&px(sdr,8)==8&&px(sdr,0)==0); // BT.601 as before
   assert(px(hdr,24)==128&&px(hdr,16)==177&&px(hdr,8)==14&&px(hdr,0)==0); // BT.2020 NCL
 }
 using Clock=std::chrono::steady_clock;using namespace std::chrono_literals;
 auto origin=Clock::time_point{}+1s,since=Clock::time_point{};
 assert(!EndOfTitleReadStalled(BD_EVENT_END_OF_TITLE,0,false,false,origin,since));
 for(int i=1;i<5000;++i) assert(!EndOfTitleReadStalled(i%2?BD_EVENT_NONE:BD_EVENT_END_OF_TITLE,0,false,false,origin+std::chrono::milliseconds(i),since));
 assert(EndOfTitleReadStalled(BD_EVENT_NONE,0,false,false,origin+5s,since));
 assert(!EndOfTitleReadStalled(BD_EVENT_IDLE,0,false,false,origin+100s,since));
 assert(!EndOfTitleReadStalled(BD_EVENT_NONE,0,true,false,origin+200s,since));
 assert(!EndOfTitleReadStalled(BD_EVENT_END_OF_TITLE,0,false,false,origin+201s,since));
 assert(!EndOfTitleReadStalled(BD_EVENT_PLAYITEM,0,false,true,origin+202s,since));
 assert(!EndOfTitleReadStalled(BD_EVENT_NONE,1,false,false,origin+1000s,since));
 // A repeated announcement without actual navigation progress cannot reset it.
 assert(!EndOfTitleReadStalled(BD_EVENT_END_OF_TITLE,0,false,false,origin+1001s,since));
 assert(EndOfTitleReadStalled(BD_EVENT_PLAYLIST,0,false,false,origin+1006s,since));
 // #184: the first end must let libbluray notify Java immediately on the next read.
 // Pace only empty retries. Title progress starts a new wait, and an authored
 // playlist change must still reach the normal cross-playlist compatibility gate.
 uint8_t input[192]{};
 for(bool bdj:{false,true}) {
  CDVDInputStreamBluray m;m.m_bd=reinterpret_cast<BLURAY*>(&m);m.m_currentTitleIsBdj=bdj;
  m.m_titleNumber=10;m.m_playlist=12;m.ReplaceTitleInfo(NewTitle(12,4));m.m_clip=&m.m_titleInfo->clips[0];
  readNow=origin;
  const BD_EVENT script[]={{BD_EVENT_END_OF_TITLE,0},{BD_EVENT_END_OF_TITLE,0},
    {BD_EVENT_NONE,0},{BD_EVENT_TITLE,8},{BD_EVENT_END_OF_TITLE,0},{BD_EVENT_END_OF_TITLE,0},
    {BD_EVENT_PLAYLIST,400},{BD_EVENT_PLAYITEM,0}};
  const int waits[]={0,0,1,2,2,2,3,3};
  size_t i=0;
  readEvent=[&](BD_EVENT& e){
   assert(i<std::size(script));
   assert(readNow==origin+(bdj?waits[i]:0)*5ms);
   e=script[i++];return 0;
  };
  assert(m.Read(input,sizeof(input))==0&&i==std::size(script));
  assert(m.m_titleNumber==8&&m.m_playlist==400&&m.m_naturalChainBoundary);
  assert(m.m_hold==m.HOLD_HELD&&readNow==origin+(bdj?15ms:0ms));
  m.ReplaceTitleInfo(nullptr);m.FreePrevTitleInfo();
 }
 for(int mode=0;mode<4;++mode) {
  CDVDInputStreamBluray m;m.m_bd=reinterpret_cast<BLURAY*>(&m);m.m_currentTitleIsBdj=true;
  readNow=origin;int calls=0;
  readEvent=[&](BD_EVENT& e){
   ++calls;assert(calls<=1002);
   e={calls%2?BD_EVENT_END_OF_TITLE:BD_EVENT_NONE,0};
   if(mode==3&&calls==2)m.m_bdStillActive=true;
   return (mode==0&&calls==2)||(mode==3&&calls==3)?192:0;
  };
  if(mode==1)onSleep=[&]{m.m_aborted=true;};
  const int result=m.Read(input,sizeof(input));onSleep={};
  if(mode==0)assert(result==192&&calls==2&&readNow==origin&&!m.m_atTitleEnd);
  if(mode==1)assert(result==-1&&calls==2&&readNow==origin+5ms&&m.m_hold!=m.HOLD_ERROR);
  if(mode==2)assert(result==-1&&readNow==origin+5s&&m.m_hold==m.HOLD_ERROR);
  if(mode==3)assert(result==192&&calls==3&&readNow==origin);
 }
 readEvent={};
 Player player;CDVDInputStreamBluray b;b.m_player=&player;
 BD_OVERLAY ov{};ov.plane=BD_OVERLAY_IG;ov.cmd=BD_OVERLAY_INIT;ov.w=4;ov.h=2;b.OverlayCallback(&ov);
 BD_PG_PALETTE_ENTRY pal[256]{};pal[1].Y=21;pal[2].Y=22;
 BD_PG_RLE_ELEM runs[]={{4,1},{0,0},{4,2}};
 ov.cmd=BD_OVERLAY_DRAW;ov.palette=pal;ov.img=runs;b.OverlayCallback(&ov);
 assert(b.m_planes[1].o.size()==1);auto image=b.m_planes[1].o.front();
 assert(image->IsDiscMenuOverlay()&&image->pixels==std::vector<uint8_t>({1,1,1,1,2,2,2,2}));
 assert(!image->m_isHdrPq); // SDR disc graphics keep the SDR path
 assert(!image->m_isPqMenuGraphics&&image->pqMenuPalette.empty()); // and never take the menu composite
 ov.cmd=BD_OVERLAY_FLUSH;b.OverlayCallback(&ov);assert(player.last&&player.last->IsDiscMenuOverlay());
 // Palette-only DRAW is valid with no rectangle and cannot mutate an in-flight image.
 pal[1].Y=99;ov.cmd=BD_OVERLAY_DRAW;ov.palette_update_flag=1;ov.w=ov.h=0;ov.img=nullptr;b.OverlayCallback(&ov);
 assert(b.m_planes[1].o.front()!=image&&image->palette[1]==21&&b.m_planes[1].o.front()->palette[1]==99);
 ov.palette_update_flag=0;ov.w=4;ov.h=2;ov.img=runs;
 BD_PG_RLE_ELEM malformed[]={{4,1},{0,0},{0,0},{4,2}};ov.img=malformed;
 auto valid=b.m_planes[1].o.front();b.OverlayCallback(&ov);assert(b.m_planes[1].o.front()==valid);
 BD_PG_RLE_ELEM overflow[]={{9,1}};ov.img=overflow;b.OverlayCallback(&ov);assert(b.m_planes[1].o.front()==valid);
 // PQ-authored IG: tagged, and its palette converted with the BT.2020 matrix to match.
 b.m_pqAuthoredGraphics=true;ov.img=runs;b.OverlayCallback(&ov);
 auto tagged=b.m_planes[1].o.front();
 assert(tagged!=valid&&tagged->m_isHdrPq&&tagged->palette[1]==1099);
 // The same IG can take the disc menu composite's raw route, on the BT.2020 matrix.
 assert(tagged->m_isPqMenuGraphics&&tagged->pqMenuPalette.size()==256&&tagged->pqMenuPalette[1]==1099);
 // Its palette alpha is 0: nothing visible, so it does not engage the composite.
 assert(!tagged->m_menuVisible);
 // A fade-in through a palette-only update makes it visible (and back).
 pal[1].T=255;ov.palette_update_flag=1;ov.w=ov.h=0;ov.img=nullptr;b.OverlayCallback(&ov);
 assert(b.m_planes[1].o.front()->m_menuVisible);
 pal[1].T=0;b.OverlayCallback(&ov);assert(!b.m_planes[1].o.front()->m_menuVisible);
 ov.palette_update_flag=0;ov.w=4;ov.h=2;ov.img=runs;
 // Drawn with a visible palette entry in use, it is visible straight away.
 pal[2].T=128;b.OverlayCallback(&ov);assert(b.m_planes[1].o.front()->m_menuVisible);pal[2].T=0;
 b.OverlayCallback(&ov);
 // A palette-only update keeps each image on the matrix its tag was drawn with.
 ov.palette_update_flag=1;ov.w=ov.h=0;ov.img=nullptr;b.OverlayCallback(&ov);
 assert(b.m_planes[1].o.front()->m_isHdrPq&&b.m_planes[1].o.front()->palette[1]==1099);
 assert(b.m_planes[1].o.front()->m_isPqMenuGraphics&&b.m_planes[1].o.front()->pqMenuPalette[1]==1099);
 ov.palette_update_flag=0;ov.w=4;ov.h=2;ov.img=runs;
 // The shared PGS HDR switch off: no IG tagging, untagged matrix.
 g_pgsHdrToSdr=false;b.OverlayCallback(&ov);
 assert(!b.m_planes[1].o.front()->m_isHdrPq&&b.m_planes[1].o.front()->palette[1]==99);
 // The menu composite route does not depend on the PGS switch: it follows the playlist.
 assert(b.m_planes[1].o.front()->m_isPqMenuGraphics&&b.m_planes[1].o.front()->pqMenuPalette[1]==1099);
 // A palette-only update keeps its BT.2020 menu palette even with the switch off.
 ov.palette_update_flag=1;ov.w=ov.h=0;ov.img=nullptr;b.OverlayCallback(&ov);
 assert(!b.m_planes[1].o.front()->m_isHdrPq&&b.m_planes[1].o.front()->palette[1]==99&&b.m_planes[1].o.front()->pqMenuPalette[1]==1099);
 ov.palette_update_flag=0;ov.w=4;ov.h=2;ov.img=runs;
 g_pgsHdrToSdr=true;
 // subtitles.discmenuhdr: "HDMV only" keeps IG on the route; "Convert" keeps IG on #66's tag only.
 b.m_discMenuHdrMode=1;b.OverlayCallback(&ov);assert(b.m_planes[1].o.front()->m_isPqMenuGraphics);
 b.m_discMenuHdrMode=2;b.OverlayCallback(&ov);
 assert(!b.m_planes[1].o.front()->m_isPqMenuGraphics&&b.m_planes[1].o.front()->pqMenuPalette.empty());
 assert(b.m_planes[1].o.front()->m_isHdrPq&&b.m_planes[1].o.front()->palette[1]==1099);
 // The mode is the one read at Open: changing the setting mid-disc changes nothing.
 b.m_discMenuHdrMode=0;g_discMenuHdr=2;assert(b.DiscMenuHdrMode()==2);
 b.OverlayCallback(&ov);assert(b.m_planes[1].o.front()->m_isPqMenuGraphics);
 g_discMenuHdr=0;b.m_pqAuthoredGraphics=false;
 // PG children retain subtitle identity even in a disc-composition envelope.
 ov.plane=BD_OVERLAY_PG;ov.cmd=BD_OVERLAY_INIT;b.OverlayCallback(&ov);ov.cmd=BD_OVERLAY_DRAW;ov.img=runs;b.OverlayCallback(&ov);
 assert(!b.m_planes[0].o.front()->IsDiscMenuOverlay());
 // PG is never tagged, even in a PQ regime: it stays on its own path and matrix.
 b.m_pqAuthoredGraphics=true;b.OverlayCallback(&ov);
 assert(!b.m_planes[0].o.front()->m_isHdrPq&&b.m_planes[0].o.front()->palette[1]<1000);
 assert(!b.m_planes[0].o.front()->m_isPqMenuGraphics&&b.m_planes[0].o.front()->pqMenuPalette.empty());
 b.m_pqAuthoredGraphics=false;
 ov.cmd=BD_OVERLAY_CLOSE;b.OverlayCallback(&ov);assert(b.m_planes[0].o.empty()&&!b.m_planes[1].o.empty());
 // The last dirty row ends at the canvas allocation; a stride*h memcpy overreads.
 BD_ARGB_OVERLAY argb{};argb.plane=1;argb.cmd=BD_ARGB_OVERLAY_INIT;argb.w=4;argb.h=2;b.OverlayCallbackARGB(&argb);
 auto canvas=std::make_unique<uint32_t[]>(8);for(int i=0;i<8;++i)canvas[i]=i+1;
 argb.cmd=BD_ARGB_OVERLAY_DRAW;argb.x=2;argb.w=2;argb.stride=4;argb.argb=canvas.get()+2;b.OverlayCallbackARGB(&argb);
 auto rgba=b.m_planes[1].o.front();assert(rgba->linesize==8&&rgba->pixels.size()==16&&!rgba->m_isHdrPq);
 assert(!rgba->m_isPqMenuGraphics);
 // BD-J graphics stay untagged even in a PQ regime until the Xlet's graphics range is known.
 b.m_pqAuthoredGraphics=true;b.OverlayCallbackARGB(&argb);assert(!b.m_planes[1].o.front()->m_isHdrPq);
 // BD-J of a PQ playlist takes the menu composite's raw route (pixels untouched).
 assert(b.m_planes[1].o.front()->m_isPqMenuGraphics);
 // Only visible menu graphics engage the composite: this canvas has alpha 0.
 assert(!b.m_planes[1].o.front()->m_menuVisible);
 canvas[3]|=0x80000000u;b.OverlayCallbackARGB(&argb);
 assert(b.m_planes[1].o.front()->m_menuVisible);
 // A cut-out that keeps only transparent pixels is not visible.
 {auto v=b.m_planes[1].o.front();CDVDOverlayImage cut(*v,v->x,v->y,1,1);assert(!cut.m_menuVisible);
  CDVDOverlayImage keep(*v,v->x+1,v->y,1,1);assert(keep.m_menuVisible);}
 canvas[3]&=~0x80000000u;
 // "HDMV only" and "Convert" keep BD-J untagged and off the route.
 b.m_discMenuHdrMode=1;b.OverlayCallbackARGB(&argb);assert(!b.m_planes[1].o.front()->m_isPqMenuGraphics&&!b.m_planes[1].o.front()->m_isHdrPq);
 b.m_discMenuHdrMode=2;b.OverlayCallbackARGB(&argb);assert(!b.m_planes[1].o.front()->m_isPqMenuGraphics);
 // Nor for BD-J: the setting changed to "Convert" mid-disc keeps the Open-time mode.
 b.m_discMenuHdrMode=0;g_discMenuHdr=2;b.OverlayCallbackARGB(&argb);assert(b.m_planes[1].o.front()->m_isPqMenuGraphics);
 g_discMenuHdr=0;b.m_pqAuthoredGraphics=false;
 b.OverlayCallbackARGB(&argb);rgba=b.m_planes[1].o.front();
 uint32_t copied[4];memcpy(copied,rgba->pixels.data(),16);assert(copied[0]==3&&copied[1]==4&&copied[2]==7&&copied[3]==8);
 b.m_readingThread=std::this_thread::get_id();b.OverlayFlush(-1);assert(b.m_pendingOverlayGroup);
 b.m_atTitleEnd=true;b.DeliverParkedOverlayIfDue();assert(b.m_pendingOverlayGroup);
 b.m_atTitleEnd=false;b.DeliverParkedOverlayIfDue();assert(!b.m_pendingOverlayGroup);
 b.m_readingThread=std::thread::id{};b.OverlayClose();assert(!b.m_hasOverlay&&!b.m_hasMenuOverlay);
 assert(b.m_player->last->iPTSStartTime==DVD_NOPTS_VALUE); // a player-side close replaces every page at once
 // A timed page is converted to player time with the seam offset current at
 // delivery: the next playlist's offset when a preloaded menu is flushed as it starts.
 {Player delivered;CDVDInputStreamBluray m;m.m_player=&delivered;
  m.ReplaceTitleInfo(NewTitle(7,2));m.m_clip=&m.m_titleInfo->clips[0];
  m.m_clip->in_time=90000ull*600;m.m_clip->out_time=90000ull*620;
  m.m_readingThread=std::this_thread::get_id();m.m_seamTimeOffset=4.0;
  m.OverlayFlush(90000*600);assert(m.m_pendingOverlayGroup&&!delivered.last);
  m.m_seamTimeOffset=0.0;m.DeliverParkedOverlayIfDue();
  assert(delivered.last&&delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(600.0)&&delivered.last->IsDiscMenuOverlay());
  m.m_seamTimeOffset=1.5;m.OverlayFlush(90000*601);m.DeliverParkedOverlayIfDue();
  assert(delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(602.5));
  m.OverlayFlush(-1);m.DeliverParkedOverlayIfDue();assert(delivered.last->iPTSStartTime==DVD_NOPTS_VALUE);
  // Playlist playback has no seams.
  m.m_navmode=false;m.OverlayFlush(90000*601);m.DeliverParkedOverlayIfDue();
  assert(delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(601.0));
  // Outside the reading thread it is delivered at once.
  m.m_navmode=true;m.m_readingThread=std::thread::id{};m.OverlayFlush(90000*610);
  assert(delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(611.5)&&!m.m_pendingOverlayGroup);
  // The repost after a stream reopen goes to the player as a repost, parked like any flush
  // (Read() is checked in source).
  m.m_readingThread=std::this_thread::get_id();m.OverlayFlush(m.REPOST_PTS);assert(m.m_pendingOverlayGroup);
  m.DeliverParkedOverlayIfDue();assert(delivered.lastEvent==BD_EVENT_MENU_OVERLAY_REPOST);
  m.OverlayFlush(90000ll*612);m.DeliverParkedOverlayIfDue();assert(delivered.lastEvent==BD_EVENT_MENU_OVERLAY);
  // A repost while a timed page is still parked keeps that page's time.
  m.m_atTitleEnd=true;m.OverlayFlush(90000ll*605);m.OverlayFlush(m.REPOST_PTS);
  assert(m.m_pendingOverlayPts==90000ll*605);m.m_atTitleEnd=false;m.DeliverParkedOverlayIfDue();
  assert(delivered.lastEvent==BD_EVENT_MENU_OVERLAY&&delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(606.5));
  m.m_readingThread=std::thread::id{};
  // Only a pts on the clip being read is timed: another clock, or a page from a clip already left, shows at once.
  for(int64_t outside:{int64_t(90000)*599,int64_t(90000)*620,int64_t(90000)*5}){
   m.OverlayFlush(outside);assert(delivered.last->iPTSStartTime==DVD_NOPTS_VALUE);}
  m.OverlayFlush(90000ll*619);assert(delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(620.5));
  // MVC (SSIF) packets do not get the seam offset, so neither do menu pages.
  m.m_bMVCPlayback=true;m.OverlayFlush(90000ll*619);assert(delivered.last->iPTSStartTime==DVD_SEC_TO_TIME(619.0));
  m.m_bMVCPlayback=false;
  // HIDE carries no time.
  BD_OVERLAY ig{};ig.plane=BD_OVERLAY_IG;ig.w=4;ig.h=4;ig.cmd=BD_OVERLAY_INIT;m.OverlayCallback(&ig);
  ig.cmd=BD_OVERLAY_HIDE;ig.pts=0;m.OverlayCallback(&ig);assert(delivered.last->iPTSStartTime==DVD_NOPTS_VALUE);
  m.ReplaceTitleInfo(nullptr);}
 // HDMV CLEAR waits for FLUSH; HIDE publishes an empty composition immediately.
 {Player delivered;CDVDInputStreamBluray m;m.m_player=&delivered;
  BD_OVERLAY ig{};ig.plane=BD_OVERLAY_IG;ig.w=1;ig.h=1;ig.cmd=BD_OVERLAY_INIT;m.OverlayCallback(&ig);
  BD_PG_PALETTE_ENTRY colors[256]{};colors[1].Y=50;colors[1].T=255;BD_PG_RLE_ELEM pixel[]={{1,1}};
  ig.cmd=BD_OVERLAY_DRAW;ig.palette=colors;ig.img=pixel;m.OverlayCallback(&ig);
  ig.cmd=BD_OVERLAY_FLUSH;m.OverlayCallback(&ig);
  auto retained=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());assert(retained->m_overlays.size()==1);
  auto oldImage=std::static_pointer_cast<const CDVDOverlayImage>(retained->m_overlays[0]);
  auto oldPalette=oldImage->palette;auto oldPixels=oldImage->pixels;
  m.OverlayCallback(&ig); // another FLUSH, unchanged persistent plane
  auto repeated=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());
  assert(repeated!=retained&&repeated->m_overlays[0]==oldImage);
  colors[1].Y=99;ig.cmd=BD_OVERLAY_DRAW;ig.palette_update_flag=1;ig.w=ig.h=0;ig.img=nullptr;
  m.OverlayCallback(&ig);ig.cmd=BD_OVERLAY_FLUSH;m.OverlayCallback(&ig);
  auto paletteGroup=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());
  auto newImage=std::static_pointer_cast<const CDVDOverlayImage>(paletteGroup->m_overlays[0]);
  assert(newImage!=oldImage&&newImage->palette!=oldPalette&&newImage->pixels==oldPixels);
  assert(oldImage->palette==oldPalette&&oldImage->pixels==oldPixels);
  ig.palette_update_flag=0;ig.w=ig.h=1;ig.img=pixel;
  ig.cmd=BD_OVERLAY_CLEAR;m.OverlayCallback(&ig);assert(delivered.last->GetPublishedRenderContent()==paletteGroup);
  ig.cmd=BD_OVERLAY_FLUSH;m.OverlayCallback(&ig);
  assert(std::static_pointer_cast<CDVDOverlayGroup>(delivered.last)->m_overlays.empty());
  assert(retained->m_overlays.size()==1); // old picture batch still owns its graphics
  ig.cmd=BD_OVERLAY_DRAW;m.OverlayCallback(&ig);ig.cmd=BD_OVERLAY_FLUSH;m.OverlayCallback(&ig);
  assert(!std::static_pointer_cast<CDVDOverlayGroup>(delivered.last)->m_overlays.empty());
  ig.cmd=BD_OVERLAY_HIDE;m.OverlayCallback(&ig);
  assert(std::static_pointer_cast<CDVDOverlayGroup>(delivered.last)->m_overlays.empty()&&!m.m_hasMenuOverlay);
 }
 // BD-J clears its canvas by drawing transparent pixels; CLOSE removes the plane.
 {Player delivered;CDVDInputStreamBluray m;m.m_player=&delivered;m.m_pqAuthoredGraphics=true;m.m_discMenuHdrMode=0;
  BD_ARGB_OVERLAY canvasEvent{};canvasEvent.plane=1;canvasEvent.w=1;canvasEvent.h=1;
  canvasEvent.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&canvasEvent);
  uint32_t pixel=0xff102030;canvasEvent.cmd=BD_ARGB_OVERLAY_DRAW;canvasEvent.stride=1;canvasEvent.argb=&pixel;
  m.OverlayCallbackARGB(&canvasEvent);canvasEvent.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&canvasEvent);
  auto retained=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());
  auto oldImage=std::static_pointer_cast<const CDVDOverlayImage>(retained->m_overlays.front());assert(oldImage->m_menuVisible);
  pixel=0;canvasEvent.cmd=BD_ARGB_OVERLAY_DRAW;m.OverlayCallbackARGB(&canvasEvent);
  canvasEvent.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&canvasEvent);
  auto cleared=std::static_pointer_cast<CDVDOverlayGroup>(delivered.last);
  assert(cleared->m_overlays.size()==1&&!std::static_pointer_cast<const CDVDOverlayImage>(cleared->m_overlays.front())->m_menuVisible);
  assert(oldImage->m_menuVisible); // clearing a new canvas cannot mutate the previous batch
  canvasEvent.cmd=BD_ARGB_OVERLAY_CLOSE;m.OverlayCallbackARGB(&canvasEvent);
  assert(std::static_pointer_cast<CDVDOverlayGroup>(delivered.last)->m_overlays.empty()&&!m.m_hasMenuOverlay);
 }
 // BD-J partial dirty rectangles preserve unaffected published plane objects.
 {Player delivered;CDVDInputStreamBluray m;m.m_player=&delivered;
  BD_ARGB_OVERLAY d{};d.plane=1;d.w=4;d.h=1;d.cmd=BD_ARGB_OVERLAY_INIT;m.OverlayCallbackARGB(&d);
  uint32_t pixels[]={0xff010203,0xff040506,0xff070809,0xff0a0b0c};
  d.cmd=BD_ARGB_OVERLAY_DRAW;d.w=2;d.stride=4;d.argb=pixels;m.OverlayCallbackARGB(&d);
  d.x=2;d.argb=pixels+2;m.OverlayCallbackARGB(&d);d.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&d);
  auto old=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());assert(old->m_overlays.size()==2);
  std::shared_ptr<const CDVDOverlayImage> left,right;
  for(const auto& o:old->m_overlays){auto image=std::static_pointer_cast<const CDVDOverlayImage>(o);if(image->x==0)left=image;else if(image->x==2)right=image;}
  assert(left&&right);auto oldLeft=left->pixels;auto oldRight=right->pixels;
  m.OverlayCallbackARGB(&d);auto same=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());
  assert(same->m_overlays==old->m_overlays);
  pixels[0]=0xffabcdef;d.cmd=BD_ARGB_OVERLAY_DRAW;d.x=0;d.w=1;d.argb=pixels;m.OverlayCallbackARGB(&d);
  d.cmd=BD_ARGB_OVERLAY_FLUSH;m.OverlayCallbackARGB(&d);
  auto changed=std::static_pointer_cast<const CDVDOverlayGroup>(delivered.last->GetPublishedRenderContent());
  bool keptRight=false,replacedLeft=false;
  for(const auto& o:changed->m_overlays){auto image=std::static_pointer_cast<const CDVDOverlayImage>(o);
    if(image->x==2){keptRight=true;assert(image==right&&image->pixels==oldRight);}
    if(image->x==0){replacedLeft=true;assert(image!=left&&image->width==1);}}
  assert(keptRight&&replacedLeft&&left->pixels==oldLeft&&right->pixels==oldRight);
 }
 // Exercise actual offset producer and source-extracted duplicate-reentry gate.
 for(int i=1;i<=3;++i){b.m_atTitleEnd=true;b.Reenter(135000,90000);assert(b.m_seamGeneration==i&&b.m_seamTimeOffset==i*0.5);b.Reenter(135000,90000);assert(b.m_seamGeneration==i&&b.m_seamTimeOffset==i*0.5);}
 b.UpdateSeamTimeOffset(180000,90000);assert(b.m_seamTimeOffset==2.5&&b.m_seamTimeOffsetPrev==1.5);
 b.UpdateSeamTimeOffset(90000,90000);assert(b.m_seamGeneration==4);
 b.ResetSeamTimeOffset("seek");assert(b.m_seamTimeOffset==0&&b.m_seamTimeOffsetPrev==0&&b.m_seamGeneration==5);
 BLURAY_CLIP_INFO ca{},cb{};BLURAY_STREAM_INFO va{},vb{},aa{},ab{};ca.video_stream_count=cb.video_stream_count=1;ca.audio_stream_count=cb.audio_stream_count=1;ca.video_streams=&va;cb.video_streams=&vb;ca.audio_streams=&aa;cb.audio_streams=&ab;
 assert(b.IsClipCodecCompatible(&ca,&cb));vb.dynamic_range_type=1;assert(!b.IsClipCodecCompatible(&ca,&cb));vb.dynamic_range_type=0;vb.color_space=1;assert(!b.IsClipCodecCompatible(&ca,&cb));vb.color_space=0;ab.pid=2;assert(!b.IsClipCodecCompatible(&ca,&cb));ab.pid=0;cb.pg_stream_count=1;assert(!b.IsClipCodecCompatible(&ca,&cb));
 uint8_t block[4096];b.m_session=std::make_shared<CBlurayDiscSession>();
 b.m_session->m_stream=std::make_unique<FakeStream>();auto* stream=b.m_session->m_stream.get();
 CBlurayIsoCache::Config config;config.enabled=false;
 b.m_session->m_cache=std::make_shared<CBlurayIsoCache>(-1,[session=b.m_session.get()](int64_t at,uint8_t* out,size_t size){return session->ReadAt(at,out,size);},config);
 stream->reads={100,1948,2048};assert(b.ReadBlocks(block,1,2)==2);
 stream->pos=0;stream->reads={-1};assert(b.ReadBlocks(block,1,1)==-1);
 stream->pos=0;stream->reads={100,0};assert(b.ReadBlocks(block,1,1)==0);
 stream->clamp=true;assert(b.ReadBlocks(block,1,1)==-1);
 b.m_aborted=true;assert(b.ReadBlocks(block,1,1)==-1);
 // Title metadata lifetime (M3GAN 2.0, #118): Top Menu changes the title while playlist
 // 801 plays on. The title change holds and the player reopens through NextStream();
 // data follows, then later play items must continue on the kept clip table.
 {CDVDInputStreamBluray m;
  auto open=[&](uint32_t playlist){m.m_event={BD_EVENT_PLAYLIST,playlist};m.ProcessEvent();m.m_event={BD_EVENT_PLAYITEM,0};m.ProcessEvent();m.m_hold=m.HOLD_NONE;};
  auto titleChange=[&](std::vector<BD_EVENT> queued){ // Read() gate, then the reopen
   m.m_event={BD_EVENT_TITLE,0};assert(m.HoldGate(0)==0&&m.m_hold==m.HOLD_HELD&&!m.m_titleInfo);
   for(auto e:queued)queuedEvents.push(e);
   assert(m.NextStream()==m.NEXTSTREAM_OPEN&&m.m_hold==m.HOLD_DATA&&queuedEvents.empty());
   m.DataRead();assert(m.m_hold==m.HOLD_NONE);
  };
  auto playItem=[&](uint32_t item){m.m_event={BD_EVENT_PLAYITEM,item};int r=m.HoldGate(0);if(r==-1000&&m.m_event.event!=BD_EVENT_NONE)m.ProcessEvent();return r;};
  open(801);auto* table=m.m_titleInfo;
  titleChange({{BD_EVENT_TITLE,0}});
  assert(m.m_titleInfo==table&&m.m_clip==&table->clips[0]&&!m.m_prevTitleInfo&&liveTitles==1);
  assert(playItem(1)==-1000&&m.m_seamlessPlayItem&&m.m_clip==&table->clips[1]);
  titleChange({}); // repeated TITLE 0 (12:32:05 in the log)
  assert(m.m_titleInfo==table&&m.m_clip==&table->clips[1]);
  m.m_seamlessPlayItem=false;assert(playItem(2)==-1000&&m.m_seamlessPlayItem);
  m.m_seamlessPlayItem=false;assert(playItem(3)==-1000&&m.m_seamlessPlayItem&&liveTitles==1);
  // An out-of-range play item still tears down, without touching memory past the table.
  assert(playItem(9)==0&&m.m_hold==m.HOLD_HELD);m.m_hold=m.HOLD_NONE;
  // A seek stays inside the playlist (libbluray _seek_internal), so the table is kept.
  m.m_event={BD_EVENT_PLAYITEM,0};m.ProcessEvent();
  titleChange({{BD_EVENT_SEEK,0}});assert(m.m_titleInfo==table&&liveTitles==1);
  // A queued playlist change installs its own table; the stash is freed.
  titleChange({{BD_EVENT_PLAYLIST,802},{BD_EVENT_PLAYITEM,0}});
  assert(m.m_titleInfo!=table&&m.m_titleInfo->playlist==802&&m.m_playlist==802&&!m.m_prevTitleInfo&&liveTitles==1);
  // A playlist change after the reopen goes through the ordinary playlist boundary.
  table=m.m_titleInfo;titleChange({});assert(m.m_titleInfo==table);
  m.m_event={BD_EVENT_PLAYLIST,803};assert(m.HoldGate(0)==0&&!m.m_titleInfo&&!m.m_prevTitleOnly);
  assert(m.NextStream()==m.NEXTSTREAM_OPEN&&m.m_titleInfo&&m.m_titleInfo->playlist==803);
  assert(!m.m_prevTitleInfo&&liveTitles==1);m.DataRead();
  m.m_event={BD_EVENT_PLAYITEM,0};m.ProcessEvent();
  // Queued events read the kept table in order (pannal review of #68): a queued play item
  // keeps its clip, and the next boundary is measured from that clip, not the stashed one.
  {CDVDInputStreamBluray q;table=nullptr;
   q.m_event={BD_EVENT_PLAYLIST,801};q.ProcessEvent();q.m_event={BD_EVENT_PLAYITEM,0};q.ProcessEvent();q.m_hold=q.HOLD_NONE;
   auto* t801=q.m_titleInfo;q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   queuedEvents.push({BD_EVENT_PLAYITEM,2});queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo==t801&&q.m_clip==&t801->clips[2]);
   assert(q.lastAudioPid==0x1101); // resolved on the kept 801 table, not an empty one (-1)
   q.DataRead();q.m_atTitleEnd=true;
   CDVDInputStreamBluray ref;ref.UpdateSeamTimeOffset(t801->clips[2].out_time,t801->clips[3].in_time);
   q.m_event={BD_EVENT_PLAYITEM,3};assert(q.HoldGate(0)==-1000&&q.m_seamlessPlayItem);
   assert(q.m_seamTimeOffset==ref.m_seamTimeOffset); // offset from clip 2's out time
   // A stream selection queued first (no play item) also resolves on the kept table.
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);q.lastAudioPid=0;
   queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.lastAudioPid==0x1101&&q.m_clip==&t801->clips[3]);
   q.DataRead();
   // A same-number playlist or angle re-announcement keeps the kept table.
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   queuedEvents.push({BD_EVENT_PLAYLIST,801});queuedEvents.push({BD_EVENT_ANGLE,0});queuedEvents.push({BD_EVENT_PLAYITEM,1});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo==t801&&q.m_clip==&t801->clips[1]&&liveTitles==2);
   // A different playlist queued first still replaces it; later selections land on the new table.
   q.DataRead();q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   queuedEvents.push({BD_EVENT_PLAYLIST,802});queuedEvents.push({BD_EVENT_PLAYITEM,1});queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});
   q.m_videoCompatBoundary=false;
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo->playlist==802&&q.m_clip==&q.m_titleInfo->clips[1]);
   assert(q.m_videoCompatBoundary); // the stash survived for the playlist boundary check
   assert(q.lastAudioPid==0x1102&&!q.m_prevTitleInfo&&liveTitles==2);
   // pannal's ordering: a selection restores the stash early, then a different playlist
   // follows in the same queue. The boundary check still sees the old clip.
   q.DataRead();q.m_event={BD_EVENT_PLAYITEM,2};q.ProcessEvent();auto* t802=q.m_titleInfo;
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);q.m_videoCompatBoundary=false;
   queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});queuedEvents.push({BD_EVENT_PLAYLIST,803});
   queuedEvents.push({BD_EVENT_PLAYITEM,1});queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo->playlist==803&&q.m_clip==&q.m_titleInfo->clips[1]);
   assert(q.m_videoCompatBoundary&&q.lastAudioPid==0x1103&&!q.m_prevTitleInfo&&q.m_restoredBoundaryClip<0&&liveTitles==2);
   // The same with a queued play item on the old playlist first: the snapshot is still the
   // clip that was playing at the title change, and an incompatible switch says so.
   q.DataRead();q.m_event={BD_EVENT_PLAYITEM,0};q.ProcessEvent();(void)t802;
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);q.m_videoCompatBoundary=true;
   queuedEvents.push({BD_EVENT_PLAYITEM,3});queuedEvents.push({BD_EVENT_PLAYLIST,900});queuedEvents.push({BD_EVENT_PLAYITEM,0});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo->playlist==900&&!q.m_videoCompatBoundary);
   assert(!q.m_prevTitleInfo&&liveTitles==2);
   // A stop or a new angle after an early restore frees the snapshot with the reopen.
   q.DataRead();q.m_event={BD_EVENT_PLAYITEM,0};q.ProcessEvent();
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});queuedEvents.push({BD_EVENT_PLAYLIST_STOP,0});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&!q.m_titleInfo&&!q.m_prevTitleInfo&&liveTitles==1);
   q.m_event={BD_EVENT_PLAYLIST,901};q.ProcessEvent();q.m_event={BD_EVENT_PLAYITEM,0};q.ProcessEvent();q.DataRead();
   auto* t901=q.m_titleInfo;q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   queuedEvents.push({BD_EVENT_AUDIO_STREAM,1});queuedEvents.push({BD_EVENT_ANGLE,1});
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo&&q.m_titleInfo!=t901&&!q.m_prevTitleInfo&&liveTitles==2);
   // After the reopen, the snapshot marker is gone: a later stop frees the kept table.
   q.ReplaceTitleInfo(nullptr);q.FreePrevTitleInfo();assert(liveTitles==1);
   q.m_event={BD_EVENT_PLAYLIST,902};q.ProcessEvent();q.m_event={BD_EVENT_PLAYITEM,0};q.ProcessEvent();q.DataRead();
   q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
   assert(q.NextStream()==q.NEXTSTREAM_OPEN&&q.m_titleInfo&&q.m_restoredBoundaryClip<0&&liveTitles==2);
   q.m_event={BD_EVENT_PLAYLIST_STOP,0};q.ProcessEvent();assert(!q.m_titleInfo&&!q.m_prevTitleInfo&&liveTitles==1);
  }
  // A stop ends the playlist: nothing is restored, and a later play item tears down as before.
  titleChange({{BD_EVENT_PLAYLIST_STOP,0}});assert(!m.m_titleInfo&&!m.m_prevTitleInfo&&liveTitles==0);
  assert(playItem(1)==0);m.m_hold=m.HOLD_NONE;
  // An angle change reloads the table for the new angle instead.
  open(804);table=m.m_titleInfo;titleChange({{BD_EVENT_ANGLE,1}});
  assert(m.m_titleInfo&&m.m_titleInfo!=table&&m.m_angle==1&&!m.m_prevTitleInfo&&liveTitles==1);
  // MVC keeps today's reopen; a title change at title end holds nothing.
  m.m_event={BD_EVENT_PLAYITEM,0};m.ProcessEvent();m.m_bMVCPlayback=true;
  titleChange({});assert(!m.m_titleInfo&&liveTitles==0);m.m_bMVCPlayback=false;
  open(805);table=m.m_titleInfo;m.m_atTitleEnd=true;m.m_event={BD_EVENT_TITLE,1};
  assert(m.HoldGate(0)==-1000&&m.m_titleInfo==table);m.m_atTitleEnd=false;
  m.ReplaceTitleInfo(nullptr);m.FreePrevTitleInfo();assert(liveTitles==0);
 }
 // The combined HDR/menu-lifetime path keeps its regime across a title-only
 // gap, then recalculates it when a genuinely different playlist replaces it.
 for (uint8_t range : {BLURAY_DYNAMIC_RANGE_HDR10, BLURAY_DYNAMIC_RANGE_DOLBY_VISION}) {
  CDVDInputStreamBluray q;q.m_playlist=801;
  auto* hdr=NewTitle(801,4);hdr->clips[0].video_streams[0].dynamic_range_type=range;
  q.ReplaceTitleInfo(hdr);q.m_clip=&hdr->clips[0];assert(q.m_pqAuthoredGraphics);
  q.m_event={BD_EVENT_TITLE,0};assert(q.HoldGate(0)==0);
  assert(!q.m_titleInfo && q.m_pqAuthoredGraphics);
  assert(q.NextStream()==q.NEXTSTREAM_OPEN && q.m_titleInfo==hdr && q.m_pqAuthoredGraphics);
  q.ReplaceTitleInfo(NewTitle(802,4));assert(!q.m_pqAuthoredGraphics);
  q.ReplaceTitleInfo(nullptr);q.FreePrevTitleInfo();assert(liveTitles==0);
 }
 std::cout<<"BD-menu watchdog, short-loop seams, stream compatibility, graphics ownership/bounds, title metadata lifetime and I/O: PASS\n";
}
'''
source=out/'navigation-behavior.cpp';source.write_text(preamble.replace('@@REAL_PALETTE@@',real_palette)+'\n'.join(functions)+tests)
cmd=shlex.split(os.environ.get('CXX', 'g++')) + ['-std=c++17','-O1','-g','-pthread','-fsanitize=address,undefined','-fno-omit-frame-pointer','-I'+str(out/'test-include'),'-I'+str(root/'xbmc'),'-I'+str(args.libbluray_include.resolve()),str(source),str(root/'xbmc/cores/VideoPlayer/DVDInputStreams/BlurayIsoCache.cpp'),'-o',str(out/'navigation-behavior')]
result=subprocess.run(cmd,capture_output=True,text=True);(out/'navigation-behavior-build.log').write_text(result.stdout+result.stderr);assert result.returncode==0,result.stderr
result=subprocess.run([str(out/'navigation-behavior')],capture_output=True,text=True);(out/'navigation-behavior.log').write_text(result.stdout+result.stderr);print(result.stdout+result.stderr);assert result.returncode==0
