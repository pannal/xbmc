#!/usr/bin/env python3
"""Production CAMLCodec::ResetInternal() against a slow subtitle-probe restart.

Extracts the whole ResetInternal body and runs it with recording doubles for the
amcodec library, packet helpers and probe lifetime. The probe restart (which
first joins the previous probe, possibly blocked in a VFS read) advances a fake
clock past the no-output watchdog interval. The watchdog must measure from the
completed reset, so the restarted decoder gets a full interval. Host decision
test only, not a device measurement.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source, signature):
    start = source.index(signature)
    level = 0
    for index in range(source.index('{', start), len(source)):
        level += (source[index] == '{') - (source[index] == '}')
        if level == 0:
            return source[start:index + 1]
    raise ValueError(signature)


def body(source, signature):
    block = function(source, signature)
    return block[block.index('{') + 1:-1]


PREFIX = r'''
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>
#include <mutex>
struct CLog {template<class... T> static void Log(T&&...) {}};
constexpr int LOGDEBUG=0, DVD_PLAYSPEED_NORMAL=1000, TRICKMODE_NONE=0;
constexpr int VIDEO_BUFFER_DELAY_MS=1000;
constexpr double DVD_NOPTS_VALUE=-1e30;
enum class StreamHdrType {HDR_TYPE_NONE, HDR_TYPE_HDR10, HDR_TYPE_DOLBYVISION};
constexpr int AV_CODEC_ID_HEVC=173;
constexpr int AVCOL_RANGE_MPEG=1, AVCOL_PRI_BT709=1, AVCOL_TRC_BT709=1, AVCOL_SPC_BT709=1;
struct CDVDStreamInfo {
  StreamHdrType hdrType=StreamHdrType::HDR_TYPE_NONE;
  int width=3840, height=2160, codec=0;
  int colorRange=0, colorPrimaries=0, colorTransferCharacteristic=0, colorSpace=0;
  double aspect=16.0/9; bool interlaced=false;
  struct {int dv_profile=0, dv_bl_signal_compatibility_id=0;} dovi;
  int subtitleProbeSource=0;
};
// Fake wall clock: production reads std::chrono::system_clock::now().
struct FakeClock {
  static inline std::chrono::system_clock::time_point value{std::chrono::seconds(1000)};
  static std::chrono::system_clock::time_point now() {return value;}
  static void Advance(std::chrono::milliseconds d) {value+=d;}
};
struct VCodec {int cntl_handle=7;};
struct Packet {VCodec* codec=nullptr;};
struct Private {VCodec vcodec; Packet am_pkt; unsigned int liveBorderToken=0;bool liveFrameL5=false;bool originalP81=false;bool liveFELWithL5Scan=false;};
struct Dll {
  int resets=0;
  void codec_set_cntl_mode(VCodec*,int) {}
  void codec_pause(VCodec*) {}
  void codec_reset(VCodec*) {++resets; FakeClock::Advance(std::chrono::milliseconds(400));}
  std::vector<int> eos;
  void codec_set_eos(VCodec*,int value) {eos.push_back(value);}
  void codec_set_video_delay_limited_ms(VCodec*,int) {}
};
static std::chrono::milliseconds probeRetireDelay{0};
static int probeStarts=0;
static int liveStarts=0;
void dumpfile_close(Private*) {}
void dumpfile_open(Private*) {}
void am_packet_release(Packet*) {}
void am_packet_init(Packet*) {}
void pre_header_feeding(Private*,Packet*) {}
void aml_dv_backend_invalidate(void*) {}
uint64_t aml_dv_backend_epoch() {return 1;}
bool aml_subtitle_active_area_configure(int,int,bool,bool,int,double,bool,bool,void*) {return true;}
bool aml_dv_detect_active_area_enabled() {return false;}
void aml_subtitle_active_area_enable_decoder_live(int, unsigned int token, bool, bool) {assert(token); ++liveStarts;}
// Stops and joins the previous probe worker before starting the next one.
void aml_dv_detect_active_area_start() {++probeStarts; FakeClock::Advance(probeRetireDelay);}
struct CAMLCodec {
  bool m_abort=true, m_opened=true;
  int m_speed=DVD_PLAYSPEED_NORMAL;
  Dll dll; Dll* m_dll=&dll; Private priv; Private* am_private=&priv;
  void* m_dvSession=nullptr; uint64_t m_dvBackendEpoch=0; double m_dvBackendSampleTime=1;
  double m_cur_pts=1, m_last_pts=1, m_prev_last_pts=1;
  double m_felInputDts=1;
  std::vector<int> m_reorderQueue{1};
  struct PeakMeter {void Flush() {}}* m_peakMeter=nullptr;
  int m_repairExcursionRun=1, m_outPtsRingPos=1, m_outPtsRingCount=1, m_state=1;
  uint32_t m_vc1SkipConfirm = 1;
  bool m_vc1SkipRevert = true;
  int8_t m_vc1SkipHalf = 1;
  uint32_t m_repairStartPictures=1, m_repairStartAnchorRun=1;
  uint64_t m_repairStartAnchorPts=1;
  bool m_repairStartAnchored=true, m_repairCatchup=true;
  bool m_repairStartBehind=true;
  uint32_t m_repairStartVerifyRun=1;
  uint64_t m_vc1DtsShifted=1;
  uint32_t m_vc1DtsAlignFrames=1, m_vc1DtsLeadCount=1;
  uint32_t m_vc1DtsVerifyRemaining=1;
  uint8_t m_vc1DtsRecoveryRemaining=2;
  uint32_t m_vc1DtsVerifyFrames=1;
  int vc1SkipClears=0;
  std::mutex m_vc1SkipMutex;
  std::vector<int> m_vc1SkipSlots{1};
  unsigned m_vc1DtsOutputs=32;
  double m_vc1DtsRemainder=0.3;
  uint64_t m_vc1PendingAnchor=7, m_vc1InputIndex=8, m_vc1LastReorderIndex=1;
  void ClearVc1SkipSlots();
  unsigned vc1HeaderRestarts=0;
  void RestartVc1Headers(const CDVDStreamInfo&) {++vc1HeaderRestarts;}
  bool m_stream_eof=true, m_buffer_level_ready=true, m_no_data_since_reset=false;
  bool m_resetHoldsVideo=true, m_inputEnded=false;
  struct {int frames=1;} m_stillFrameDrain;
  float m_dataLevel=1;
  CDVDStreamInfo m_hints;
  StreamHdrType m_originalSourceHdrType=StreamHdrType::HDR_TYPE_NONE;
  std::chrono::system_clock::time_point m_tp_last_frame{};
  int m_decoder_timeout=5;
  void HoldVideo(bool) {}
  bool VideoRestartHoldWanted() {return false;}
  void SetPollDevice(int) {}
  void SetSpeedInternal(int) {}
  void ResetInternal();
  // The watchdog decision in GetPicture(): no frame within m_decoder_timeout.
  bool TimedOut() const {
    return FakeClock::now() - m_tp_last_frame > std::chrono::seconds(m_decoder_timeout);
  }
};
'''

TESTS = r'''
int main() {
  CAMLCodec sdr;
  sdr.m_hints.codec = AV_CODEC_ID_HEVC;
  sdr.m_hints.colorPrimaries = AVCOL_PRI_BT709;
  sdr.m_hints.colorTransferCharacteristic = AVCOL_TRC_BT709;
  sdr.m_hints.colorSpace = AVCOL_SPC_BT709;
  sdr.ResetInternal();
  assert(liveStarts == 0);
  assert(sdr.m_vc1DtsVerifyRemaining == 0 && sdr.m_vc1DtsVerifyFrames == 0);
  assert(!sdr.m_vc1SkipConfirm && !sdr.m_vc1SkipRevert && !sdr.m_vc1SkipHalf);
  assert(sdr.m_repairStartPictures == 0);
  assert(sdr.m_repairStartAnchorRun == 0);
  assert(sdr.m_repairStartAnchorPts == static_cast<uint64_t>(DVD_NOPTS_VALUE));
  assert(!sdr.m_repairStartBehind);
  assert(!sdr.m_repairStartAnchored && !sdr.m_repairCatchup && sdr.m_repairStartVerifyRun == 0);
  assert(sdr.vc1SkipClears == 1 && sdr.m_vc1SkipSlots.empty());
  assert(!sdr.m_vc1DtsOutputs && sdr.m_vc1PendingAnchor == UINT64_MAX);
  assert(sdr.m_vc1DtsRemainder == 0.0);
  sdr.m_hints.colorRange = AVCOL_RANGE_MPEG;
  sdr.priv.liveBorderToken = 1;
  sdr.ResetInternal();
  assert(liveStarts == 1);

  // A probe retirement longer than the watchdog interval must not turn the
  // first post-reset poll into a timeout (an unfair second escalation step).
  for (int delay : {0, 6000, 20000}) {
    probeRetireDelay = std::chrono::milliseconds(delay);
    CAMLCodec codec;
    codec.m_tp_last_frame = FakeClock::now();
    codec.ResetInternal();
    assert(codec.dll.resets == 1 && probeStarts > 0);
    assert(codec.m_felInputDts == DVD_NOPTS_VALUE);
    assert(!codec.TimedOut() && "watchdog must start after all reset work");
    FakeClock::Advance(std::chrono::seconds(codec.m_decoder_timeout));
    assert(!codec.TimedOut());
    FakeClock::Advance(std::chrono::milliseconds(1));
    assert(codec.TimedOut() && "a full interval after the reset still times out");
  }
  // A closed decoder returns early and leaves the watchdog untouched.
  CAMLCodec closed; closed.m_opened = false;
  closed.m_tp_last_frame = FakeClock::now() - std::chrono::seconds(9);
  closed.ResetInternal();
  assert(closed.TimedOut() && closed.dll.resets == 0);
  // A reset after the end of the input lets the decoder accept input again.
  CAMLCodec ended; ended.m_inputEnded = true;
  ended.ResetInternal();
  assert(ended.dll.eos == std::vector<int>{0} && !ended.m_inputEnded);
  ended.ResetInternal();
  assert(ended.dll.eos.size() == 1);
  std::puts("PASS: aml-reset-watchdog");
}
'''


def harness(root):
    aml = (root / 'xbmc/cores/VideoPlayer/DVDCodecs/Video/AMLCodec.cpp').read_text()
    reset = body(aml, 'void CAMLCodec::ResetInternal()')
    assert 'aml_dv_detect_active_area_start();' in reset
    reset = reset.replace('std::chrono::system_clock::now()', 'FakeClock::now()')
    clear = body(aml, 'void CAMLCodec::ClearVc1SkipSlots()')
    return PREFIX + 'void CAMLCodec::ClearVc1SkipSlots() { ++vc1SkipClears;' + clear + '}' + 'void CAMLCodec::ResetInternal() {' + reset + '}\n' + TESTS


def run(source, directory, label, expect_failure=False):
    path = directory / (label + '.cpp')
    path.write_text(source)
    exe = directory / label
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer', str(path), '-o', str(exe)],
                   check=True)
    result = subprocess.run([str(exe)], text=True, capture_output=True)
    if expect_failure:
        if result.returncode == 0:
            raise AssertionError('negative control was not rejected: ' + label)
        print('REJECTED:', label)
    elif result.returncode:
        raise AssertionError(result.stdout + result.stderr)
    else:
        print(result.stdout, end='')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT)
    parser.add_argument('--negative-controls', action='store_true')
    args = parser.parse_args()
    source = harness(args.root)
    with tempfile.TemporaryDirectory(prefix='aml-reset-watchdog-') as tmp:
        directory = Path(tmp)
        run(source, directory, 'aml-reset-watchdog')
        if args.negative_controls:
            stamp = '  m_tp_last_frame = FakeClock::now();\n'
            assert stamp in source
            early = source.replace(stamp, '', 1).replace(
                '  SetSpeedInternal(m_speed);\n', stamp + '  SetSpeedInternal(m_speed);\n', 1)
            run(early, directory, 'stamp-before-probe-restart', expect_failure=True)
            run(source.replace(stamp, '', 1), directory, 'no-stamp-after-reset', expect_failure=True)


if __name__ == '__main__':
    main()
