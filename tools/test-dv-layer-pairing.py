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
        'void CDVDVideoCodecAmlogic::PopLayer(', 'bool CDVDVideoCodecAmlogic::SubmitLayer(',
        'bool CDVDVideoCodecAmlogic::SubmitBase(', 'bool CDVDVideoCodecAmlogic::AddLayer(',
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
constexpr int LOGWARNING=3, LOGDEBUG=0, LOGVIDEO=1, LOGINFO=2, LOGERROR=3, STREAM_VIDEO=1;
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
  bool pending=false,sourceConverted=false,ended=false,draining=false;
  int reject=0, opens=0;
  bool admit=true;
  std::vector<double> nativePts,nativeDts;
  std::vector<bool> nativeConverted;
  bool InputEnded(){return false;}
  bool HasPendingInput(){return pending;}
  bool OpenDecoder(){++opens;return admit;}
  static void SetCaptureSource(CAMLCodec*){}
  bool AddData(uint8_t* data,unsigned,double dts,double pts,bool=false){
    assert(!ended && *data<128);
    if(reject){--reject;return false;}
    if (pending) {pending=false;return false;}
    nativePts.push_back(pts);nativeDts.push_back(dts);nativeConverted.push_back(sourceConverted);return true;
  }
  void SetSourceConverted(){sourceConverted=true;}
  void SetStreamEOF(bool){}
  void SetDrain(bool enabled){draining=enabled;}
  void SetInputEnded(){ended=true;}
  bool DVOpened() const {return true;}
};
void aml_dv_codec_pending(bool){}
struct Converter {
  bool ready=true,valid=true,repair=true,hdr10Plus=false;
  int hdr10PlusFrom=-1; // The picture whose HDR10+ replaces the DV metadata.
  uint8_t output=0;uint8_t* borrowed=nullptr;
  std::vector<double> rpuPts;
  std::vector<int> pictures,baseOnly;
  void SetMissingElRepair(bool enabled){repair=enabled;}
  bool Convert(uint8_t* bl,int,uint8_t* el,int,double pts){
    assert(!repair && *bl<128 && *el==*bl+128);
    hdr10Plus|=*bl==hdr10PlusFrom;
    if(!valid)return false;
    borrowed=nullptr;output=*bl; pictures.push_back(*bl);rpuPts.push_back(pts);return true;
  }
  bool Convert(uint8_t* bl,int,double){
    assert(*bl<128);hdr10Plus|=*bl==hdr10PlusFrom;
    borrowed=bl; pictures.push_back(*bl);baseOnly.push_back(*bl);return true;
  }
  bool Hdr10PlusConverted(){return hdr10Plus;}
  bool CanStartDecode(){return ready;}
  bool CanStartDecode(uint8_t*,unsigned){return ready;}
  uint8_t* GetConvertBuffer(){return borrowed?borrowed:&output;}
  int GetConvertSize(){return 1;}
};
struct CDVDVideoCodecAmlogic {
  @LayerPacket@
  @PendingInput@
  std::list<LayerPacket> m_baseLayers,m_enhancements;
  double m_layerDtsOffset=0;
  size_t m_packagesBytes=0;
  std::optional<PendingInput> m_pendingInput;
  bool m_has_keyframe=true,m_opened=true,m_inputPauseAllowed=false;
  bool m_dvCodecPending=false;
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
  void PopLayer(bool);
  bool AddLayer(const DemuxPacket&);
  bool SubmitBase(const DemuxPacket* = nullptr);
  bool SubmitLayer(const DemuxPacket*,double,double,bool);
  bool AddPreparedInput(const DemuxPacket*);
  bool empty()const{return m_baseLayers.empty() && m_enhancements.empty() && !m_packagesBytes;}
  bool AddData(const DemuxPacket&);
  void feed(int i,bool el,double dts,double pts) {
    uint8_t byte=i+(el?128:0);
    assert(AddData(layer(&byte,el,dts,pts)));
  }
};
'''

TESTS = r'''
int main(){
  // Changing the EL decode lead must not change the BL clock. The very
  // first pair and each subsequent pair are submitted on the second call.
  constexpr double step=41708;
  for(bool elFirst:{false,true}) for(double offset:{0.,10000.,11000.,-11000.,step,-step})
    for(int missing:{0,1,2,3}) for(int gap:{-1,3}){
      CDVDVideoCodecAmlogic c;
      c.m_opened=false;
      std::vector<double> expectedPts,expectedDts;
      constexpr int display[]={0,8,4,2,1,3,6,5,7,10,9,11};
      for(int i=0;i<12;i++){
        double dts=1000000+step*i,pts=1000000+step*display[i];
        double blDts=(missing&1)?DVD_NOPTS_VALUE:dts;
        double elDts=(missing&2)?DVD_NOPTS_VALUE:dts+offset;
        expectedPts.push_back(pts);expectedDts.push_back(blDts);
        if(elFirst && i!=gap)c.feed(i,true,elDts,pts);
        c.feed(i,false,blDts,pts);
        if(!elFirst && i!=gap)c.feed(i,true,elDts,pts);
        if(i!=gap) {
          assert(c.decoder.opens==1 && c.decoder.nativePts==expectedPts);
          assert(c.decoder.nativeDts==expectedDts);
        }
      }
      assert(c.empty() && c.converter.rpuPts.size()==(gap<0?12:11));
      assert(c.converter.baseOnly==(gap<0?std::vector<int>{}:std::vector<int>{gap}));
    }
  for(bool elFirst:{false,true}){
    // Separate PIDs can deliver an entire burst first. No speculative BL-only output.
    CDVDVideoCodecAmlogic c;
    for(int i=0;i<48;i++)c.feed(i,elFirst,step*i,step*i);
    assert(c.decoder.nativePts.empty());
    for(int i=0;i<48;i++){
      c.feed(i,!elFirst,step*i,step*i);
      assert(c.decoder.nativePts.size()==size_t(i+1));
    }
    assert(c.empty() && c.converter.baseOnly.empty());
  }
  for(bool elFirst:{false,true}){
    // One missing enhancement packet. Rejection must preserve the BL conversion,
    // the incoming partner, and the original player-adjusted BL timestamps.
    CDVDVideoCodecAmlogic c;
    uint8_t bytes[]={1,2,130};
    auto gap=layer(bytes,false,step,step);
    auto bl=layer(bytes+1,false,step*2,step*2);
    auto el=layer(bytes+2,true,step*2,step*2);
    gap.pts=400;gap.dts=300;bl.pts=500;bl.dts=450;
    assert(c.AddData(gap));
    assert(c.AddData(elFirst?el:bl));
    auto& trigger=elFirst?bl:el;
    c.decoder.reject=2;
    assert(!c.AddData(trigger));
    assert(!c.AddData(trigger));
    assert(c.AddData(trigger));
    assert((c.decoder.nativePts==std::vector<double>{400,500}));
    assert((c.decoder.nativeDts==std::vector<double>{300,450}));
    assert((c.converter.pictures==std::vector<int>{1,2}) && c.empty());
  }
  for(int tail:{3,520,65}){
    CDVDVideoCodecAmlogic c;
    c.feed(0,false,0,0);c.feed(0,true,0,0);
    std::vector<uint8_t> bytes(tail==65?1024*1024:1);
    std::vector<double> expected{0};
    for(int i=1;i<=tail;i++){
      bytes[0]=i%127;
      auto bl=layer(bytes.data(),false,i*step,i*step);
      bl.iSize=bytes.size();expected.push_back(bl.pts);
      if(i==513 || (tail==65 && i==65)){
        c.decoder.reject=1;
        assert(!c.AddData(bl));
      }
      assert(c.AddData(bl));
      assert(c.m_baseLayers.size()<=512 && c.m_packagesBytes<=64*1024*1024);
    }
    assert(c.decoder.nativePts.size()==size_t(tail==3?1:tail==520?9:2));
    c.decoder.reject=1;
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN|DVD_CODEC_CTRL_END_OF_INPUT);
    assert(!c.decoder.ended && !c.decoder.draining && c.m_pendingInput);
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN|DVD_CODEC_CTRL_END_OF_INPUT);
    assert(c.decoder.ended && c.empty() && !c.m_pendingInput);
    assert(c.decoder.nativePts==expected && c.decoder.nativeDts==expected);
    assert(c.converter.baseOnly.size()==size_t(tail));
  }
  for(bool elFirst:{false,true}){
    // A PTS-confirmed DTS shift carries through an EL gap even when PTS
    // temporarily disappears. It must not move the BL check-in clock.
    CDVDVideoCodecAmlogic c;
    for(int i=0;i<6;i++){
      double pts=i==3?DVD_NOPTS_VALUE:i*step;
      if(elFirst && i!=2)c.feed(i,true,step*(i+1),pts);
      c.feed(i,false,step*i,pts);
      if(!elFirst && i!=2)c.feed(i,true,step*(i+1),pts);
    }
    assert(c.empty() && c.converter.baseOnly==std::vector<int>{2});
    assert(c.decoder.nativePts[3]==DVD_NOPTS_VALUE && c.decoder.nativeDts[3]==3*step);
    // Genuine DTS matches with differing PTS must still start immediately.
    CDVDVideoCodecAmlogic aligned;
    aligned.feed(0,elFirst,0,100000);
    aligned.feed(0,!elFirst,0,141708);
    assert(aligned.empty() && aligned.decoder.nativePts.size()==1);
  }
  for(bool elFirst:{false,true}){
    // Converter rejects the pair. Preserve the BL and pin its output
    // through backpressure regardless of which layer arrived first.
    CDVDVideoCodecAmlogic c;
    uint8_t bytes[]={7,135};
    auto bl=layer(bytes,false,111,222),el=layer(bytes+1,true,111,222);
    assert(c.AddData(elFirst?el:bl));
    c.converter.valid=false;c.decoder.reject=1;
    auto& trigger=elFirst?bl:el;
    assert(!c.AddData(trigger));assert(c.AddData(trigger));
    assert(c.empty() && c.converter.baseOnly==std::vector<int>{7});
    assert(c.decoder.nativePts==std::vector<double>{222});
  }
  {
    // No partner ever arrived. Opening and then writing the borrowed BL
    // buffer both block once. Only the successful write may release it.
    CDVDVideoCodecAmlogic c;
    c.m_opened=false;c.decoder.admit=false;
    c.feed(1,false,step,step);
    const int flags=DVD_CODEC_CTRL_DRAIN|DVD_CODEC_CTRL_END_OF_INPUT;
    c.SetCodecControl(flags);
    assert(!c.decoder.ended && c.m_pendingInput && c.decoder.nativePts.empty());
    c.decoder.admit=true;c.decoder.reject=1;
    c.SetCodecControl(flags);
    assert(!c.decoder.ended && c.m_pendingInput && c.decoder.nativePts.empty());
    c.SetCodecControl(flags);
    assert(c.empty() && c.decoder.ended && c.decoder.nativePts==std::vector<double>{step});
    assert(c.converter.pictures==std::vector<int>{1});
  }
  {
    // Without any usable timestamps preserve FIFO and do not invent a clock.
    CDVDVideoCodecAmlogic c;
    for(int i=0;i<4;i++)c.feed(i,false,DVD_NOPTS_VALUE,DVD_NOPTS_VALUE);
    for(int i=0;i<4;i++)c.feed(i,true,DVD_NOPTS_VALUE,DVD_NOPTS_VALUE);
    assert(c.empty() && c.decoder.nativePts==std::vector<double>(4,DVD_NOPTS_VALUE));
  }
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
    assert(c.converter.rpuPts==expected);
    if(elFirst && orphan>=0) expected.insert(expected.begin()+orphan,4199000000.+order[orphan]*41708);
    assert(c.decoder.nativePts==expected);
    assert(c.empty() && c.m_packagesBytes==0);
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
    const auto expected=elFirst?std::vector<int>{1,3,4}:std::vector<int>{0,2,1,3,4};
    assert(c.converter.pictures==expected && c.empty());
  }
  for(bool elFirst:{false,true}){
    CDVDVideoCodecAmlogic c;
    c.m_hints.dovi_el_type=DOVIELType::TYPE_MEL;
    for(int i=0;i<4;i++) c.feed(i,elFirst,i*41708,i*50000);
    // Stale leading units in the waiting burst.
    c.feed(2,!elFirst,2*41708,100000);
    c.feed(3,!elFirst,3*41708,150000);
    assert(c.converter.pictures==(elFirst?std::vector<int>{2,3}:std::vector<int>{0,1,2,3}));
    // Do not order missing DTS packets by PTS.
    c.feed(4,elFirst,DVD_NOPTS_VALUE,90000);
    c.feed(4,!elFirst,DVD_NOPTS_VALUE,90000);
    assert(c.empty() && c.decoder.nativePts.back()==90000);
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
    assert(c.AddData(bl) && c.AddData(el) && c.empty());
    c.converter.ready=true;c.converter.valid=false;
    assert(c.AddData(el) && c.AddData(bl) && c.empty());
    assert(c.decoder.nativePts.size()==4 && c.converter.baseOnly==std::vector<int>{7});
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
    assert(c.m_enhancements.size()==512 && c.m_packagesBytes==512);
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN);
    assert(c.empty() && !c.m_packagesBytes && c.converter.pictures.empty());
    c.feed(5,false,0,42);
    c.SetCodecControl(DVD_CODEC_CTRL_DRAIN | DVD_CODEC_CTRL_END_OF_INPUT);
    assert(c.empty() && !c.m_packagesBytes && c.decoder.nativePts.back()==42);
  }
  {
    CDVDVideoCodecAmlogic c;
    std::vector<uint8_t> data(1024*1024,128);
    auto el=layer(data.data(),true,0,0);
    el.iSize=data.size();
    for(int i=0;i<65;i++)assert(c.AddData(el));
    assert(c.m_enhancements.size()==64 && c.m_packagesBytes==64*data.size());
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
    assert(c.AddData(single) && !c.converter.repair && c.empty());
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
            ('ignore corrected base PTS', 'el ? partner->pts : packet.pts', 'packet.pts'),
            ('ignore equal DTS ties', 'partner = it;\n      if (timed)', 'partner = other.begin();\n      if (timed)'),
            ('latch missing first BL timestamp', 'packet && !packet->isDualStream && pending.pts', 'pending.pts'),
            ('retain stale playitem', 'staleLead = 2 *', 'staleLead = 120 *'),
            ('order by player timestamps', 'dts = packet.dvPairDts;', 'dts = packet.dts;'),
            ('discard unpaired BL', 'return SubmitLayer(packet, dts, pts, queued);', '(void)dts; if (queued) PopLayer(false);\n  return true;'),
            ('conversion not passed on', 'if (m_bitstream->Hdr10PlusConverted())', 'if (false)'),
            ('unbounded queue', 'maxBytes = 64 *', 'maxBytes = 128 *'),
            ('lose pending tail', 'if (!SubmitBase())\n          return;', 'if (!SubmitBase()) { m_pendingInput.reset(); PopLayer(false); return; }'),
            ('ignore DTS offset', 'maxDecodeOffset = DVD_MSEC_TO_TIME(250)', 'maxDecodeOffset = tolerance'),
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
