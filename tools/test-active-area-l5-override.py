#!/usr/bin/env python3
"""Exercise production Kodi L5 ownership and the supplied CE driver's ETSI substitution.

The two production function bodies execute together. Sysfs is an in-memory
parameter boundary; driver register packing is a byte-buffer boundary. This is
host verification of metadata precedence, not device/HDMI or RPU decoder proof.
"""
import argparse, hashlib, json, pathlib, runpy, subprocess, tempfile
ROOT=pathlib.Path(__file__).resolve().parents[1]
F=runpy.run_path(str(ROOT/'tools/test-render-slot-publication.py'))['function']
PREFIX=r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "utils/DetectorPlayback.h"
using u8=uint8_t;using u16=uint16_t;using u32=uint32_t;
constexpr int LOGDEBUG=0,ETSI_META_OFFSET=71,CORE_META_LENGTH=2048,LEVEL_5_LENGTH=13;
bool xbmc_detect_active_area=true,xbmc_force_l5_override=false,xbmc_l5_override_additive=false;
bool xbmc_meta_level_5=true,xbmc_meta_level_5_osdst=false,xbmc_meta_level_5_subt=false;
bool dolby_vision_xbmc_osd=false,dolby_vision_subtitles=false,dump_enable=false;int debug_dolby=0;
u16 xbmc_detected_l5_top=42,xbmc_detected_l5_bottom=42,xbmc_detected_l5_left=0,xbmc_detected_l5_right=0;
u16 xbmc_override_l5_top=0,xbmc_override_l5_bottom=0,xbmc_override_l5_left=0,xbmc_override_l5_right=0;
unsigned char reversed_meta_buffer[CORE_META_LENGTH]{},combo_meta_buffer[CORE_META_LENGTH]{};
constexpr int DV_SRC_MD_YCC2RGB=2,DV_SRC_MD_CHROMA=62,DV_SRC_MD_MIN_PQ=64;
struct vinfo_s{u32 width,height;};
struct md_reg_ipcore3{std::vector<unsigned char> data;};
struct provider_active_area_req_s {const void* vf;bool valid;u16 top,bottom,left,right;};
size_t reverse_dv_meta(unsigned char* out,md_reg_ipcore3*){memset(out,0,ETSI_META_OFFSET);return ETSI_META_OFFSET;}
int prepare_dv_meta(md_reg_ipcore3* out,unsigned char* data,size_t size){out->data.assign(data,data+size);return int(size);}
u16 get_unaligned_be16(const u8* p){return (u16(p[0])<<8)|p[1];}
void put_unaligned_be16(u16 n,u8* p){p[0]=n>>8;p[1]=n;}
u32 get_unaligned_be32(const unsigned char* p){return (u32(p[0])<<24)|(u32(p[1])<<16)|(u32(p[2])<<8)|p[3];}
void dump_buffer(const char*,unsigned char*,size_t){}
#define pr_err(...) ((void)0)
struct CLog{template<class... T>static void Log(T...) {}};
struct DetectResult{u16 top,bottom,left,right;bool highConfidence=false;};
struct DetectSource{bool nativeDV=true,allowProbe=true,boundUsable=false,nativeP81=false;std::shared_ptr<std::atomic<bool>> superseded=std::make_shared<std::atomic<bool>>(false);std::shared_ptr<DetectResult> result;std::shared_ptr<DETECTOR_PLAYBACK::Binding> binding;std::shared_ptr<const void> dvSession;};
auto s_detectSource=std::make_shared<DetectSource>();std::mutex s_detectSourceMutex;
bool nativeEnabled=true,manual=false,autoLetterbox=false;std::array<u16,4> manualOffsets{},autoOffsets{68,68,0,0};std::atomic<bool> s_autoLbAdditive{true};
bool _l5_override_parse(u16& t,u16& b,u16& l,u16& r){if(!manual)return false;t=manualOffsets[0];b=manualOffsets[1];l=manualOffsets[2];r=manualOffsets[3];return true;}
bool _auto_letterbox_geometry(u16& t,u16& b,u16& l,u16& r){if(!autoLetterbox)return false;t=autoOffsets[0];b=autoOffsets[1];l=autoOffsets[2];r=autoOffsets[3];return true;}
bool aml_dv_detect_active_area_enabled(){return nativeEnabled&&!manual;}
std::shared_ptr<const void> liveL5Session=std::make_shared<const int>(1);
bool aml_dv_live_frame_l5_eligible(const std::shared_ptr<const void>& session){return session==liveL5Session;}
bool aml_dv_l5_override_active(){return manual;}
constexpr int DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL=1;
int s_dvModeCached=DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL;
struct CSettings{static constexpr int SETTING_COREELEC_AMLOGIC_DV_LEVEL5=1;};
struct Settings{bool GetBool(int){return true;}}settingsValue;
Settings* settings(){return &settingsValue;}
struct CSysfsPath{CSysfsPath(const char* path,int value){std::string name=path;name=name.substr(name.find_last_of('/')+1);
 if(name=="xbmc_force_l5_override")xbmc_force_l5_override=value;
 else if(name=="xbmc_l5_override_additive")xbmc_l5_override_additive=value;
 else if(name=="xbmc_override_l5_top")xbmc_override_l5_top=value;
 else if(name=="xbmc_override_l5_bottom")xbmc_override_l5_bottom=value;
 else if(name=="xbmc_override_l5_left")xbmc_override_l5_left=value;
 else if(name=="xbmc_override_l5_right")xbmc_override_l5_right=value;
 else assert(false);
}};
'''
TEST=r'''
vinfo_s source{3840,2160},mode{3840,2160};
std::array<u16,4> output(std::array<u16,4> authored,bool hasL5=true,
                        const provider_active_area_req_s* live=nullptr,bool late=false){
 std::vector<unsigned char> input(ETSI_META_OFFSET,0);input.insert(input.end(),{0,0,0,1,1,0});
 if(late)input.insert(input.end(),{0,0,0,1,6,0});
 if(hasL5){unsigned char block[13];const bool osd=dolby_vision_xbmc_osd,subs=dolby_vision_subtitles;dolby_vision_xbmc_osd=dolby_vision_subtitles=false;
 build_level_5_data_from(block,authored[0],authored[1],authored[2],authored[3]);dolby_vision_xbmc_osd=osd;dolby_vision_subtitles=subs;input.insert(input.end(),block,block+13);}
 md_reg_ipcore3 core;assert(source_meta_copy(input.data(),input.size(),&core,live,false,source.width,source.height,&mode));assert(core.data.size()>=ETSI_META_OFFSET);
 std::array<u16,4> result{};bool found=false;
 for(size_t p=ETSI_META_OFFSET;p+5<=core.data.size();){auto size=get_unaligned_be32(core.data.data()+p)+5;assert(p+size<=core.data.size());if(core.data[p+4]==5){assert(!found&&size==13);found=true;auto* z=core.data.data()+p;result={u16((z[9]<<8)|z[10]),u16((z[11]<<8)|z[12]),u16((z[5]<<8)|z[6]),u16((z[7]<<8)|z[8])};}p+=size;}
 assert(found);return result;
}
int main(){
 const std::array<u16,4> authored{7,7,1,2},zero{};
 const std::array<u16,4> pillars{0,0,300,300};
 const provider_active_area_req_s live{nullptr,true,272,272,0,0},full{nullptr,true,0,0,0,0};
 mode={1920,1080};
 assert(output(zero,false,&live)==(std::array<u16,4>{136,136,0,0}));
 assert(output(pillars)==(std::array<u16,4>{0,0,150,150}));
 mode={3840,2160};
 const std::array<u16,4> liveOffsets{272,272,0,0};
 assert(output(authored,true,&live)==authored);
 assert(output(authored,true,&live,true)==authored);
 assert(output(zero,true,&live)==liveOffsets);
 assert(output(zero,false,&live)==liveOffsets);
 assert(output(zero,true,&full)==zero);
 assert(output(pillars,true,&live)==pillars);
 xbmc_meta_level_5_osdst=true;dolby_vision_xbmc_osd=true;
 assert(output(zero,true,&live)==zero);
 assert(output(pillars,true,&live)==zero);
 dolby_vision_xbmc_osd=false;
 assert(output(pillars,true,&live)==pillars);
 assert(output(authored)==authored);assert(output(zero)==(std::array<u16,4>{42,42,0,0})); // legacy fills zeros only
 s_detectSource->result=std::make_shared<DetectResult>(DetectResult{132,132,0,0,false});aml_dv_apply_l5_override_sysfs();
 assert(!xbmc_force_l5_override&&output(authored)==authored);
 s_detectSource->result->highConfidence=true;aml_dv_apply_l5_override_sysfs();
 assert(xbmc_force_l5_override&&!xbmc_l5_override_additive);assert(output(authored)==(std::array<u16,4>{132,132,0,0}));
 assert(output(authored,false)==(std::array<u16,4>{132,132,0,0})); // missing L5 append uses same owner
 manual=true;manualOffsets=zero;aml_dv_apply_l5_override_sysfs();assert(xbmc_force_l5_override&&output(authored)==zero);
 manualOffsets={80,80,3,4};aml_dv_apply_l5_override_sysfs();assert(output(authored)==manualOffsets);
 assert(output(zero,true,&live)==manualOffsets);
 source={1920,1080};
 assert(output(authored)==(std::array<u16,4>{160,160,6,8}));
 source={3840,2160};
 manual=false;s_detectSource->result=std::make_shared<DetectResult>(DetectResult{0,0,0,0,true});aml_dv_apply_l5_override_sysfs();assert(xbmc_force_l5_override&&output(authored)==zero);
 s_detectSource->superseded->store(true);aml_dv_apply_l5_override_sysfs();assert(!xbmc_force_l5_override&&output(authored)==authored);
 s_detectSource->superseded->store(false);s_detectSource->result=std::make_shared<DetectResult>(DetectResult{132,132,0,0,true});
 nativeEnabled=false;aml_dv_apply_l5_override_sysfs();assert(!xbmc_force_l5_override&&output(authored)==authored);nativeEnabled=true;
 s_detectSource->nativeDV=false;aml_dv_apply_l5_override_sysfs();assert(!xbmc_force_l5_override);s_detectSource->nativeDV=true;
 s_detectSource->allowProbe=false;aml_dv_apply_l5_override_sysfs();assert(!xbmc_force_l5_override);s_detectSource->allowProbe=true;
 autoLetterbox=true;aml_dv_apply_l5_override_sysfs();assert(xbmc_l5_override_additive&&output(authored)==(std::array<u16,4>{75,75,1,2}));
 source={1920,944};
 assert(output(authored)==(std::array<u16,4>{150,150,2,4}));
 source={3840,2160};
 s_autoLbAdditive=false;aml_dv_apply_l5_override_sysfs();assert(output(authored)==autoOffsets);autoLetterbox=false;
 aml_dv_apply_l5_override_sysfs();xbmc_meta_level_5_osdst=true;dolby_vision_xbmc_osd=true;assert(output(authored)==zero);
 dolby_vision_xbmc_osd=false;xbmc_meta_level_5_subt=true;dolby_vision_subtitles=true;assert(output(authored)==zero);
 dolby_vision_subtitles=false;assert(output(authored)==(std::array<u16,4>{132,132,0,0}));
 s_detectSource->result.reset();aml_dv_apply_l5_override_sysfs();assert(!xbmc_force_l5_override&&output(authored)==authored);
 s_detectSource->nativeP81=true;s_detectSource->dvSession=liveL5Session;
 s_detectSource->result=std::make_shared<DetectResult>(DetectResult{132,132,0,0,true});
 assert(detect_native_result_enabled(s_detectSource));aml_dv_apply_l5_override_sysfs();
 assert(!xbmc_force_l5_override&&output(pillars,true,&live)==pillars);
 std::cout<<"PASS: actual Kodi owner + CE driver nonzero/zero/absent L5 replacement, manual precedence, confidence rejection, stale clearing, output scaling, cropped composition and OSD/subtitle suppression\n";
}
'''
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--kernel-source',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args();a.output.mkdir(parents=True,exist_ok=True)
 aml=(ROOT/'xbmc/utils/AMLUtils.cpp').read_text();kernel=a.kernel_source.read_text();code=PREFIX
 for signature in ['static bool detect_native_fill_only(','static bool detect_native_result_enabled(','static void detect_apply_l5_override_locked()','void aml_dv_apply_l5_override_sysfs()']:code+='\n'+F(aml,signature)
 for signature in ['static inline void build_level_5_data_from(','static inline void build_level_5_data(','static inline void build_level_5_override_data(','static inline u16 l5_saturating_add(','static inline void build_level_5_additive_data(','static inline void build_level_5_data_select(','static inline bool is_level_5_all_zero(','static bool source_has_level_5(','static void scale_level_5_data(','static inline bool source_meta_copy(']:code+='\n'+F(kernel,signature)
 cpp=a.output/'repro.cpp';cpp.write_text(code+'\n'+TEST);exe=a.output/'repro';argv=['g++','-std=c++17','-O1','-Wall','-Wextra','-Werror','-Wno-unused-variable','-Wno-unused-but-set-variable','-fsanitize=address,undefined','-fno-omit-frame-pointer','-fno-pie','-no-pie','-I',str(ROOT/'xbmc'),str(cpp),'-o',str(exe)]
 with (a.output/'compile.log').open('w') as log:subprocess.run(argv,stdout=log,stderr=subprocess.STDOUT,check=True)
 import os
 with (a.output/'result.log').open('w') as log:subprocess.run([str(exe)],stdout=log,stderr=subprocess.STDOUT,check=True,env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0'})
 (a.output/'verification.json').write_text(json.dumps(dict(result='PASS',compiler_argv=argv,kernel_source=str(a.kernel_source),source_sha256={str(path):hashlib.sha256(path.read_bytes()).hexdigest() for path in [ROOT/'xbmc/utils/AMLUtils.cpp',ROOT/'xbmc/utils/DetectorPlayback.h',pathlib.Path(__file__),a.kernel_source,cpp]},driver_register_packing_stubbed=True,device_verified=False),indent=2));print((a.output/'result.log').read_text().strip())
if __name__=='__main__':main()
