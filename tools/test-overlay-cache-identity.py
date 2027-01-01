#!/usr/bin/env python3
"""Production cache/conversion checks with fake GPU uploads and libass rasterizer.

Exercises the complete Convert and ConvertLibass methods, cache retirement,
and actual SPU highlight replacement with real producer overlay classes.
Exercises owned ASS output and per-consumer result identity with a fake rasterizer.
Checks immutable content publication with real overlay classes and container methods,
and that a handed-over decoder bitmap is moved into its content, not copied.
Does not claim real rasterization or GPU validation. Temporary outputs are removed.
"""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']


def main():
    root = ROOT / 'xbmc/cores/VideoPlayer'
    renderer = (root / 'VideoRenderers/OverlayRenderer.cpp').read_text()
    header = (root / 'VideoRenderers/OverlayRenderer.h').read_text()
    libass_header = (root / 'DVDCodecs/Overlay/DVDOverlayLibass.h').read_text()
    container = (root / 'DVDOverlayContainer.cpp').read_text()
    # No renderer-generated identity is written to, or consulted on, a producer.
    for name in ['VideoRenderers/OverlayRenderer.cpp', 'VideoRenderers/OverlayRenderer.h',
                 'DVDCodecs/Overlay/DVDOverlay.h', 'DVDCodecs/Overlay/DVDOverlayImage.h',
                 'DVDOverlayContainer.cpp']:
        assert 'm_textureid' not in (root / name).read_text()
    # The subtitle decoder hands its bitmaps over; nothing else does.
    codec = (root / 'DVDCodecs/Overlay/DVDOverlayCodecFFmpeg.cpp').read_text()
    assert codec.count('HandOverPayload()') == 1
    assert codec.index('HandOverPayload()') > codec.index('std::make_shared<CDVDOverlayImage>()')
    # Moving source depth must not silently turn on the previously unused GPU depth.
    assert 'int m_3dSubtitleDepth{0};' in header and 'bool m_pgsSubtitle{false};' in header
    assert 'subtitleDepth' not in renderer
    begin = header.index('using TextureCache =')
    cache = header[begin:header.index(';', begin) + 1]
    source = (PRELUDE.replace('@CACHE@', cache)
              .replace('@ELEMENT@', function(header, 'struct SElement') + ';')
              .replace('@LIBASS_OVERLAY@', function(libass_header, 'class CDVDOverlayLibass') + ';'))
    for signature in ['void CRenderer::SetOverlays(', 'void CRenderer::Release(std::vector',
                      'void CRenderer::Release(int', 'void CRenderer::ReleaseCache()',
                      'void CRenderer::ReleaseUnused(', 'void CRenderer::Flush()',
                      'void CRenderer::Reset()', 'std::shared_ptr<COverlay> CRenderer::ConvertLibass(',
                      'std::shared_ptr<COverlay> CRenderer::Convert(',
                      'bool COverlay::PlainPremultiplyDiscMenu(']:
        source += '\n' + function(renderer, signature)
    libass = (root / 'DVDSubtitles/DVDSubtitlesLibass.cpp').read_text()
    source += '\n' + function(libass, 'CLibassRenderResult::CLibassRenderResult(')
    source += '\nCLibassRenderResult::~CLibassRenderResult() = default;\n'
    source += function(renderer, 'std::shared_ptr<COverlay> COverlay::Create(const CLibassRenderResult&')
    for name in ['SetMenuStill(', 'UpdateMenuStill(', 'ProcessAndAddOverlayIfValid(',
                 'UpdateOverlayInfo(', 'Flush(', 'ClearSubtitles(', 'Clear(']:
        source += '\n' + function(container, 'void CDVDOverlayContainer::' + name)
    subtitle = (root / 'VideoPlayerSubtitle.cpp').read_text()
    source += '\n' + function(subtitle, 'void CVideoPlayerSubtitle::CloseStream(')
    source += TESTS
    with tempfile.TemporaryDirectory(prefix='overlay-cache-test-') as temporary:
        out = Path(temporary)
        (out / 'PlatformDefs.h').write_text('#pragma once\n#define PIXEL_ASHIFT 24\n')
        (out / 'test.cpp').write_text(source)
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-I', str(out), '-I', str(ROOT / 'xbmc'), str(out / 'test.cpp'),
                        '-o', str(out / 'test')], check=True)
        subprocess.run([str(out / 'test')], check=True)
    print('Overlay cache identity: PASS (production conversion/cache/COW; ASan/UBSan; fake GPU/libass)')


PRELUDE = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstring>
#include <map>
#include <limits>
#include <stdexcept>
#include "cores/VideoPlayer/DVDSubtitles/DVDSubtitlesLibassRenderResult.h"
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayImage.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlayMenuStill.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/DVDCodecs/Overlay/DVDOverlaySpu.h"
#include "cores/VideoPlayer/DVDSubtitles/SubtitlesStyle.h"
using CCriticalSection=std::recursive_mutex;
constexpr int NUM_BUFFERS=5;
const auto ownerThread=std::this_thread::get_id();
namespace KODI::SUBTITLES {
enum class Align{MANUAL,BOTTOM_OUTSIDE,BOTTOM_INSIDE,TOP_INSIDE};
enum class HorizontalAlign{LEFT,CENTER,RIGHT};
}
using namespace KODI;
struct CRect {float w=1920,h=1080;float Width() const{return w;}float Height() const{return h;}};
struct RESOLUTION_INFO {int iSubtitles=1000;float fPixelRatio=1;struct{int top=0;}Overscan;};
struct Gfx {RESOLUTION_INFO info;RESOLUTION_INFO GetResInfo(){return info;}int GetVideoResolution(){return 0;}
  void SetResInfo(int,const RESOLUTION_INFO& r){info=r;}};
struct Window {bool active=false,guiHdr=false;Gfx gfx;bool IsMenuCompositeActive(){return active;}
  bool IsGuiOutputHdr(){return guiHdr;}Gfx& GetGfxContext(){return gfx;}};
struct CServiceBroker {static Window* GetWinSystem(){static Window w;return &w;}};
struct ass_image {int w=1,h=1,stride=1;unsigned char* bitmap=nullptr;
  uint32_t color=0;int dst_x=0,dst_y=0;ASS_Image* next=nullptr;int type=0;};
struct CDVDSubtitlesLibass {
  struct {unsigned char value=0;} image;bool visible=true;int changes=2,calls=0;bool sawStyle=false;
  std::shared_ptr<const CLibassRenderResult> result;
  SUBTITLES::STYLE::renderOpts opts{};double lastPts=0;
  int GetPlayResY(){return 720;}
  bool IsAdapted()const{return false;}
  std::shared_ptr<const CLibassRenderResult> RenderImage(double pts,SUBTITLES::STYLE::renderOpts o,bool update,
                        std::shared_ptr<const SUBTITLES::STYLE::style>){
    assert(std::this_thread::get_id()==ownerThread);++calls;lastPts=pts;opts=o;sawStyle=update;
    if(!visible){result.reset();return nullptr;}
    if(update||changes||!result){ASS_Image node;node.bitmap=&image.value;result=std::make_shared<const CLibassRenderResult>(&node);}
    return result;
  }
};
@LIBASS_OVERLAY@
struct CDVDDemuxSPU{};
struct CDVDInputStreamNavigator {
  int value=0;bool changed=true;void CheckButtons(){}
  bool GetCurrentButtonInfo(CDVDOverlaySpu& o,CDVDDemuxSPU*,int){
    if(changed){
      o.highlight_color[0][0]=value;
      o.crop_i_x_start=value;o.crop_i_x_end=value+199;
      o.crop_i_y_start=100;o.crop_i_y_end=139;
    }
    return changed;
  }
};
struct CDVDOverlayContainer:CCriticalSection{
  VecOverlays m_overlays;
  std::shared_ptr<CDVDOverlayMenuStill> m_menuStill;
  void SetMenuStill(bool);
  void UpdateMenuStill(const std::shared_ptr<CDVDOverlay>&);
  void ProcessAndAddOverlayIfValid(const std::shared_ptr<CDVDOverlay>&);
  void Flush();void ClearSubtitles();void Clear();
  void UpdateOverlayInfo(const std::shared_ptr<CDVDInputStreamNavigator>&,CDVDDemuxSPU*,int);
};
struct CVideoPlayerSubtitle {
  CCriticalSection m_section;
  std::shared_ptr<int> m_pSubtitleFileParser, m_pOverlayCodec;
  struct {void FlushCurrentPacket(){}} m_dvdspus;
  CDVDOverlayContainer* m_pOverlayContainer;
  void CloseStream(bool);
};
namespace OVERLAY {
struct COverlay {
  bool valid=true;bool IsValid()const{return valid;}
  std::weak_ptr<const CLibassRenderResult> m_libassResult;
  static int created,destroyed;uint32_t value=0;bool m_rawPqMenu=false,m_discMenuOverlay=false,m_plainPmaMenu=false,m_canPosition=false;
  static bool PlainPremultiplyDiscMenu(const CDVDOverlayImage& o);
  ~COverlay(){assert(std::this_thread::get_id()==ownerThread);++destroyed;}
  static std::shared_ptr<COverlay> New(uint32_t value){
    assert(std::this_thread::get_id()==ownerThread);++created;auto p=std::make_shared<COverlay>();p->value=value;return p;
  }
  static std::shared_ptr<COverlay> Create(const CDVDOverlayImage& o,CRect&){
    uint32_t value=0;
    if(!o.palette.empty())value=o.palette[0];else if(o.pixels.size()>=4)memcpy(&value,o.pixels.data(),4);
    auto p=New(value);p->m_rawPqMenu=o.m_isPqMenuGraphics&&CServiceBroker::GetWinSystem()->active;return p;
  }
  static std::shared_ptr<COverlay> Create(const CDVDOverlaySpu& o){return New(o.highlight_color[0][0]);}
  static std::shared_ptr<COverlay> Create(ASS_Image* o,float,float){return New(o->bitmap[0]);}
  static std::shared_ptr<COverlay> Create(const CLibassRenderResult&,float,float);
};
int COverlay::created=0,COverlay::destroyed=0;
class CRenderer {
public:
  @ELEMENT@
  using OverlayBatch=std::vector<SElement>;
  @CACHE@
  TextureCache m_textureCache;CCriticalSection m_section;OverlayBatch m_buffers[NUM_BUFFERS];
  CRect m_rs,m_rd,m_rv,m_activePicture;std::string m_stereomode;
  bool m_restrictToActivePicture=false;
  SUBTITLES::Align m_subtitleAlign=SUBTITLES::Align::BOTTOM_INSIDE;
  SUBTITLES::HorizontalAlign m_subtitleHorizontalAlign=SUBTITLES::HorizontalAlign::CENTER;
  int m_subtitlePosition=900,m_subtitlePosResInfo=1000,m_subtitleVerticalMargin=10;
  int m_activeAreaTopOffset=0,m_activeAreaBottomOffset=0;bool m_activeAreaApplyUserPos=false;
  enum{POSRESINFO_SAVE_CHANGES=-2};
  bool m_isSettingsChanged=false;int styleLoads=0;
  std::shared_ptr<const SUBTITLES::STYLE::style> m_overlayStyle;
  void ResetSubtitlePosition(){m_subtitlePosResInfo=1000;}
  void LoadSettings(){++styleLoads;}
  void CreateSubtitlesStyle(){m_overlayStyle=std::make_shared<const SUBTITLES::STYLE::style>();}
  void SetOverlays(OverlayBatch,int);void Release(int);void Release(std::vector<SElement>&);
  void ReleaseCache();void ReleaseUnused(const OverlayBatch& selected={});void Flush();void Reset();
  std::shared_ptr<COverlay> Convert(const CDVDOverlay&,double);
  std::shared_ptr<COverlay> ConvertLibass(const CDVDOverlayLibass&,double,bool,std::shared_ptr<const SUBTITLES::STYLE::style>);
};
}
using namespace OVERLAY;
'''

TESTS = r'''
std::shared_ptr<CDVDOverlayImage> image(bool bdj,uint32_t color){
  auto p=std::make_shared<CDVDOverlayImage>();p->SetDiscMenuOverlay(true);p->m_isPqMenuGraphics=true;p->m_isHdrPq=true;
  p->m_menuVisible=(color>>24)!=0;p->width=p->height=1;
  if(bdj){p->pixels.resize(4);memcpy(p->pixels.data(),&color,4);}else{p->pixels={0};p->palette={color};p->pqMenuPalette={color};}
  return p;
}
int main(){
  static_assert(!std::is_copy_assignable_v<CDVDOverlayImage> && !std::is_copy_assignable_v<CDVDOverlaySpu>);
  static_assert(std::is_same_v<decltype(std::declval<const CDVDOverlayImage&>().data_at(0,0)),const uint8_t*>);
  static_assert(std::is_same_v<decltype(CRenderer::SElement{}.overlay_dvd),std::shared_ptr<const CDVDOverlay>>);
  // Actual container publication freezes complete payloads and recursive group
  // membership. Persistent plane children reuse the same owned allocation.
  for(bool bdj:{false,true}){
    CDVDOverlayContainer container;auto p=image(bdj,0xff112233);p->x=9;p->source_width=1920;
    // Untimed menu compositions, as OverlayFlush(-1) and OverlayClose deliver them.
    auto group=std::make_shared<CDVDOverlayGroup>();group->SetDiscMenuOverlay(true);group->SetOverlayContainerFlushable(false);
    group->iPTSStartTime=DVD_NOPTS_VALUE;group->m_overlays={p};container.ProcessAndAddOverlayIfValid(group);
    auto old=std::static_pointer_cast<const CDVDOverlayGroup>(group->GetPublishedRenderContent());
    auto held=std::static_pointer_cast<const CDVDOverlayImage>(old->m_overlays[0]);
    auto savedPixels=held->pixels;auto savedPalette=held->palette;auto savedPq=held->pqMenuPalette;
    p->pixels.assign(p->pixels.size(),0);p->palette.assign(p->palette.size(),0);p->pqMenuPalette.assign(p->pqMenuPalette.size(),0);
    p->x=42;p->source_width=1;p->m_isHdrPq=false;p->m_isPqMenuGraphics=false;p->m_menuVisible=false;p->SetDiscMenuOverlay(false);
    group->m_overlays.clear();
    assert(held->pixels==savedPixels&&held->palette==savedPalette&&held->pqMenuPalette==savedPq);
    assert(held->x==9&&held->source_width==1920&&held->m_isHdrPq&&held->m_isPqMenuGraphics&&held->m_menuVisible&&held->IsDiscMenuOverlay());
    assert(old->m_overlays.size()==1&&group->GetPublishedRenderContent()==old);
    container.SetMenuStill(true);
    auto still=container.m_menuStill;
    assert(still->Snapshot()==old);
    // A track change must drop even non-flushable subtitles, while a menu
    // already attached to the held picture must still receive the next draw.
    CVideoPlayerSubtitle sub;
    sub.m_pOverlayContainer=&container;
    for(bool flushable:{true,false}){
      auto text=image(false,0xff445566);
      text->SetDiscMenuOverlay(false);
      text->SetOverlayContainerFlushable(flushable);
      text->bForced=true;
      container.ProcessAndAddOverlayIfValid(text);
    }
    assert(container.m_overlays.size()==3);
    sub.CloseStream(false);
    assert(container.m_overlays.size()==1&&container.m_overlays.front()==group);
    assert(container.m_menuStill==still);
    auto redraw=std::make_shared<CDVDOverlayGroup>();redraw->SetDiscMenuOverlay(true);redraw->SetOverlayContainerFlushable(false);
    redraw->iPTSStartTime=DVD_NOPTS_VALUE;redraw->m_overlays={p};container.ProcessAndAddOverlayIfValid(redraw);
    auto persisted=std::static_pointer_cast<const CDVDOverlayGroup>(redraw->GetPublishedRenderContent());
    assert(persisted!=old&&persisted->m_overlays[0]==held); // edits need explicit publication
    assert(still->Snapshot()==persisted);
    p->PublishRenderContent();redraw->PublishRenderContent();
    auto replacement=std::static_pointer_cast<const CDVDOverlayGroup>(redraw->GetPublishedRenderContent());
    assert(replacement->m_overlays[0]!=held&&old->m_overlays[0]==held);
    container.Flush();assert(container.m_overlays.size()==1); // disc persistence policy unchanged
    auto hide=std::make_shared<CDVDOverlayGroup>();hide->SetDiscMenuOverlay(true);hide->iPTSStartTime=DVD_NOPTS_VALUE;
    container.ProcessAndAddOverlayIfValid(hide);assert(container.m_overlays.size()==1);
    assert(std::static_pointer_cast<const CDVDOverlayGroup>(hide->GetPublishedRenderContent())->m_overlays.empty());
    sub.CloseStream(false);
    assert(container.m_overlays.size()==1&&container.m_overlays.front()==hide);
    auto timed=std::make_shared<CDVDOverlayGroup>();timed->SetDiscMenuOverlay(true);
    timed->iPTSStartTime=1000;container.ProcessAndAddOverlayIfValid(timed);
    sub.CloseStream(false);
    assert(container.m_overlays.size()==2&&container.m_overlays.back()==timed);
    container.Clear();assert(container.m_overlays.empty()&&!container.m_menuStill&&held->pixels==savedPixels);
    assert(!container.m_menuStill && still->Snapshot()->m_overlays.empty());
  }
  // All SPU arrays and crop/field descriptors are copied explicitly; base Clone
  // aliases and therefore cannot be used as the publication contract.
  {CDVDOverlayContainer c;auto p=std::make_shared<CDVDOverlaySpu>();p->result[10]=17;p->pTFData=4;p->pBFData=8;
   p->alpha[1]=5;p->color[2][1]=6;p->highlight_alpha[3]=7;p->highlight_color[2][2]=8;p->crop_i_x_start=11;
   c.ProcessAndAddOverlayIfValid(p);auto held=std::static_pointer_cast<const CDVDOverlaySpu>(p->GetPublishedRenderContent());
   p->result[10]=0;p->pTFData=0;p->pBFData=0;p->alpha[1]=0;p->color[2][1]=0;
   p->highlight_alpha[3]=0;p->highlight_color[2][2]=0;p->crop_i_x_start=0;
   assert(held->result[10]==17&&held->pTFData==4&&held->pBFData==8&&held->alpha[1]==5&&held->color[2][1]==6);
   assert(held->highlight_alpha[3]==7&&held->highlight_color[2][2]==8&&held->crop_i_x_start==11);
   c.ProcessAndAddOverlayIfValid(p);auto changed=p->GetPublishedRenderContent();assert(changed!=held);
   c.Flush();assert(c.m_overlays.empty()&&held->result[10]==17);}

  for(bool bdj:{false,true}){
    CRenderer a,b;auto p=image(bdj,0xff102030);auto* bytes=p->pixels.data();auto* palette=p->palette.data();
    auto content=std::static_pointer_cast<const CDVDOverlayImage>(p->GetPublishedRenderContent());
    auto* ownedBytes=content->pixels.data();auto* ownedPalette=content->palette.data();
    assert(content.get()!=p.get()&&ownedBytes!=bytes);
    auto first=a.Convert(*content,1);int uploads=COverlay::created;
    for(int i=0;i<30;++i)assert(a.Convert(*p->GetPublishedRenderContent(),i)==first);
    assert(COverlay::created==uploads&&p->pixels.data()==bytes&&p->palette.data()==palette);
    auto sameContent=std::static_pointer_cast<const CDVDOverlayImage>(p->GetPublishedRenderContent());
    assert(sameContent==content&&sameContent->pixels.data()==ownedBytes&&sameContent->palette.data()==ownedPalette);
    auto other=b.Convert(*p->GetPublishedRenderContent(),1);assert(other!=first&&a.Convert(*p->GetPublishedRenderContent(),2)==first);
    // Cache identity is per-renderer, and converting elsewhere cannot disturb it.
    b.Flush();assert(a.Convert(*p->GetPublishedRenderContent(),3)==first);
    auto replacement=std::static_pointer_cast<CDVDOverlayImage>(p->Clone());
    if(bdj){uint32_t color=0xffabcdef;memcpy(replacement->pixels.data(),&color,4);}else replacement->palette[0]=0xffabcdef;
    auto second=a.Convert(*replacement->GetPublishedRenderContent(),4);assert(second!=first&&second->value==0xffabcdef&&first->value==0xff102030);
    assert(a.Convert(*p->GetPublishedRenderContent(),5)==first);
    // PQ raw-route conversion still invalidates only the appropriate texture.
    auto* window=CServiceBroker::GetWinSystem();window->active=true;auto raw=a.Convert(*p->GetPublishedRenderContent(),6);
    assert(raw!=first&&raw->m_rawPqMenu&&a.Convert(*p->GetPublishedRenderContent(),7)==raw);
    window->active=false;auto converted=a.Convert(*p->GetPublishedRenderContent(),8);assert(converted!=raw&&!converted->m_rawPqMenu);
    // Disc menu premultiply follows the GUI output: a texture built for SDR
    // output is not reused once the GUI is converted to HDR, and back.
    // PQ-tagged menu graphics stay plain on both, so keep their texture.
    assert(converted->m_plainPmaMenu&&a.Convert(*p->GetPublishedRenderContent(),10)==converted);
    window->guiHdr=true;assert(a.Convert(*p->GetPublishedRenderContent(),11)==converted);window->guiHdr=false;
    auto sdrMenu=image(bdj,0xff708090);sdrMenu->m_isHdrPq=false;sdrMenu->m_isPqMenuGraphics=false;sdrMenu->PublishRenderContent();
    auto sdrTex=a.Convert(*sdrMenu->GetPublishedRenderContent(),12);assert(sdrTex->m_plainPmaMenu);
    window->guiHdr=true;auto hdrOut=a.Convert(*sdrMenu->GetPublishedRenderContent(),13);
    assert(hdrOut!=sdrTex&&!hdrOut->m_plainPmaMenu&&a.Convert(*sdrMenu->GetPublishedRenderContent(),14)==hdrOut);
    window->guiHdr=false;auto sdrOut=a.Convert(*sdrMenu->GetPublishedRenderContent(),15);assert(sdrOut!=hdrOut&&sdrOut->m_plainPmaMenu);
    // Not disc menu graphics (subtitles): never plain, and the output flip keeps the texture.
    auto subtitle=image(bdj,0xff405060);subtitle->SetDiscMenuOverlay(false);subtitle->PublishRenderContent();
    auto subTex=a.Convert(*subtitle->GetPublishedRenderContent(),16);assert(!subTex->m_plainPmaMenu);
    window->guiHdr=true;assert(a.Convert(*subtitle->GetPublishedRenderContent(),17)==subTex);window->guiHdr=false;
    auto transparent=image(bdj,0);assert(a.Convert(*transparent->GetPublishedRenderContent(),9)->value==0);
    // Clear/hide releases slot membership, while the retained selection keeps
    // only its content reachable until main drops it. No producer copies needed.
    a.SetOverlays({{0,p}},0);CRenderer::OverlayBatch selected={{0,p}};a.SetOverlays({},0);
    a.ReleaseUnused(selected);assert(a.m_textureCache.size()==1&&a.m_textureCache.count(p->GetPublishedRenderContent()));
    selected.clear();a.ReleaseUnused();assert(a.m_textureCache.empty());
  }
  // Actual container highlight callback replaces shared SPU content. Base Clone
  // aliases, so this test relies on the explicit copy constructor used by COW.
  {CRenderer r;CDVDOverlayContainer container;auto p=std::make_shared<CDVDOverlaySpu>();
   p->bForced=true;p->highlight_color[0][0]=10;p->result[0]=77;container.ProcessAndAddOverlayIfValid(p);
   assert(p->Clone()==p);auto old=r.Convert(*p->GetPublishedRenderContent(),0);auto nav=std::make_shared<CDVDInputStreamNavigator>();nav->value=20;
   container.UpdateOverlayInfo(nav,nullptr,0);auto next=std::static_pointer_cast<CDVDOverlaySpu>(container.m_overlays[0]);
   assert(next!=p&&next->highlight_color[0][0]==20&&next->result[0]==77&&p->highlight_color[0][0]==10);
   auto prepared=r.Convert(*next->GetPublishedRenderContent(),1);assert(prepared!=old&&prepared->value==20&&old->value==10);
   // Only the rendered highlight gets menu geometry. The queue still owns an SPU.
   assert(!old->m_discMenuOverlay&&!next->IsDiscMenuOverlay()&&prepared->m_discMenuOverlay);
   assert(r.Convert(*next->GetPublishedRenderContent(),2)==prepared&&prepared->m_discMenuOverlay);
   assert(r.Convert(*p->GetPublishedRenderContent(),2)==old&&!old->m_discMenuOverlay);
   nav->value=30;container.UpdateOverlayInfo(nav,nullptr,0);assert(next->highlight_color[0][0]==20&&prepared->value==20);
   nav->changed=false;container.UpdateOverlayInfo(nav,nullptr,0);assert(r.Convert(*container.m_overlays[0]->GetPublishedRenderContent(),2)->value==30);}
  // A single-row highlight is valid. An absent or inverted rectangle is not.
  {CRenderer r;
   auto checkSpu=[&](bool forced,int x1,int y1,int x2,int y2,bool menu){
     auto spu=std::make_shared<CDVDOverlaySpu>();
     spu->bForced=forced;
     spu->crop_i_x_start=x1;spu->crop_i_x_end=x2;
     spu->crop_i_y_start=y1;spu->crop_i_y_end=y2;
     auto content=spu->GetPublishedRenderContent();
     assert(r.Convert(*content,0)->m_discMenuOverlay==menu);
     assert(r.Convert(*content,1)->m_discMenuOverlay==menu);
   };
   checkSpu(true,0,0,0,0,false);
   checkSpu(false,0,0,199,39,false);
   checkSpu(true,0,0,199,0,true);
   checkSpu(true,200,0,199,39,false);
   checkSpu(true,0,40,199,39,false);}
  // Run complete production libass conversion with controlled change/output
  // signals: timing, animation/style and empty output retain their policy.
  {CRenderer r;auto handler=std::make_shared<CDVDSubtitlesLibass>();
   auto p=std::make_shared<CDVDOverlayLibass>(handler,DVDOVERLAY_TYPE_SSA);handler->image.value=1;
   auto first=r.Convert(*p->GetPublishedRenderContent(),100);assert(handler->lastPts==100&&handler->sawStyle&&r.styleLoads==1);
   handler->changes=0;auto same=r.Convert(*p->GetPublishedRenderContent(),101);assert(same==first&&!handler->sawStyle);
   handler->changes=2;handler->image.value=2;auto animated=r.Convert(*p->GetPublishedRenderContent(),102);assert(animated!=first&&animated->value==2);
   handler->changes=0;r.m_isSettingsChanged=true;handler->image.value=3;
   auto styled=r.Convert(*p->GetPublishedRenderContent(),103);assert(styled!=animated&&handler->sawStyle&&r.styleLoads==2);
   r.m_activeAreaTopOffset=100;r.m_activeAreaBottomOffset=120;r.m_activeAreaApplyUserPos=true;
   r.Convert(*p->GetPublishedRenderContent(),104);assert(handler->opts.marginsMode==SUBTITLES::STYLE::MarginsMode::INSIDE_ACTIVE_AREA);
   assert(handler->opts.activeAreaTopMargin==100&&handler->opts.activeAreaBottomMargin==120&&handler->opts.activeAreaApplyUserPos);
   handler->visible=false;assert(!r.Convert(*p->GetPublishedRenderContent(),105));handler->visible=true;handler->changes=2;
   assert(r.Convert(*p->GetPublishedRenderContent(),106));r.Flush();handler->changes=0;
   auto afterFlush=r.Convert(*p->GetPublishedRenderContent(),107);assert(afterFlush&&afterFlush!=styled);
   // DebugRenderer calls ConvertLibass directly with its own style and cache.
   CRenderer debug;auto debugStyle=std::make_shared<const SUBTITLES::STYLE::style>();
   const auto& published=static_cast<const CDVDOverlayLibass&>(*p->GetPublishedRenderContent());
   auto debugImage=debug.ConvertLibass(published,108,true,debugStyle);handler->changes=0;
   assert(debug.ConvertLibass(published,109,false,debugStyle)==debugImage);
   // Another consumer changed the handler output. Its subsequent changes=0
   // must not validate the old texture in r.
   auto refreshed=r.Convert(*p->GetPublishedRenderContent(),110);assert(refreshed!=afterFlush&&r.Convert(*p->GetPublishedRenderContent(),111)==refreshed);
   handler->image.value=7;handler->changes=2;auto changed=debug.ConvertLibass(published,112,false,debugStyle);
   handler->changes=0;auto caughtUp=r.Convert(*p->GetPublishedRenderContent(),113);
   assert(caughtUp!=refreshed&&caughtUp->value==7&&changed->value==7&&refreshed->value==3);
   assert(r.Convert(*p->GetPublishedRenderContent(),114)==caughtUp);
   std::weak_ptr<const CLibassRenderResult> weak=handler->result;handler->result.reset();
   assert(weak.expired());auto rebuilt=r.Convert(*p->GetPublishedRenderContent(),115);assert(rebuilt!=caughtUp);
   // Prepared owned bytes do not follow later producer mutation.
   auto held=handler->result;handler->image.value=8;
   assert(COverlay::Create(*held,1920,1080)->value==7);}
  // Context-invalid GPU conversions must rebuild even when immutable content
  // and libass raster identity are unchanged, then resume ordinary cache reuse.
  {CRenderer r;auto p=image(false,0xff123456);auto content=p->GetPublishedRenderContent();
   auto first=r.Convert(*content,0);first->valid=false;
   auto replacement=r.Convert(*content,1);assert(replacement&&replacement!=first);
   assert(replacement->value==first->value&&r.Convert(*content,2)==replacement);}
  {CRenderer r;auto handler=std::make_shared<CDVDSubtitlesLibass>();handler->changes=0;
   auto p=std::make_shared<CDVDOverlayLibass>(handler,DVDOVERLAY_TYPE_SSA);
   auto first=r.Convert(*p,0);auto raster=handler->result;first->valid=false;
   auto replacement=r.Convert(*p,1);assert(replacement&&replacement!=first&&handler->result==raster);
   assert(r.Convert(*p,2)==replacement&&!handler->sawStyle);}
  // Strong cache keys retain immutable content, independently of its builder.
  {CRenderer r;auto p=image(false,0xff123456);std::weak_ptr<CDVDOverlay> producer=p;
   std::weak_ptr<const CDVDOverlay> weak=p->GetPublishedRenderContent();r.Convert(*p->GetPublishedRenderContent(),0);p.reset();
   assert(producer.expired()&&!weak.expired());int before=COverlay::destroyed;r.ReleaseUnused();
   assert(weak.expired()&&COverlay::destroyed==before+1);}
  // Cache rebuild consumes the frozen publication, not later builder edits.
  // Explicit replacement publishes new content without altering retained draws.
  {CRenderer r;auto p=image(false,0xff123456);auto prepared=r.Convert(*p->GetPublishedRenderContent(),0);p->palette[0]=0xffaabbcc;
   assert(prepared->value==0xff123456&&r.Convert(*p->GetPublishedRenderContent(),1)==prepared);
   r.Flush();assert(r.Convert(*p->GetPublishedRenderContent(),2)->value==0xff123456);
   auto selected=p->GetPublishedRenderContent();p->PublishRenderContent();
   assert(r.Convert(*p->GetPublishedRenderContent(),3)->value==0xffaabbcc);
   assert(r.Convert(*selected,4)->value==0xff123456);}
  // A handed-over bitmap (subtitle decoder output) is moved into its content
  // by the container: one allocation, the builder keeps timing but no pixels.
  // Republishing keeps that content. Copies taken before publication do not
  // inherit the hand-over and still copy. Palette and ARGB bitmaps alike.
  for(bool argb:{false,true}){
    CDVDOverlayContainer c;CRenderer r;
    auto p=std::make_shared<CDVDOverlayImage>();p->width=2;p->height=1;p->linesize=argb?8:2;
    p->x=5;p->source_width=1920;p->iPTSStartTime=100;p->bForced=true;
    if(argb)p->pixels.assign(8,0x7f);else{p->pixels={0,0};p->palette={0xff112233};}
    p->HandOverPayload();
    auto copy=std::make_shared<CDVDOverlayImage>(*p);
    const auto* bytes=p->pixels.data();const auto saved=p->pixels;
    c.ProcessAndAddOverlayIfValid(p);
    auto content=std::static_pointer_cast<const CDVDOverlayImage>(p->GetPublishedRenderContent());
    assert(content.get()!=p.get()&&content->pixels.data()==bytes&&content->pixels==saved);
    assert(p->pixels.empty()&&p->iPTSStartTime==100&&c.m_overlays.size()==1&&c.m_overlays[0]==p);
    assert(content->palette==p->palette&&content->x==5&&content->width==2&&content->height==1);
    assert(content->linesize==(argb?8:2)&&content->source_width==1920&&content->bForced);
    const uint32_t value=argb?0x7f7f7f7fu:0xff112233u;
    auto tex=r.Convert(*p->GetPublishedRenderContent(),0);assert(tex&&tex->value==value);
    p->PublishRenderContent();c.ProcessAndAddOverlayIfValid(p);
    assert(p->GetPublishedRenderContent()==content&&content->pixels==saved);
    assert(r.Convert(*p->GetPublishedRenderContent(),1)==tex);
    copy->PublishRenderContent();
    auto copied=std::static_pointer_cast<const CDVDOverlayImage>(copy->GetPublishedRenderContent());
    assert(copy->pixels==saved&&copied->pixels==saved&&copied->pixels.data()!=copy->pixels.data());
    // The content outlives its builder and the container.
    std::weak_ptr<CDVDOverlay> builder=p;p.reset();c.Clear();
    assert(builder.expired()&&content->pixels==saved);
    r.ReleaseUnused();content.reset();
  }
}
'''

if __name__ == '__main__':
    main()
