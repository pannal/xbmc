#!/usr/bin/env python3
"""Exercise the actual Dolby prime encoder's frame-geometry and rewrite handling."""

import pathlib
import subprocess
import sys
import tempfile

root = pathlib.Path(__file__).resolve().parents[1]
source = (root / "xbmc/cores/AudioEngine/Engines/ActiveAE/ActiveAESink.cpp").read_text()
params = source[source.index("struct SilenceParams"):source.index("uint64_t Ac3Layout")]
encoder = source[source.index("std::vector<std::vector<uint8_t>> EncodeSilence"):
                 source.index("// TrueHD has no on-device encoder")]
if "--negative-control" in sys.argv:
    encoder = encoder.replace("ctx->frame_size != 6 * 256", "false", 1)

driver = r"""
#include <cassert>
#include <cstdint>
#include <vector>
enum AVCodecID { AV_CODEC_ID_NONE, AV_CODEC_ID_AC3, AV_CODEC_ID_EAC3 };
constexpr int AV_SAMPLE_FMT_FLTP = 1, LOGWARNING = 1, LOGDEBUG = 2;
int warnings = 0;
struct CLog {
  template<typename... T> static void Log(int level, const char*, T...) {
    if (level == LOGWARNING) ++warnings;
  }
};
struct AVCodec {};
struct Layout { int nb_channels = 2; };
struct AVCodecContext {
  int sample_fmt = 0, sample_rate = 0, frame_size = 0;
  int64_t bit_rate = 0;
  Layout ch_layout;
};
struct AVFrame {
  int nb_samples = 0, format = 0, sample_rate = 0;
  int64_t pts = 0;
  Layout ch_layout;
  uint8_t** extended_data = nullptr;
};
struct AVPacket { uint8_t* data = nullptr; int size = 0; };
struct CAEStreamInfo {
  enum DataType { STREAM_TYPE_AC3, STREAM_TYPE_EAC3 };
  DataType m_type;
  unsigned int m_repeat = 0;
};
int frameSamples = 1536, sends = 0, queued = 0;
bool rewrite = true, openFails = false;
CAEStreamInfo::DataType expectedType = CAEStreamInfo::STREAM_TYPE_EAC3;
struct CAEBitstreamSilence {
  static bool Generate(const CAEStreamInfo& info, const uint8_t*, unsigned int,
                       std::vector<uint8_t>& out) {
    assert(info.m_type == expectedType && info.m_repeat == 1);
    if (!rewrite) return false;
    out = {0};
    return true;
  }
};
const AVCodec* avcodec_find_encoder(AVCodecID) { static AVCodec c; return &c; }
AVCodecContext* avcodec_alloc_context3(const AVCodec*) { return new AVCodecContext; }
AVFrame* av_frame_alloc() { return new AVFrame; }
AVPacket* av_packet_alloc() { return new AVPacket; }
int av_channel_layout_from_mask(Layout*, uint64_t) { return 0; }
int avcodec_open2(AVCodecContext* c, const AVCodec*, void*) {
  c->frame_size = frameSamples;
  return openFails ? -1 : 0;
}
int av_channel_layout_copy(Layout* dst, const Layout* src) { *dst = *src; return 0; }
int av_frame_get_buffer(AVFrame*, int) { return 0; }
void av_samples_set_silence(uint8_t**, int, int, int, int) {}
int avcodec_send_frame(AVCodecContext*, AVFrame*) { ++sends; ++queued; return 0; }
int avcodec_receive_packet(AVCodecContext*, AVPacket* p) {
  static uint8_t bytes[] = {7};
  if (!queued) return -1;
  --queued;
  p->data = bytes; p->size = 1;
  return 0;
}
void av_packet_unref(AVPacket*) {}
void av_packet_free(AVPacket** p) { delete *p; *p = nullptr; }
void av_frame_free(AVFrame** p) { delete *p; *p = nullptr; }
void avcodec_free_context(AVCodecContext** p) { delete *p; *p = nullptr; }
""" + params + encoder + r"""
int main() {
  SilenceParams p{AV_CODEC_ID_EAC3, 3, 682666};
  frameSamples = 768;
  auto shortFrames = EncodeSilence(p, 32000, 2);
  assert(shortFrames.empty() && sends == 0);
  frameSamples = 1536;
  auto silent = EncodeSilence(p, 48000, 2);
  assert(silent.size() == 2 && silent[0] == std::vector<uint8_t>{0}
         && silent[1] == std::vector<uint8_t>{0});
  rewrite = false;
  int beforeFallback = warnings;
  auto fallback = EncodeSilence(p, 48000, 2);
  assert(fallback.size() == 2 && fallback[0] == std::vector<uint8_t>{7}
         && warnings == beforeFallback + 1);
  rewrite = true;
  p.codec = AV_CODEC_ID_AC3;
  expectedType = CAEStreamInfo::STREAM_TYPE_AC3;
  auto ac3 = EncodeSilence(p, 48000, 2);
  assert(ac3.size() == 2 && ac3[0] == std::vector<uint8_t>{0});
  openFails = true;
  assert(EncodeSilence(p, 48000, 2).empty());
}
"""

with tempfile.TemporaryDirectory() as directory:
    path = pathlib.Path(directory)
    (path / "test.cpp").write_text(driver)
    subprocess.run(["g++", "-std=c++17", str(path / "test.cpp"), "-o", str(path / "test")],
                   check=True)
    subprocess.run([str(path / "test")], check=True)
print("Dolby prime encoding tests passed")
