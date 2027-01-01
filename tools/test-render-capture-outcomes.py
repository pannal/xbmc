#!/usr/bin/env python3
"""Exercise production capture outcomes with controlled syscall/GL/service stand-ins.

Extracts complete AML video capture, AML/GLES RenderCapture and AML/GLES screenshot
Capture methods, and the AML video composition. Checks bytes, failure states,
composition cancellation, stale readback suppression, geometry/matrix
restoration and which video capture an AML screenshot falls back to; the vdin1
capture result is a stand-in. Direct screenshot source
admission is an always-open session stand-in here; test-aml-screenshot-admission.py
executes the production source snapshot/admission protocol. ASan/UBSan do not prove GPU
or driver behavior, nor detect reads of uninitialized memory; differing initialized
nonblend inputs verify output independence instead.
"""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']


def harness():
    aml = (ROOT / 'xbmc/utils/ScreenshotAML.cpp').read_text()
    defines = '\n'.join(line for line in aml.splitlines() if line.startswith('#define '))
    source = PRELUDE + '\n' + defines + '\n'
    source += '\n' + function(aml, 'std::mutex& CScreenshotAML::CaptureMutex(')
    source += function(aml, 'bool CScreenshotAML::CaptureVideoFrame(')
    source += '\n' + function(aml, 'bool CScreenshotAML::ComposeVideo(')
    source += '\n#undef open\n#undef ioctl\n#undef pread\n#undef close\n'
    for path, signature in [
        ('cores/VideoPlayer/VideoRenderers/HwDecRender/RendererAML.cpp', 'bool CRendererAML::RenderCapture('),
        ('cores/VideoPlayer/VideoRenderers/LinuxRendererGLES.cpp', 'bool CLinuxRendererGLES::RenderCapture('),
        ('platform/linux/ScreenshotSurfaceAML.cpp', 'bool CScreenshotSurfaceAML::Capture()'),
        ('rendering/gles/ScreenshotSurfaceGLES.cpp', 'bool CScreenshotSurfaceGLES::Capture()'),
    ]:
        source += '\n' + function((ROOT / 'xbmc' / path).read_text(), signature)
    return source + TESTS


def main():
    with tempfile.TemporaryDirectory(prefix='render-capture-') as temporary:
        directory = Path(temporary)
        (directory / 'test.cpp').write_text(harness())
        subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra',
                        '-Werror', '-Wno-unused-parameter', '-fsanitize=address,undefined',
                        '-fno-omit-frame-pointer', '-fno-pie', '-no-pie', '-I', str(ROOT / 'xbmc'),
                        str(directory / 'test.cpp'), '-o', str(directory / 'test')], check=True)
        subprocess.run([str(directory / 'test')], check=True)
    print('Render capture outcomes: PASS (six production methods; ASan/UBSan; GPU/driver/services stubbed)')


PRELUDE = r'''
#include "utils/PlaybackDiagnostics.h"
constexpr int LOGDEBUG=0, LOGINFO=1, LOGWARNING=2;
struct CLog {template<class... T> static void Log(T&&...) {}};

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "utils/Geometry.h"
#include "cores/VideoPlayer/DVDCodecs/Video/AMLSession.h"
#include "utils/ScreenshotAML.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
// The vdin1 capture's outcome; UNAVAILABLE takes the amvideocap read.
namespace AML_VIDEO_CAPTURE {
enum class Result {OK,NO_VIDEO,UNAVAILABLE,FAILED};
struct Frame {int displayWidth=0,displayHeight=0;};
struct State {Result result=Result::UNAVAILABLE; int captures=0; int displayWidth=0,displayHeight=0;} vdin;
Result Capture(Frame& f){
  ++vdin.captures;f.displayWidth=vdin.displayWidth;f.displayHeight=vdin.displayHeight;return vdin.result;
}
}
using AML_VIDEO_CAPTURE::vdin;
namespace AML_CAPTURE_CONVERT {
// The GUI scaled to the display and the size the video was composed at.
struct Scaling {int calls=0,from[2]={0,0},to[2]={0,0},composed[2]={0,0};bool fail=false;} scaling;
bool ComposeUnder(const AML_VIDEO_CAPTURE::Frame&,unsigned char* buffer,int width,int height,int stride){
  assert(stride==width*4);
  scaling.composed[0]=width;scaling.composed[1]=height;
  for(int i=0;i<width*height*4;++i) buffer[i]=i%4==3 ? 255 : 90+i%4;
  return true;
}
bool ScaleGui(const unsigned char* bgra,int width,int height,unsigned char* out,int outWidth,int outHeight){
  ++scaling.calls;scaling.from[0]=width;scaling.from[1]=height;scaling.to[0]=outWidth;scaling.to[1]=outHeight;
  if(scaling.fail)return false;
  for(int i=0;i<outWidth*outHeight*4;++i) out[i]=bgra[i%4];
  return true;
}
}
using AML_CAPTURE_CONVERT::scaling;
#define HAS_GLES 2
constexpr int CAPTURESTATE_WORKING=1, CAPTURESTATE_DONE=2, CAPTURESTATE_FAILED=3;
constexpr int GL_BLEND=1, GL_VIEWPORT=2, GL_RGBA=3, GL_UNSIGNED_BYTE=4;
using GLint=int;
using GLvoid=void;
using CCriticalSection=std::recursive_mutex;
struct Hardware {
  int openResult=7, failIoctl=0, ioctlCalls=0, opens=0, closes=0, reads=0;
  int width=0, height=0;
  bool shortRead=false, readError=false;
} hardware;
int fakeOpen(const char* path,int flags,int mode) {
  assert(std::strcmp(path,"/dev/amvideocap0")==0 && flags==O_RDWR && mode==0);
  ++hardware.opens; return hardware.openResult;
}
int fakeIoctl(int fd,unsigned long request,int value) {
  assert(fd==7); ++hardware.ioctlCalls;
  if (hardware.ioctlCalls==1) {
    assert(request==_IOW('V',0x02,int));hardware.width=value;
  } else {
    assert(request==_IOW('V',0x03,int));hardware.height=value;
  }
  return hardware.failIoctl==hardware.ioctlCalls ? -1 : 0;
}
ssize_t fakePread(int fd,void* buffer,size_t size,off_t offset) {
  assert(fd==7 && offset==0); ++hardware.reads;
  assert(size==static_cast<size_t>(hardware.width*hardware.height*3));
  auto* bytes=static_cast<unsigned char*>(buffer);
  for(int y=0;y<hardware.height;++y)
    for(int x=0;x<hardware.width;++x)
      for(int c=0;c<3;++c) bytes[(y*hardware.width+x)*3+c]=10+y*30+x*3+c;
  if(hardware.readError) return -1;
  return hardware.shortRead ? static_cast<ssize_t>(size)-1 : static_cast<ssize_t>(size);
}
int fakeClose(int fd) { assert(fd==7); ++hardware.closes; return 0; }
struct RenderSystem {
  bool valid=true,plain=false; unsigned generation=1; int clears=0;
  bool CanRender() const { return valid; }
  void SetPlainGuiEncoding(bool on) { plain=on; }
  void ClearBuffers(int color) { assert(color==0); ++clears; }
  unsigned CaptureRenderTarget() const { return generation; }
  bool IsRenderTargetCurrent(unsigned target) const { return valid && target==generation; }
} renderSystem;
using CRenderSystemBase=RenderSystem;
struct Gfx : CCriticalSection { int GetHeight() const { return 1080; } void ResetScissors() {} };
struct CWinSystemBase {
  Gfx gfx; bool begin=true,end=true,plain=false; int begins=0,ends=0,cancels=0;
  Gfx& GetGfxContext() { return gfx; }
  void SetPlainGuiCapture(bool on) { plain=on; }
  bool BeginGuiComposite() { ++begins; return begin; }
  bool EndGuiComposite() { ++ends; return end; }
  void CancelGuiComposite() { ++cancels; }
} window;
struct WindowManager {
  int renders=0; bool stale=false;
  void Render() { ++renders; if(stale) ++renderSystem.generation; }
  void RenderForCapture() { assert(window.plain && renderSystem.plain && renderSystem.clears==1); Render(); }
};
struct CGUIComponent { WindowManager manager; WindowManager& GetWindowManager(){return manager;} } gui;
struct CServiceBroker {
  static inline RenderSystem* renderer=&renderSystem;
  static inline CWinSystemBase* win=&window;
  static inline CGUIComponent* guiPtr=&gui;
  static RenderSystem* GetRenderSystem(){return renderer;}
  static CWinSystemBase* GetWinSystem(){return win;}
  static CGUIComponent* GetGUI(){return guiPtr;}
};
struct Matrix {
  int value=17, loads=0,pops=0,popLoads=0; std::vector<int> stack;
  Matrix* operator->(){return this;}
  void Push(){stack.push_back(value);}
  void Translatef(float,float,float){value+=3;}
  void Scalef(float,float,float){value+=5;}
  void Load(){++loads;}
  void Pop(){assert(!stack.empty());value=stack.back();stack.pop_back();++pops;}
  void PopLoad(){Pop();++popLoads;}
} glMatrixModview;
int readbacks=0,disables=0;
void glDisable(int what){assert(what==GL_BLEND);++disables;}
void glGetIntegerv(int what,int* viewport){assert(what==GL_VIEWPORT);viewport[0]=viewport[1]=0;viewport[2]=viewport[3]=2;}
void glReadPixels(int x,int y,int width,int height,int format,int type,void* buffer){
  assert(x==0 && y>=0 && format==GL_RGBA && type==GL_UNSIGNED_BYTE && buffer);
  ++readbacks;auto* bytes=static_cast<unsigned char*>(buffer);
  for(int row=0;row<height;++row)for(int col=0;col<width;++col){
    const int i=(row*width+col)*4;bytes[i]=10+row*40+col*4;
    bytes[i+1]=bytes[i]+1;bytes[i+2]=bytes[i]+2;bytes[i+3]=255;
  }
}
struct CRenderCapture {
  unsigned width=2,height=2;int begins=0,ends=0,state=0;
  std::array<unsigned char,16> bytes{};bool nullBuffer=false;
  unsigned GetWidth(){return width;} unsigned GetHeight(){return height;}
  void* GetRenderBuffer(){return nullBuffer ? nullptr : bytes.data();}
  void BeginRender(){++begins;state=CAPTURESTATE_WORKING;}
  void EndRender(){++ends;state=CAPTURESTATE_DONE;}
  void SetState(int value){state=value;}
};
struct CAMLCodec {
  CAMLSession session;
  CAMLCodec(){auto request=session.Fence();assert(session.BeginMutation(request));assert(session.Complete(request,true));}
  CAMLSession::Permit AcquirePresentation(uint64_t epoch){return session.Acquire(epoch);}
  CAMLSession::Permit AcquireMainControl(uint64_t epoch,bool wait){return session.AcquireControl(epoch,wait);}
  // This fixture isolates capture outcomes. The direct-admission fixture tests
  // the production registry, exact source epoch, and lifecycle rejection.
  struct CaptureSource {
    std::shared_ptr<CAMLCodec> codec;
    CAMLSession::Permit Acquire() const {return codec->AcquirePresentation(codec->session.Epoch());}
  };
  static CaptureSource GetCaptureSource(){return {std::make_shared<CAMLCodec>()};}
};
struct CVideoBuffer {virtual ~CVideoBuffer()=default;};
struct CAMLVideoBuffer:CVideoBuffer {
  std::shared_ptr<CAMLCodec> codec;uint64_t epoch=0;
  CAMLSession::Permit AcquirePresentation(){return codec->AcquirePresentation(epoch);}
  std::shared_ptr<CAMLCodec> Codec() const {return codec;}
  uint64_t OperationEpoch() const {return epoch;}
};
struct CRendererAML {
  static constexpr int m_numRenderBuffers=1;
  struct {CVideoBuffer* videoBuffer=nullptr;}m_buffers[1];
  std::shared_ptr<CAMLCodec> m_pollCodec=std::make_shared<CAMLCodec>();
  uint64_t m_pollEpoch=m_pollCodec->session.Epoch();
  bool RenderCapture(int,CRenderCapture*);
};
struct CLinuxRendererGLES {
  bool m_bValidated=true,rendered=true,stale=false,invalid=false;
  int renders=0,dirty=0;
  CRect m_destRect{5,6,105,206};std::array<int,4> rotated{3,7,11,13},saved{};
  void saveRotatedCoords(){saved=rotated;}
  void syncDestRectToRotatedPoints(){rotated={0,0,2,2};}
  void restoreRotatedCoords(){rotated=saved;}
  void MarkDirty(){++dirty;}
  bool Render(int flags,int index){
    assert(flags==RENDER_FLAG_NOOSD && index==5);++renders;
    assert(m_destRect==CRect(0,0,2,2));assert(glMatrixModview.value==25);
    if(stale)++renderSystem.generation;
    if(invalid)renderSystem.valid=false;
    return rendered;
  }
  bool RenderCapture(int,CRenderCapture*);
};
struct Surface {
  int m_width=0,m_height=0,m_stride=0;unsigned char* m_buffer=nullptr;
  ~Surface(){delete[] m_buffer;}
};
struct CScreenshotSurfaceAML : Surface { bool Capture(); };
struct CScreenshotSurfaceGLES : Surface { bool Capture(); };
void reset(){
  assert(!window.plain && !renderSystem.plain);
  hardware={};vdin={};scaling={};renderSystem={};gui={};window.begin=window.end=true;
  window.begins=window.ends=window.cancels=0;
  CServiceBroker::renderer=&renderSystem;CServiceBroker::win=&window;CServiceBroker::guiPtr=&gui;
  glMatrixModview={};readbacks=disables=0;
}
#define open fakeOpen
#define ioctl fakeIoctl
#define pread fakePread
#define close fakeClose
'''

TESTS = r'''
void testHardware(){
  reset();std::array<unsigned char,16> a{},b{};b.fill(231);
  assert(!CScreenshotAML::CaptureVideoFrame(nullptr,2,2,false));
  assert(!CScreenshotAML::CaptureVideoFrame(a.data(),0,2,false));
  assert(!CScreenshotAML::CaptureVideoFrame(a.data(),2,-1,false));
  assert(!CScreenshotAML::CaptureVideoFrame(a.data(),std::numeric_limits<int>::max(),2,false));
  assert(!CScreenshotAML::CaptureVideoFrame(a.data(),32,std::numeric_limits<int>::max(),false));
  assert(hardware.opens==0);
  for(int failure=0;failure<5;++failure){
    reset();a.fill(93);const auto before=a;
    hardware.openResult=failure==0 ? -1 : 7;
    hardware.failIoctl=failure==1 ? 1 : failure==2 ? 2 : 0;
    hardware.shortRead=failure==3;hardware.readError=failure==4;
    assert(!CScreenshotAML::CaptureVideoFrame(a.data(),2,2,false));assert(a==before);
    assert(hardware.closes==(failure==0 ? 0 : 1));
    assert(hardware.reads==(failure>=3 ? 1 : 0));
  }
  reset();assert(CScreenshotAML::CaptureVideoFrame(a.data(),2,2,false));
  assert(hardware.width==32 && hardware.height==2 && hardware.closes==1);
  reset();assert(CScreenshotAML::CaptureVideoFrame(b.data(),2,2,false));assert(a==b);
  const std::array<unsigned char,16> expected{10,11,12,255,13,14,15,255,40,41,42,255,43,44,45,255};
  assert(a==expected);
  // The overlay is premultiplied, as the GUI pass draws it: the video shows
  // through by 1 - alpha under the overlay's colour as it is.
  reset();a={0,0,0,0,113,114,115,255,70,71,72,128,35,36,37,64};
  assert(CScreenshotAML::CaptureVideoFrame(a.data(),2,2,true));
  const std::array<unsigned char,16> blended{10,11,12,255,113,114,115,255,90,91,93,255,67,69,71,255};
  assert(a==blended);
}
void testRenderers(){
  reset();CRendererAML aml;assert(!aml.RenderCapture(0,nullptr));
  for(int failure=0;failure<4;++failure){
    reset();CRenderCapture capture;capture.bytes.fill(99);const auto previous=capture.bytes;
    if(failure==0)hardware.openResult=-1;
    if(failure==1)hardware.shortRead=true;
    if(failure==2)capture.nullBuffer=true;
    const bool result=aml.RenderCapture(0,&capture);
    assert(result==(failure==3));assert(capture.begins==1);
    assert(capture.state==(result ? CAPTURESTATE_DONE : CAPTURESTATE_FAILED));
    assert(capture.ends==(result ? 1 : 0));
    if(!result)assert(capture.bytes==previous);
  }
  // The independent path publishes a CPU observation with source=-1.
  for(int index : {-1, 1}) {
    reset();CRenderCapture capture;
    assert(aml.RenderCapture(index,&capture));
    assert(capture.state==CAPTURESTATE_DONE && capture.begins==1 && capture.ends==1);
  }
  // Rejected admission never starts readback or touches capture bytes.
  {auto fence=aml.m_pollCodec->session.Fence();CRenderCapture capture;capture.bytes.fill(88);
   const auto before=capture.bytes;assert(!aml.RenderCapture(0,&capture));
   assert(capture.begins==0&&capture.bytes==before&&capture.state==CAPTURESTATE_FAILED);
   assert(aml.m_pollCodec->session.BeginMutation(fence));
   assert(aml.m_pollCodec->session.Complete(fence,true));
   assert(!aml.RenderCapture(0,&capture));assert(capture.begins==0);}
  reset();CLinuxRendererGLES renderer;assert(!renderer.RenderCapture(5,nullptr));
  for(int mode=0;mode<7;++mode){
    reset();CLinuxRendererGLES subject;CRenderCapture capture;capture.bytes.fill(66);
    const auto before=capture.bytes;const CRect original=subject.m_destRect;const auto rotated=subject.rotated;
    if(mode==0)subject.m_bValidated=false;
    if(mode==1)renderSystem.valid=false;
    if(mode==2)CServiceBroker::renderer=nullptr;
    if(mode==3)subject.rendered=false;
    if(mode==4)subject.stale=true;
    if(mode==5)subject.invalid=true;
    const bool result=subject.RenderCapture(5,&capture);
    assert(result==(mode==6));assert(capture.state==(result ? CAPTURESTATE_DONE : CAPTURESTATE_FAILED));
    assert(readbacks==(result ? 1 : 0));assert(capture.ends==(result ? 1 : 0));
    assert(subject.m_destRect==original && subject.rotated==rotated);
    assert(glMatrixModview.value==17 && glMatrixModview.stack.empty());
    assert(glMatrixModview.pops==(mode>=3 ? 1 : 0));
    assert(glMatrixModview.popLoads==((mode==3 || mode==6) ? 1 : 0));
    if(!result)assert(capture.bytes==before);
    else assert(capture.bytes[0]==12 && capture.bytes[1]==11 && capture.bytes[2]==10 && capture.bytes[3]==255);
  }
}
template<class T>void testScreenshot(){
  for(int mode=0;mode<6;++mode){
    reset();T surface;
    if(mode==0)CServiceBroker::renderer=nullptr;
    if(mode==1)renderSystem.valid=false;
    if(mode==2)window.begin=false;
    if(mode==3)gui.manager.stale=true;
    if(mode==4)window.end=false;
    vdin.result=AML_VIDEO_CAPTURE::Result::NO_VIDEO; // AML: no video, the GUI alone.
    const bool result=surface.Capture();assert(result==(mode==5));
    assert(readbacks==(result ? 1 : 0));
    assert(window.cancels==((mode==3 || mode==4) ? 1 : 0));
    assert(window.ends==((mode==4 || mode==5) ? 1 : 0));
    if(result){
      assert(surface.m_width==2 && surface.m_height==2 && surface.m_stride==8);
      const std::array<unsigned char,16> expected{52,51,50,255,56,55,54,255,12,11,10,255,16,15,14,255};
      assert(std::equal(expected.begin(),expected.end(),surface.m_buffer));
    }else assert(!surface.m_buffer);
  }
}
void testAmlVideo(){
  // Only an unavailable vdin1 capture falls back to amvideocap. A screenshot
  // whose video cannot be captured fails rather than saving the GUI alone.
  using AML_VIDEO_CAPTURE::Result;
  const std::array<unsigned char,16> gui{52,51,50,255,56,55,54,255,12,11,10,255,16,15,14,255};
  const std::array<unsigned char,16> video{90,91,92,255,90,91,92,255,90,91,92,255,90,91,92,255};
  for(int mode=0;mode<5;++mode){
    reset();CScreenshotSurfaceAML surface;
    vdin.result=mode==0 ? Result::OK : mode==1 ? Result::FAILED : Result::UNAVAILABLE;
    if(mode==3)hardware.openResult=-1;
    if(mode==4)hardware.shortRead=true;
    const bool result=surface.Capture();
    assert(result==(mode==0 || mode==2));
    assert(vdin.captures==1 && readbacks==1);
    assert(hardware.opens==(mode>=2 ? 1 : 0));
    assert(!window.plain && !renderSystem.plain);
    if(mode==0)assert(std::equal(video.begin(),video.end(),surface.m_buffer));
    // The GUI read back is opaque here, so the amvideocap video stays under it.
    else if(mode==2)assert(std::equal(gui.begin(),gui.end(),surface.m_buffer) && hardware.reads==1);
    else assert(!surface.m_buffer);
    // A display the GUI's size: the GUI is not scaled.
    assert(scaling.calls==0 && surface.m_width==2 && surface.m_height==2 && surface.m_stride==8);
    if(mode==0)assert(scaling.composed[0]==2 && scaling.composed[1]==2);
  }
  // A GUI smaller than the display (the 1080p GUI of a 4K output): the GUI is
  // scaled up to the display's size and the video composed at it, as on screen;
  // if the GUI cannot be scaled, the screenshot fails.
  for(bool fail:{false,true}){
    reset();CScreenshotSurfaceAML surface;
    vdin.result=Result::OK;vdin.displayWidth=4;vdin.displayHeight=3;scaling.fail=fail;
    const bool result=surface.Capture();
    assert(result==!fail && scaling.calls==1);
    assert(scaling.from[0]==2 && scaling.from[1]==2 && scaling.to[0]==4 && scaling.to[1]==3);
    if(fail){assert(!surface.m_buffer && scaling.composed[0]==0);continue;}
    assert(surface.m_width==4 && surface.m_height==3 && surface.m_stride==16);
    assert(scaling.composed[0]==4 && scaling.composed[1]==3);
    for(int i=0;i<4*3*4;++i)assert(surface.m_buffer[i]==(i%4==3 ? 255 : 90+i%4));
  }
}
int main(){
  testHardware();testRenderers();testScreenshot<CScreenshotSurfaceAML>();testScreenshot<CScreenshotSurfaceGLES>();
  testAmlVideo();
  reset();CScreenshotSurfaceGLES noWindow;CServiceBroker::win=nullptr;assert(!noWindow.Capture());
  reset();CScreenshotSurfaceGLES noGui;CServiceBroker::guiPtr=nullptr;assert(!noGui.Capture());
}
'''

if __name__ == '__main__':
    main()
