#!/usr/bin/env python3
"""Exercise HEVC dual-layer packet ordering with recorded RPU writes and in-memory AVIO."""
from pathlib import Path
import subprocess
import tempfile

CPP = (Path(__file__).resolve().parents[1] / "xbmc/utils/BitstreamConverter.cpp").read_text()


def function(signature):
    begin = CPP.index(signature)
    return CPP[begin:CPP.index("\n}", begin) + 2] + "\n"


source = r"""
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

using Bytes = std::vector<uint8_t>;
using AVIOContext = Bytes;
int avio_open_dyn_buf(AVIOContext** p) { *p = new Bytes; return 0; }
void avio_wb32(AVIOContext* p, uint32_t n) {
  for (int i=24; i>=0; i-=8) p->push_back(n >> i);
}
void avio_write(AVIOContext* p, const uint8_t* src, int n) { p->insert(p->end(),src,src+n); }
void avio_close_dyn_buf(AVIOContext* p, uint8_t** dst) {
  *dst = static_cast<uint8_t*>(malloc(p->size()));
  memcpy(*dst,p->data(),p->size());
  delete p;
}
uint32_t AV_RB32(const uint8_t* p) { return p[0]*0x1000000u + p[1]*65536u + p[2]*256u + p[3]; }
#define av_realloc realloc
#define av_free free
#define LOGVIDEO 0
#define LOGDEBUG 0
struct CLog { static void Log(...) {} };
struct Hdr10PlusMetadata {};
enum class DOVIMode { MODE_NONE };
"""
source += CPP[CPP.index('enum {\n  AVC_NAL_SLICE'):CPP.index('enum {\n  SEI_BUFFERING')]
source += function("static const uint8_t* avc_find_startcode_internal(")
source += function("static const uint8_t* avc_find_startcode(")
source += r"""
struct CBitstreamConverter {
  bool m_convert_bitstream=false, m_is_dt_dl=false, m_first_frame=true, m_combine=false;
  bool m_removeDovi=false, m_lastHdr10PlusMetaValid=false;
  DOVIMode m_convert_dovi=DOVIMode::MODE_NONE;
  uint8_t *m_convertBuffer=nullptr, *m_inputBuffer=nullptr;
  int m_inputSize=0, m_convertSize=0;
  struct {struct {bool bl_present_flag=false, el_present_flag=false;} dovi;} m_hints;
  Hdr10PlusMetadata m_lastHdr10PlusMeta;
  ~CBitstreamConverter(){free(m_convertBuffer);}
  bool Convert(uint8_t*,int,uint8_t*,int,double);
  static int avc_parse_nal_units(AVIOContext*,const uint8_t*,int);
  void BitstreamAllocAndCopy(uint8_t**,uint32_t*,const uint8_t*,uint32_t,uint8_t);
  void ProcessDoViRpuWrap(uint8_t* p,int n,uint8_t** out,uint32_t& off,double) {
    BitstreamAllocAndCopy(out,&off,p,n,62);
  }
  void ProcessSeiPrefixWrap(uint8_t*,int,uint8_t**,uint32_t&,Hdr10PlusMetadata&,bool&) {assert(false);}
  void AddDoViRpuNaluWrap(Hdr10PlusMetadata&,uint8_t**,uint32_t&,double) {assert(false);}
};
"""
source += function('int CBitstreamConverter::avc_parse_nal_units(')
source += function('void CBitstreamConverter::BitstreamAllocAndCopy(uint8_t** poutbuf,\n                                                uint32_t*')
source += function('bool CBitstreamConverter::Convert(uint8_t *pData_bl')
source += r"""
Bytes packet(const Bytes& types, bool lengths) {
  Bytes bytes;
  for (uint8_t type : types) {
    if (lengths) avio_wb32(&bytes,3);
    else bytes.insert(bytes.end(),{0,0,0,1});
    bytes.insert(bytes.end(),{uint8_t(type<<1),1,0x80});
  }
  return bytes;
}
int main() {
  for (bool lengths : {false,true}) {
    CBitstreamConverter c;
    c.m_convert_bitstream=lengths;
    auto check=[&](Bytes base, Bytes expected) {
      auto bl=packet(base,lengths), el=packet({1,62},lengths);
      assert(c.Convert(bl.data(),bl.size(),el.data(),el.size(),0));
      Bytes actual;
      CBitstreamConverter::avc_parse_nal_units(&actual,c.m_convertBuffer,c.m_convertSize);
      Bytes wanted;
      for (auto type:expected) {
        if (type==63) {
          avio_wb32(&wanted,5);
          wanted.insert(wanted.end(),{126,1,2,1,0x80});
        } else {
          auto nal=packet({type},true);
          wanted.insert(wanted.end(),nal.begin(),nal.end());
        }
      }
      assert(actual==wanted);
    };
    check({19,36},{19,63,62,36});
    check({19,36,37},{19,63,62,36,37});
    check({36,19},{36,19,63,62});
    check({10,19,37},{10,19,63,62,37});
    check({19},{19,63,62});
    c.m_removeDovi=true;
    check({19,36,37},{19,36,37});
  }
}
"""
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / "order.cpp"
    path.write_text(source)
    binary = path.with_suffix("")
    subprocess.run(["g++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-no-pie",
                    path, "-o", binary], check=True)
    subprocess.run([binary], check=True)
print("Dual-layer HEVC EOS order, Annex B and length-prefixed input: PASS")
