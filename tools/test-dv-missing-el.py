#!/usr/bin/env python3
"""CE #159. Exercise the converter's packet walk and output with no decoder or I/O.

For actual RPU conversion also pass --include (containing libdovi/rpu_parser.h),
--library (host libdovi) and --samples (dovi_tool assets/tests). The default
run stubs the RPU writer and checks packet classification and Annex B delivery.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CPP = (ROOT / 'xbmc/utils/BitstreamConverter.cpp').read_text()
HEADER = (ROOT / 'xbmc/utils/BitstreamConverter.h').read_text()


def function(signature):
    start = CPP.index(signature)
    return CPP[start:CPP.index('\n}', start) + 2] + '\n'


def harness(real):
    source = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>
using Bytes = std::vector<uint8_t>;
enum { AV_CODEC_ID_H264, AV_CODEC_ID_HEVC, LOGDEBUG, LOGINFO };
enum class StreamHdrType { HDR_TYPE_DOLBYVISION, HDR_TYPE_HDR10PLUS, HDR_TYPE_HDR10 };
struct CLog { template<class... T> static void Log(T...) {} };
enum DOVIELType { TYPE_FEL, TYPE_MEL };
struct Hdr10PlusMetadata {};
struct Hints {
  StreamHdrType hdrType = StreamHdrType::HDR_TYPE_DOLBYVISION;
  DOVIELType dovi_el_type = TYPE_FEL;
  int dovi = 7;
  bool is_dual_track = false;
};
struct DOVIFrameMetadata { double pts; };
struct DOVIStreamMetadata { std::string meta_version; };
struct Cache {
  double pts = 0;
  void SetVideoDoViFrameMetadata(DOVIFrameMetadata frame) { pts = frame.pts; }
  DOVIStreamMetadata GetVideoDoViStreamMetadata() { return {}; }
  void SetVideoDoViStreamMetadata(DOVIStreamMetadata) {}
};
bool has_sei_recovery_point(const uint8_t*, const uint8_t*) { return false; }
#define av_realloc realloc
#define av_free free
#define AV_WB32(p,v) do { memset(p,0,3); (p)[3]=v; } while (0)
'''
    source += CPP[CPP.index('enum {\n  AVC_NAL_SLICE'):CPP.index('enum {\n  SEI_BUFFERING')]
    source += HEADER[HEADER.index('enum DOVIMode :'):HEADER.index('};', HEADER.index('enum DOVICMv40Mode :'))+2]
    source += '\n' + function('static bool PictureWithoutEl(')
    if real:
        source += r'''
#define HAVE_LIBDOVI
extern "C" {
#include <libdovi/rpu_parser.h>
}
namespace StringUtils {bool EqualsNoCase(const char* x,const char* y) {return strcasecmp(x,y)==0;}}
int max_pq_to_nits(int v) { return v; }
// Compare repair output before trailer injection. test-aml-lifecycle exercises the writer.
bool AppendPtsToDoviRpuNalu(Bytes&, double) { return false; }
template<class... T> void ConvertDoVi(T...) { assert(false); }
template<class... T>
void PopulateDoviRpuInfo(DoviRpuOpaque*,bool,DOVIELType&,int,double pts,Cache& cache,
                         bool,DOVIFrameMetadata* frame,T...) { frame->pts = cache.pts = pts; }
'''
        for name in ['bool CachedRpuInputMatches(', 'inline bool HasL2Trim100Nits(', 'inline bool AppendCMv40(', 'inline bool StripCMv40(']:
            source += function(name)
    source += r'''
struct CBitstreamConverter {
  struct { uint8_t length_size=4, first_idr=1, idr_sps_pps_seen=0;
           uint8_t* sps_pps_data=nullptr; uint32_t size=0; } m_sps_pps_context;
  int m_codec = AV_CODEC_ID_HEVC;
  bool m_start_decode = true, m_first_frame = true, m_is_dt_dl = false;
  bool m_removeDovi = false, m_repairMissingEl = true, m_cachedMissingEl = false;
  bool m_lastHdr10PlusMetaValid = false, m_strip_cmv40 = false, m_l5_override_active = false;
  bool m_convert_hdr10_static_rpu = false, m_hdr10_static_rpu_active = false;
  bool m_hdr10plus_dropped_for_static = false, m_static_trim_keeps_cmv29 = false;
  int m_l5_override_top=0, m_l5_override_bottom=0, m_l5_override_left=0, m_l5_override_right=0;
  int m_smart_display_nits=0, m_smart_threshold_pct=20, m_cmv40_auto_trigger=0;
  DOVIMode m_convert_dovi = MODE_NONE;
  DOVICMv40Mode m_append_cmv40 = CMV40_NONE, m_smart_last_effective = CMV40_SMART;
  Hdr10PlusMetadata m_lastHdr10PlusMeta;
  Hints m_hints;
  Cache m_dataCacheCore;
  DOVIFrameMetadata m_cached_dovi_frame_metadata{};
  Bytes m_cached_dovi_rpu_in_nal, m_cached_dovi_rpu_out_nal;
  bool IsIDR(uint8_t);
  bool IsSlice(uint8_t);
  bool BitstreamConvert(uint8_t*,int,uint8_t**,int*,double);
  void BitstreamAllocAndCopy(uint8_t**,int*,const uint8_t*,uint32_t,const uint8_t*,uint32_t,uint8_t);
  void ProcessDoViRpu(uint8_t*,int32_t,uint8_t**,int*,double,bool);
  template<class... T> void ProcessSeiPrefix(T...) {assert(false);}
  template<class... T> void AddDoViRpuNalu(T...) {assert(false);}
  template<class... T> void AddStaticDoViRpuNalu(T...) {assert(false);}
};
'''
    for name in ['bool CBitstreamConverter::IsIDR(', 'bool CBitstreamConverter::IsSlice(',
                 'void CBitstreamConverter::BitstreamAllocAndCopy(', 'bool CBitstreamConverter::BitstreamConvert(']:
        source += function(name)
    if real:
        source += function('void CBitstreamConverter::ProcessDoViRpu(')
    else:
        source += r'''
void CBitstreamConverter::ProcessDoViRpu(uint8_t* p,int32_t n,uint8_t** out,int* size,
                                        double pts,bool missing) {
  m_dataCacheCore.pts = pts;
  if (missing) p[n-1] = 2;
  BitstreamAllocAndCopy(out,size,nullptr,0,p,n,62);
}
'''
    return source + TESTS


TESTS = r'''
Bytes packet(const std::vector<Bytes>& units, int width=4) {
  Bytes out;
  for (const auto& unit : units) {
    for (int i=width-1; i>=0; --i) out.push_back(unit.size() >> (8*i));
    out.insert(out.end(),unit.begin(),unit.end());
  }
  return out;
}
Bytes convert(CBitstreamConverter& c, std::vector<Bytes> units, double pts=42) {
  Bytes data = packet(units);
  uint8_t* out = nullptr;
  int size = 0;
  assert(c.BitstreamConvert(data.data(),data.size(),&out,&size,pts));
  assert(size && out && c.m_convert_dovi==MODE_NONE && c.m_hints.dovi_el_type==TYPE_FEL);
  Bytes result(out,out+size);
  free(out);
  return result;
}
#ifdef HAVE_LIBDOVI
Bytes sample(std::string path) {
  std::ifstream f(path,std::ios::binary);
  Bytes bytes(std::istreambuf_iterator<char>(f),{});
  assert(bytes.size()>6 && bytes[3]==1);
  bytes.erase(bytes.begin(),bytes.begin()+2);
  bytes[0]=0x7c; bytes[1]=1;
  return bytes;
}
#endif
int main(int argc, char** argv) {
#ifdef HAVE_LIBDOVI
  assert(argc==2);
  const std::string dir=argv[1];
  const Bytes fel=sample(dir+"/fel_orig.bin"), mel=sample(dir+"/fel_to_mel.bin");
#else
  (void)argc; (void)argv;
  const Bytes fel{124,1,1}, mel{124,1,2};
#endif
  const Bytes bl{38,1,0x80,0x51}, el{126,1,0x55}, sps{66,1,0x99};
  auto check=[](Bytes data,bool expected,int width=4) {
    assert(PictureWithoutEl(data.data(),data.size(),width)==expected);
  };
  for(int width:{1,2,3,4}) {
    const Bytes r{124,1,1};
    check(packet({bl,r},width),true,width);
    check(packet({bl,r,el},width),false,width);
  }
  for(auto units:std::vector<std::vector<Bytes>>{{bl},{fel},{bl,bl,fel},{bl,fel,fel},
         {{38,1,0},fel},{{38,0,128},fel},{{38,9,128},fel},{{38,1},fel},{{166,1,128},fel}})
    check(packet(units),false);
  auto truncated=packet({bl,fel});
  truncated.pop_back(); check(truncated,false);
  auto tail=packet({bl,fel}); tail.push_back(0); check(tail,false);
  check({255,255,255,255},false);
  check(packet({bl,{38,1,1},fel}),true);
  std::vector<Bytes> many(128,sps);
  many.push_back(bl); many.push_back(fel);
  check(packet(many),false);
  for(uint8_t type:{1,19,20,21}) {
    Bytes picture=bl; picture[0]=type<<1;
    for(bool prefix:{false,true}) {
      CBitstreamConverter c, reference;
      reference.m_repairMissingEl=false;
      auto order=[&](Bytes r) {return prefix?std::vector<Bytes>{r,picture}:std::vector<Bytes>{picture,r};};
      assert(convert(c,order(fel))==convert(reference,order(mel)));
      assert(convert(c,order(fel),47)==convert(reference,order(mel)));
      assert(c.m_dataCacheCore.pts==47);
    }
  }
  for(bool early:{false,true}) {
    auto intact=early?std::vector<Bytes>{bl,el,fel}:std::vector<Bytes>{bl,fel,el};
    for(bool delayed:{false,true}) {
      CBitstreamConverter c, reference;
      reference.m_repairMissingEl=false;
      if(delayed) {
        assert(convert(c,{sps})==convert(reference,{sps}));
        assert(convert(c,{bl,fel})==convert(reference,{bl,mel}));
      }
      const auto output=convert(c,intact);
      assert(output==convert(reference,intact));
      // Check the bytes independently of the unmodified converter path too.
      Bytes expected{0,0,0,1};
      expected.insert(expected.end(),bl.begin(),bl.end());
      for (const auto& nal : {intact[1],intact[2]}) {
        if (nal==fel) expected.push_back(0);
        expected.insert(expected.end(),{0,0,1});
        expected.insert(expected.end(),nal.begin(),nal.end());
      }
      assert(output==expected);
      assert(!c.m_repairMissingEl);
      assert(convert(c,{bl,fel})==convert(reference,{bl,fel}));
    }
  }
  CBitstreamConverter c, reference;
  reference.m_repairMissingEl=false;
  assert(convert(c,{bl,fel})==convert(reference,{bl,mel}));
  // The decoder vetoes repair when side data appears, even on a cache hit.
  c.m_repairMissingEl=false;
  assert(convert(c,{bl,fel})==convert(reference,{bl,fel}));
  c.m_repairMissingEl=true;
  c.m_removeDovi=true;
  assert(convert(c,{bl,fel})==convert(reference,{bl}));
  c.m_removeDovi=false;
  c.m_hints.hdrType=StreamHdrType::HDR_TYPE_HDR10PLUS;
  assert(convert(c,{bl,fel})==convert(reference,{bl,fel}));
  c.m_hints.hdrType=StreamHdrType::HDR_TYPE_DOLBYVISION;
  c.m_is_dt_dl=true;
  assert(convert(c,{bl,fel})==convert(reference,{bl,fel}));
#ifdef HAVE_LIBDOVI
  c.m_is_dt_dl=false;
  for(auto file:{"mel_orig.bin","profile5.bin","profile8.bin"}) {
    auto r=sample(dir+"/"+file);
    assert(convert(c,{bl,r})==convert(reference,{bl,r}));
  }
  auto bad=fel;bad.back()^=0x44;
  assert(convert(c,{bl,bad})==convert(reference,{bl,bad}));
  c.m_append_cmv40=CMV40_ALWAYS;
  auto result=convert(c,{bl,fel});
  const size_t start=4+bl.size()+4;
  auto* opaque=dovi_parse_unspec62_nalu(result.data()+start,result.size()-start);
  auto* header=dovi_rpu_get_header(opaque);
  auto* dm=dovi_rpu_get_vdr_dm_data(opaque);
  assert(header && header->el_type && std::string(header->el_type)=="MEL");
  assert(dm && dm->dm_data.level254);
  dovi_rpu_free_header(header);dovi_rpu_free_vdr_dm_data(dm);dovi_rpu_free(opaque);
  std::cout<<"libdovi serialized RPU checks passed\n";
#endif
  std::cout<<"CE #159 packet, PTS and EL preservation checks passed\n";
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('include', 'library', 'samples'):
        parser.add_argument('--' + name, type=Path)
    args = parser.parse_args()
    real = all(vars(args).values())
    if not real and any(vars(args).values()):
        parser.error('specify --include, --library and --samples together')
    codec = (ROOT / 'xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAmlogic.cpp').read_text()
    assert re.search(r'else if \(!m_hints.is_dual_track && m_hints.dovi.bl_present_flag &&\s*'
                     r'm_hints.dovi.rpu_present_flag\)\s*m_bitstream->SetMissingElRepair\(true\)', codec)
    assert re.search(r'if \(packet.isDualStream\)\s*m_bitstream->SetMissingElRepair\(false\)', codec)
    side = codec.index('sd[i].type == AV_PKT_DATA_MATROSKA_BLOCKADDITIONAL')
    assert codec.index('SetMissingElRepair(false)', side) < codec.index('m_bitstream->Convert(', side)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'test.cpp'
        path.write_text(harness(real))
        exe = path.with_suffix('')
        flags = ['-I', args.include, args.library, '-ldl', '-pthread'] if real else []
        subprocess.run(['g++','-std=c++17','-O1','-Wall','-Wextra','-Werror','-no-pie',
                        '-fsanitize=address,undefined',path,*flags,'-o',exe],check=True)
        subprocess.run([exe, args.samples] if real else [exe],check=True)


if __name__ == '__main__':
    main()
