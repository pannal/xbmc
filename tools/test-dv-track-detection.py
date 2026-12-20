#!/usr/bin/env python3
"""Exercise the production demux pairing decision with controlled stream records.

The device tests cover real FFmpeg records, RPUs and packet delivery. Here the
probe result is an input, so it can also expire independently of a stream map.
"""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
function = runpy.run_path(str(ROOT / 'tools/test-render-slot-publication.py'))['function']
source = (ROOT / 'xbmc/cores/VideoPlayer/DVDDemuxers/DVDDemuxFFmpeg.cpp').read_text()

FIXTURE = r'''
#include <cassert>
#include <map>
#include <string>

constexpr int AV_CODEC_ID_HEVC=1, STREAM_VIDEO=2, AV_DISPOSITION_ATTACHED_PIC=4;
constexpr int DVDSTREAM_TYPE_BLURAY=3;
enum class StreamHdrType { HDR_TYPE_HDR10, HDR_TYPE_DOLBYVISION };
struct AVDOVIDecoderConfigurationRecord {
  int dv_version_major=1, dv_profile=7, dv_level=6, rpu_present_flag=1;
  int el_present_flag=1, bl_present_flag=0, dv_bl_signal_compatibility_id=6;
};
struct Entry { const char* value; };
const Entry* av_dict_get(Entry* entry, const char* key, void*, int) {
  assert(std::string(key)=="dovi_dependency_id");
  return entry;
}
struct AVStream {
  int index, id, disposition=0;
  Entry* metadata=nullptr;
  AVDOVIDecoderConfigurationRecord* config=nullptr;
};
auto GetDoviConfig(const AVStream* st) { return st->config; }
StreamHdrType DetermineHdrType(AVStream* st) {
  return st->config ? StreamHdrType::HDR_TYPE_DOLBYVISION : StreamHdrType::HDR_TYPE_HDR10;
}
bool enabled=true;
bool aml_dolby_vision_enabled() {return enabled;}
struct CDemuxStreamVideo {
  virtual ~CDemuxStreamVideo()=default;
  int type=STREAM_VIDEO, codec=AV_CODEC_ID_HEVC;
  bool is_dual_track=false;
  AVDOVIDecoderConfigurationRecord dovi;
  StreamHdrType hdr_type=StreamHdrType::HDR_TYPE_HDR10;
};
struct CDVDDemuxFFmpeg {
  bool disc=false, m_fileInfo=false;
  int m_dvElStream=-1, m_dv_preferred_video_stream=-1;
  unsigned m_program=0, nb_programs=1;
  struct Program {int program_num=8;} pg;
  Program* programs[1]={&pg};
  CDVDDemuxFFmpeg *m_pInput=this, *m_pFormatContext=this;
  struct {const AVStream* base;const AVStream* enhancement;int program;} m_probedDv{};
  AVStream tracks[3]={{0,1},{1,0x1015},{2,3}};
  CDemuxStreamVideo video[3];
  std::map<int,CDemuxStreamVideo*> m_streams{{0,&video[0]},{1,&video[1]}};
  bool IsStreamType(int type) const {return disc && type==DVDSTREAM_TYPE_BLURAY;}
  AVStream* GetAVStream(unsigned i) {return i<3 ? tracks+i : nullptr;}
  CDemuxStreamVideo* GetStream(int i) {return m_streams.count(i) ? m_streams.at(i) : nullptr;}
  void UpdateDolbyVisionPair();
  int preferredForPair() {
    assert(m_dvElStream>=0);
    compute();
    return m_dv_preferred_video_stream;
  }
  void compute() {
    m_dv_preferred_video_stream=-1;
    @PAIRED_SELECTION@
  }
  void check(bool paired) {
    UpdateDolbyVisionPair();
    assert(m_dvElStream==(paired ? 1 : -1));
    assert(video[0].is_dual_track==paired);
    assert((video[0].hdr_type==StreamHdrType::HDR_TYPE_DOLBYVISION)==paired);
    if (paired) assert(video[0].dovi.dv_profile==7);
  }
};
'''

TESTS = r'''
int main() {
  CDVDDemuxFFmpeg d;
  auto& bl=d.tracks[0];
  auto& el=d.tracks[1];
  d.check(false); // MP4 track 0x1015 alone
  AVDOVIDecoderConfigurationRecord config;
  Entry link{"1"};
  el.metadata=&link;
  d.check(false); // metadata alone
  el.config=&config;
  d.check(true);
  assert(d.preferredForPair()==0);
  link.value="3"; d.check(false);
  link.value="-1"; d.check(false);
  el.metadata=nullptr; d.check(true); // unambiguous older demuxer
  d.m_streams[2]=&d.video[2]; d.check(false);
  link.value="1"; el.metadata=&link; d.check(true);
  assert(d.preferredForPair()==-1);
  d.tracks[2].config=&config; d.check(false);
  d.m_streams.erase(2);
  config.bl_present_flag=1; d.check(false); // separate, playable DV
  config.bl_present_flag=0; config.dv_profile=8; d.check(false);
  config.dv_profile=7; config.rpu_present_flag=0; d.check(false);
  config.rpu_present_flag=1;
  enabled=false; d.check(false);
  d.m_fileInfo=true; d.check(true);
  enabled=true; d.m_fileInfo=false;
  bl.id=0x1011; el.config=nullptr; el.metadata=nullptr;
  d.check(false); // standalone M2TS with matching PIDs only
  d.disc=true; d.check(true);
  d.disc=false; d.check(false);
  assert(d.video[1].hdr_type==StreamHdrType::HDR_TYPE_HDR10);
  d.m_probedDv={&bl,&el,8}; d.check(true);
  d.pg.program_num=9; d.check(false);
  d.pg.program_num=8; d.m_probedDv.base=&d.tracks[2]; d.check(false);
  d.m_probedDv.base=&bl; el.id=0x1012; d.check(false);
  el.id=0x1015; d.check(true);
  d.video[1].codec=0; d.check(false);
}
'''

with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'pair.cpp'
    method = function(source, 'void CDVDDemuxFFmpeg::UpdateDolbyVisionPair(')
    preferred = function(source, 'void CDVDDemuxFFmpeg::ComputePreferredVideoStream(')
    paired = function(preferred, 'if (m_dvElStream >= 0)')
    path.write_text(FIXTURE.replace('@PAIRED_SELECTION@', paired) + method + TESTS)
    exe = path.with_suffix('')
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra',
                    '-Werror', '-fsanitize=address,undefined', '-fno-pie', '-no-pie',
                    str(path), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('PASS Dolby Vision track detection')
