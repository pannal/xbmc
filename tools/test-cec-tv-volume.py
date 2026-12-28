#!/usr/bin/env python3
"""Exercise production CEC routing, discovery, queue and key mapping on host adapters.

Native libCEC, app volume, manager, thread lifecycle and clock are explicit test
adapters. Production method bodies and volume state declarations are extracted
unchanged except for a deterministic steady-clock provider. This does not test
physical HDMI/TV acceptance. Semantic mutations must fail the same assertions.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CEC_INCLUDE = Path(os.environ.get('CEC_INCLUDE', '/usr/include/libcec'))


def block(source, marker):
    start = source.index(marker)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


PRELUDE = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <tuple>
#include <vector>
#include <cectypes.h>
#include "input/remote/IRRemote.h"
using namespace CEC;
using namespace std::chrono_literals;
using CCriticalSection=std::recursive_mutex;
constexpr int LOGDEBUG=0, LOGERROR=1, LOGWARNING=2, LOGINFO=3, FEATURE_CEC=1;
constexpr int ACTION_MUTE=1,ACTION_VOLUME_UP=2,ACTION_VOLUME_DOWN=3;
constexpr int VOLUME_REFRESH_TIMEOUT=100,VOLUME_CHANGE_TIMEOUT=250,VOLUME_RECOVERY_INTERVAL=1000;
std::function<void()> beforeMappedKey;
struct CLog { template<class... T> static void Log(int,const char* format,T&&...) {
 if(std::string(format).find("received key")!=std::string::npos && beforeMappedKey)beforeMappedKey();
} };
struct TestClock {
 static inline std::atomic<int> ms{1000};
 static auto now() { return std::chrono::steady_clock::time_point(std::chrono::milliseconds(ms.load())); }
};
struct Gate {
 std::mutex m; std::condition_variable cv; bool entered=false,released=false;
 void pause() { std::unique_lock<std::mutex> l(m);entered=true;cv.notify_all();assert(cv.wait_for(l,3s,[&]{return released;})); }
 void await() { std::unique_lock<std::mutex> l(m);assert(cv.wait_for(l,3s,[&]{return entered;})); }
 void release() { std::lock_guard<std::mutex> l(m);released=true;cv.notify_all(); }
};
struct Native {
 using Tx=std::tuple<char,int,int>;
 std::vector<Tx> traffic;
 std::vector<cec_device_type> probes;
 bool tv=true,avr=false,pressOK=true,releaseOK=true;
 std::function<void()> onPress,onRelease,onProbe;
 bool SendKeypress(cec_logical_address target,cec_user_control_code key,bool) {
  traffic.emplace_back('P',target,key); if(onPress)onPress(); return pressOK;
 }
 bool SendKeyRelease(cec_logical_address target,bool) {
  traffic.emplace_back('R',target,0);if(onRelease)onRelease();return releaseOK;
 }
 bool IsActiveDeviceType(cec_device_type type) {
  probes.push_back(type);if(onProbe)onProbe();return type==CEC_DEVICE_TYPE_TV?tv:avr;
 }
 std::string GetDeviceOSDName(cec_logical_address target) { return target==CECDEVICE_TV?"TV":"AVR"; }
};
struct CGUIDialogKaiToast {
 enum eMessageType {Default,Info,Warning,Error};
 static inline int notices=0;
 static void QueueNotification(eMessageType,const std::string&,const std::string&){++notices;}
};
struct CLocalizeStrings {std::string Get(int)const{return {};}} g_localizeStrings;
struct CAction { int id; float amount=1.0f; int GetID() const{return id;} float GetAmount()const{return amount;} };
struct CApplicationVolumeHandling {
 static constexpr float VOLUME_MAXIMUM=1.0f;
 float gain=0.7f;bool m_muted=true;bool& muted=m_muted;int changes=0;
 void SetMute(bool mute);void SetLocalMute(bool mute);void ToggleMute();void Mute();void UnMute();
 void VolumeChanged(){++changes;}void SetVolume(float value,bool){gain=value;++changes;}
};
struct Components {
 std::shared_ptr<CApplicationVolumeHandling> app=std::make_shared<CApplicationVolumeHandling>();
 template<class T> auto GetComponent(){return app;}
};
struct IAE {bool muted=true;void SetMute(bool value){muted=value;}};
struct Messenger {
 std::mutex mutex;std::queue<std::function<void()>> pending;
 void PostCallback(std::function<void()> cb){std::lock_guard<std::mutex> lock(mutex);pending.push(std::move(cb));}
 void Drain(){while(true){std::function<void()> cb;{std::lock_guard<std::mutex> lock(mutex);if(pending.empty())return;cb=std::move(pending.front());pending.pop();}cb();}}
};
namespace PERIPHERALS {class CPeripherals;}
struct CSettings {
 static constexpr const char* SETTING_LOOKANDFEEL_SMOOTHHOLDSCROLL="lookandfeel.smoothholdscroll";
 bool holdScroll=false;bool GetBool(const std::string&)const{return holdScroll;}
};
struct SettingsComponent {CSettings settings;CSettings* GetSettings(){return &settings;}};
struct CServiceBroker {
 static SettingsComponent* GetSettingsComponent(){static SettingsComponent s;return &s;}
 static Components& GetAppComponents(){static Components c;return c;}
 static Messenger* GetAppMessenger(){static Messenger m;return &m;}
 static IAE* GetActiveAE(){static IAE ae;return &ae;}
 static PERIPHERALS::CPeripherals& GetPeripherals();
};
namespace PERIPHERALS {
struct CecButtonPress { int iButton;unsigned int iDuration;bool bHoldRepeat=false;bool bHoldRelease=false; };
enum CecVolumeChange { VOLUME_CHANGE_NONE,VOLUME_CHANGE_UP,VOLUME_CHANGE_DOWN,VOLUME_CHANGE_MUTE };
class CPeripheralCecAdapterUpdateThread;
class CPeripheralCecAdapter:public std::enable_shared_from_this<CPeripheralCecAdapter> {
public:
 Native native;Native* m_cecAdapter=&native;
 CCriticalSection m_critSection,m_lifecycleSection;
 std::atomic<uint64_t> m_sourceEventGeneration{7};
 std::atomic<bool> m_bStop{false},m_retired{false};
 std::vector<CecButtonPress> m_buttonQueue;CecButtonPress m_currentButton{};
 bool m_bHasButton=false,m_bIsReady=true;
 std::chrono::steady_clock::time_point m_lastCecKeypressTime{};
 struct Config {unsigned int iButtonRepeatRateMs=0;unsigned int iButtonReleaseDelayMs=CEC_BUTTON_TIMEOUT;} m_configuration;
 CPeripheralCecAdapterUpdateThread* m_queryThread=nullptr;
 /*HELD*/
 /*STATE*/
 CPeripheralCecAdapter(){m_lastChange=VOLUME_CHANGE_NONE;m_bIsMuted=false;}
 bool IsRunning()const{return !m_bStop;}
 bool HasAudioControl();bool HasAudioControlLocked()const;
 void SetTvVolumeControl(bool);void InvalidateVolumeControl();void ResetVolumeControl();
 void OnVolumeControlConnected(cec_logical_address,uint64_t,uint64_t);
 void OnVolumeSendFailure(cec_logical_address);void OnVolumeSendSuccess(cec_logical_address);
 bool ReleaseVolumeKey(std::unique_lock<CCriticalSection>&);void ProcessVolumeChange(bool stopping=false);
 bool QueueVolumeChange(CecVolumeChange);bool VolumeUp();bool VolumeDown();bool ToggleMute();bool IsMuted();
 bool SuppressCecVolumeKey(cec_user_control_code)const;
 void PushCecKeypress(const cec_keypress&);void PushCecKeypress(const CecButtonPress&);
 bool TrackHeldKey(CecButtonPress&,bool);bool TakeHoldRelease();
 void GetNextKey();int GetButton();unsigned int GetHoldTime();void ResetButton();
};
class CPeripheralCecAdapterUpdateThread {
public:
 CPeripheralCecAdapter* m_adapter;std::atomic<bool> m_audioControlRefreshPending{false};
 std::chrono::steady_clock::time_point m_lastAudioRecovery{};
 explicit CPeripheralCecAdapterUpdateThread(CPeripheralCecAdapter* a):m_adapter(a){}
 void RefreshAudioControl();std::string UpdateAudioSystemStatus();void RecoverAudioControl();
};
using PeripheralVector=std::vector<std::shared_ptr<CPeripheralCecAdapter>>;
class CPeripherals {
public:
 bool supported=true;PeripheralVector devices;
 bool SupportsCEC(){return supported;}
 bool GetPeripheralsWithFeature(PeripheralVector& out,int){out=devices;return !out.empty();}
 bool OnAction(const CAction&);bool ToggleMute();bool Mute(){return ToggleMute();}bool UnMute(){return ToggleMute();}
};
}
using namespace PERIPHERALS;
CPeripherals* currentManager=nullptr;
CPeripherals& CServiceBroker::GetPeripherals(){assert(currentManager);return *currentManager;}
'''
TEST = r'''
int checks=0;
void check(bool value,const char* label){++checks;if(!value){std::cerr<<"FAIL "<<label<<"\n";std::abort();}}
struct Fixture {
 std::shared_ptr<CPeripheralCecAdapter> a=std::make_shared<CPeripheralCecAdapter>();
 CPeripheralCecAdapterUpdateThread q{a.get()};CPeripherals p;
 Fixture(){TestClock::ms=1000;a->m_queryThread=&q;a->m_volumeEnabled=true;p.devices={a};currentManager=&p;
 CServiceBroker::GetAppComponents().app=std::make_shared<CApplicationVolumeHandling>();CServiceBroker::GetActiveAE()->muted=true;
 CGUIDialogKaiToast::notices=0;}
 ~Fixture(){currentManager=nullptr;}
 void tv(){a->SetTvVolumeControl(true);q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();}
 void avr(){a->native.avr=true;q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();}
 void step(int ms=0){TestClock::ms+=ms;a->ProcessVolumeChange();}
 void seen(int ms=0){TestClock::ms+=ms;a->m_volumeTargetSeen=true;q.RecoverAudioControl();CServiceBroker::GetAppMessenger()->Drain();}
 bool up(){return p.OnAction({ACTION_VOLUME_UP});}
 bool down(){return p.OnAction({ACTION_VOLUME_DOWN});}
 bool mute(){return p.OnAction({ACTION_MUTE});}
 void expect(std::initializer_list<Native::Tx> tx,const char* label){check(a->native.traffic==std::vector<Native::Tx>(tx),label);}
};
int main(){
 {Fixture f;f.q.UpdateAudioSystemStatus();check(!f.a->m_tvVolumeControl,"default policy");
 check(!f.up()&&!f.down()&&!f.mute(),"TV-only default local fallback");
 check(f.a->native.probes==std::vector<cec_device_type>{CEC_DEVICE_TYPE_AUDIO_SYSTEM},"default amplifier discovery");
 f.step();f.expect({},"default no TV traffic");}
 {Fixture f;f.avr();check(f.a->HasAudioControl(),"AVR availability");
 auto app=CServiceBroker::GetAppComponents().app;check(app->gain==1.0f&&!app->muted,"AVR normalizes local output");
 check(f.up(),"AVR route action consumed");f.step();f.step(251);
 f.expect({{'P',5,0x41},{'R',5,0}},"default AVR press and release");
 check(f.mute(),"AVR mute admitted");f.step();check(f.a->IsMuted(),"legacy AVR mute estimate");}
 {Fixture f;f.tv();check(f.q.m_audioControlRefreshPending,"setting requests discovery");
 check(f.a->native.probes==std::vector<cec_device_type>{CEC_DEVICE_TYPE_TV},"TV-only discovery");
 auto app=CServiceBroker::GetAppComponents().app;check(app->gain==1.0f&&!app->muted&&app->changes==2,"TV normalizes local gain and mute before routing");
 check(f.up(),"TV route consumed");f.step();f.step(251);
 f.expect({{'P',0,0x41},{'R',0,0}},"TV short press release");}
 {Fixture f;f.tv();f.up();f.step();f.step(50);f.up();f.step();
 f.step(51);f.up();f.step();f.step(101);f.up();f.step();f.step(251);
 f.expect({{'P',0,0x41},{'P',0,0x41},{'P',0,0x41},{'R',0,0}},"held repeats release once");}
 {Fixture f;f.tv();f.up();f.step();check(f.down(),"direction admitted");f.step(20);
 check(f.mute(),"TV mute admitted");f.step(20);check(!f.a->IsMuted(),"TV status remains unknown");
 f.step(120);f.mute();f.step();f.step(251);
 f.expect({{'P',0,0x41},{'R',0,0},{'P',0,0x42},{'R',0,0},{'P',0,0x43},{'R',0,0}},"direction and mute paired; held mute once");}
 {Fixture f;f.tv();f.up();f.step();f.down();f.a->SetTvVolumeControl(false);f.avr();f.mute();f.step(120);
 f.expect({{'P',0,0x41},{'R',0,0},{'P',5,0x43}},"setting change releases old TV and discards queued down");
 check(CServiceBroker::GetAppComponents().app->gain==1.0f,"default restored AVR normalization");}
 {Fixture f;f.tv();f.up();f.step();f.a->SetTvVolumeControl(false);f.a->SetTvVolumeControl(true);
 f.q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();f.up();f.step(120);
 f.expect({{'P',0,0x41},{'R',0,0},{'P',0,0x41}},"same-recipient new generation still releases");}
 {Fixture f;f.tv();f.up();f.a->SetTvVolumeControl(false);f.q.UpdateAudioSystemStatus();f.step(300);
 f.expect({},"queued press never survives target switch");check(!f.up(),"no AVR on restoration falls back local");}
 {Fixture f;f.a->native.tv=false;f.tv();check(!f.up()&&!f.mute(),"missing TV local fallback");f.step();f.expect({},"missing TV no send");}
 {Fixture f;f.tv();f.up();f.a->m_volumeEnabled=false;f.a->InvalidateVolumeControl();check(!f.up(),"disabled admission");
 f.step();f.expect({},"disabled queued work cleared");}
 {Fixture f;f.tv();f.up();f.step();f.a->m_volumeEnabled=false;f.a->InvalidateVolumeControl();f.step(120);
 f.expect({{'P',0,0x41},{'R',0,0}},"disabled release saved recipient");}
 {Fixture f;f.tv();f.up();f.step();f.down();f.a->ProcessVolumeChange(true);
 f.expect({{'P',0,0x41},{'R',0,0}},"shutdown flushes work and releases held key");check(!f.up(),"shutdown closes admission");}
 {Fixture f;f.tv();f.up();f.a->m_volumeConnectionLost=true;check(!f.down(),"loss admission fence");f.step();
 f.expect({},"loss drops queued command");f.a->m_volumeConnectionLost=false;f.q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();f.step();
 f.expect({},"reconnect never replays queued command");}
 {Fixture f;f.tv();f.up();f.step();f.a->m_volumeConnectionLost=true;f.step();f.a->m_volumeConnectionLost=false;
 f.q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();f.down();f.step();f.step(251);
 f.expect({{'P',0,0x41},{'P',0,0x42},{'R',0,0}},"no old release enters reconnected session");}
 {Fixture f;f.tv();f.a->native.pressOK=false;f.mute();f.step();
 f.expect({{'P',0,0x43},{'R',0,0}},"failed press attempts release");check(f.up()&&!f.a->IsMuted(),"failed send keeps the CEC route and claims no mute");}
 {Fixture f;f.tv();f.up();f.step();f.a->native.releaseOK=false;f.down();f.step(120);
 check(f.up(),"failed release keeps the CEC route");f.a->native.releaseOK=true;f.step(120);
 f.expect({{'P',0,0x41},{'R',0,0},{'R',0,0},{'P',0,0x41}},"failed release retries saved recipient before the next press");}
 {Fixture f;f.tv();f.up();f.step();f.a->native.releaseOK=false;
 for(int i=0;i<10;i++)f.step(300);
 check(f.a->native.traffic.size()==4,"failed release retries bounded to three");check(f.up(),"release exhaustion keeps the CEC route");
 f.a->ProcessVolumeChange(true);check(f.a->native.traffic.size()==5,"shutdown final release attempt after exhaustion");}
 {Fixture f;f.tv();f.up();f.step();f.a->native.releaseOK=false;
 for(int i=0;i<3;i++){f.step(300);}f.a->ProcessVolumeChange(true);
 f.a->ResetVolumeControl();f.a->native.traffic.clear();f.a->native.releaseOK=true;f.a->m_volumeEnabled=true;
 f.q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();check(f.up(),"new enabled native session recovers from exhausted release");f.step();f.step(251);
 f.expect({{'P',0,0x41},{'R',0,0}},"new session never releases old native recipient");}
 {Fixture f;f.tv();f.up();f.step();f.a->native.releaseOK=false;for(int i=0;i<3;i++)f.step(300);
 f.a->ProcessVolumeChange(true);f.a->ResetVolumeControl();f.a->native.traffic.clear();f.a->m_volumeEnabled=true;
 f.q.UpdateAudioSystemStatus();CServiceBroker::GetAppMessenger()->Drain();f.a->native.pressOK=false;f.up();f.step();
 for(int i=0;i<5;i++){f.step(300);}
 f.expect({{'P',0,0x41},{'R',0,0},{'R',0,0},{'R',0,0}},"new session release retries start from zero");}
 {Fixture f;f.tv();f.a->native.onPress=[&]{f.a->m_volumeConnectionLost=true;};f.up();f.step();
 check(!f.down(),"synchronous callback closes admission without lock deadlock");f.step(300);
 f.expect({{'P',0,0x41}},"no native send after connection-loss callback");}
 {Fixture f;f.tv();f.a->m_retired=true;check(!f.up()&&!f.mute(),"retired admission");}
 {Fixture f;f.tv();f.a->m_bStop=true;check(!f.up()&&!f.mute(),"stopped admission");}
 {Fixture f;f.a->SetTvVolumeControl(true);f.q.UpdateAudioSystemStatus();
 check(!f.a->HasAudioControl(),"TV routing waits for main normalization");CServiceBroker::GetAppMessenger()->Drain();
 check(f.a->HasAudioControl()&&CServiceBroker::GetAppComponents().app->gain==1.0f&&!CServiceBroker::GetAppComponents().app->muted,"TV publishes only normalized output");}
 {Fixture f;f.a->native.tv=false;f.tv();auto app=CServiceBroker::GetAppComponents().app;
 check(app->gain==0.7f&&app->muted&&app->changes==0,"unavailable target does not normalize local output");}
 {Fixture f;f.tv();f.a->native.pressOK=false;f.up();f.step();
 check(CServiceBroker::GetAppComponents().app->gain==1.0f&&!CServiceBroker::GetAppComponents().app->muted,"send failure fallback keeps normalized level");}
 {Fixture f;f.tv();f.p.supported=false;check(!f.up()&&!f.mute(),"CEC unsupported manager fallback");}
 {Fixture f;f.tv();for(auto key:{CEC_USER_CONTROL_CODE_VOLUME_UP,CEC_USER_CONTROL_CODE_VOLUME_DOWN,
 CEC_USER_CONTROL_CODE_MUTE,CEC_USER_CONTROL_CODE_MUTE_FUNCTION,CEC_USER_CONTROL_CODE_RESTORE_VOLUME_FUNCTION}) {
 cec_keypress k;k.keycode=key;k.duration=0;f.a->PushCecKeypress(k);k.duration=500;f.a->PushCecKeypress(k);}
 check(f.a->GetButton()==0,"incoming volume press repeat release suppressed in TV mode");
 cec_keypress k;k.keycode=CEC_USER_CONTROL_CODE_UP;k.duration=0;f.a->PushCecKeypress(k);
 check(f.a->GetButton()==XINPUT_IR_REMOTE_UP,"incoming navigation preserved");}
 {Fixture f;cec_keypress k;k.keycode=CEC_USER_CONTROL_CODE_VOLUME_UP;k.duration=0;f.a->PushCecKeypress(k);
 check(f.a->GetButton()==XINPUT_IR_REMOTE_VOLUME_PLUS,"default incoming volume mapping unchanged");
 f.a->SetTvVolumeControl(true);check(f.a->GetButton()==0,"policy switch clears already mapped volume input");}
 {Fixture f;Gate key;beforeMappedKey=[&]{key.pause();};
 cec_keypress k;k.keycode=CEC_USER_CONTROL_CODE_VOLUME_UP;k.duration=0;
 std::thread callback([&]{f.a->PushCecKeypress(k);});key.await();f.tv();key.release();callback.join();beforeMappedKey={};
 check(f.a->GetButton()==0,"callback that passed raw guard before opt-in cannot echo after queue clear");}
 {Fixture f;f.tv();f.up();f.step();f.a->native.tv=false;f.q.UpdateAudioSystemStatus();f.step(120);
 check(!f.up(),"discovered missing target falls back");f.expect({{'P',0,0x41},{'R',0,0}},"missing target releases prior recipient");}
 {Fixture f;f.tv();Gate probe;std::atomic<int> probes{0};
 f.a->native.onProbe=[&]{if(probes.fetch_add(1)==0)probe.pause();};
 std::thread discovery([&]{f.q.UpdateAudioSystemStatus();});probe.await();f.a->SetTvVolumeControl(false);f.avr();
 check(f.a->m_volumeTarget==CECDEVICE_AUDIOSYSTEM,"new AVR route established before stale TV discovery returns");
 probe.release();discovery.join();CServiceBroker::GetAppMessenger()->Drain();
 check(f.a->HasAudioControl()&&f.a->m_volumeTarget==CECDEVICE_AUDIOSYSTEM,"stale discovery cannot destroy or replace newer route");
 check(CServiceBroker::GetAppComponents().app->changes==4,"stale TV discovery cannot repeat normalization");}
 {Fixture f;f.tv();Gate send;f.a->native.onPress=[&]{send.pause();};f.up();
 std::thread worker([&]{f.step();});send.await();std::atomic<bool> switched{false};
 std::thread settings([&]{f.a->SetTvVolumeControl(false);switched=true;});
 // Main producers and settings must stay responsive while native transport is blocked.
 auto deadline=std::chrono::steady_clock::now()+1s;
 while(!switched && std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
 check(switched,"settings remain responsive during native send");
 send.release();worker.join();settings.join();f.a->native.onPress={};f.step(120);
 f.expect({{'P',0,0x41},{'R',0,0}},"concurrent switch releases admitted recipient");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();
 check(!f.a->HasAudioControl(),"AVR waits for main local normalization");f.a->SetTvVolumeControl(true);
 CServiceBroker::GetAppMessenger()->Drain();check(CServiceBroker::GetAppComponents().app->changes==0,"stale main normalization rejected after TV selection");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();f.a->native.avr=false;f.q.UpdateAudioSystemStatus();
 CServiceBroker::GetAppMessenger()->Drain();
 check(!f.a->HasAudioControl(),"new absent discovery cancels queued AVR publication");
 check(CServiceBroker::GetAppComponents().app->changes==0,"new absent discovery cancels queued local normalization");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();f.a->m_retired=true;
 CServiceBroker::GetAppMessenger()->Drain();check(CServiceBroker::GetAppComponents().app->changes==0,"retired main normalization rejected");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();++f.a->m_sourceEventGeneration;
 CServiceBroker::GetAppMessenger()->Drain();check(CServiceBroker::GetAppComponents().app->changes==0,"reconnected main normalization rejected");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();f.p.devices.clear();f.a.reset();
 CServiceBroker::GetAppMessenger()->Drain();check(CServiceBroker::GetAppComponents().app->changes==0,"destroyed main normalization weak ownership");}
 {Fixture f;f.tv();auto other=std::make_shared<CPeripheralCecAdapter>();other->m_volumeEnabled=true;other->m_volumeTarget=CECDEVICE_AUDIOSYSTEM;
 f.p.devices.push_back(other);CServiceBroker::GetAppComponents().app->m_muted=true;
 f.a->SetTvVolumeControl(false);f.avr();
 check(other->m_volumeChangeQueue.empty(),"AVR local unmute cannot toggle another adapter");
 check(!CServiceBroker::GetActiveAE()->muted,"local AE actually unmuted");}
 {Fixture f;f.tv();auto app=CServiceBroker::GetAppComponents().app;app->SetLocalMute(false);
 check(!app->muted&&!CServiceBroker::GetActiveAE()->muted,"local-only API updates app and AE");
 f.step();f.expect({},"local-only API sends no TV key");app->SetMute(true);f.step();
 f.expect({{'P',0,0x43}},"ordinary SetMute retains peripheral routing");}
 {Fixture f;f.avr();Gate send;f.a->native.onPress=[&]{send.pause();};f.mute();
 std::thread worker([&]{f.step();});send.await();std::atomic<bool> produced{false};
 std::thread producer([&]{f.down();produced=true;});auto deadline=std::chrono::steady_clock::now()+1s;
 while(!produced && std::chrono::steady_clock::now()<deadline)std::this_thread::yield();
 check(produced,"volume producer remains responsive during native send");producer.join();f.a->SetTvVolumeControl(false);f.avr();
 send.release();worker.join();f.a->native.onPress={};check(!f.a->IsMuted()&&!f.a->m_bIsMuted,"old AVR mute result cannot alter new AVR status");f.step(120);
 f.expect({{'P',5,0x43},{'R',5,0}},"old-generation send releases saved AVR recipient after policy refresh");}
 {Fixture f;f.avr();f.up();f.step();f.down();Gate release;
 f.a->native.onRelease=[&]{release.pause();};std::thread worker([&]{f.step(20);});release.await();f.tv();
 release.release();worker.join();f.a->native.onRelease={};
 f.expect({{'P',5,0x41},{'R',5,0}},"direction queued before target change cannot press new target after release");
 f.mute();f.step();f.expect({{'P',5,0x41},{'R',5,0},{'P',0,0x43}},"fresh-generation command uses new target");}

 // CoreELEC discussion #183: a working soundbar could generate a notice per key.
 {Fixture f;f.avr();f.a->native.pressOK=false;
 for(int i=0;i<4;i++){check(f.up(),"failed press retains AVR route");f.step(500);}
 check(f.a->native.traffic.size()==8,"each failed press still gets a release");
 check(CGUIDialogKaiToast::notices==0,"successful cleanup releases prevent false notices");}
 {Fixture f;f.avr();
 for(int i=0;i<4;i++){
   f.up();f.step();f.a->native.releaseOK=false;f.step(251);f.step(100);
   check(CGUIDialogKaiToast::notices==0,"no warning while release retries remain");
   f.a->native.releaseOK=true;f.step(100);
 }
 check(f.a->native.traffic.size()==16&&CGUIDialogKaiToast::notices==0,
       "release recovery on the last attempt stays silent across keys");}
 {Fixture f;f.tv();f.down();f.step();f.a->native.releaseOK=false;f.step(251);f.step(100);
 check(CGUIDialogKaiToast::notices==0,"TV release still has one attempt");
 f.step(100);check(CGUIDialogKaiToast::notices==1,"exhausted TV release warns even after a successful press");
 f.seen(1000);for(int i=0;i<3;i++)f.step(100);
 check(CGUIDialogKaiToast::notices==1,"traffic without a successful release does not rearm the warning");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;f.step(251);f.step(100);
 f.tv();f.step(100);
 check(f.a->m_volumeReleaseFailures==3&&CGUIDialogKaiToast::notices==0,
       "a stale AVR release cannot warn on the new TV route");}

 // 2026-11-28 13:17: the soundbar stopped acknowledging after CEC volume worked.
 {Fixture f;f.avr();auto app=CServiceBroker::GetAppComponents().app;const int changes=app->changes;
 f.up();f.step();f.step(251);f.a->native.pressOK=f.a->native.releaseOK=false;
 f.up();f.step();check(f.up(),"unacknowledged press keeps the soundbar route");f.step(120);
 for(int i=0;i<10;i++)f.step(300);
 f.expect({{'P',5,0x41},{'R',5,0},{'P',5,0x41},{'R',5,0},{'R',5,0},{'R',5,0}},"outage release retries stay bounded");
 check(app->changes==changes&&app->gain==1.0f,"outage never changes Kodi volume");
 check(CGUIDialogKaiToast::notices==1,"one notice per outage");
 check(f.down(),"key during outage stays with the soundbar");f.step();
 for(int i=0;i<10;i++)f.step(300);
 check(f.a->native.traffic.size()==7,"each key during outage makes one release attempt and no press");
 check(CGUIDialogKaiToast::notices==1,"repeated failures in one outage add no notice");
 f.a->native.pressOK=f.a->native.releaseOK=true;
 check(f.up(),"soundbar return needs no restart");f.step();f.step(251);
 f.expect({{'P',5,0x41},{'R',5,0},{'P',5,0x41},{'R',5,0},{'R',5,0},{'R',5,0},{'R',5,0},{'R',5,0},{'P',5,0x41},{'R',5,0}},
 "first key after return releases the stale press, then presses and releases");
 check(f.a->HasAudioControl()&&f.a->m_volumeReleaseFailures==0,"route restored and failure count reset");
 f.a->native.pressOK=f.a->native.releaseOK=false;f.up();f.step();f.step(251);
 check(CGUIDialogKaiToast::notices==1,"a new outage must exhaust retries again");
 f.step(100);check(CGUIDialogKaiToast::notices==2,"a new outage gives a new notice");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;for(int i=0;i<5;i++)f.step(300);
 check(f.a->m_volumeReleaseFailures==3,"release exhausted");f.a->native.releaseOK=true;
 f.step(300);f.expect({{'P',5,0x41},{'R',5,0},{'R',5,0},{'R',5,0}},"no timer retry after exhaustion");
 f.seen();check(f.a->m_volumeReleaseFailures==0,"frame from the soundbar resets the failure count");f.step();
 f.expect({{'P',5,0x41},{'R',5,0},{'R',5,0},{'R',5,0},{'R',5,0}},"frame from the soundbar releases the stale press");
 check(f.a->HasAudioControl(),"route kept after recovery");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;for(int i=0;i<5;i++)f.step(300);
 const auto before=f.a->native.traffic.size();f.seen();for(int i=0;i<4;i++)f.step(110);
 const auto sent=f.a->native.traffic.size();check(sent==before+3,"frame allows three more release attempts");
 f.a->m_volumeTargetSeen=true;TestClock::ms+=60;f.q.RecoverAudioControl();for(int i=0;i<5;i++)f.step(1);
 check(f.a->native.traffic.size()==sent,"frames within the recovery interval add no bus traffic");
 TestClock::ms+=500;f.q.RecoverAudioControl();for(int i=0;i<4;i++)f.step(110);
 check(f.a->native.traffic.size()==sent+3,"a held observation is used after the interval");}
 {Fixture f;f.a->native.avr=false;f.q.UpdateAudioSystemStatus();check(!f.up(),"absent soundbar at discovery uses Kodi volume");
 f.a->native.avr=true;f.seen();check(f.a->HasAudioControl()&&CServiceBroker::GetAppComponents().app->gain==1.0f,
 "frame from a returned soundbar restores the route");check(f.up(),"returned soundbar receives keys");}
 {Fixture f;f.avr();auto app=CServiceBroker::GetAppComponents().app;const int changes=app->changes;const auto probes=f.a->native.probes.size();
 f.seen();check(app->changes==changes&&f.a->native.probes.size()==probes&&f.a->HasAudioControl(),"frame on a healthy route does no discovery or normalization");}
 {Fixture f;f.a->native.avr=true;f.q.UpdateAudioSystemStatus();f.seen();
 check(f.a->native.probes.size()==1,"frame during pending normalization starts no second discovery");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;f.step(251);
 for(int i=0;i<5;i++){f.step(1);}
 check(f.a->native.traffic.size()==2,"failed release retry waits for the refresh interval on a kept route");
 f.step(100);check(f.a->native.traffic.size()==3,"failed release retried after the refresh interval");}
 {Fixture f;f.avr();f.mute();f.step();f.step(251);check(f.a->IsMuted(),"mute estimate before outage");
 f.a->native.pressOK=false;f.up();f.step();check(!f.a->IsMuted(),"failure resets the mute estimate");}
 {Fixture f;f.avr();f.a->native.pressOK=false;f.up();f.down();f.step();f.a->native.pressOK=true;for(int i=0;i<5;i++)f.step(300);
 f.expect({{'P',5,0x41},{'R',5,0}},"failed press drops queued keys without replay");}
 {Fixture f;f.tv();f.a->native.pressOK=false;f.up();f.step();auto app=CServiceBroker::GetAppComponents().app;
 check(f.up()&&app->gain==1.0f,"TV speaker failure keeps the TV route");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;f.step(251);f.step(100);f.a->ProcessVolumeChange(true);
 check(CGUIDialogKaiToast::notices==0,"shutdown release failure shows no notice");}
 {Fixture f;f.avr();f.up();f.step();f.a->native.releaseOK=false;f.step(251);f.step(100);
 f.a->native.onRelease=[&]{f.a->m_bStop=true;};f.step(100);
 check(f.a->m_volumeReleaseFailures==3&&CGUIDialogKaiToast::notices==0,
       "stop during the final native release suppresses the warning");}
 {Fixture f;f.avr();f.a->m_volumeConnectionLost=true;f.seen();check(!f.a->HasAudioControl(),"frame cannot reopen a lost connection");}
 // A held direction key, with a TV's repeat timing: its repeats carry the time held, its
 // release is a stop signal, and a press after a hold without a release is a new press.
 for(const bool custom:{true,false}){Fixture f;CServiceBroker::GetSettingsComponent()->settings.holdScroll=custom;
 const auto key=[&](int after,unsigned duration){TestClock::ms+=after;cec_keypress k;k.keycode=CEC_USER_CONTROL_CODE_UP;k.duration=duration;f.a->PushCecKeypress(k);};
 const auto next=[&](unsigned hold,bool repeat,const char* label){
 check(f.a->GetButton()==XINPUT_IR_REMOTE_UP&&f.a->GetHoldTime()==hold&&f.a->m_currentButton.bHoldRepeat==repeat,label);f.a->ResetButton();};
 key(0,0);next(0,false,"first press of a held key is a press");
 key(490,0);next(custom?490:0,custom,"a repeat of a held key carries its hold time");
 key(107,0);next(custom?597:0,custom,"the next repeat of a held key carries its hold time");
 key(107,0);next(custom?704:0,custom,"a third repeat of a held key carries its hold time");
 if(custom){
 key(300,0);next(0,false,"a late press after a hold without a release is a new press");
 key(490,0);next(490,true,"the new press can be held");
 key(60,550);check(f.a->GetButton()==0,"the release of a held key is no key");
 check(f.a->TakeHoldRelease()&&!f.a->TakeHoldRelease(),"the release of a held key stops it once");
 key(2000,0);key(150,150);next(1,false,"a tap released before it was handled is no hold");}
 CServiceBroker::GetSettingsComponent()->settings.holdScroll=false;}
 {Fixture f;f.tv();for(int i=0;i<200;i++) {if(i%2)f.up();else f.down();}
 check(f.a->m_volumeChangeQueue.size()<=32,"bounded alternating producer backlog");}
 std::cout<<"PASS "<<checks<<" CEC routing/queue/discovery/feedback/lifecycle assertions\n";
}
'''


def source_text():
    adapter = (ROOT / 'xbmc/peripherals/devices/PeripheralCecAdapter.cpp').read_text()
    header = (ROOT / 'xbmc/peripherals/devices/PeripheralCecAdapter.h').read_text()
    peripherals = (ROOT / 'xbmc/peripherals/Peripherals.cpp').read_text()
    methods = [
        'bool CPeripheralCecAdapter::HasAudioControl(',
        'bool CPeripheralCecAdapter::HasAudioControlLocked(',
        'void CPeripheralCecAdapter::InvalidateVolumeControl(',
        'void CPeripheralCecAdapter::ResetVolumeControl(',
        'void CPeripheralCecAdapter::SetTvVolumeControl(',
        'void CPeripheralCecAdapter::OnVolumeControlConnected(',
        'void CPeripheralCecAdapter::OnVolumeSendFailure(',
        'void CPeripheralCecAdapter::OnVolumeSendSuccess(',
        'bool CPeripheralCecAdapter::ReleaseVolumeKey(',
        'void CPeripheralCecAdapter::ProcessVolumeChange(',
        'bool CPeripheralCecAdapter::QueueVolumeChange(',
        'bool CPeripheralCecAdapter::VolumeUp(',
        'bool CPeripheralCecAdapter::VolumeDown(',
        'bool CPeripheralCecAdapter::ToggleMute(',
        'bool CPeripheralCecAdapter::IsMuted(',
        'bool CPeripheralCecAdapter::SuppressCecVolumeKey(',
        'void CPeripheralCecAdapter::PushCecKeypress(const cec_keypress&',
        'void CPeripheralCecAdapter::PushCecKeypress(const CecButtonPress&',
        'bool CPeripheralCecAdapter::TrackHeldKey(',
        'bool CPeripheralCecAdapter::TakeHoldRelease(',
        'void CPeripheralCecAdapter::GetNextKey(',
        'int CPeripheralCecAdapter::GetButton(',
        'unsigned int CPeripheralCecAdapter::GetHoldTime(',
        'void CPeripheralCecAdapter::ResetButton(',
        'void CPeripheralCecAdapterUpdateThread::RefreshAudioControl(',
        'std::string CPeripheralCecAdapterUpdateThread::UpdateAudioSystemStatus(',
        'void CPeripheralCecAdapterUpdateThread::RecoverAudioControl(',
    ]
    state = header[header.index('  std::queue<CecVolumeChange>'):header.index('  bool m_bGoingToStandby;')]
    held = header[header.index('  // Direction key last pressed'):header.index('  std::queue<CecVolumeChange>')]
    bodies = '\n'.join(block(adapter, m) for m in methods)
    app = (ROOT / 'xbmc/application/ApplicationVolumeHandling.cpp').read_text()
    for method in ['SetLocalMute(bool', 'SetMute(bool', 'ToggleMute(void', 'Mute()', 'UnMute()']:
        bodies += '\n' + block(app, 'void CApplicationVolumeHandling::' + method)
    bodies += '\n' + block(peripherals, 'bool CPeripherals::OnAction(')
    bodies += '\n' + block(peripherals, 'bool CPeripherals::ToggleMute(')
    # Lifecycle integration guards supplement runtime tests; native/thread owners
    # are adapters here and are separately exercised by test-cec-adapter-lifetime.py.
    process = block(adapter, 'void CPeripheralCecAdapter::Process(')
    assert process.index('StopThread(true)') < process.index('ProcessVolumeChange(true)') < process.index('m_cecAdapter->Close()')
    reset = block(adapter, 'void CPeripheralCecAdapter::ResetMembers(')
    assert 'ResetVolumeControl()' in reset and 'm_buttonQueue.clear()' in reset
    initialize = block(adapter, 'bool CPeripheralCecAdapter::InitialiseFeature(')
    assert initialize.index('StopThread(true)') < initialize.index('CECDestroy(m_cecAdapter)') < initialize.index('ResetVolumeControl()') < initialize.index('m_cecAdapter = CECInitialise(')
    assert initialize.index('CECDestroy(m_cecAdapter)') < initialize.index('m_buttonQueue.clear()') < initialize.index('m_cecAdapter = CECInitialise(')
    setting = block(adapter, 'void CPeripheralCecAdapter::OnSettingChanged(')
    assert 'SetTvVolumeControl(GetSettingBool("volume_control_tv"))' in setting
    assert 'm_volumeEnabled = false' in setting and 'InvalidateVolumeControl()' in setting
    alert = block(adapter, 'void CPeripheralCecAdapter::CecAlert(')
    assert alert.index('m_volumeConnectionLost = true') < alert.index('ReopenConnection(true)')
    assert 'm_volumeSection' not in block(adapter, 'void CPeripheralCecAdapter::CecKeyPress(')
    command = block(adapter, 'void CPeripheralCecAdapter::CecCommand(')
    assert 'm_volumeTargetSeen = true' in command and 'm_volumeSection' not in command
    assert command.index('m_volumeTargetSeen = true') < command.index('if (adapter->m_bIsReady)')
    query = block(adapter, 'void CPeripheralCecAdapterUpdateThread::Process(')
    assert query.index('SetInitialConfiguration()') < query.index('RecoverAudioControl()')
    return PRELUDE.replace('/*HELD*/', held).replace('/*STATE*/', state) + bodies.replace('std::chrono::steady_clock::now()', 'TestClock::now()') + TEST


CONTROLS = {
    'wrong-TV-recipient': ('m_pressedVolumeTarget = m_volumeTarget;', 'm_pressedVolumeTarget = CECDEVICE_AUDIOSYSTEM;'),
    'wrong-release-recipient': ('SendKeyRelease(target, false)', 'SendKeyRelease(m_volumeTarget, false)'),
    'no-generation-release': ('m_pressedVolumeGeneration != m_volumeGeneration', 'false'),
    'retain-stale-queue': ('m_volumeChangeQueue = {};', '/* unsafe: retain queue */'),
    'repeat-mute-toggle': ('change == VOLUME_CHANGE_MUTE || sincePress.count()', 'false || sincePress.count()'),
    'claim-TV-mute-status': ('!m_tvVolumeControl && HasAudioControlLocked() && m_bIsMuted', 'HasAudioControlLocked()'),
    'race-incoming-volume': ('if (m_tvVolumeControl &&\n      (key.iButton', 'if (false &&\n      (key.iButton'),
    'publish-stale-discovery': ('generation != m_adapter->m_volumeGeneration ||', '(false && generation != m_adapter->m_volumeGeneration) ||'),
    'accept-stopped': ('!m_volumeConnectionLost && !m_bStop', '!m_volumeConnectionLost && true'),
    'accept-after-loss': ('!m_volumeConnectionLost && !m_bStop', 'true && !m_bStop'),
    'ignore-send-failure': ('if (!sent)', 'if (false)'),
    'stale-direction-after-release': (' || generation != m_volumeGeneration)', ')'),
    'stale-mute-result': (' && generation == m_volumeGeneration)', ')'),
    'block-GUI-on-native-send': [('lock.unlock();\n  const bool sent', '/* unsafe: hold lock */\n  const bool sent'), ('lock.lock();\n  CLog::Log(sent', '/* unsafe: already locked */\n  CLog::Log(sent')],
    'unbounded-release-retry': ('if (!stopping && m_volumeReleaseFailures >= MAX_VOLUME_RELEASE_FAILURES)', 'if (false)'),
    'retain-exhausted-release-on-enable': ('  m_volumeReleaseFailures = 0;\n  m_lastChange', '  /* unsafe: retain release exhaustion */\n  m_lastChange'),
    'skip-TV-local-normalization': ('  if (present)\n', '  if (present && !tv)\n'),
    'stale-main-normalization': ('if (!current())', 'if (false)'),
    'retain-superseded-normalization': (' || m_adapter->m_audioNormalizationPending)', ')'),
    'route-local-unmute-to-peripheral': ('appVolume->SetLocalMute(false)', 'appVolume->SetMute(false)'),
    'local-fallback-on-send-failure': ('OnVolumeSendFailure(target);', 'InvalidateVolumeControl();'),
    'close-admission-after-release-exhaustion': ('m_volumeTarget != CECDEVICE_UNKNOWN;', 'm_volumeTarget != CECDEVICE_UNKNOWN && m_volumeReleaseFailures < 3;'),
    'press-before-failed-release': (' && m_volumeReleaseFailures == 0)', ')'),
    'fast-release-retry': ('(!ready || m_volumeReleaseFailures > 0)', '!ready'),
    'ignore-target-frame': ('m_adapter->m_volumeReleaseFailures = 0;', '/* unsafe: ignore frame */'),
    'unbounded-frame-recovery': ('now - m_lastAudioRecovery < std::chrono::milliseconds(VOLUME_RECOVERY_INTERVAL)', 'false'),
    'drop-held-frame': ('if (now - m_lastAudioRecovery < std::chrono::milliseconds(VOLUME_RECOVERY_INTERVAL) ||\n      !m_adapter->m_volumeTargetSeen.exchange(false))',
                        'if (!m_adapter->m_volumeTargetSeen.exchange(false) ||\n      now - m_lastAudioRecovery < std::chrono::milliseconds(VOLUME_RECOVERY_INTERVAL))'),
    'rediscover-healthy-route': ('if (m_adapter->m_volumeTarget == CECDEVICE_UNKNOWN)\n    {', 'if (true)\n    {'),
    'rediscover-during-normalization': ('discover = !m_adapter->m_audioNormalizationPending;', 'discover = true;'),
    'notice-every-failure': ('if (m_volumeTargetUnresponsive)\n    return;', '/* unsafe: notice every failure */'),
    'keep-mute-estimate-on-failure': ('  m_bIsMuted = false;\n  if (m_volumeTargetUnresponsive)', '  if (m_volumeTargetUnresponsive)'),
    'notice-before-retries': ('if (m_volumeReleaseFailures < MAX_VOLUME_RELEASE_FAILURES)', 'if (false)'),
    'notice-on-stale-route': ('if (!HasAudioControlLocked() || m_pressedVolumeGeneration != m_volumeGeneration)', 'if (!HasAudioControlLocked())'),
    'notice-at-shutdown': ('if (!HasAudioControlLocked() || m_pressedVolumeGeneration != m_volumeGeneration)', 'if (m_pressedVolumeGeneration != m_volumeGeneration)'),
    'held-key-as-presses': ('key.bHoldRepeat = true;', '/* unsafe: repeats stay presses */'),
    'late-press-continues-hold': ('m_heldInterval > 0 && gap > 2 * m_heldInterval', 'false'),
    'queued-tap-as-hold': ('    key.iDuration = 1;\n', ''),
    'hold-release-as-key': ('  key.bHoldRelease = true;\n', ''),
    'consume-local-fallback': ('if (action.GetID() == ACTION_VOLUME_UP ? cecDevice->VolumeUp() : cecDevice->VolumeDown())', 'if (true)'),
}


def run(out, controls, cec_include):
    source = source_text()
    reports = []
    for name, change in [('candidate', None)] + (list(CONTROLS.items()) if controls else []):
        text = source
        if change:
            for old, new in (change if isinstance(change, list) else [change]):
                assert old in text, (name, old)
                text = text.replace(old, new)
        cpp = out / (name + '.cpp')
        cpp.write_text(text)
        argv = [os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                '-Wno-unused-variable', '-pthread', '-fsanitize=address,undefined',
                '-fno-omit-frame-pointer', '-fno-pie', '-no-pie',
                '-I' + str(ROOT / 'xbmc'), '-I' + str(cec_include), str(cpp), '-o', str(out / name)]
        (out / (name + '.argv.json')).write_text(json.dumps(argv, indent=2) + '\n')
        compiled = subprocess.run(argv, capture_output=True, text=True, timeout=60)
        (out / (name + '.compile.log')).write_text(compiled.stdout + compiled.stderr)
        assert compiled.returncode == 0, name + ': ' + compiled.stderr
        p = subprocess.run([str(out / name)], capture_output=True, text=True, timeout=15,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0', 'UBSAN_OPTIONS': 'halt_on_error=1'})
        (out / (name + '.run.log')).write_text(p.stdout + p.stderr)
        if change:
            assert p.returncode != 0 and 'FAIL ' in p.stderr, name + ' did not fail semantically: ' + p.stdout + p.stderr
            reports.append(name + ': rejected (' + p.stderr.strip() + ')')
        else:
            assert p.returncode == 0, p.stdout + p.stderr
            reports.append(p.stdout.strip())
        print(reports[-1], flush=True)
    (out / 'results.json').write_text(json.dumps(reports, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--controls', action='store_true')
    parser.add_argument('--cec-include', type=Path, default=CEC_INCLUDE)
    args = parser.parse_args()
    if args.output:
        args.output.mkdir(parents=True, exist_ok=True)
        run(args.output, args.controls, args.cec_include)
    else:
        with tempfile.TemporaryDirectory(prefix='cec-tv-volume-') as temporary:
            run(Path(temporary), args.controls, args.cec_include)
