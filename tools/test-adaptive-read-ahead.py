#!/usr/bin/env python3
"""Exercise the selected input policy and real VideoPlayer message queues.

Use the lifecycle fixture's messages, event and log stubs. Drive the production
queue with synthetic packet sizes and timestamps, without allocating payloads,
running an add-on or advancing the playback clock.
"""
from pathlib import Path
import runpy
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PLAYER = ROOT / 'xbmc/cores/VideoPlayer'
fixture = runpy.run_path(str(ROOT / 'tools/test-player-lifecycle.py'))
block = fixture['block']


def harness():
    player = (PLAYER / 'VideoPlayer.cpp').read_text()
    header = (PLAYER / 'DVDMessageQueue.h').read_text()
    queue = (PLAYER / 'DVDMessageQueue.cpp').read_text()
    # The final input may differ from the one selected before an HLS redirect.
    opening = block(player, 'bool CVideoPlayer::OpenInputStream(')
    assert opening.index('ReopenIfRedirectedToHls(') < opening.index('ConfigureQueueReadAhead();')
    source = fixture['harness'](ROOT).split('struct DVDMessageListItem')[0]
    source = source.replace('int iSize=7;', 'int iSize=7; double dts=DVD_NOPTS_VALUE, pts=DVD_NOPTS_VALUE;')
    source += '\n#include <cmath>\nstruct CEvent : Event { explicit CEvent(bool) {} };\n'
    source += header[header.index('struct DVDMessageListItem'):]
    source += queue[queue.index('CDVDMessageQueue::CDVDMessageQueue('):
                    queue.index('void CDVDMessageQueue::WaitUntilEmpty(')]
    source += queue[queue.index('int CDVDMessageQueue::GetLevel('):]
    video = (PLAYER / 'VideoPlayerVideo.cpp').read_text()
    return (source + INPUTS + block(player, 'void CVideoPlayer::ConfigureQueueReadAhead(')
            + block(video, 'bool CVideoPlayerVideo::AcceptsData(') + TESTS)


INPUTS = r'''
enum DVDStreamType { DVDSTREAM_TYPE_FILE, DVDSTREAM_TYPE_HTTP, DVDSTREAM_TYPE_FFMPEG,
                     DVDSTREAM_TYPE_DVD, DVDSTREAM_TYPE_BLURAY, DVDSTREAM_TYPE_ADDON };
struct CDVDInputStream {
  explicit CDVDInputStream(DVDStreamType type) : type(type) {}
  virtual ~CDVDInputStream() = default;
  bool IsStreamType(DVDStreamType t) const { return t == type; }
  DVDStreamType type;
};
struct CInputStreamAddon : CDVDInputStream {
  CInputStreamAddon(std::string id, bool network, bool demux = true)
    : CDVDInputStream(DVDSTREAM_TYPE_ADDON), id(id), network(network), demux(demux) {}
  CInputStreamAddon* GetIDemux() { return demux ? this : nullptr; }
  const std::string& ID() const { return id; }
  bool GetURL() const { return network; }
  std::string id;
  bool network, demux;
};
namespace URIUtils { bool IsInternetStream(bool network) { return network; } }
struct CVideoPlayerVideo {
  CDVDMessageQueue& m_messageQueue;
  bool AcceptsData() const;
};
struct CVideoPlayer {
  void ConfigureQueueReadAhead();
  std::shared_ptr<CDVDInputStream> m_pInputStream;
  CDVDMessageQueue audio{"audio"}, video{"video"};
  CDVDMessageQueue *m_VideoPlayerAudio=&audio, *m_VideoPlayerVideo=&video;
  double m_messageQueueTimeSize=16;
  bool m_inputTimeBound=false;
};
'''

TESTS = r'''
static auto packet(double seconds, int size=1024, bool ptsOnly=false)
{
  auto msg = std::make_shared<CDVDMsgDemuxerPacket>(0);
  DemuxPacket* p = msg->GetPacket();
  p->iSize = size;
  if (seconds != DVD_NOPTS_VALUE)
  {
    p->pts = DVD_SEC_TO_TIME(seconds);
    if (!ptsOnly)
      p->dts = p->pts;
  }
  return msg;
}

static auto pop(CDVDMessageQueue& q)
{
  std::shared_ptr<CDVDMsg> msg;
  assert(q.Get(msg, 0ms) == MSGQ_OK);
  return msg;
}

int main()
{
  CVideoPlayer player;
  auto& video = player.video;
  auto& audio = player.audio;
  CVideoPlayerVideo consumer{video};
  video.SetMaxDataSize(256 * 1024 * 1024);
  audio.SetMaxDataSize(36 * 1024 * 1024);
  auto open = [&](std::shared_ptr<CDVDInputStream> input, bool bounded) {
    player.m_pInputStream = input;
    player.ConfigureQueueReadAhead();
    for (auto* q : {&audio, &video})
    {
      q->Init();
      assert(q->Put(packet(36)) == MSGQ_OK);
      q->Put(packet(51));
      assert(!q->IsFull());
      q->Put(packet(52));
      assert(q->IsFull() == bounded);
      q->Flush(CDVDMsg::NONE);
      assert(!q->IsFull());
    }
    // At low bitrate the old policy accepts the entire reported 36..500 s
    // range. Stop as soon as the real player would suspend demux reads.
    for (int t=36; t<=500 && consumer.AcceptsData(); ++t)
      video.Put(packet(t, 500000));
    assert(video.GetTimeSizeSeconds() == (bounded ? 16 : 464));
    assert(video.GetDataSize() == (bounded ? 17 : 465) * 500000);
    video.Flush();
    assert(consumer.AcceptsData());
  };

  // Reuse the same queues across opens. A prior add-on must not change
  // native file (including FEL), FFmpeg, or other input policies.
  open(std::make_shared<CInputStreamAddon>("inputstream.sabr", false), true);
  open(std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_FILE), false);
  open(std::make_shared<CInputStreamAddon>("inputstream.adaptive", true), true);
  open(std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_HTTP), false);
  open(std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_FFMPEG), false);
  open(std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_BLURAY), true);
  open(std::make_shared<CDVDInputStream>(DVDSTREAM_TYPE_DVD), true);
  open(std::make_shared<CInputStreamAddon>("inputstream.adaptive", false), false);
  open(std::make_shared<CInputStreamAddon>("inputstream.ffmpegdirect", true), false);
  open(std::make_shared<CInputStreamAddon>("inputstream.adaptive", true, false), false);
  open(std::make_shared<CInputStreamAddon>("inputstream.sabr", true, false), false);
  open(std::make_shared<CInputStreamAddon>("inputstream.sabr", true), true);

  // The producer pauses at the time limit. Draining one packet allows the
  // next representation to enter behind the original packets, in FIFO order.
  for (int i=0; i<=16; ++i)
  {
    assert(!video.IsFull());
    video.Put(packet(i, 1000, true));
  }
  assert(video.IsFull() && video.GetDataSize() == 17000);
  auto first = pop(video);
  assert(!video.IsFull());
  video.PutBack(first);
  assert(video.IsFull() && pop(video) == first);
  auto change = std::make_shared<CDVDMsg>(CDVDMsg::GENERAL_STREAMCHANGE);
  video.Put(change);
  video.Put(packet(17));
  assert(video.IsFull());
  for (int i=1; i<=16; ++i)
  {
    auto msg = std::static_pointer_cast<CDVDMsgDemuxerPacket>(pop(video));
    assert(msg->packet.pts == DVD_SEC_TO_TIME(i));
    assert(msg->packet.dts == DVD_NOPTS_VALUE);
  }
  assert(pop(video) == change);
  pop(video);
  assert(!video.IsFull() && !video.HasMessages());

  // A seek clears stale timestamps. A discontinuity must not wedge the
  // producer, and a queue with no usable timestamps still has its byte cap.
  for (auto* q : {&audio, &video})
  {
    q->Put(packet(100));
    q->Put(packet(116));
    assert(q->IsFull());
    q->Flush();
    q->Put(packet(300));
    q->Put(packet(0));
    assert(!q->IsFull());
    pop(*q);
    q->Put(packet(16));
    assert(q->IsFull());
    q->Flush();
    q->Put(packet(DVD_NOPTS_VALUE, q->GetMaxDataSize()-1));
    assert(!q->IsFull());
    q->Put(packet(DVD_NOPTS_VALUE, 1));
    assert(q->IsFull());
    q->End();
  }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='adaptive-read-ahead-') as tmp:
        cpp = Path(tmp) / 'test.cpp'
        exe = Path(tmp) / 'test'
        cpp.write_text(harness())
        subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                        str(cpp), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True, timeout=10)
    print('PASS: adaptive queue limits, input changes, timestamp fallback, FIFO, drain and seek')


if __name__ == '__main__':
    main()
