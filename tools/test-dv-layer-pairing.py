#!/usr/bin/env python3
"""Replay reordered disc access units through the production demux and AML wrapper.

The recording converter and decoder check the exact inputs to RPU injection
and native check-in. No HEVC, hardware output or display timing is simulated.
"""
import argparse
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PLAYER = ROOT / 'xbmc/cores/VideoPlayer'
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']


def harness():
    owner = PLAYER / 'DVDCodecs/Video/DVDVideoCodecAmlogic'
    cpp = owner.with_suffix('.cpp').read_text()
    header = owner.with_suffix('.h').read_text()
    demux = (PLAYER / 'DVDDemuxers/DVDDemuxFFmpeg.cpp').read_text()
    methods = '\n'.join(function(cpp, signature) for signature in (
        'void CDVDVideoCodecAmlogic::PopLayer()', 'bool CDVDVideoCodecAmlogic::ConvertLayers(',
        'bool CDVDVideoCodecAmlogic::AddData(', 'bool CDVDVideoCodecAmlogic::AddPreparedInput(',
        'void CDVDVideoCodecAmlogic::SetCodecControl('))
    source = FIXTURE.replace('@DEMUX@', function(demux, 'if (stream && m_dvElStream >= 0'))
    for name in ('LayerPacket', 'PendingInput'):
        source = source.replace('@' + name + '@', function(header, 'struct ' + name) + ';')
    return source + methods + TESTS


FIXTURE = r'''
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <list>
#include <memory>
#include <optional>
#include <vector>
constexpr int LOGDEBUG=0, LOGVIDEO=1, LOGINFO=2, LOGERROR=3, STREAM_VIDEO=1;
constexpr int DVD_CODEC_CTRL_DRAIN=1, DVD_CODEC_CTRL_DROP=2, DVD_CODEC_CTRL_END_OF_INPUT=4;
constexpr int DVP_FLAG_DROPPED=1, DV_MODE_ON=1, AV_INPUT_BUFFER_PADDING_SIZE=64;
constexpr int AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL=1;
struct AVPacketSideData {int type; unsigned size; uint8_t* data;};
struct CLog {template <class... Args> static void Log(Args&&...) {}};
namespace KODI::MEMORY {
void* AlignedMalloc(size_t n,size_t align) {void* p=nullptr; assert(!posix_memalign(&p,align,n));return p;}
void AlignedFree(void* p) {free(p);}
}
bool aml_dolby_vision_enabled(){return true;}
int aml_dv_mode(){return 0;}
void aml_dv_set_osd_max(int){}
enum class DOVIELType {TYPE_FEL,TYPE_MEL};
struct DemuxPacket {
  uint8_t* pData; int iSize; double dts,pts; int iStreamId;
  bool isDualStream=false,isELPackage=false;
  double dvPairDts=DVD_NOPTS_VALUE,dvPairPts=DVD_NOPTS_VALUE;
  AVPacketSideData* pSideData=nullptr;int iSideDataElems=0;
};
DemuxPacket layer(uint8_t* data,bool el,double dts,double pts) {
  DemuxPacket packet{data,1,dts,pts,el?1:0};
  auto* pPacket=&packet;
  struct Stream { int type=STREAM_VIDEO; } video;
  auto* stream=&video;
  int m_dvElStream=1;
  @DEMUX@
  assert(packet.isDualStream && packet.isELPackage==el);
  return packet;
}
using CAMLVideoBufferPool=int;
struct CAMLCodec {
  bool pending=false,sourceConverted=false;
  std::vector<double> nativePts,nativeDts;
  std::vector<bool> nativeConverted;
  bool InputEnded(){return false;}
  bool HasPendingInput(){return pending;}
  bool OpenDecoder(){return true;}
  static void SetCaptureSource(CAMLCodec*){}
  bool AddData(uint8_t*,unsigned,double dts,double pts,bool=false){
    if (pending) {pending=false;return false;}
    nativePts.push_back(pts);nativeDts.push_back(dts);nativeConverted.push_back(sourceConverted);return true;
  }
  void SetSourceConverted(){sourceConverted=true;}
  void SetStreamEOF(bool){}
  void SetDrain(bool){}
  void SetInputEnded(){}
};
struct Converter {
  bool ready=true,valid=true,repair=true,hdr10Plus=false;
  int hdr10PlusFrom=-1; // The picture whose HDR10+ replaces the DV metadata.
  uint8_t output=0;
  std::vector<double> rpuPts;
  std::vector<int> pictures;
  void SetMissingElRepair(bool enabled){repair=enabled;}
  bool Convert(uint8_t* bl,int,uint8_t* el,int,double pts){
    assert(!repair && *bl<128 && *el==*bl+128);
    hdr10Plus|=*bl==hdr10PlusFrom;
    pictures.push_back(*bl);rpuPts.push_back(pts);return valid;
  }
  bool Convert(uint8_t* bl,int,double){assert(*bl<128);hdr10Plus|=*bl==hdr10PlusFrom;pictures.push_back(*bl);return true;}
  bool Hdr10PlusConverted(){return hdr10Plus;}
  bool CanStartDecode(){return ready;}
  bool CanStartDecode(uint8_t*,unsigned){return ready;}
  uint8_t* GetConvertBuffer(){return &output;}
  int GetConvertSize(){return 1;}
};
struct CDVDVideoCodecAmlogic {
  @LayerPacket@
  @PendingInput@
  std::list<LayerPacket> m_packages;
  size_t m_packagesBytes=0;
  std::optional<PendingInput> m_pendingInput;
  bool m_has_keyframe=true,m_opened=true,m_inputPauseAllowed=false;
  int m_codecControlFlags=0;
  struct {int iFlags=0;} m_videobuffer;
  struct {bool ptsinvalid=false; int fpsrate=24000,fpsscale=1001;
          DOVIELType dovi_el_type=DOVIELType::TYPE_FEL;} m_hints;
  std::shared_ptr<int> m_videoBufferPool;
  CAMLCodec decoder; CAMLCodec* m_Codec=&decoder;
  Converter converter; Converter* m_bitstream=&converter; Converter* m_bitparser=nullptr;
  void ApplyDynamicDoViSettings(){}
  void FrameRateTracking(uint8_t*,unsigned,double,double){}
  bool ContinueLifecycle(){return true;}
  void ResetDecoder(bool){assert(false);}
  void SetCodecControl(int);
  void PopLayer();
  bool ConvertLayers(const DemuxPacket&,double&,double&);
  bool AddPreparedInput(const DemuxPacket&);
  bool AddData(const DemuxPacket&);
  void feed(int i,bool el,double dts,double pts) {
    uint8_t byte=i+(el?128:0);
    assert(AddData(layer(&byte,el,dts,pts)));
  }
};
'''

TESTS = r'''
int main(){
  // HEVC decode order. Missing either layer must not shift later pairings.
  constexpr int order[]={0,8,4,2,1,3,6,5,7,16,12,10,9,11,14,13,15};
  for(bool elFirst:{false,true}) for(int orphan:{-1,0,3,9}) {
    CDVDVideoCodecAmlogic c;
    std::vector<double> expected;
    for(int i=0;i<17;i++){
      double dts=4199000000.+i*41708;
      double pts=4199000000.+order[i]*41708;
      if(i!=orphan){c.feed(i,elFirst,dts,pts);expected.push_back(pts);}
      c.feed(i,!elFirst,dts,pts);
    }
    assert(c.converter.rpuPts==expected && c.decoder.nativePts==expected);
    assert(c.m_packages.empty() && c.m_packagesBytes==0);
  }
  for(bool elFirst:{false,true}){
    // Playlist 800 starts with three identical DTS values in decode
    // order 2,1,3. Test an orphan in the burst and an older prefix.
    CDVDVideoCodecAmlogic c;
    c.feed(0,elFirst,4199042000.,4199167000.);
    c.feed(2,elFirst,4199083000.,4199083000.);
    c.feed(1,elFirst,4199083000.,4199042000.);
    c.feed(3,elFirst,4199083000.,4199125000.);
    c.feed(1,!elFirst,4199083000.,4199042000.);
    c.feed(3,!elFirst,4199083000.,4199125000.);
    // A previous playitem has left a packet far ahead of the new IDR.
    c.feed(7,elFirst,4259000000.,4259000000.);
    c.feed(4,!elFirst,4199000000.,4199000000.);
    c.feed(4,elFirst,4199000000.,4199000000.);
    assert((c.converter.pictures==std::vector<int>{1,3,4}) && c.m_packages.empty());
  }
  for(bool elFirst:{false,true}){
    CDVDVideoCodecAmlogic c;
    c.m_hints.dovi_el_type=DOVIELType::TYPE_MEL;
    for(int i=0;i<4;i++) c.feed(i,elFirst,i*41708,i*50000);
    // Stale leading units in the waiting burst.
    c.feed(2,!elFirst,2*41708,100000);
    c.feed(3,!elFirst,3*41708,150000);
    assert((c.converter.pictures==std::vector<int>{2,3}));
    // Do not order missing DTS packets by PTS.
    c.feed(4,elFirst,DVD_NOPTS_VALUE,90000);
    c.feed(4,!elFirst,DVD_NOPTS_VALUE,90000);
    assert(c.m_packages.empty() && c.decoder.nativePts.back()==90000);
  }
  {
    CDVDVideoCodecAmlogic c;
    uint8_t b=7,e=135;
    auto bl=layer(&b,false,880000,1100000);
    auto el=layer(&e,true,889999,1100000);
    // Only the BL timeline was corrected by the player after demux.
    bl.dts-=500000;bl.pts-=500000;
    assert(c.AddData(bl) && c.AddData(el));
    assert(c.converter.rpuPts.size()==1 && c.decoder.nativePts.size()==1);
    assert(c.converter.rpuPts.back()==600000 && c.decoder.nativePts.back()==600000);
    assert(c.decoder.nativeDts.back()==380000);
    assert(c.AddData(el) && c.AddData(bl));
    assert(c.decoder.nativePts.size()==2 && c.decoder.nativeDts.back()==380000);
    bl.dts=bl.pts=DVD_NOPTS_VALUE;
    assert(c.AddData(el) && c.AddData(bl));
    assert(c.converter.rpuPts.back()==DVD_NOPTS_VALUE && c.decoder.nativePts.back()==DVD_NOPTS_VALUE);
    c.converter.ready=false;
    assert(c.AddData(bl) && c.AddData(el) && c.m_packages.empty());
    c.converter.ready=true;c.converter.valid=false;
    assert(c.AddData(el) && c.AddData(bl) && c.m_packages.empty());
    assert(c.decoder.nativePts.size()==3);
  }
  for(bool invalid:{false,true}){
    CDVDVideoCodecAmlogic c;
    c.m_opened=false;
    c.m_hints.ptsinvalid=invalid;
    c.feed(1,false,100000,DVD_NOPTS_VALUE);
    c.feed(1,true,100000,200000);
    c.feed(2,true,141708,241708);
    c.feed(2,false,141708,241708);
    assert((c.decoder.nativePts==std::vector<double>{DVD_NOPTS_VALUE,invalid?DVD_NOPTS_VALUE:241708.}));
  }
  {
    CDVDVideoCodecAmlogic c;
    for(int i=0;i<520;i++) c.feed(i%127,true,i*41708,0);
    assert(c.m_packages.size()==512 && c.m_packagesBytes==512);
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN);
    assert(c.m_packages.empty() && !c.m_packagesBytes && c.converter.pictures.empty());
    c.feed(5,false,0,42);
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN | DVD_CODEC_CTRL_END_OF_INPUT);
    assert(c.m_packages.empty() && !c.m_packagesBytes && c.decoder.nativePts.back()==42);
  }
  {
    CDVDVideoCodecAmlogic c;
    std::vector<uint8_t> data(1024*1024,128);
    auto el=layer(data.data(),true,0,0);
    el.iSize=data.size();
    for(int i=0;i<65;i++)assert(c.AddData(el));
    assert(c.m_packages.size()==64 && c.m_packagesBytes==64*data.size());
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN);
  }
  for(bool elFirst:{false,true}) for(int from:{-1,0,2}) {
    // The codec hears of converted HDR10+ before it gets that picture.
    CDVDVideoCodecAmlogic c;
    c.converter.hdr10PlusFrom=from;
    std::vector<bool> expected;
    for(int i=0;i<4;i++){
      c.feed(i,elFirst,i*41708,i*41708);c.feed(i,!elFirst,i*41708,i*41708);
      expected.push_back(from>=0 && i>=from);
    }
    assert(c.decoder.nativeConverted==expected);
    CDVDVideoCodecAmlogic drain;
    drain.converter.hdr10PlusFrom=from;
    drain.feed(2,false,0,42);
    drain.SetCodecControl(DVD_CODEC_CTRL_DRAIN);
    assert(drain.decoder.nativeConverted==std::vector<bool>{from==2});
  }
  {
    // Single-track packets and Matroska block additions bypass the queue.
    CDVDVideoCodecAmlogic c;
    uint8_t b=3,e[9]={};e[8]=131;
    DemuxPacket single{&b,1,44,55,0};
    assert(c.AddData(single) && c.converter.repair);
    AVPacketSideData side{AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL,9,e};
    single.pSideData=&side; single.iSideDataElems=1;
    assert(c.AddData(single) && !c.converter.repair && c.m_packages.empty());
    assert((c.decoder.nativePts==std::vector<double>{55,55}));
  }
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    source = harness()
    cases = [('DV layer pairing', '', '')]
    if args.negative_controls:
        cases += [
            ('blind alternation', '> tolerance)', '> tolerance + 1e9)'),
            ('ignore corrected base PTS', 'pts = partner.pts;', 'pts = packet.pts;'),
            ('ignore equal DTS ties', 'm_packages.size() > 1', 'false'),
            ('latch missing first BL timestamp', '!pending.dualLayer && pending.pts', 'pending.pts'),
            ('retain stale playitem', 'staleLead = 2 *', 'staleLead = 120 *'),
            ('order by player timestamps', 'pairDts = packet.dvPairDts;', 'pairDts = packet.dts;'),
            ('retain rejected packet', 'if (!converted)', 'if (false)'),
            ('conversion not passed on', 'if (m_bitstream->Hdr10PlusConverted())', 'if (false)'),
            ('drained conversion not passed on', 'm_Codec->SetSourceConverted();\n          m_Codec->AddData',
             '(void)0;\n          m_Codec->AddData'),
            ('unbounded queue', 'maxBytes = 64 *', 'maxBytes = 128 *'),
        ]
    with tempfile.TemporaryDirectory(prefix='dv-pair-') as tmp:
        path = Path(tmp) / 'pair.cpp'
        for name, old, new in cases:
            assert old in source
            path.write_text(source.replace(old, new, 1))
            subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-I', str(ROOT / 'xbmc'), '-fsanitize=address,undefined', '-fno-pie',
                            '-no-pie', str(path), '-o', str(path.with_suffix(''))], check=True)
            result = subprocess.run([str(path.with_suffix(''))], capture_output=True, timeout=15)
            if old:
                assert result.returncode and b'Assertion' in result.stderr, (name, result.stderr)
                print('REJECTED', name)
            else:
                assert result.returncode == 0, result.stderr.decode()
                print('PASS', name)


if __name__ == '__main__':
    main()
