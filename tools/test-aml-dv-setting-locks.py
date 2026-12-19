#!/usr/bin/env python3
"""VIDEO-2: paired threads must finish DV setting writers and type options.

Runs production SetValue/GetValue/UpdateDynamicOptions, CSetting callback
dispatch, full DV callback/filler and CSharedSection. Only OS condition-variable,
settings lookup, native/sysfs and effects use the existing host adapters.
Cases: preset setter vs type options (concurrent), Force all display modes
setter vs type options (force), a DV edit while another thread owns the preset
lock (flip) and serial policy (serial). These are real two-thread lock cycles,
not ordering-only source assertions.
"""
import argparse
from pathlib import Path
import re
import runpy

ROOT = Path(__file__).resolve().parents[1]
dv = runpy.run_path(str(ROOT / "tools/test-aml-dv-options.py"))
function = dv["function"]


def replace(source, old, new):
    assert source.count(old) == 1, old
    return source.replace(old, new)


def source(case="concurrent"):
    code = dv["source"]().split("int main(){")[0]
    setting = (ROOT / "xbmc/settings/lib/Setting.cpp").read_text()
    header = (ROOT / "xbmc/settings/lib/Setting.h").read_text()
    shared = (ROOT / "xbmc/threads/SharedSection.h").read_text()
    production = (ROOT / "xbmc/windowing/amlogic/DolbyVisionAML.cpp").read_text()
    callback = function(production, "void CDolbyVisionAML::OnSettingChanged(")
    manual = (function(production, "static std::optional<unsigned int>& manual_flip_generation()") +
              function(production, "void CDolbyVisionAML::schedule_tv_preset_manual(") +
              function(production, "bool CDolbyVisionAML::stale_manual_flip("))
    force_modes = function(production, "static bool force_modes()")
    code = replace(code, "using CSharedSection=std::shared_mutex;", r"""
#include <condition_variable>
#include <functional>
#include <optional>
#include <future>
#include <thread>
#include <shared_mutex>
using namespace std::chrono_literals;
using CCriticalSection=std::recursive_mutex;
namespace XbmcThreads {
struct ConditionVariable {
  std::condition_variable_any value;
  template<class L,class P> void wait(L& lock,P predicate){value.wait(lock,predicate);}
  void notifyAll(){value.notify_all();}
};
}
""" + function(shared, "class CSharedSection") + ";")
    code = replace(code,
                   "struct CSetting {virtual ~CSetting()=default;virtual SettingType GetType()const{return SettingType::Integer;}};",
                   r"""
struct CSetting;
struct Callback {
  virtual ~Callback()=default;
  virtual bool OnSettingChanging(const std::shared_ptr<const CSetting>&)=0;
  virtual void OnSettingChanged(const std::shared_ptr<const CSetting>&)=0;
};
struct CSetting {
  virtual ~CSetting()=default;
  virtual SettingType GetType()const{return SettingType::Integer;}
  std::string id;
  const std::string& GetId()const{return id;}
  Callback* m_callback=nullptr;
  bool OnSettingChanging(const std::shared_ptr<const CSetting>&);
  void OnSettingChanged(const std::shared_ptr<const CSetting>&);
};
""" + function(setting, "bool CSetting::OnSettingChanging(")
                   + function(setting, "void CSetting::OnSettingChanged("))
    code = replace(code, " void SetValue(int v){m_value=v;++writes;}", r"""
 int m_default=42;bool m_changed=false;
 bool CheckValidity(int)const{return true;}
 bool SetValue(int value);
 """ + function(header, "int GetValue() const"))
    code = replace(code, "IntegerSettingOptions CSettingInt::UpdateDynamicOptions(",
                   function(setting, "bool CSettingInt::SetValue(") +
                   function(setting, "bool CSettingBool::SetValue(") +
                   "\nIntegerSettingOptions CSettingInt::UpdateDynamicOptions(")
    boolean = header[header.index("class CSettingBool "):]
    code = replace(code, " //BOOL_EXTRA", " bool SetValue(bool value);\n " +
                   function(boolean, "bool GetValue() const"))
    ids = sorted(set(re.findall(r"CSettings::(SETTING_\w+)", callback + manual + force_modes)))
    constants = "\n".join(
        'static constexpr auto ' + name + '="' +
        ("preset" if name.endswith("_DV_TV_PRESET") else name) + '";' for name in ids)
    code = replace(code,
                   'struct CSettings {static constexpr auto SETTING_COREELEC_AMLOGIC_DV_TV_PRESET="preset";\n'
                   ' static constexpr auto SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES="force";};',
                   "struct CSettings {" + constants + "};")
    code = replace(code, """struct Settings {
 int preset=1;
 int GetInt(const char*) const{return preset;}
 std::shared_ptr<CSetting> GetSetting(const char* key) const{
   if(std::string(key)==CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES){
     auto value=std::make_shared<CSettingBool>();value->m_value=forceModes;return value;
   }
   auto value=std::make_shared<CSettingInt>();value->m_value=preset;return value;
 }
} optionsSettings;""", r"""
static thread_local bool enumerating=false;
static std::atomic<bool> optionsReadsPreset{false},optionsReadsForce{false};
static bool presetWrites=false;
static std::function<void()> beforePresetWrite;
struct Settings {
 int preset=1;
 std::shared_ptr<CSettingInt> typeValue,presetValue;
 std::shared_ptr<CSettingBool> forceValue;
 std::shared_ptr<CSetting> GetSetting(const char* key)const{
   if(std::string(key)==CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES){
     if(enumerating)optionsReadsForce=true;
     if(forceValue)return forceValue;
     auto value=std::make_shared<CSettingBool>();value->m_value=forceModes;return value;
   }
   assert(std::string(key)==CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET);
   if(enumerating)optionsReadsPreset=true;
   return presetValue;
 }
 int GetInt(const char* key)const{
   const std::string id(key);
   if(id==CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET){
     if(enumerating)optionsReadsPreset=true;
     return presetValue?presetValue->GetValue():preset;
   }
   if(id==CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE)return typeValue->GetValue();
   return 0;
 }
 bool GetBool(const char* key)const{
   if(forceValue && std::string(key)==CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES)
     return forceValue->GetValue();
   return false;
 }
 void SetInt(const char* key,int value){
   assert(presetWrites && std::string(key)==CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET &&
          "unexpected preset policy write");
   if(beforePresetWrite)beforePresetWrite();
   presetValue->SetValue(value);
 }
 void SetBool(const char*,bool){assert(false && "unexpected preset policy write");}
} optionsSettings;""")
    code += r"""
constexpr int LOGINFO=1;
struct CLog {template<class...T>static void Log(T&&...){}};
enum DV_MODE {DV_MODE_OFF,DV_MODE_ON,DV_MODE_ON_DEMAND};
bool aml_display_support_dv_std(){return false;}
bool aml_support_dolby_vision(){return false;}
void set_visible(const char*,bool){}
void set_dv_settings_visible(bool){}
void set_vsvdb_children_visible(bool){}
std::promise<void> presetHeld,releasePreset;
bool concurrencyGate=true;
struct CDolbyVisionAML:Callback {
  bool m_retiring=false,m_applying_tv_preset=false;
  std::atomic<bool> m_tv_preset_apply_scheduled{false},m_applying_vsvdb{false};
  bool stale_manual_flip(const std::shared_ptr<const CSetting>&)const;
  bool OnSettingChanging(const std::shared_ptr<const CSetting>& setting)override{
    if(stale_manual_flip(setting))return false;
    if(!concurrencyGate)return true;
    presetHeld.set_value();
    releasePreset.get_future().wait();
    return true;
  }
  void OnSettingChanged(const std::shared_ptr<const CSetting>&)override;
  std::atomic<unsigned int> m_tv_preset_generation{0};
  struct DeferredWork {
    std::vector<std::function<void()>> jobs;
    bool Schedule(std::chrono::milliseconds,std::function<void()> job){
      jobs.push_back(std::move(job));return true;
    }
    void Run(){auto ready=std::move(jobs);jobs.clear();for(auto& job:ready)job();}
  } m_deferredWork;
  std::vector<int> scheduledPresets;
  void schedule_tv_preset_apply(int preset){scheduledPresets.push_back(preset);++m_tv_preset_generation;}
  void schedule_tv_preset_manual(const std::string& trigger);
  void schedule_native_setting_apply(const std::string&){}
  void schedule_vsvdb_payload_apply(){}
};
"""
    if "aml_lldv_vsif_suppress_supported()" in callback:
        # The LLDV VSIF setting keeps its own visibility; it is not part of these lock cycles.
        code = replace(code, "bool aml_support_dolby_vision(){return false;}\n",
                       "bool aml_support_dolby_vision(){return false;}\n"
                       "bool aml_lldv_vsif_suppress_supported(){return false;}\n")
    code += force_modes + callback + manual
    if case in MAINS:
        return code + MAINS[case]
    return code + r"""
int main(){
 auto display=CAMLSession::FenceDisplay();
 assert(CAMLSession::TryBeginDisplay(display));
 assert(CAMLSession::EndDisplay(display,CAMLSession::DisplayPhase::READY));
 auto stream=decoder.Fence();assert(decoder.BeginMutation(stream)&&decoder.Complete(stream,true));
 auto preset=std::make_shared<CSettingInt>(),type=std::make_shared<CSettingInt>();
 preset->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET;preset->m_value=TV_PRESET_AUTO;
 type->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE;type->m_value=DV_TYPE_PLAYER_LED_LLDV;
 type->m_optionsFiller=dv_type_filler;
 optionsSettings.presetValue=preset;optionsSettings.typeValue=type;
 CDolbyVisionAML callback;preset->m_callback=&callback;
 std::promise<void> presetDone,optionsDone;
 auto held=presetHeld.get_future(),presetFinished=presetDone.get_future(),optionsFinished=optionsDone.get_future();
 std::thread writer([&]{assert(preset->SetValue(TV_PRESET_MANUAL));presetDone.set_value();});
 assert(held.wait_for(2s)==std::future_status::ready);
 const bool setterOwnsLock=!preset->m_critical.try_lock();
 if(!setterOwnsLock)preset->m_critical.unlock();
 std::thread reader([&]{enumerating=true;type->UpdateDynamicOptions();optionsDone.set_value();});
 const auto deadline=std::chrono::steady_clock::now()+2s;
 while(!optionsReadsPreset && optionsFinished.wait_for(0ms)!=std::future_status::ready &&
       std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
 assert(optionsReadsPreset || optionsFinished.wait_for(0ms)==std::future_status::ready);
 releasePreset.set_value(); // synchronous production callback now tries the type read
 const bool writerReady=presetFinished.wait_for(2s)==std::future_status::ready;
 const bool readerReady=optionsFinished.wait_for(2s)==std::future_status::ready;
 std::cerr<<"VIDEO-2 paired threads: setterOwnsLock="<<setterOwnsLock
          <<" optionsReadsPreset="<<optionsReadsPreset
          <<" writerReady="<<writerReady<<" readerReady="<<readerReady<<"\n";
 assert(writerReady && readerReady &&
        "VIDEO-2 real preset setter/type options threads deadlocked across production setting locks");
 writer.join();reader.join();
 assert(preset->GetValue()==TV_PRESET_MANUAL);
 std::cout<<"PASS: paired preset setter/type enumeration completed without ABBA\n";
}
"""

SETUP = r"""
 auto display=CAMLSession::FenceDisplay();
 assert(CAMLSession::TryBeginDisplay(display));
 assert(CAMLSession::EndDisplay(display,CAMLSession::DisplayPhase::READY));
 auto stream=decoder.Fence();assert(decoder.BeginMutation(stream)&&decoder.Complete(stream,true));
 auto preset=std::make_shared<CSettingInt>(),type=std::make_shared<CSettingInt>();
 preset->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET;
 type->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE;type->m_value=DV_TYPE_PLAYER_LED_LLDV;
 type->m_optionsFiller=dv_type_filler;
 optionsSettings.presetValue=preset;optionsSettings.typeValue=type;
 files[dvPath]="";files[hdrPath]="";
 CDolbyVisionAML callback;
"""

FORCE = r"""
int main(){""" + SETUP + r"""
 // Force all display modes setter: holds its lock and then, like its DV callback
 // and its type update dependency, needs the type lock. Type options are being
 // enumerated on another thread (e.g. the preset update dependency or the GUI).
 preset->m_value=TV_PRESET_MANUAL;
 auto force=std::make_shared<CSettingBool>();
 force->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES;force->m_callback=&callback;
 optionsSettings.forceValue=force;
 std::promise<void> forceDone,optionsDone;bool optionsPending=false;
 auto held=presetHeld.get_future(),forceFinished=forceDone.get_future(),optionsFinished=optionsDone.get_future();
 std::thread writer([&]{assert(force->SetValue(true));forceDone.set_value();});
 assert(held.wait_for(2s)==std::future_status::ready);
 const bool setterOwnsLock=!force->m_critical.try_lock();
 if(!setterOwnsLock)force->m_critical.unlock();
 std::thread reader([&]{enumerating=true;type->UpdateDynamicOptions(&optionsPending);optionsDone.set_value();});
 const auto deadline=std::chrono::steady_clock::now()+2s;
 while(!optionsReadsForce && optionsFinished.wait_for(0ms)!=std::future_status::ready &&
       std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
 releasePreset.set_value(); // the force callback now reads DV type
 const bool writerReady=forceFinished.wait_for(2s)==std::future_status::ready;
 const bool readerReady=optionsFinished.wait_for(2s)==std::future_status::ready;
 std::cerr<<"force/type paired threads: setterOwnsLock="<<setterOwnsLock
          <<" optionsReadsForce="<<optionsReadsForce
          <<" writerReady="<<writerReady<<" readerReady="<<readerReady<<"\n";
 assert(writerReady && readerReady &&
        "Force all display modes setter/type options threads deadlocked across setting locks");
 writer.join();reader.join();
 assert(setterOwnsLock && optionsReadsForce && optionsPending && type->DynamicOptionsPending());
 assert(type->m_dynamicOptions.empty() && type->m_value==DV_TYPE_PLAYER_LED_LLDV);
 assert(force->GetValue());
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({0,1,2,3,4}));
 assert(!type->DynamicOptionsPending() && type->m_value==DV_TYPE_PLAYER_LED_LLDV);
 std::cout<<"PASS: paired Force all display modes setter/type enumeration reports pending without ABBA\n";
}
"""

FLIP = r"""
int main(){""" + SETUP + r"""
 preset->m_value=TV_PRESET_AUTO;preset->m_callback=&callback;concurrencyGate=false;
 // Another thread is inside the preset setter; its type update dependency
 // would wait for the lock held by this DV edit's setter.
 std::promise<void> locked,release;
 auto releaseNow=release.get_future();
 std::thread writer([&]{
   std::unique_lock<CSharedSection> held(preset->m_critical);
   locked.set_value();releaseNow.wait();
 });
 assert(locked.get_future().wait_for(2s)==std::future_status::ready);
 auto edited=std::async(std::launch::async,[&]{callback.OnSettingChanged(type);});
 const bool callbackReady=edited.wait_for(2s)==std::future_status::ready;
 std::cerr<<"DV edit while preset is busy: callbackReady="<<callbackReady<<"\n";
 assert(callbackReady && "DV edit callback waited for the preset writer");
 edited.get();
 assert(callback.m_deferredWork.jobs.size()==1 && preset->m_value==TV_PRESET_AUTO);
 release.set_value();writer.join();
 presetWrites=true;callback.m_deferredWork.Run();
 assert(preset->GetValue()==TV_PRESET_MANUAL);
 assert(callback.scheduledPresets==std::vector<int>({TV_PRESET_MANUAL}));
 // Already Manual: nothing to queue.
 callback.OnSettingChanged(type);assert(callback.m_deferredWork.jobs.empty());
 // A preset selected after the edit wins over the queued flip.
 assert(preset->SetValue(TV_PRESET_AUTO));
 callback.OnSettingChanged(type);assert(callback.m_deferredWork.jobs.size()==1);
 assert(preset->SetValue(TV_PRESET_LG));
 callback.m_deferredWork.Run();assert(preset->GetValue()==TV_PRESET_LG);
 // A preset admitted on another thread after the queued flip validated the
 // generation, but before its write, still wins.
 assert(preset->SetValue(TV_PRESET_AUTO));
 callback.OnSettingChanged(type);assert(callback.m_deferredWork.jobs.size()==1);
 beforePresetWrite=[&]{
   beforePresetWrite=nullptr;
   std::thread([&]{assert(preset->SetValue(TV_PRESET_LG));}).join();
 };
 callback.m_deferredWork.Run();
 std::cerr<<"preset admitted between flip validation and write: preset="<<preset->GetValue()<<"\n";
 assert(preset->GetValue()==TV_PRESET_LG && "queued Manual flip overwrote a newer preset");
 assert(callback.scheduledPresets.back()==TV_PRESET_LG);
 // Uncontended edit still flips, after the callback returns.
 callback.OnSettingChanged(type);assert(preset->GetValue()==TV_PRESET_LG);
 callback.m_deferredWork.Run();assert(preset->GetValue()==TV_PRESET_MANUAL);
 std::cout<<"PASS: DV edits never wait for or write the preset in callback context; "
             "queued Manual flip yields to later presets\n";
}
"""

SERIAL = r"""
int main(){
 auto display=CAMLSession::FenceDisplay();
 assert(CAMLSession::TryBeginDisplay(display));
 assert(CAMLSession::EndDisplay(display,CAMLSession::DisplayPhase::READY));
 auto stream=decoder.Fence();assert(decoder.BeginMutation(stream)&&decoder.Complete(stream,true));
 auto preset=std::make_shared<CSettingInt>(),type=std::make_shared<CSettingInt>();
 preset->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET;preset->m_value=TV_PRESET_AUTO;
 type->id=CSettings::SETTING_COREELEC_AMLOGIC_DV_TYPE;type->m_value=DV_TYPE_PLAYER_LED_LLDV;
 type->m_optionsFiller=dv_type_filler;
 optionsSettings.presetValue=preset;optionsSettings.typeValue=type;
 CDolbyVisionAML callback;preset->m_callback=&callback;concurrencyGate=false;
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({4}));
 assert(preset->SetValue(TV_PRESET_MANUAL));
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({1,4}));
 for(int automatic=TV_PRESET_AUTO;automatic<=TV_PRESET_TCL;++automatic){
   assert(preset->SetValue(automatic));
   assert(values(type->UpdateDynamicOptions())==std::vector<int>({4}));
 }
 files[dvPath]="LL_YCbCr_422_12BIT";
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({1,4}));
 files[dvPath]="";forceModes=true;
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({0,1,2,3,4}));
 forceModes=false;
 assert(values(type->UpdateDynamicOptions())==std::vector<int>({4}));
 std::cout<<"PASS: actual preset SetValue/callback changes preserve Manual-only opt-in and automatic EDID gating\n";
}
"""


MAINS = {"serial": SERIAL, "force": FORCE, "flip": FLIP}
NEGATIVE = [
    ("force", "blocking force read in options",
     "if (!try_read_setting<CSettingBool>(CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES, force))",
     "if ((force = settings()->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_FORCE_MODES), false))"),
    ("flip", "blocking preset read in DV callback",
     "!try_read_setting<CSettingInt>(CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET, preset) ||",
     "(preset = settings()->GetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET), false) ||"),
    ("flip", "synchronous Manual flip",
     "schedule_tv_preset_manual(settingId);",
     "settings()->SetInt(CSettings::SETTING_COREELEC_AMLOGIC_DV_TV_PRESET, TV_PRESET_MANUAL);"),
    ("flip", "queued Manual flip races a newer preset admission",
     "m_tv_preset_generation.load() != *generation;",
     "((void)*generation, false);"),
]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=["concurrent", "serial", "force", "flip"])
    parser.add_argument("--negative-controls", action="store_true")
    args = parser.parse_args()
    for case in [args.case] if args.case else ["concurrent", "serial", "force", "flip"]:
        dv["run"](source(case))
    if args.negative_controls:
        for case, label, old, new in NEGATIVE:
            code = source(case)
            assert code.count(old) == 1, label
            dv["run"](code.replace(old, new), negative=True)
            print("REJECTED:", label)
