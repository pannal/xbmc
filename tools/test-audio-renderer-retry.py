#!/usr/bin/env python3
"""Exercise renderer admission and the real control queue selection with a simulated AE.

Use the same queue and frame fixtures as the paused-startup test. Replace decoder
and DSP work with counters so replaying a borrowed frame cannot pass unnoticed.
"""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
fixture = runpy.run_path(str(root / 'tools/test-audio-startup-resync-wait.py'))
audio = (root / 'xbmc/cores/VideoPlayer/VideoPlayerAudio.cpp').read_text()
between = fixture['between']
wait, selection, branch, hold = fixture['sources'](root)
src = fixture['HARNESS'].split('// A frame the codec just served')[0]
src = src.replace('  int buffered = 0;', r'''
  int calls = 0, failures = 0, written = 0, resumes = 0;
  bool IsValidFormat(const DVDAudioFrame&) { return stream; }
  void Drain() {}
  void Destroy(bool) { stream = false; }
  bool Create(const DVDAudioFrame&, int, bool) {
    ++calls;
    return stream = !suspended && calls > failures;
  }
  void Resume() { ++resumes; paused = false; }
  unsigned AddPackets(const DVDAudioFrame& frame) {
    CHECK(stream, "submitted to a missing renderer");
    written += frame.nb_frames - frame.framesOut;
    buffered = 19200;
    return frame.nb_frames - frame.framesOut;
  }
  int buffered = 0;''')
src = src.replace('struct Player {', r'''
struct CLog { template<typename... Args> static void Log(Args...) {} };
struct CServiceBroker {
  static CServiceBroker* GetActiveAE() { static CServiceBroker ae; return &ae; }
  bool IsSuspended() { return suspended; }
};
struct Player {
  int m_prevsynctype = 0, m_synctype = 0, prepared = 0;
  static constexpr int SYNC_RESAMPLE = 9, LOGERROR = 1, LOGDEBUG = 2;
  bool m_displayReset = false, change = false;
  struct Settings { bool load() const { return false; } } m_audioSettingsChanged;
  unsigned int m_rendererFailures = 0;
  struct Stream { int codec = 0, samplerate = 48000; } m_streaminfo;
  bool SwitchCodecIfNeeded() { m_displayReset = false; return change; }
''')
src = 'bool suspended = false;\n' + src.replace(
    'struct DVDAudioFrame {', 'struct DVDAudioFrame { struct { unsigned m_sampleRate=48000; } format;')
# Keep the production decode-vs-retry branch, reset handling, sink setup,
# hold, and startup threshold. Stub only the work between these sections.
method = audio[audio.index('bool CVideoPlayerAudio::ProcessDecoderOutput('):]
src = src[:src.index('  bool ProcessDecoderOutput')] + '''
  bool ProcessDecoderOutput(DVDAudioFrame& audioframe) {
''' + between(method, '  if (audioframe.nb_frames <= audioframe.framesOut)', '    audioframe.hasDownmix = false;') + '''
    if (codec.empty()) return false;
    ++decoderCalls;
    audioframe = codec.front();
    codec.pop_front();
''' + between(method, '    m_rendererPending = true;', '    // Passthrough codec toggles') + '''
''' + between(method, '    if (!m_audioSink.IsValidFormat(audioframe))', '    m_audioSink.SetDynamicRangeCompression') + '''
    ++prepared;
  }
''' + hold + '''
  int framesOutput = m_audioSink.AddPackets(audioframe);
''' + between(method, '  audioframe.framesOut += framesOutput;', '      m_stalled = false;') + '''
    }
  }
  return true;
}
''' + src[src.index('  // One pass of Process'):]
src = src.replace('@WAITS@', wait).replace('@SELECTION@', selection).replace('@BRANCH@', branch)
src += r'''
int main() {
  using S = IDVDStreamPlayer;
  for (bool raw : {false,true}) for (bool startup : {false,true}) {
    Player p;
    p.m_syncState = startup ? S::SYNC_STARTING : S::SYNC_INSYNC;
    p.m_speed = DVD_PLAYSPEED_NORMAL;
    p.m_audioSink.stream = false;
    p.codec.push_back(Block(1536, raw));
    p.codec.push_back(Block(512, raw));
    p.m_messageQueue.Put(CDVDMsg::DEMUXER_PACKET);
    suspended = true;
    CHECK(p.ProcessDecoderOutput(p.audioframe), "lost suspended frame");
    std::shared_ptr<CDVDMsg> msg;
    for (int i=0; i<20; ++i) {
      CHECK(p.Step(msg)==MSGQ_TIMEOUT, "packet may overwrite held frame");
      CHECK(p.m_messageQueue.timeouts.back() > 0ms, "busy poll");
    }
    CHECK(!p.m_audioSink.calls && !p.m_audioSink.written && !p.prepared &&
          p.m_syncState != S::SYNC_WAITSYNC, "false start");
    p.m_messageQueue.Put(CDVDMsg::GENERAL_RESYNC);
    CHECK(p.Step(msg)==MSGQ_OK && msg->type==CDVDMsg::GENERAL_RESYNC, "control blocked");
    p.m_paused = true;
    suspended = false;
    p.Step(msg);
    CHECK(!p.m_audioSink.calls, "created during pause");
    p.m_paused = false;
    p.m_displayReset = true;
    p.m_audioSink.failures = 1; // suspension race inside MakeStream
    p.Step(msg);
    CHECK(p.m_audioSink.calls==1 && !p.m_audioSink.written && !p.prepared, "failed Create advanced");
    p.Step(msg);
    CHECK(p.decoderCalls==1 && p.prepared==1 && p.m_audioSink.written==1536 &&
          p.m_audioSink.calls==2 && !p.m_displayReset, "retry lost or duplicated first frame");
    CHECK(p.m_audioSink.resumes==!startup && (p.m_syncState==S::SYNC_WAITSYNC)==startup,
          "wrong startup/resume state");
  }
  for (bool rateChange : {false,true}) {
    Player p;
    p.m_syncState = S::SYNC_STARTING;
    p.m_audioSink.stream = false;
    p.m_displayReset = true;
    p.codec.push_back(Block(1536, true));
    if (rateChange) p.m_streaminfo.samplerate = 0;
    suspended = true;
    p.ProcessDecoderOutput(p.audioframe);
    CHECK(p.m_displayReset, "queried stale display capabilities");
    suspended = false;
    p.change = true;
    p.ProcessDecoderOutput(p.audioframe);
    CHECK(!p.audioframe.nb_frames && !p.m_audioSink.calls, "wrote old codec after reset");
  }
  {
    Player p;
    p.m_syncState = S::SYNC_STARTING;
    p.m_audioSink.stream = false;
    p.m_audioSink.failures = 3;
    p.m_eofDraining = p.m_eofPending = p.onlyPrioMsgs = true;
    p.codec.push_back(Block(1536));
    p.codec.push_back(Block(512));
    std::shared_ptr<CDVDMsg> msg;
    for (int i=0; i<3; ++i) p.Step(msg);
    CHECK(p.m_eofPending && p.m_eofDraining, "early EOF on renderer failure");
    p.Step(msg);
    CHECK(p.m_audioSink.written==512, "drain lost following frame");
    p.Step(msg);
    CHECK(!p.m_eofPending && !p.m_eofDraining, "drain never finished");
  }
  for (int event : {0,1,2}) {
    Player p;
    p.m_syncState = S::SYNC_STARTING;
    p.m_audioSink.stream = false;
    p.codec.push_back(Block(1536));
    p.codec.push_back(Block(512));
    suspended = true;
    p.ProcessDecoderOutput(p.audioframe);
    suspended = false;
    if (event==0) p.audioframe.nb_frames = 0; // flush/reset
    if (event==1) p.m_displayReset = p.change = true;
    if (event==2) p.m_audioSink.failures = 100;
    for (int i=0; i<5 && p.audioframe.nb_frames; i++) p.ProcessDecoderOutput(p.audioframe);
    CHECK(!p.audioframe.nb_frames && !p.m_audioSink.written && p.m_syncState==S::SYNC_STARTING,
          "failed to retire unavailable or obsolete frame");
    p.m_audioSink.failures = 0;
    p.ProcessDecoderOutput(p.audioframe);
    CHECK(p.m_audioSink.written==512 && p.decoderCalls==2, "fresh frame blocked");
  }
  std::cout << "PASS: renderer suspension, retry, controls, reset, codec change and failure bounds\n";
}
'''
with tempfile.TemporaryDirectory(prefix='audio-renderer-') as tmp:
    exe = Path(tmp) / 'test'
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Werror', '-fsanitize=address,undefined',
                    '-no-pie', '-x', 'c++', '-', '-o', exe], input=src, text=True, check=True)
    subprocess.run([exe], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
