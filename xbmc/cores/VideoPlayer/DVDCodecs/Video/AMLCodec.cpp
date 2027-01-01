/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "AMLCodec.h"
#include "messaging/ApplicationMessenger.h"

#include "DynamicDll.h"
#include "ServiceBroker.h"
#include "aom_integer.h"
#include "application/ApplicationComponents.h"
#include "application/ApplicationPowerHandling.h"
#include "cores/VideoPlayer/Interface/TimingConstants.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "cores/VideoPlayer/VideoRenderers/RenderFlags.h"
#include "cores/VideoPlayer/VideoRenderers/RenderManager.h"
#include "obu_util.h"
#include "settings/AdvancedSettings.h"
#include "settings/DisplaySettings.h"
#include "settings/MediaSettings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "utils/AMLDecoderPts.h"
#include "utils/AMLUtils.h"
#include "utils/AMLVideoMute.h"
#include "utils/StreamDetails.h"
#include "utils/StringUtils.h"
#include "utils/TimeUtils.h"
#include "utils/log.h"
#include "windowing/GraphicContext.h"

#include "platform/linux/SysfsPath.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <queue>
#include <random>
#include <signal.h>
#include <sstream>
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/poll.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace
{

std::mutex pollSyncMutex;

}

// amcodec include
extern "C" {
#include <amcodec/codec.h>
}  // extern "C"

CEvent g_aml_sync_event;

class PosixFile
{
public:
  PosixFile() :
    m_fd(-1)
  {
  }

  PosixFile(int fd) :
    m_fd(fd)
  {
  }

  ~PosixFile()
  {
    if (m_fd >= 0)
     close(m_fd);
  }

  bool Open(const std::string &pathName, int flags)
  {
    m_fd = open(pathName.c_str(), flags);
    return m_fd >= 0;
  }

  int GetDescriptor() const { return m_fd; }

  int IOControl(unsigned long request, void *param)
  {
    return ioctl(m_fd, request, param);
  }

private:
  int m_fd;
};

typedef struct {
  bool          noblock;
  int           video_pid;
  int           video_type;
  stream_type_t stream_type;
  unsigned int  format;
  unsigned int  width;
  unsigned int  height;
  unsigned int  rate;
  unsigned int  extra;
  unsigned int  status;
  unsigned int  ratio;
  unsigned long long ratio64;
  void          *param;
  dec_mode_t    dec_mode;
  enum FRAME_BASE_VIDEO_PATH video_path;
  unsigned int  dv_enable;
} aml_generic_param;

class DllLibamCodecInterface
{
public:
  virtual ~DllLibamCodecInterface() {};

  virtual int codec_init(codec_para_t *pcodec)=0;
  virtual int codec_close(codec_para_t *pcodec)=0;
  virtual int codec_reset(codec_para_t *pcodec)=0;
  virtual int codec_pause(codec_para_t *pcodec)=0;
  virtual int codec_resume(codec_para_t *pcodec)=0;
  virtual int codec_write(codec_para_t *pcodec, void *buffer, int len)=0;
  virtual int codec_checkin_pts_us64(codec_para_t *pcodec, unsigned long long pts)=0;
  virtual int codec_get_vbuf_state(codec_para_t *pcodec, struct buf_status *buf)=0;
  virtual int codec_get_vdec_state(codec_para_t *pcodec, struct vdec_status *vdec)=0;
  virtual int codec_get_vdec_info(codec_para_t *pcodec, struct vdec_info *vdec) = 0;

  virtual int codec_init_cntl(codec_para_t *pcodec)=0;
  virtual int codec_poll_cntl(codec_para_t *pcodec)=0;
  virtual int codec_set_cntl_mode(codec_para_t *pcodec, unsigned int mode)=0;
  virtual int codec_set_eos(codec_para_t *pcodec, int is_eos)=0;
  virtual int codec_set_cntl_avthresh(codec_para_t *pcodec, unsigned int avthresh)=0;
  virtual int codec_set_cntl_syncthresh(codec_para_t *pcodec, unsigned int syncthresh)=0;

  virtual int codec_set_av_threshold(codec_para_t *pcodec, int threshold)=0;
  virtual int codec_set_video_delay_limited_ms(codec_para_t *pcodec,int delay_ms)=0;
  virtual int codec_get_video_delay_limited_ms(codec_para_t *pcodec,int *delay_ms)=0;
  virtual int codec_get_video_cur_delay_ms(codec_para_t *pcodec,int *delay_ms)=0;
};

class DllLibAmCodec : public DllDynamic, DllLibamCodecInterface
{
  // libamcodec is static linked into libamcodec.so
  DECLARE_DLL_WRAPPER(DllLibAmCodec, "libamcodec.so")

  DEFINE_METHOD1(int, codec_init,               (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_close,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_reset,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_pause,              (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_resume,             (codec_para_t *p1))
  DEFINE_METHOD3(int, codec_write,              (codec_para_t *p1, void *p2, int p3))
  DEFINE_METHOD2(int, codec_checkin_pts_us64,   (codec_para_t *p1, unsigned long long p2))
  DEFINE_METHOD2(int, codec_get_vbuf_state,     (codec_para_t *p1, struct buf_status * p2))
  DEFINE_METHOD2(int, codec_get_vdec_state,     (codec_para_t *p1, struct vdec_status * p2))
  DEFINE_METHOD2(int, codec_get_vdec_info,      (codec_para_t *p1, struct vdec_info * p2))

  DEFINE_METHOD1(int, codec_init_cntl,          (codec_para_t *p1))
  DEFINE_METHOD1(int, codec_poll_cntl,          (codec_para_t *p1))
  DEFINE_METHOD2(int, codec_set_cntl_mode,      (codec_para_t *p1, unsigned int p2))
  DEFINE_METHOD2(int, codec_set_eos,            (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_set_cntl_avthresh,  (codec_para_t *p1, unsigned int p2))
  DEFINE_METHOD2(int, codec_set_cntl_syncthresh,(codec_para_t *p1, unsigned int p2))

  DEFINE_METHOD2(int, codec_set_av_threshold,   (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_set_video_delay_limited_ms, (codec_para_t *p1, int p2))
  DEFINE_METHOD2(int, codec_get_video_delay_limited_ms, (codec_para_t *p1, int *p2))
  DEFINE_METHOD2(int, codec_get_video_cur_delay_ms, (codec_para_t *p1, int *p2))

  BEGIN_METHOD_RESOLVE()
    RESOLVE_METHOD(codec_init)
    RESOLVE_METHOD(codec_close)
    RESOLVE_METHOD(codec_reset)
    RESOLVE_METHOD(codec_pause)
    RESOLVE_METHOD(codec_resume)
    RESOLVE_METHOD(codec_write)
    RESOLVE_METHOD(codec_checkin_pts_us64)
    RESOLVE_METHOD(codec_get_vbuf_state)
    RESOLVE_METHOD(codec_get_vdec_state)
    RESOLVE_METHOD(codec_get_vdec_info)

    RESOLVE_METHOD(codec_init_cntl)
    RESOLVE_METHOD(codec_poll_cntl)
    RESOLVE_METHOD(codec_set_cntl_mode)
    RESOLVE_METHOD(codec_set_eos)
    RESOLVE_METHOD(codec_set_cntl_avthresh)
    RESOLVE_METHOD(codec_set_cntl_syncthresh)

    RESOLVE_METHOD(codec_set_av_threshold)
    RESOLVE_METHOD(codec_set_video_delay_limited_ms)
    RESOLVE_METHOD(codec_get_video_delay_limited_ms)
    RESOLVE_METHOD(codec_get_video_cur_delay_ms)
  END_METHOD_RESOLVE()

public:
  void codec_init_para(aml_generic_param *p_in, codec_para_t *p_out)
  {
    memset(p_out, 0x00, sizeof(codec_para_t));

    // direct struct usage, we do not know which flavor
    // so just use what we get from headers and pray.
    p_out->handle             = -1; //init to invalid
    p_out->cntl_handle        = -1;
    p_out->sub_handle         = -1;
    p_out->audio_utils_handle = -1;
    p_out->has_video          = 1;
    p_out->noblock            = p_in->noblock;
    p_out->video_pid          = p_in->video_pid;
    p_out->video_type         = p_in->video_type;
    p_out->stream_type        = p_in->stream_type;
    p_out->am_sysinfo.format  = p_in->format;
    p_out->am_sysinfo.width   = p_in->width;
    p_out->am_sysinfo.height  = p_in->height;
    p_out->am_sysinfo.rate    = p_in->rate;
    p_out->am_sysinfo.extra   = p_in->extra;
    p_out->am_sysinfo.status  = p_in->status;
    p_out->am_sysinfo.ratio   = p_in->ratio;
    p_out->am_sysinfo.ratio64 = p_in->ratio64;
    p_out->am_sysinfo.param   = p_in->param;
    p_out->dec_mode           = p_in->dec_mode;
    p_out->video_path         = p_in->video_path;
    p_out->dv_enable          = p_in->dv_enable;
  }
};

//-----------------------------------------------------------------------------------
//-----------------------------------------------------------------------------------
// AppContext - Application state
#define MODE_3D_DISABLE         0x00000000
#define MODE_3D_ENABLE          0x00000001
#define MODE_3D_FA              0x00000020
#define MODE_3D_LR              0x00000101
#define MODE_3D_LR_SWITCH       0x00000501
#define MODE_3D_BT              0x00000201
#define MODE_3D_BT_SWITCH       0x00000601
#define MODE_3D_TO_2D_L         0x00000200
#define MODE_3D_TO_2D_R         0x00000400
#define MODE_3D_TO_2D_T         0x00000202
#define MODE_3D_TO_2D_B         0x00000a02
#define MODE_3D_OUT_TB          0x00010000
#define MODE_3D_OUT_LR          0x00020000

#define PTS_FREQ        90000

#define UNIT_FREQ       96000
#define AV_SYNC_THRESH  PTS_FREQ*30

namespace
{
// Decoder overrides follow VideoPlayerVideo's 5..120 fps timing window. This
// does not limit stream-hint timing: unusual rates keep their established value.
constexpr unsigned int MIN_DECODER_VIDEO_RATE = UNIT_FREQ / 120;
constexpr unsigned int MAX_DECODER_VIDEO_RATE = UNIT_FREQ / 5;

unsigned int VideoRateFromHints(int fpsRate, int fpsScale, unsigned int fields = 1)
{
  constexpr unsigned int fallback = 3203; // Rounded 96000 * 1001 / 30000.
  if (fpsRate <= 0 || fpsScale <= 0)
    return fallback;
  const uint64_t numerator = static_cast<uint64_t>(UNIT_FREQ) * fpsScale * fields;
  const uint64_t duration = (numerator + fpsRate / 2) / fpsRate;
  // Keep positive, representable stream timing, including rates outside the
  // decoder override window. int consumers must not receive a wrapped duration.
  return duration > 0 && duration <= static_cast<uint64_t>(std::numeric_limits<int>::max())
             ? static_cast<unsigned int>(duration)
             : fallback;
}
} // namespace

#define TRICKMODE_NONE  0x00
#define TRICKMODE_I     0x01
#define TRICKMODE_FFFB  0x02

static const uint64_t UINT64_0 = 0x8000000000000000ULL;

#define EXTERNAL_PTS    (1)
#define SYNC_OUTSIDE    (2)
#define KEYFRAME_PTS_ONLY 0x100

// missing tags
#ifndef CODEC_TAG_VC_1
#define CODEC_TAG_VC_1  (0x312D4356)
#endif

#ifndef HAS_LIBAMCODEC_VP9
#define VFORMAT_VP9           VFORMAT_UNSUPPORT
#define VIDEO_DEC_FORMAT_VP9  VIDEO_DEC_FORMAT_MAX
#endif

#define CODEC_TAG_RV30  (0x30335652)
#define CODEC_TAG_RV40  (0x30345652)
#define CODEC_TAG_MJPEG (0x47504a4d)
#define CODEC_TAG_mjpeg (0x47504a4c)
#define CODEC_TAG_jpeg  (0x6765706a)
#define CODEC_TAG_mjpa  (0x61706a6d)

#define RW_WAIT_TIME    (5 * 1000) // 20ms

static constexpr int VIDEO_BUFFER_DELAY_MS = 1000;

#define P_PRE           (0x02000000)
#define F_PRE           (0x03000000)
#define PLAYER_SUCCESS          (0)
#define PLAYER_FAILED           (-(P_PRE|0x01))
#define PLAYER_NOMEM            (-(P_PRE|0x02))
#define PLAYER_EMPTY_P          (-(P_PRE|0x03))

#define PLAYER_WR_FAILED        (-(P_PRE|0x21))
#define PLAYER_WR_EMPTYP        (-(P_PRE|0x22))
#define PLAYER_WR_FINISH        (P_PRE|0x1)

#define PLAYER_PTS_ERROR        (-(P_PRE|0x31))
#define PLAYER_UNSUPPORT        (-(P_PRE|0x35))
#define PLAYER_CHECK_CODEC_ERROR  (-(P_PRE|0x39))

#define HDR_BUF_SIZE 1024
typedef struct hdr_buf {
    char *data;
    int size;
} hdr_buf_t;

typedef struct am_packet {
    AVPacket      avpkt;
    uint64_t      avpts;
    uint64_t      avdts;
    int           avduration;
    int           isvalid;
    int           newflag;
    uint64_t      lastpts;
    unsigned char *data;
    unsigned char *buf;
    int           data_size;
    int           buf_size;
    hdr_buf_t     *hdr;
    codec_para_t  *codec;
} am_packet_t;

typedef enum {
    AM_STREAM_UNKNOWN = 0,
    AM_STREAM_TS,
    AM_STREAM_PS,
    AM_STREAM_ES,
    AM_STREAM_RM,
    AM_STREAM_AUDIO,
    AM_STREAM_VIDEO,
} pstream_type;

typedef struct am_private_t
{
  am_packet_t       am_pkt;
  hdr_buf_t         hdr_buf;
  aml_generic_param gcodec;
  codec_para_t      vcodec;
  unsigned int      liveBorderToken;
  bool              originalP81;
  bool              convertProfile7;
  bool              liveFrameL5;
  bool              liveFELWithL5Scan;

  pstream_type      stream_type;
  int               check_first_pts;

  vformat_t         video_format;
  int               video_pid;
  unsigned int      video_codec_id;
  unsigned int      video_codec_tag;
  vdec_type_t       video_codec_type;
  unsigned int      video_width;
  unsigned int      video_height;
  unsigned int      video_ratio;
  unsigned int      video_ratio64;
  // Presentation can refresh the rate while the decoder reads frame/drain
  // timing. Session permits exclude teardown, not concurrent normal operations.
  std::atomic<unsigned int> video_rate{0};
  unsigned int      video_rotation_degree;
  FFmpegExtraData   extradata;
  DllLibAmCodec     *m_dll;

  int               dumpfile;
  bool              dumpdemux;
} am_private_t;

typedef struct vframe_states
{
  int vf_pool_size;
  int buf_free_num;
  int buf_recycle_num;
  int buf_avail_num;
} vframe_states_t;

/*************************************************************************/
/*************************************************************************/
void dumpfile_open(am_private_t *para)
{
  if (para->dumpdemux)
  {
    static int amcodec_dumpid = 0;
    char dump_path[128] = {0};
    sprintf(dump_path, "/temp/dump_amcodec-%d.dat", amcodec_dumpid++);

    para->dumpfile = open(dump_path, O_CREAT | O_RDWR, 0666);
  }
}
void dumpfile_close(am_private_t *para)
{
  if (para->dumpdemux && para->dumpfile != -1)
    close(para->dumpfile), para->dumpfile = -1;
}
void dumpfile_write(am_private_t *para, void* buf, int bufsiz)
{
  if (!buf)
  {
    CLog::Log(LOGERROR, "dumpfile_write: wtf ? buf is null, bufsiz({:d})", bufsiz);
    return;
  }

  if (para->dumpdemux && para->dumpfile != -1)
    write(para->dumpfile, buf, bufsiz);
}

static vformat_t codecid_to_vformat(enum AVCodecID id)
{
  vformat_t format;
  switch (id)
  {
    case AV_CODEC_ID_MPEG1VIDEO:
    case AV_CODEC_ID_MPEG2VIDEO:
      format = VFORMAT_MPEG12;
      break;
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_MPEG4:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
    case AV_CODEC_ID_MSMPEG4V2:
    case AV_CODEC_ID_MSMPEG4V3:
    case AV_CODEC_ID_FLV1:
      format = VFORMAT_MPEG4;
      break;
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
    case AV_CODEC_ID_RV30:
    case AV_CODEC_ID_RV40:
      format = VFORMAT_REAL;
      break;
    case AV_CODEC_ID_H264:
      format = VFORMAT_H264;
      break;
    /*
    case AV_CODEC_ID_H264MVC:
      // H264 Multiview Video Coding (3d blurays)
      format = VFORMAT_H264MVC;
      break;
    */
    case AV_CODEC_ID_MJPEG:
      format = VFORMAT_MJPEG;
      break;
    case AV_CODEC_ID_VC1:
    case AV_CODEC_ID_WMV3:
      format = VFORMAT_VC1;
      break;
    case AV_CODEC_ID_VP9:
      format = VFORMAT_VP9;
      break;
    case AV_CODEC_ID_AV1:
      format = VFORMAT_AV1;
      break;
    case AV_CODEC_ID_AVS:
    case AV_CODEC_ID_CAVS:
      format = VFORMAT_AVS;
      break;
    case AV_CODEC_ID_HEVC:
      format = VFORMAT_HEVC;
      break;

    default:
      format = VFORMAT_UNSUPPORT;
      break;
  }

  CLog::Log(LOGDEBUG, "codecid_to_vformat, id({:d}) -> vformat({:d})", (int)id, format);
  return format;
}

static vdec_type_t codec_tag_to_vdec_type(unsigned int codec_tag)
{
  vdec_type_t dec_type;
  switch (codec_tag)
  {
    case CODEC_TAG_MJPEG:
    case CODEC_TAG_mjpeg:
    case CODEC_TAG_jpeg:
    case CODEC_TAG_mjpa:
      // mjpeg
      dec_type = VIDEO_DEC_FORMAT_MJPEG;
      break;
    case CODEC_TAG_XVID:
    case CODEC_TAG_xvid:
    case CODEC_TAG_XVIX:
      // xvid
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_COL1:
    case CODEC_TAG_DIV3:
    case CODEC_TAG_MP43:
      // divx3.11
      dec_type = VIDEO_DEC_FORMAT_MPEG4_3;
      break;
    case CODEC_TAG_DIV4:
    case CODEC_TAG_DIVX:
      // divx4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_4;
      break;
    case CODEC_TAG_DIV5:
    case CODEC_TAG_DX50:
    case CODEC_TAG_M4S2:
    case CODEC_TAG_FMP4:
      // divx5
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_DIV6:
      // divx6
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case CODEC_TAG_MP4V:
    case CODEC_TAG_RMP4:
    case CODEC_TAG_MPG4:
    case CODEC_TAG_mp4v:
    case AV_CODEC_ID_MPEG4:
      // mp4
      dec_type = VIDEO_DEC_FORMAT_MPEG4_5;
      break;
    case AV_CODEC_ID_H263:
    case CODEC_TAG_H263:
    case CODEC_TAG_h263:
    case CODEC_TAG_s263:
    case CODEC_TAG_F263:
      // h263
      dec_type = VIDEO_DEC_FORMAT_H263;
      break;
    case CODEC_TAG_AVC1:
    case CODEC_TAG_avc1:
    case CODEC_TAG_H264:
    case CODEC_TAG_h264:
    case CODEC_TAG_AMVC:
    case CODEC_TAG_MVC1:
    case AV_CODEC_ID_H264:
      // h264
      dec_type = VIDEO_DEC_FORMAT_H264;
      break;
    /*
    case AV_CODEC_ID_H264MVC:
      dec_type = VIDEO_DEC_FORMAT_H264;
      break;
    */
    case AV_CODEC_ID_RV30:
    case CODEC_TAG_RV30:
      // realmedia 3
      dec_type = VIDEO_DEC_FORMAT_REAL_8;
      break;
    case AV_CODEC_ID_RV40:
    case CODEC_TAG_RV40:
      // realmedia 4
      dec_type = VIDEO_DEC_FORMAT_REAL_9;
      break;
    case CODEC_TAG_WMV3:
      // wmv3
      dec_type = VIDEO_DEC_FORMAT_WMV3;
      break;
    case AV_CODEC_ID_VC1:
    case CODEC_TAG_VC_1:
    case CODEC_TAG_WVC1:
    case CODEC_TAG_WMVA:
      // vc1
      dec_type = VIDEO_DEC_FORMAT_WVC1;
      break;
    case AV_CODEC_ID_VP6F:
      // vp6
      dec_type = VIDEO_DEC_FORMAT_SW;
      break;
    case AV_CODEC_ID_VP9:
      dec_type = VIDEO_DEC_FORMAT_VP9;
      break;
    case AV_CODEC_ID_CAVS:
    case AV_CODEC_ID_AVS:
      // avs
      dec_type = VIDEO_DEC_FORMAT_AVS;
      break;
    case AV_CODEC_ID_HEVC:
      // h265
      dec_type = VIDEO_DEC_FORMAT_HEVC;
      break;
    default:
      dec_type = VIDEO_DEC_FORMAT_UNKNOW;
      break;
  }

  CLog::Log(LOGDEBUG, "codec_tag_to_vdec_type, codec_tag({:d}) -> vdec_type({:d})", codec_tag, dec_type);
  return dec_type;
}

static void am_packet_init(am_packet_t *pkt)
{
  memset(&pkt->avpkt, 0, sizeof(AVPacket));
  pkt->avpts      = 0;
  pkt->avdts      = 0;
  pkt->avduration = 0;
  pkt->isvalid    = 0;
  pkt->newflag    = 0;
  pkt->lastpts    = UINT64_0;
  pkt->data       = NULL;
  pkt->buf        = NULL;
  pkt->data_size  = 0;
  pkt->buf_size   = 0;
  pkt->hdr        = NULL;
  pkt->codec      = NULL;
}

void am_packet_release(am_packet_t *pkt)
{
  if (pkt->buf != NULL)
    free(pkt->buf), pkt->buf= NULL;
  if (pkt->hdr != NULL)
  {
    if (pkt->hdr->data != NULL)
      free(pkt->hdr->data), pkt->hdr->data = NULL;
    free(pkt->hdr), pkt->hdr = NULL;
  }
  av_buffer_unref(&pkt->avpkt.buf);
  pkt->codec = NULL;
}

int check_in_pts(am_private_t *para, am_packet_t *pkt)
{
  if (para->stream_type == AM_STREAM_ES
    && UINT64_0 != pkt->avpts
    && para->m_dll->codec_checkin_pts_us64(pkt->codec, pkt->avpts) != 0)
  {
    CLog::Log(LOGDEBUG, "ERROR check in pts error!");
    return PLAYER_PTS_ERROR;
  }
  return PLAYER_SUCCESS;
}

static int write_header(am_private_t *para, am_packet_t *pkt)
{
    int write_bytes = 0, len = 0;

    if (pkt->hdr && pkt->hdr->size > 0) {
        if ((NULL == pkt->codec) || (NULL == pkt->hdr->data)) {
            CLog::Log(LOGDEBUG, "[write_header]codec null!");
            return PLAYER_EMPTY_P;
        }
        //some wvc1 es data not need to add header
        if (para->video_format == VFORMAT_VC1 && para->video_codec_type == VIDEO_DEC_FORMAT_WVC1) {
            if ((pkt->data) && (pkt->data_size >= 4)
              && (pkt->data[0] == 0) && (pkt->data[1] == 0)
              && (pkt->data[2] == 1)
              && (pkt->data[3] == 0x0c || pkt->data[3] == 0x0d ||
                  pkt->data[3] == 0x0e || pkt->data[3] == 0x0f ||
                  (pkt->data[3] >= 0x1b && pkt->data[3] <= 0x1f))) {
                return PLAYER_SUCCESS;
            }
        }
        while (1) {
            write_bytes = para->m_dll->codec_write(pkt->codec, pkt->hdr->data + len, pkt->hdr->size - len);
            if (write_bytes < 0 || write_bytes > (pkt->hdr->size - len)) {
                if (-errno != AVERROR(EAGAIN)) {
                    CLog::Log(LOGDEBUG, "ERROR:write header failed! write_bytes({:d}), errno({:d}:{})",
                      write_bytes, errno, strerror(errno));
                    return PLAYER_WR_FAILED;
                } else {
                    continue;
                }
            } else {
                dumpfile_write(para, pkt->hdr->data, write_bytes);
                len += write_bytes;
                if (len == pkt->hdr->size) {
                    break;
                }
            }
        }
    }
    return PLAYER_SUCCESS;
}

int check_avbuffer_enough(am_private_t *para, am_packet_t *pkt)
{
    return 1;
}

int write_av_packet(am_private_t *para, am_packet_t *pkt)
{
  //CLog::Log(LOGDEBUG, "write_av_packet, pkt->isvalid({:d}), pkt->data({:p}), pkt->data_size({:d})",
  //  pkt->isvalid, pkt->data, pkt->data_size);

    int write_bytes = 0, len = 0, ret;
    unsigned char *buf;
    int size;

    // do we need to check in pts or write the header ?
    if (pkt->newflag) {
        if (pkt->isvalid) {
            ret = check_in_pts(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                CLog::Log(LOGDEBUG, "check in pts failed");
                return PLAYER_WR_FAILED;
            }
        }
        if (write_header(para, pkt) == PLAYER_WR_FAILED) {
            CLog::Log(LOGDEBUG, "[{}]write header failed!", __FUNCTION__);
            return PLAYER_WR_FAILED;
        }
        pkt->newflag = 0;
    }

    buf = pkt->data;
    size = pkt->data_size ;
    if (size == 0 && pkt->isvalid) {
        pkt->isvalid = 0;
        pkt->data_size = 0;
    }

    while (size > 0 && pkt->isvalid) {
        write_bytes = para->m_dll->codec_write(pkt->codec, buf, size);
        if (write_bytes < 0 || write_bytes > size) {
            CLog::Log(LOGDEBUG, "write codec data failed, write_bytes({:d}), errno({:d}), size({:d})", write_bytes, errno, size);
            if (-errno != AVERROR(EAGAIN)) {
                CLog::Log(LOGDEBUG, "write codec data failed!");
                return PLAYER_WR_FAILED;
            } else {
                // adjust for any data we already wrote into codec.
                // we sleep a bit then exit as we will get called again
                // with the same pkt because pkt->isvalid has not been cleared.
                pkt->data += len;
                pkt->data_size -= len;
                usleep(RW_WAIT_TIME);
                CLog::Log(LOGDEBUG, "Codec buffer full, try after {:d} ms, len({:d})",
                  RW_WAIT_TIME / 1000, len);
                return PLAYER_SUCCESS;
            }
        } else {
            dumpfile_write(para, buf, write_bytes);
            // keep track of what we write into codec from this pkt
            // in case we get hit with EAGAIN.
            len += write_bytes;
            if (len == pkt->data_size) {
                pkt->isvalid = 0;
                pkt->data_size = 0;
                break;
            } else if (len < pkt->data_size) {
                buf += write_bytes;
                size -= write_bytes;
            } else {
                // writing more that we should is a failure.
                return PLAYER_WR_FAILED;
            }
        }
    }

    return PLAYER_SUCCESS;
}

/*************************************************************************/
static int m4s2_dx50_mp4v_add_header(am_private_t *para, unsigned char *buf, int size,  am_packet_t *pkt)
{
  hdr_buf_t *hdr = &para->hdr_buf;

  if (size > hdr->size) {
      free(hdr->data), hdr->data = NULL;
      hdr->size = 0;

      hdr->data = (char*)malloc(size);
      if (!hdr->data) {
          CLog::Log(LOGDEBUG, "[m4s2_dx50_add_header] NOMEM!");
          return PLAYER_FAILED;
      }
  }

  hdr->size = size;
  memcpy(hdr->data, buf, size);
  return PLAYER_SUCCESS;
}

static int m4s2_dx50_mp4v_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "m4s2_dx50_mp4v_write_header");
    return m4s2_dx50_mp4v_add_header(para, para->extradata.GetData(), para->extradata.GetSize(), pkt);
}

static int mjpeg_data_prefeeding(am_packet_t *pkt)
{
    const unsigned char mjpeg_addon_data[] = {
        0xff, 0xd8, 0xff, 0xc4, 0x01, 0xa2, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02,
        0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x01, 0x00, 0x03, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x10,
        0x00, 0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00,
        0x00, 0x01, 0x7d, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31,
        0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1,
        0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72,
        0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28, 0x29,
        0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47,
        0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
        0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79,
        0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95,
        0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9,
        0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4,
        0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8,
        0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1,
        0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0x11, 0x00, 0x02, 0x01,
        0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00, 0x01, 0x02, 0x77,
        0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51,
        0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1,
        0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24,
        0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a,
        0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
        0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82,
        0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96,
        0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa,
        0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
        0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9,
        0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4,
        0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa
    };

    if (pkt->hdr->data) {
        memcpy(pkt->hdr->data, &mjpeg_addon_data, sizeof(mjpeg_addon_data));
        pkt->hdr->size = sizeof(mjpeg_addon_data);
    } else {
        CLog::Log(LOGDEBUG, "[mjpeg_data_prefeeding]No enough memory!");
        return PLAYER_FAILED;
    }
    return PLAYER_SUCCESS;
}

static int mjpeg_write_header(am_private_t *para, am_packet_t *pkt)
{
    mjpeg_data_prefeeding(pkt);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[mjpeg_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int divx3_data_prefeeding(am_packet_t *pkt, unsigned w, unsigned h)
{
    unsigned i = (w << 12) | (h & 0xfff);
    unsigned char divx311_add[10] = {
        0x00, 0x00, 0x00, 0x01,
        0x20, 0x00, 0x00, 0x00,
        0x00, 0x00
    };
    divx311_add[5] = (i >> 16) & 0xff;
    divx311_add[6] = (i >> 8) & 0xff;
    divx311_add[7] = i & 0xff;

    if (pkt->hdr->data) {
        memcpy(pkt->hdr->data, divx311_add, sizeof(divx311_add));
        pkt->hdr->size = sizeof(divx311_add);
    } else {
        CLog::Log(LOGDEBUG, "[divx3_data_prefeeding]No enough memory!");
        return PLAYER_FAILED;
    }
    return PLAYER_SUCCESS;
}

static int divx3_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "divx3_write_header");
    divx3_data_prefeeding(pkt, para->video_width, para->video_height);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[divx3_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    write_av_packet(para, pkt);
    return PLAYER_SUCCESS;
}

static int h264_add_header(unsigned char *buf, int size, am_packet_t *pkt)
{
    if (size > HDR_BUF_SIZE)
    {
        free(pkt->hdr->data);
        pkt->hdr->data = (char *)malloc(size);
        if (!pkt->hdr->data)
            return PLAYER_NOMEM;
    }

    memcpy(pkt->hdr->data, buf, size);
    pkt->hdr->size = size;
    return PLAYER_SUCCESS;
}

static int h264_write_header(am_private_t *para, am_packet_t *pkt)
{
    // CLog::Log(LOGDEBUG, "h264_write_header");
    int ret = h264_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    if (ret == PLAYER_SUCCESS) {
        //if (ctx->vcodec) {
        if (1) {
            pkt->codec = &para->vcodec;
        } else {
            //CLog::Log(LOGDEBUG, "[pre_header_feeding]invalid video codec!");
            return PLAYER_EMPTY_P;
        }

        pkt->newflag = 1;
        ret = write_av_packet(para, pkt);
    }
    return ret;
}

static int hevc_add_header(unsigned char *buf, int size,  am_packet_t *pkt)
{
    if (size > HDR_BUF_SIZE)
    {
        free(pkt->hdr->data);
        pkt->hdr->data = (char *)malloc(size);
        if (!pkt->hdr->data)
            return PLAYER_NOMEM;
    }

    memcpy(pkt->hdr->data, buf, size);
    pkt->hdr->size = size;
    return PLAYER_SUCCESS;
}

static int hevc_write_header(am_private_t *para, am_packet_t *pkt)
{
    int ret = -1;

    if (para->extradata) {
      ret = hevc_add_header(para->extradata.GetData(), para->extradata.GetSize(), pkt);
    }
    if (ret == PLAYER_SUCCESS) {
      pkt->codec = &para->vcodec;
      pkt->newflag = 1;
      ret = write_av_packet(para, pkt);
    }
    return ret;
}

int mpeg12_add_frame_dec_info(am_private_t *para)
{
  am_packet_t *pkt = &para->am_pkt;
  int ret;

  pkt->avpkt.data = pkt->data;
  pkt->avpkt.size = pkt->data_size;

  av_buffer_unref(&pkt->avpkt.buf);
  ret = av_grow_packet(&(pkt->avpkt), 4);
  if (ret < 0)
  {
    CLog::Log(LOGDEBUG, "ERROR!!! grow_packet for apk failed.!!!");
    return ret;
  }

  pkt->data = pkt->avpkt.data;
  pkt->data_size = pkt->avpkt.size;

  uint8_t *fdata = pkt->data + pkt->data_size - 4;
  fdata[0] = 0x00;
  fdata[1] = 0x00;
  fdata[2] = 0x01;
  fdata[3] = 0x00;

  return PLAYER_SUCCESS;
}

// A sizing pass and a writing pass use the same OBU walk. Only a complete
// result replaces the input packet.
static int av1_parser_frame(const uint8_t* data, const uint8_t* data_end,
                            uint8_t* dst_data, size_t capacity, size_t& frame_len)
{
    int frame_decoding_finished = 0;
    uint32_t obu_size = 0;
    ObuHeader obu_header;
    memset(&obu_header, 0, sizeof(obu_header));
    int seen_frame_header = 0;
    uint8_t header[20] = {
        0x00, 0x00, 0x01, 0x54,
        0xFF, 0xFF, 0xFE, 0xAB,
        0x00, 0x00, 0x00, 0x01,
        0x41, 0x4D, 0x4C, 0x56,
        0xD0, 0x82, 0x80, 0x00
    };
    frame_len = 0;

    // decode frame as a series of OBUs
    while (!frame_decoding_finished) {
        //      struct read_bit_buffer rb;
        size_t payload_size = 0;
        size_t bytes_read = 0;
        size_t bytes_written = 0;
        const size_t bytes_available = data_end - data;
        uint64_t type;

        if (bytes_available == 0 && !seen_frame_header) {
            break;
        }

        int status =
            aom_read_obu_header_and_size(data, bytes_available, 0,
                &obu_header, &payload_size, &bytes_read);

        if (status != 0) {
            return -1;
        }

        if (bytes_read == 0 || bytes_read > bytes_available ||
            payload_size > bytes_available - bytes_read)
            return PLAYER_FAILED;

        const size_t obuBytes = bytes_read + payload_size;
        if (capacity - frame_len < sizeof(header) ||
            obuBytes > capacity - frame_len - sizeof(header))
            return PLAYER_FAILED;
        obu_size = obuBytes + 4;
        if (aom_uleb_encode_fixed_size(obu_size, 4, 4, header + 16, &bytes_written) != 0)
            return PLAYER_FAILED;
        header[0] = ((obu_size + 4) >> 24) & 0xff;
        header[1] = ((obu_size + 4) >> 16) & 0xff;
        header[2] = ((obu_size + 4) >> 8) & 0xff;
        header[3] = ((obu_size + 4) >> 0) & 0xff;
        header[4] = header[0] ^ 0xff;
        header[5] = header[1] ^ 0xff;
        header[6] = header[2] ^ 0xff;
        header[7] = header[3] ^ 0xff;
        if (dst_data)
        {
            memcpy(dst_data + frame_len, header, sizeof(header));
            memcpy(dst_data + frame_len + sizeof(header), data, obuBytes);
        }
        frame_len += sizeof(header) + obuBytes;
        data += bytes_read;

        switch (obu_header.type) {
        case OBU_TEMPORAL_DELIMITER:
            seen_frame_header = 0;
            break;
        case OBU_SEQUENCE_HEADER:
            // The sequence header should not change in the middle of a frame.
            if (seen_frame_header) {
                return -1;
            }
            break;
        case OBU_FRAME_HEADER:
            if (data_end == data + payload_size) {
                frame_decoding_finished = 1;
            }
            else {
                seen_frame_header = 1;
            }
            break;
        case OBU_REDUNDANT_FRAME_HEADER:
        case OBU_FRAME:
            if (obu_header.type == OBU_REDUNDANT_FRAME_HEADER) {
                if (!seen_frame_header) {
                    return -1;
                }
            }
            else {
                // OBU_FRAME_HEADER or OBU_FRAME.
                if (seen_frame_header) {
                    return -1;
                }
            }
            if (obu_header.type == OBU_FRAME) {
                if (data_end == data + payload_size) {
                    frame_decoding_finished = 1;
                    seen_frame_header = 0;
                }
            }
            break;

        case OBU_TILE_GROUP:
            if (!seen_frame_header) {
                return -1;
            }
            if (data + payload_size == data_end)
                frame_decoding_finished = 1;
            if (frame_decoding_finished)
                seen_frame_header = 0;
            break;
        case OBU_METADATA:
            if (aom_uleb_decode(data, payload_size, &type, &bytes_read) != 0 ||
                bytes_read > payload_size)
                return PLAYER_FAILED;
            if ((type == OBU_METADATA_TYPE_HDR_CLL && payload_size - bytes_read < 4) ||
                (type == OBU_METADATA_TYPE_HDR_MDCV && payload_size - bytes_read < 24))
                return PLAYER_FAILED;
            // The AML decoder receives the original metadata OBU, including
            // reserved types and T.35 payloads.
            break;
        case OBU_TILE_LIST:
            break;
        case OBU_PADDING:
            break;
        default:
            // Skip unrecognized OBUs
            break;
        }

        data += payload_size;
    }

    return 0;
}

int av1_add_frame_dec_info(am_private_t *para)
{
  am_packet_t* pkt = &para->am_pkt;
  if (!pkt->data || pkt->data_size <= 0)
    return PLAYER_FAILED;

  size_t size = 0;
  const uint8_t* end = pkt->data + pkt->data_size;
  if (av1_parser_frame(pkt->data, end, nullptr, INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE, size) != 0)
    return PLAYER_FAILED;

  AVPacket output{};
  if (av_new_packet(&output, size) < 0)
    return PLAYER_NOMEM;
  size_t written = 0;
  if (av1_parser_frame(pkt->data, end, output.data, size, written) != 0 || written != size)
  {
    av_packet_unref(&output);
    return PLAYER_FAILED;
  }
  av_packet_unref(&pkt->avpkt);
  av_packet_move_ref(&pkt->avpkt, &output);
  pkt->data = pkt->avpkt.data;
  pkt->data_size = pkt->avpkt.size;
  return PLAYER_SUCCESS;
}

static int vp9_update_frame_header(am_packet_t* pkt)
{
  const uint8_t* buf = pkt->data;
  const int dsize = pkt->data_size;
  if (!buf || dsize <= 0)
    return PLAYER_FAILED;

  const uint8_t marker = buf[dsize - 1];
  int frameCount = 1;
  int payloadSize = dsize;
  int sizes[8] = {dsize};
  if ((marker & 0xe0) == 0xc0)
  {
    frameCount = (marker & 7) + 1;
    const int width = ((marker >> 3) & 3) + 1;
    payloadSize -= 2 + frameCount * width;
    if (payloadSize <= 0 || buf[payloadSize] != marker)
      return PLAYER_FAILED;
    int remaining = payloadSize;
    const uint8_t* index = buf + payloadSize + 1;
    for (int i = 0; i < frameCount; ++i)
    {
      uint32_t length = 0;
      for (int byte = 0; byte < width; ++byte)
        length |= static_cast<uint32_t>(*index++) << (8 * byte);
      if (!length || length > static_cast<unsigned int>(remaining))
        return PLAYER_FAILED;
      sizes[i] = length;
      remaining -= length;
    }
    if (remaining)
      return PLAYER_FAILED;
  }

  if (payloadSize > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE - frameCount * 16)
    return PLAYER_FAILED;
  AVPacket output{};
  if (av_new_packet(&output, payloadSize + frameCount * 16) < 0)
    return PLAYER_NOMEM;
  uint8_t* fdata = output.data;
  for (int i = 0; i < frameCount; ++i)
  {
    const int framesize = sizes[i] + 4;
    /*add amlogic frame headers.*/
    fdata[0] = (framesize >> 24) & 0xff;
    fdata[1] = (framesize >> 16) & 0xff;
    fdata[2] = (framesize >> 8) & 0xff;
    fdata[3] = (framesize >> 0) & 0xff;
    fdata[4] = ((framesize >> 24) & 0xff) ^0xff;
    fdata[5] = ((framesize >> 16) & 0xff) ^0xff;
    fdata[6] = ((framesize >> 8) & 0xff) ^0xff;
    fdata[7] = ((framesize >> 0) & 0xff) ^0xff;
    fdata[8] = 0;
    fdata[9] = 0;
    fdata[10] = 0;
    fdata[11] = 1;
    fdata[12] = 'A';
    fdata[13] = 'M';
    fdata[14] = 'L';
    fdata[15] = 'V';
    memcpy(fdata + 16, buf, sizes[i]);
    fdata += 16 + sizes[i];
    buf += sizes[i];
  }

  av_packet_unref(&pkt->avpkt);
  av_packet_move_ref(&pkt->avpkt, &output);
  pkt->data = pkt->avpkt.data;
  pkt->data_size = pkt->avpkt.size;
  return PLAYER_SUCCESS;
}

static bool reserve_codec_header(hdr_buf_t* hdr, size_t size)
{
  char* data = static_cast<char*>(realloc(hdr->data, size));
  if (!data)
    return false;
  hdr->data = data;
  return true;
}

static int wmv3_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "wmv3_write_header");
    unsigned i, check_sum = 0;
    const size_t extra = para->extradata.GetSize();
    if (extra > 0xffffff - 4 || !reserve_codec_header(pkt->hdr, extra + 26))
      return PLAYER_FAILED;
    unsigned data_len = extra + 4;

    pkt->hdr->data[0] = 0;
    pkt->hdr->data[1] = 0;
    pkt->hdr->data[2] = 1;
    pkt->hdr->data[3] = 0x10;

    pkt->hdr->data[4] = 0;
    pkt->hdr->data[5] = (data_len >> 16) & 0xff;
    pkt->hdr->data[6] = 0x88;
    pkt->hdr->data[7] = (data_len >> 8) & 0xff;
    pkt->hdr->data[8] = data_len & 0xff;
    pkt->hdr->data[9] = 0x88;

    pkt->hdr->data[10] = 0xff;
    pkt->hdr->data[11] = 0xff;
    pkt->hdr->data[12] = 0x88;
    pkt->hdr->data[13] = 0xff;
    pkt->hdr->data[14] = 0xff;
    pkt->hdr->data[15] = 0x88;

    for (i = 4 ; i < 16 ; i++) {
        check_sum += pkt->hdr->data[i];
    }

    pkt->hdr->data[16] = (check_sum >> 8) & 0xff;
    pkt->hdr->data[17] =  check_sum & 0xff;
    pkt->hdr->data[18] = 0x88;
    pkt->hdr->data[19] = (check_sum >> 8) & 0xff;
    pkt->hdr->data[20] =  check_sum & 0xff;
    pkt->hdr->data[21] = 0x88;

    pkt->hdr->data[22] = (para->video_width >> 8) & 0xff;
    pkt->hdr->data[23] =  para->video_width & 0xff;
    pkt->hdr->data[24] = (para->video_height >> 8) & 0xff;
    pkt->hdr->data[25] =  para->video_height & 0xff;

    if (para->extradata.GetSize())
        memcpy(pkt->hdr->data + 26, para->extradata.GetData(), para->extradata.GetSize());
    pkt->hdr->size = para->extradata.GetSize() + 26;
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[wmv3_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

// Position just past the first VC-1 start code 00 00 01 <suffix> within the
// first `limit` bytes of buf, or SIZE_MAX if there is none.
static size_t vc1_find_ebdu(const uint8_t* buf, size_t size, uint8_t suffix, size_t limit)
{
  const size_t end = std::min(size, limit);
  for (size_t i = 0; i + 4 <= end; i++)
  {
    if (buf[i] == 0 && buf[i + 1] == 0 && buf[i + 2] == 1 && buf[i + 3] == suffix)
      return i + 4;
  }
  return SIZE_MAX;
}

// INTERLACE from an Advanced Profile sequence header (EBDU 0x0F) in buf:
// -1 when there is none, or it is not Advanced Profile, 0 or 1 otherwise.
static int vc1_sequence_interlace(const uint8_t* buf, size_t size, size_t limit)
{
  if (!buf)
    return -1;
  const size_t pos = vc1_find_ebdu(buf, size, 0x0F, limit);
  if (pos == SIZE_MAX || size - pos < 6)
    return -1;
  const uint8_t* p = buf + pos;
  // An emulation prevention byte this early would shift the fields below;
  // decline rather than misread.
  for (size_t i = 0; i + 2 < 6; i++)
  {
    if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 3)
      return -1;
  }
  // PROFILE(2) LEVEL(3) COLORDIFF_FORMAT(2) FRMRTQ_POSTPROC(3)
  // BITRTQ_POSTPROC(5) POSTPROCFLAG(1) MAX_CODED_WIDTH(12)
  // MAX_CODED_HEIGHT(12) PULLDOWN(1), then INTERLACE as bit 41.
  if ((p[0] >> 6) != 3)
    return -1;
  return (p[5] >> 6) & 1;
}

enum class Vc1Picture
{
  UNKNOWN, // not parsed (no frame start code found, or no sequence header yet)
  I,
  P,
  B,
  BI,
  SKIPPED, // PTYPE 1111: a repeat of the previous picture, nothing decoded
  FIELD, // field-interlaced frame: per-field types, not classified here
};

// Picture type of one Advanced Profile frame from its picture header: FCM
// (only when the sequence is INTERLACE) and then the PTYPE VLC - 0 P, 10 B,
// 110 I, 1110 BI, 1111 skipped. A skipped frame carries nothing after its
// type but stuffing (00 00 01 0D F2 on Blu-ray) and amvdec_vc1 outputs no
// picture for it; a coded picture is never that short, so a 1111 on anything
// longer is left UNKNOWN rather than counted.
static Vc1Picture vc1_picture_type(const uint8_t* data, size_t size, int interlace)
{
  if (!data || interlace < 0 || size == 0)
    return Vc1Picture::UNKNOWN;
  size_t pos = 0;
  if (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1)
  {
    // Start-code framed; sequence and entry-point headers may come first.
    pos = vc1_find_ebdu(data, size, 0x0D, 64);
    if (pos == SIZE_MAX)
      return Vc1Picture::UNKNOWN;
  }
  const size_t payload = size - pos;
  if (payload == 0)
    return Vc1Picture::UNKNOWN;
  unsigned bits = static_cast<unsigned>(data[pos]) << 8;
  if (payload > 1)
    bits |= data[pos + 1];
  int used = 0;
  if (interlace)
  {
    // FCM: 0 progressive, 10 frame interlace, 11 field interlace.
    if ((bits & 0x8000) == 0)
      used = 1;
    else if ((bits & 0x4000) == 0)
      used = 2;
    else
      return Vc1Picture::FIELD;
  }
  const unsigned ptype = (bits << used) & 0xF000;
  if ((ptype & 0x8000) == 0)
    return Vc1Picture::P;
  if ((ptype & 0x4000) == 0)
    return Vc1Picture::B;
  if ((ptype & 0x2000) == 0)
    return Vc1Picture::I;
  if ((ptype & 0x1000) == 0)
    return Vc1Picture::BI;
  return payload <= 2 ? Vc1Picture::SKIPPED : Vc1Picture::UNKNOWN;
}

namespace
{
// Reads header fields from an EBDU, dropping emulation prevention bytes.
class CVc1BitReader
{
public:
  CVc1BitReader(const uint8_t* data, size_t size) : m_data(data), m_size(size) {}

  unsigned int Read(unsigned int bits)
  {
    unsigned int value = 0;
    while (bits-- > 0)
    {
      if (m_bit == 0 && m_zeros >= 2 && m_pos < m_size && m_data[m_pos] == 3)
      {
        m_pos++;
        m_zeros = 0;
      }
      if (m_pos >= m_size)
      {
        m_ok = false;
        return 0;
      }
      value = value << 1 | ((m_data[m_pos] >> (7 - m_bit)) & 1);
      if (++m_bit == 8)
      {
        m_zeros = m_data[m_pos] == 0 ? m_zeros + 1 : 0;
        m_bit = 0;
        m_pos++;
      }
    }
    return value;
  }
  bool Ok() const { return m_ok; }

private:
  const uint8_t* m_data;
  size_t m_size;
  size_t m_pos = 0;
  unsigned int m_bit = 0;
  unsigned int m_zeros = 0;
  bool m_ok = true;
};
} // namespace

// SMPTE 421M 6.1. `headers` is left without a usable sequence for anything but
// progressive 4:2:0 Advanced Profile.
static void vc1_read_sequence(const uint8_t* data, size_t size, AMLVc1Headers& headers)
{
  headers = {};
  CVc1BitReader bits(data, size);
  const bool advanced = bits.Read(2) == 3;
  bits.Read(3); // LEVEL
  const bool yuv420 = bits.Read(2) == 1;
  bits.Read(3 + 5); // FRMRTQ_POSTPROC, BITRTQ_POSTPROC
  headers.postproc = bits.Read(1);
  bits.Read(12); // MAX_CODED_WIDTH
  headers.sequenceRows = (bits.Read(12) * 2 + 2 + 15) / 16;
  headers.pulldown = bits.Read(1);
  const bool interlace = bits.Read(1);
  headers.tfcntr = bits.Read(1);
  headers.finterp = bits.Read(1);
  bits.Read(1 + 1); // RESERVED, PSF
  if (bits.Read(1)) // DISPLAY_EXT
  {
    bits.Read(14 + 14);
    if (bits.Read(1) && bits.Read(4) == 15) // ASPECT_RATIO
      bits.Read(8 + 8);
    if (bits.Read(1)) // FRAMERATE
      bits.Read(bits.Read(1) ? 16 : 8 + 4);
    if (bits.Read(1)) // COLOR_FORMAT
      bits.Read(8 + 8 + 8);
  }
  if (bits.Read(1)) // HRD_PARAM
    headers.hrdBuckets = static_cast<uint8_t>(bits.Read(5));
  headers.sequence = bits.Ok() && advanced && yuv420 && !interlace;
}

// SMPTE 421M 6.2.
static void vc1_read_entry_point(const uint8_t* data, size_t size, AMLVc1Headers& headers)
{
  CVc1BitReader bits(data, size);
  bits.Read(1 + 1); // BROKEN_LINK, CLOSED_ENTRY
  headers.panscan = bits.Read(1);
  bits.Read(1 + 1 + 1); // REFDIST_FLAG, LOOPFILTER, FASTUVMC
  headers.extendedMv = bits.Read(1);
  headers.dquant = static_cast<uint8_t>(bits.Read(2));
  headers.vstransform = bits.Read(1);
  bits.Read(1); // OVERLAP
  headers.quantizer = static_cast<uint8_t>(bits.Read(2));
  for (unsigned int i = 0; i < headers.hrdBuckets; i++)
    bits.Read(8); // HRD_FULL
  headers.rows = headers.sequenceRows;
  if (bits.Read(1)) // CODED_SIZE
  {
    bits.Read(12);
    headers.rows = (bits.Read(12) * 2 + 2 + 15) / 16;
  }
  headers.entry = headers.sequence && bits.Ok() && headers.dquant != 3;
}

// Follow the sequence and entry-point headers in front of a packet's picture.
static void vc1_track_headers(const uint8_t* data, size_t size, AMLVc1Headers& headers)
{
  // Bounds the scan of extradata and headers; a picture ends it at once.
  constexpr size_t HEADER_LIMIT = 1024;
  const size_t end = std::min(size, HEADER_LIMIT);
  for (size_t i = 0; data && i + 4 <= end; i++)
  {
    if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1)
      continue;
    const uint8_t suffix = data[i + 3];
    if (suffix == 0x0D)
      return;
    // A truncated header must not borrow fields from the following EBDU.
    const size_t start = i + 4;
    size_t next = start;
    // A prefix starting inside the scan can extend two bytes past it.
    while (next < end && (size - next < 3 || data[next] != 0 || data[next + 1] != 0 ||
                          data[next + 2] != 1))
      ++next;

    if (suffix == 0x0F)
      vc1_read_sequence(data + start, next - start, headers);
    else if (suffix == 0x0E)
      vc1_read_entry_point(data + start, next - start, headers);
    i = next - 1;
  }
  // If a framed packet exceeded the scan before its picture, we may have
  // missed a sequence or entry point. Never copy using stale dimensions.
  if (data && size > end && data[0] == 0 && data[1] == 0 && data[2] == 1)
    headers = {};
}

// The P picture that decodes to the same thing as a skipped one: every
// macroblock skipped, so each is copied from the reference with no motion.
// `skip` starts at the skipped picture's PTYPE. Empty if it cannot be written.
static std::vector<uint8_t> vc1_copy_picture(const AMLVc1Headers& headers,
                                             const uint8_t* skip,
                                             size_t size)
{
  // Pan-scan windows would have to be carried over too. Leave those alone.
  if (!headers.sequence || !headers.entry || headers.panscan || headers.rows == 0)
    return {};

  CVc1BitReader source(skip, size);
  source.Read(4); // PTYPE 1111
  const unsigned int tfcntr = headers.tfcntr ? source.Read(8) : 0;
  const unsigned int rptfrm = headers.pulldown ? source.Read(2) : 0;
  if (!source.Ok())
    return {};

  std::vector<uint8_t> out;
  uint8_t byte = 0;
  unsigned int used = 0;
  unsigned int zeros = 0;
  const auto put = [&](unsigned int value, unsigned int bits)
  {
    while (bits-- > 0)
    {
      byte = static_cast<uint8_t>(byte << 1 | ((value >> bits) & 1));
      if (++used < 8)
        continue;
      if (zeros >= 2 && byte <= 3) // emulation prevention
      {
        out.push_back(3);
        zeros = 0;
      }
      out.push_back(byte);
      zeros = byte == 0 ? zeros + 1 : 0;
      byte = 0;
      used = 0;
    }
  };

  // SMPTE 421M 7.1.1, progressive P picture.
  put(0, 1); // PTYPE P
  if (headers.tfcntr)
    put(tfcntr, 8);
  if (headers.pulldown)
    put(rptfrm, 2);
  put(0, 1); // RNDCTRL
  if (headers.finterp)
    put(0, 1); // INTERPFRM
  put(5, 5); // PQINDEX
  put(0, 1); // HALFQP, present up to PQINDEX 8
  if (headers.quantizer == 1)
    put(1, 1); // PQUANTIZER
  if (headers.postproc)
    put(0, 2); // POSTPROC
  if (headers.extendedMv)
    put(0, 1); // MVRANGE default
  put(1, 1); // MVMODE 1-MV
  put(1, 1); // SKIPMB: INVERT, row-skip coding and every row empty, so all set
  put(2, 3);
  for (unsigned int row = 0; row < headers.rows; row++)
    put(0, 1);
  put(0, 2); // MVTAB
  put(0, 2); // CBPTAB
  if (headers.dquant == 2)
    put(0, 3); // PQDIFF
  else if (headers.dquant == 1)
    put(0, 1); // DQUANTFRM
  if (headers.vstransform)
    put(4, 3); // TTMBF, TTFRM 8x8
  put(0, 1); // TRANSACFRM
  put(0, 1); // TRANSDCTAB
  put(1, 1); // trailing bits
  while (used != 0)
    put(0, 1);
  return out;
}

static int wvc1_write_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "wvc1_write_header");
    const size_t extra = para->extradata.GetSize();
    const uint8_t* data = para->extradata.GetData();
    // Elementary-stream containers (e.g. MPEG-TS / Blu-ray) pass the Annex-B
    // sequence header (00 00 01 0F) directly without ASF's 1-byte binding prefix.
    const bool hasStartCode = extra >= 4 && data[0] == 0 && data[1] == 0 &&
                              data[2] == 1 && data[3] == 0x0f;
    const size_t offset = hasStartCode ? 0 : 1;
    if (extra <= offset) // Sequence headers can arrive in-band.
      return PLAYER_SUCCESS;
    const size_t copySize = extra - offset;
    if (copySize > INT_MAX || !reserve_codec_header(pkt->hdr, copySize))
      return PLAYER_FAILED;
    memcpy(pkt->hdr->data, data + offset, copySize);
    pkt->hdr->size = copySize;
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[wvc1_write_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }
    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

static int mpeg_add_header(am_private_t *para, am_packet_t *pkt)
{
    CLog::Log(LOGDEBUG, "mpeg_add_header");
#define STUFF_BYTES_LENGTH     (256)
    int size;
    unsigned char packet_wrapper[] = {
        0x00, 0x00, 0x01, 0xe0,
        0x00, 0x00,                                /* pes packet length */
        0x81, 0xc0, 0x0d,
        0x20, 0x00, 0x00, 0x00, 0x00, /* PTS */
        0x1f, 0xff, 0xff, 0xff, 0xff, /* DTS */
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff
    };

    if (para->extradata.GetSize() > INT_MAX - sizeof(packet_wrapper) - STUFF_BYTES_LENGTH ||
        !reserve_codec_header(pkt->hdr, sizeof(packet_wrapper) + para->extradata.GetSize() + STUFF_BYTES_LENGTH))
      return PLAYER_FAILED;
    size = para->extradata.GetSize() + sizeof(packet_wrapper);
    packet_wrapper[4] = size >> 8 ;
    packet_wrapper[5] = size & 0xff ;
    memcpy(pkt->hdr->data, packet_wrapper, sizeof(packet_wrapper));
    size = sizeof(packet_wrapper);
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]wrapper size={:d}",__LINE__,size);
    if (para->extradata.GetSize())
        memcpy(pkt->hdr->data + size, para->extradata.GetData(), para->extradata.GetSize());
    size += para->extradata.GetSize();
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]wrapper+seq size={:d}",__LINE__,size);
    memset(pkt->hdr->data + size, 0xff, STUFF_BYTES_LENGTH);
    size += STUFF_BYTES_LENGTH;
    pkt->hdr->size = size;
    //CLog::Log(LOGDEBUG, "[mpeg_add_header:{:d}]hdr_size={:d}",__LINE__,size);
    if (1) {
        pkt->codec = &para->vcodec;
    } else {
        CLog::Log(LOGDEBUG, "[mpeg_add_header]invalid codec!");
        return PLAYER_EMPTY_P;
    }

    pkt->newflag = 1;
    return write_av_packet(para, pkt);
}

static int write_codec_header(am_private_t *para, am_packet_t *pkt)
{
    int ret;
    if (para->stream_type == AM_STREAM_ES) {
        if (pkt->hdr == NULL) {
            pkt->hdr = (hdr_buf_t*)calloc(1, sizeof(hdr_buf_t));
            if (!pkt->hdr)
                return PLAYER_NOMEM;
            pkt->hdr->data = (char *)malloc(HDR_BUF_SIZE);
            if (!pkt->hdr->data) {
                //CLog::Log(LOGDEBUG, "[pre_header_feeding] NOMEM!");
                return PLAYER_NOMEM;
            }
        }

        if (para->video_format == VFORMAT_H264 ||
            para->video_format == VFORMAT_H264_4K2K ||
            para->video_format == VFORMAT_H264MVC) {
            ret = h264_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((VFORMAT_MPEG4 == para->video_format) && (VIDEO_DEC_FORMAT_MPEG4_3 == para->video_codec_type)) {
            ret = divx3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_M4S2 == para->video_codec_tag)
                || (CODEC_TAG_DX50 == para->video_codec_tag)
                || (CODEC_TAG_mp4v == para->video_codec_tag)) {
            ret = m4s2_dx50_mp4v_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        /*
        } else if ((AVI_FILE == para->file_type)
                && (VIDEO_DEC_FORMAT_MPEG4_3 != para->vstream_info.video_codec_type)
                && (VFORMAT_H264 != para->vstream_info.video_format)
                && (VFORMAT_VC1 != para->vstream_info.video_format)) {
            ret = avi_write_header(para);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        */
        } else if (CODEC_TAG_WMV3 == para->video_codec_tag) {
            CLog::Log(LOGDEBUG, "CODEC_TAG_WMV3 == para->video_codec_tag");
            ret = wmv3_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if ((CODEC_TAG_WVC1 == para->video_codec_tag)
                || (CODEC_TAG_VC_1 == para->video_codec_tag)
                || (CODEC_TAG_WMVA == para->video_codec_tag)) {
            if (para->extradata.GetSize() > 4 && !para->extradata.GetData()[0] && !para->extradata.GetData()[1] &&
                para->extradata.GetData()[2] == 0x01 && para->extradata.GetData()[3] == 0x0f &&
                (para->extradata.GetData()[4] >> 6) != 3 &&
                ((para->extradata.GetData()[4] & 0x03) == 0x03))
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag, using wmv3_write_header");
                ret = wmv3_write_header(para, pkt);
            }
            else
            {
                CLog::Log(LOGDEBUG, "CODEC_TAG_WVC1 == para->video_codec_tag");
                ret = wvc1_write_header(para, pkt);
            }
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        /*
        } else if ((MKV_FILE == para->file_type) &&
                  ((VFORMAT_MPEG4 == para->vstream_info.video_format)
                || (VFORMAT_MPEG12 == para->vstream_info.video_format))) {
            ret = mkv_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        */
        } else if (VFORMAT_MJPEG == para->video_format) {
            ret = mjpeg_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        } else if (VFORMAT_HEVC == para->video_format) {
            ret = hevc_write_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }
    }
    else if (para->stream_type == AM_STREAM_PS) {
        if (pkt->hdr == NULL) {
            pkt->hdr = (hdr_buf_t*)calloc(1, sizeof(hdr_buf_t));
            if (!pkt->hdr)
                return PLAYER_NOMEM;
            pkt->hdr->data = (char*)malloc(HDR_BUF_SIZE);
            if (!pkt->hdr->data) {
                CLog::Log(LOGDEBUG, "[pre_header_feeding] NOMEM!");
                return PLAYER_NOMEM;
            }
        }
        if (( AV_CODEC_ID_MPEG1VIDEO == para->video_codec_id)
          || (AV_CODEC_ID_MPEG2VIDEO == para->video_codec_id)) {
            ret = mpeg_add_header(para, pkt);
            if (ret != PLAYER_SUCCESS) {
                return ret;
            }
        }
    }
    return PLAYER_SUCCESS;
}

// write_av_packet sends pkt->hdr before every packet, so the codec header
// buffer must not outlive the header write, also when the write fails or the
// stream has no header (an HEVC stream without extradata).
int pre_header_feeding(am_private_t *para, am_packet_t *pkt)
{
    const int ret = write_codec_header(para, pkt);
    if (pkt->hdr) {
        free(pkt->hdr->data);
        free(pkt->hdr);
        pkt->hdr = NULL;
    }
    return ret;
}

int divx3_prefix(am_packet_t *pkt)
{
#define DIVX311_CHUNK_HEAD_SIZE 13
    const unsigned char divx311_chunk_prefix[DIVX311_CHUNK_HEAD_SIZE] = {
        0x00, 0x00, 0x00, 0x01, 0xb6, 'D', 'I', 'V', 'X', '3', '.', '1', '1'
    };
    if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
        free(pkt->hdr->data);
        pkt->hdr->data = NULL;
    }

    if (pkt->hdr == NULL) {
        pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
        if (!pkt->hdr) {
            CLog::Log(LOGDEBUG, "[divx3_prefix] NOMEM!");
            return PLAYER_FAILED;
        }

        pkt->hdr->data = NULL;
        pkt->hdr->size = 0;
    }

    pkt->hdr->data = (char*)malloc(DIVX311_CHUNK_HEAD_SIZE + 4);
    if (pkt->hdr->data == NULL) {
        CLog::Log(LOGDEBUG, "[divx3_prefix] NOMEM!");
        return PLAYER_FAILED;
    }

    memcpy(pkt->hdr->data, divx311_chunk_prefix, DIVX311_CHUNK_HEAD_SIZE);

    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 0] = (pkt->data_size >> 24) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 1] = (pkt->data_size >> 16) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 2] = (pkt->data_size >>  8) & 0xff;
    pkt->hdr->data[DIVX311_CHUNK_HEAD_SIZE + 3] = pkt->data_size & 0xff;

    pkt->hdr->size = DIVX311_CHUNK_HEAD_SIZE + 4;
    pkt->newflag = 1;

    return PLAYER_SUCCESS;
}

int set_header_info(am_private_t *para)
{
  am_packet_t *pkt = &para->am_pkt;

  //if (pkt->newflag)
  {
    //if (pkt->hdr)
    //  pkt->hdr->size = 0;

    if (para->video_format == VFORMAT_MPEG4)
    {
      if (para->video_codec_type == VIDEO_DEC_FORMAT_MPEG4_3)
      {
        return divx3_prefix(pkt);
      }
      else if (para->video_codec_type == VIDEO_DEC_FORMAT_H263)
      {
        return PLAYER_UNSUPPORT;
      }
    } else if (para->video_format == VFORMAT_VC1) {
        if (para->video_codec_type == VIDEO_DEC_FORMAT_WMV3) {
            unsigned i, check_sum = 0, data_len = 0;
            if (pkt->data_size < 0 || pkt->data_size > 0xffffff)
                return PLAYER_FAILED;

            if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }

            if (pkt->hdr == NULL) {
                pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
                if (!pkt->hdr) {
                    return PLAYER_NOMEM;
                }

                pkt->hdr->data = NULL;
                pkt->hdr->size = 0;
            }

            if (pkt->avpkt.flags) {
                if (para->extradata.GetSize() > 0xffffff - 4)
                    return PLAYER_FAILED;
                pkt->hdr->data = (char*)malloc(para->extradata.GetSize() + 26 + 22);
                if (pkt->hdr->data == NULL) {
                    return PLAYER_NOMEM;
                }

                pkt->hdr->data[0] = 0;
                pkt->hdr->data[1] = 0;
                pkt->hdr->data[2] = 1;
                pkt->hdr->data[3] = 0x10;

                data_len = para->extradata.GetSize() + 4;
                pkt->hdr->data[4] = 0;
                pkt->hdr->data[5] = (data_len >> 16) & 0xff;
                pkt->hdr->data[6] = 0x88;
                pkt->hdr->data[7] = (data_len >> 8) & 0xff;
                pkt->hdr->data[8] =  data_len & 0xff;
                pkt->hdr->data[9] = 0x88;

                pkt->hdr->data[10] = 0xff;
                pkt->hdr->data[11] = 0xff;
                pkt->hdr->data[12] = 0x88;
                pkt->hdr->data[13] = 0xff;
                pkt->hdr->data[14] = 0xff;
                pkt->hdr->data[15] = 0x88;

                for (i = 4 ; i < 16 ; i++) {
                    check_sum += pkt->hdr->data[i];
                }

                pkt->hdr->data[16] = (check_sum >> 8) & 0xff;
                pkt->hdr->data[17] =  check_sum & 0xff;
                pkt->hdr->data[18] = 0x88;
                pkt->hdr->data[19] = (check_sum >> 8) & 0xff;
                pkt->hdr->data[20] =  check_sum & 0xff;
                pkt->hdr->data[21] = 0x88;

                pkt->hdr->data[22] = (para->video_width  >> 8) & 0xff;
                pkt->hdr->data[23] =  para->video_width  & 0xff;
                pkt->hdr->data[24] = (para->video_height >> 8) & 0xff;
                pkt->hdr->data[25] =  para->video_height & 0xff;

                if (para->extradata.GetSize())
                    memcpy(pkt->hdr->data + 26, para->extradata.GetData(), para->extradata.GetSize());

                check_sum = 0;
                data_len = para->extradata.GetSize() + 26;
            } else {
                pkt->hdr->data = (char*)malloc(22);
                if (pkt->hdr->data == NULL) {
                    return PLAYER_NOMEM;
                }
            }

            pkt->hdr->data[data_len + 0]  = 0;
            pkt->hdr->data[data_len + 1]  = 0;
            pkt->hdr->data[data_len + 2]  = 1;
            pkt->hdr->data[data_len + 3]  = 0xd;

            pkt->hdr->data[data_len + 4]  = 0;
            pkt->hdr->data[data_len + 5]  = (pkt->data_size >> 16) & 0xff;
            pkt->hdr->data[data_len + 6]  = 0x88;
            pkt->hdr->data[data_len + 7]  = (pkt->data_size >> 8) & 0xff;
            pkt->hdr->data[data_len + 8]  =  pkt->data_size & 0xff;
            pkt->hdr->data[data_len + 9]  = 0x88;

            pkt->hdr->data[data_len + 10] = 0xff;
            pkt->hdr->data[data_len + 11] = 0xff;
            pkt->hdr->data[data_len + 12] = 0x88;
            pkt->hdr->data[data_len + 13] = 0xff;
            pkt->hdr->data[data_len + 14] = 0xff;
            pkt->hdr->data[data_len + 15] = 0x88;

            for (i = data_len + 4 ; i < data_len + 16 ; i++) {
                check_sum += pkt->hdr->data[i];
            }

            pkt->hdr->data[data_len + 16] = (check_sum >> 8) & 0xff;
            pkt->hdr->data[data_len + 17] =  check_sum & 0xff;
            pkt->hdr->data[data_len + 18] = 0x88;
            pkt->hdr->data[data_len + 19] = (check_sum >> 8) & 0xff;
            pkt->hdr->data[data_len + 20] =  check_sum & 0xff;
            pkt->hdr->data[data_len + 21] = 0x88;

            pkt->hdr->size = data_len + 22;
            pkt->newflag = 1;
        } else if (para->video_codec_type == VIDEO_DEC_FORMAT_WVC1) {
            if ((pkt->hdr != NULL) && (pkt->hdr->data != NULL)) {
                free(pkt->hdr->data);
                pkt->hdr->data = NULL;
            }

            if (pkt->hdr == NULL) {
                pkt->hdr = (hdr_buf_t*)malloc(sizeof(hdr_buf_t));
                if (!pkt->hdr) {
                    CLog::Log(LOGDEBUG, "[wvc1_prefix] NOMEM!");
                    return PLAYER_NOMEM;
                }

                pkt->hdr->data = NULL;
                pkt->hdr->size = 0;
            }

            pkt->hdr->data = (char*)malloc(4);
            if (pkt->hdr->data == NULL) {
                CLog::Log(LOGDEBUG, "[wvc1_prefix] NOMEM!");
                return PLAYER_NOMEM;
            }

            pkt->hdr->data[0] = 0;
            pkt->hdr->data[1] = 0;
            pkt->hdr->data[2] = 1;
            pkt->hdr->data[3] = 0xd;
            pkt->hdr->size = 4;
            pkt->newflag = 1;
        }
    }
    else if (para->video_format == VFORMAT_VP9) {
      return vp9_update_frame_header(pkt);
    }
    else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_AV1) {
      return av1_add_frame_dec_info(para);
    }
    else if (para->vcodec.dec_mode == STREAM_TYPE_FRAME && para->video_format == VFORMAT_MPEG12)
      mpeg12_add_frame_dec_info(para);

  }
  return PLAYER_SUCCESS;
}

// calc padding if needed to match up pkt size
static inline int calc_chunk_size(int size)
{
// arch/arm64/include/asm/cache.h
#define L1_CACHE_SHIFT         (6)
#define L1_CACHE_BYTES         (1 << L1_CACHE_SHIFT)
//arch/arm64/include/asm/page-def.h
#define PAGE_SIZE              (4096)
//drivers/frame_provider/decoder/utils/vdec_input.c
#define MIN_FRAME_PADDING_SIZE ((int)(L1_CACHE_BYTES))

  int need_padding_size = MIN_FRAME_PADDING_SIZE;
  if (size < PAGE_SIZE) {
    need_padding_size += PAGE_SIZE - ((size + need_padding_size) & (PAGE_SIZE - 1));
  } else {
    /*to 64 bytes aligned;*/
    if (size & 0x3f)
      need_padding_size += 64 - (size & 0x3f);
  }
  return (size + need_padding_size);
}

/*************************************************************************/
CAMLCodec::CAMLCodec(CProcessInfo& processInfo,
                     CDVDStreamInfo& hints,
                     StreamHdrType originalSourceHdrType,
                     bool convertProfile7)
  : m_session(CServiceBroker::GetAppMessenger()->GetProcessThreadId())
  , m_opened(false)
  , m_speed(DVD_PLAYSPEED_NORMAL)
  , m_cur_pts(DVD_NOPTS_VALUE)
  , m_last_pts(DVD_NOPTS_VALUE)
  , m_bufferIndex(-1)
  , m_state(0)
  , m_hints(hints)
  , m_originalSourceHdrType(originalSourceHdrType)
  , m_processInfo(processInfo)
  , m_dataCacheCore(CServiceBroker::GetDataCacheCore())
{
  am_private = new am_private_t();
  am_private->originalP81 = originalSourceHdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
      hints.dovi.dv_profile == 8 && hints.dovi.dv_bl_signal_compatibility_id == 1 &&
      !hints.dovi.el_present_flag && !hints.is_dual_track;
  am_private->convertProfile7 = convertProfile7;
  m_dll = new DllLibAmCodec;
  if(!m_dll->Load())
    CLog::Log(LOGWARNING, "CAMLCodec::CAMLCodec libamcodec.so not found");
  am_private->m_dll = m_dll;
  am_private->vcodec.handle             = -1; //init to invalid
  am_private->vcodec.cntl_handle        = -1;
  am_private->vcodec.sub_handle         = -1;
  am_private->vcodec.audio_utils_handle = -1;
}


CAMLCodec::~CAMLCodec()
{
  HoldVideo(false);
  delete am_private;
  am_private = NULL;
  delete m_dll, m_dll = NULL;
}

float CAMLCodec::OMXPtsToSeconds(int omxpts)
{
  return static_cast<float>(omxpts) / PTS_FREQ;
}

int CAMLCodec::OMXDurationToNs(int duration)
{
  return static_cast<int>(static_cast<float>(duration) / PTS_FREQ * 1000000 );
}

int CAMLCodec::GetAmlDuration() const
{
  return am_private ? static_cast<int>(
      (static_cast<uint64_t>(am_private->video_rate.load(std::memory_order_relaxed)) * PTS_FREQ) /
      UNIT_FREQ) : 0;
};


std::string CAMLCodec::intToFourCCString(unsigned int value) 
{
  char bytes[4];
  bytes[0] = value & 0xFF;
  bytes[1] = (value >> 8) & 0xFF;
  bytes[2] = (value >> 16) & 0xFF;
  bytes[3] = (value >> 24) & 0xFF;

  std::string fourCCString(bytes, 4);

  for (auto& c : fourCCString) {
      c = std::tolower(c, std::locale());
  }

  return fourCCString;
}

std::string CAMLCodec::GetDoViCodecFourCC(unsigned int codec_tag)
{
  if (codec_tag == 0) return "----";

  std::string fourCC = intToFourCCString(codec_tag);

  // some files don't have dvhe or dvh1 tag set up but have Dolby Vision side data
  // page 10, table 2 from https://professional.dolby.com/siteassets/content-creation/dolby-vision-for-content-creators/dolby-vision-streams-within-the-http-live-streaming-format-v2.0-13-november-2018.pdf
  if (fourCC == "hev1") return "dvhe";
  if (fourCC == "hvc1") return "dvh1";
  if (fourCC == "avc3") return "dvav";
  if (fourCC == "avc1") return "dva1";
  if (fourCC == "vvc1") return "dvc1";
  if (fourCC == "vvi1") return "dvi1";

  return fourCC;
}

void CAMLCodec::SetProcessInfoVideoDetails() 
{
  // Only a player's decoder may publish its stream details: a thumbnail job
  // decoding another file at the same time would overwrite the playing ones.
  if (!m_processInfo.HasDataCache())
    return;

  m_dataCacheCore.SetVideoHdrType(m_hints.hdrType);
  m_dataCacheCore.SetVideoColorSpace(m_hints.colorSpace);
  m_dataCacheCore.SetVideoColorRange(m_hints.colorRange);
  m_dataCacheCore.SetVideoColorPrimaries(m_hints.colorPrimaries);
  m_dataCacheCore.SetVideoColorTransferCharacteristic(m_hints.colorTransferCharacteristic);

  if (m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) 
  {
    m_dataCacheCore.SetVideoDoViCodecFourCC(GetDoViCodecFourCC(m_hints.codec_tag));

    if (m_hints.dovi_el_type == DOVIELType::TYPE_FEL)
      m_dataCacheCore.SetVideoBitDepth(12); // 12 bit for FEL (once DV processed)
    else
      m_dataCacheCore.SetVideoBitDepth(m_hints.bitdepth);
  }
  else
  {
    m_dataCacheCore.SetVideoBitDepth(m_hints.bitdepth);
  }
}

std::mutex CAMLCodec::s_captureMutex;
std::weak_ptr<CAMLCodec> CAMLCodec::s_captureCodec;

void CAMLCodec::SetCaptureSource(const std::shared_ptr<CAMLCodec>& codec)
{
  std::lock_guard<std::mutex> lock(s_captureMutex);
  s_captureCodec = codec;
}

CAMLCodec::CaptureSource CAMLCodec::GetCaptureSource()
{
  std::lock_guard<std::mutex> lock(s_captureMutex);
  auto codec = s_captureCodec.lock();
  const uint64_t epoch = codec ? codec->GetOperationEpoch() : 0;
  return {std::move(codec), epoch};
}

void CAMLCodec::SetSourceConverted()
{
  if (m_originalSourceHdrType != StreamHdrType::HDR_TYPE_DOLBYVISION)
    return;

  // Like any other converted HDR10+, which the demuxer reports as HDR10. Opening
  // and seeking use this; DV that is open already has to be told.
  m_originalSourceHdrType = StreamHdrType::HDR_TYPE_HDR10;
  aml_dv_clear_source_native(m_dvSession);
}

bool CAMLCodec::OpenDecoder()
{
  if (m_opened && !LifecyclePending())
    return true;
  return BeginLifecycle(Lifecycle::OPEN);
}

bool CAMLCodec::CloseDecoder(std::function<void()> beforeClose)
{
  return BeginLifecycle(Lifecycle::CLOSE, std::move(beforeClose));
}

bool CAMLCodec::Reset(bool holdVideo)
{
  m_resetHoldsVideo = holdVideo;
  return BeginLifecycle(Lifecycle::RESET);
}

bool CAMLCodec::ReopenDecoder()
{
  return BeginLifecycle(Lifecycle::REOPEN);
}

bool CAMLCodec::BeginLifecycle(Lifecycle operation, std::function<void()> beforeClose)
{
  // Only the serialized decoder lifecycle owner enters here. Close can supersede
  // an unstarted recovery after the decode thread has joined.
  if (m_nativeLifecycleRequest &&
      (m_lifecycle != operation ||
       m_nativeLifecycleRequest->owner != std::this_thread::get_id()))
  {
    // Supersession or serialized post-join owner transfer revokes only pending
    // work. An active native owner must finish; never redirect its completion.
    if (!CAMLSession::CancelNative(m_nativeLifecycleRequest))
      return false;
    m_nativeLifecycleRequest.reset();
  }
  if (m_lifecycle != operation)
  {
    m_inputPending = false;
    aml_subtitle_active_area_invalidate(operation == Lifecycle::RESET,
                                        operation != Lifecycle::CLOSE);
    aml_dv_backend_invalidate(m_dvSession);
    if (operation == Lifecycle::CLOSE || operation == Lifecycle::REOPEN)
      aml_dv_cancel_deferred_session(m_dvSession);
    // Select the prefix only with the new operation. Retries, including nested
    // calls from settings callbacks, cannot replace or replay the original work.
    m_beforeClose = operation == Lifecycle::CLOSE ? std::move(beforeClose) : nullptr;
    m_lifecycleFailed = false;
    m_lifecycleRequest = m_session.Fence();
    m_lifecycle = operation;
    const auto state = m_session.Diagnostics();
    CLog::Log(LOGINFO, "p3i-transition t_us={} session={} epoch={} request={} codec_op={} stage=requested",
              PLAYBACK_DIAGNOSTICS::NowUs(), state.id, state.epoch, m_lifecycleRequest.serial,
              static_cast<int>(operation));
  }
  return ContinueLifecycle();
}

bool CAMLCodec::ContinueLifecycle()
{
  if (m_lifecycle == Lifecycle::NONE)
  {
    if (m_lifecycleFailed || m_session.DisplayBlocked())
      return false;
    // A reset can retire the sole paused frame. Service its hold even when
    // neither decoding nor presentation polls, without bypassing native fences.
    {
      auto operation = m_session.AcquireDecoder();
      if (operation)
        CheckVideoHold();
    }
    if (m_speedPending)
      SetSpeed(m_requestedSpeed);
    return !m_speedPending;
  }
  // Preserve local retirement admission while this session still has an
  // operation in flight. The outer fence rechecks all counts after closing new
  // admission, so a return arriving between this observation and fencing is safe.
  if (!m_nativeLifecycleRequest &&
      !m_session.Wait(m_lifecycleRequest, std::chrono::milliseconds::zero()))
    return false;
  if (!m_nativeLifecycleRequest)
    m_nativeLifecycleRequest = CAMLSession::FenceNative(m_lifecycleRequest.identity);
  if (!CAMLSession::TryBeginNative(m_nativeLifecycleRequest))
    return false;
  if (!m_session.BeginMutation(m_lifecycleRequest, m_nativeLifecycleRequest))
  {
    CAMLSession::EndNative(m_nativeLifecycleRequest);
    m_nativeLifecycleRequest.reset();
    return false;
  }

  const Lifecycle operation = m_lifecycle;
  const auto executionStart = PLAYBACK_DIAGNOSTICS::NowUs();
  const auto diagnostic = m_session.Diagnostics();
  CLog::Log(LOGINFO, "p3i-transition t_us={} session={} epoch={} request={} native={} codec_op={} "
            "stage=executing pending_us={}",
            executionStart, diagnostic.id, diagnostic.epoch, m_lifecycleRequest.serial,
            m_nativeLifecycleRequest->serial, static_cast<int>(operation),
            executionStart - m_lifecycleRequest.sinceUs);
  bool success = true;
  try
  {
    // A terminal close releases its startup/seek mask before display restoration.
    // Reopening still restarts decode, so keep the mask through that transition.
    if (operation == Lifecycle::CLOSE)
      HoldVideo(false);
    else if (operation == Lifecycle::REOPEN && m_decoderNeedsClose)
      HoldVideo(VideoRestartHoldWanted());
    if (operation == Lifecycle::CLOSE && m_beforeClose)
    {
      // Consume before invocation: nested retries or exceptions must not replay
      // settings callbacks and already-applied wrapper restoration effects.
      auto beforeClose = std::move(m_beforeClose);
      m_beforeClose = {};
      beforeClose();
    }
    if ((operation == Lifecycle::CLOSE || operation == Lifecycle::REOPEN) && m_decoderNeedsClose)
      CloseDecoderInternal();
    if (operation == Lifecycle::RESET)
      ResetInternal();
    if (operation == Lifecycle::OPEN || operation == Lifecycle::REOPEN)
    {
      success = OpenDecoderInternal();
      // Partial-open unwind retains both the session and outer native admission.
      if (!success && m_decoderNeedsClose)
        CloseDecoderInternal();
    }
  }
  catch (...)
  {
    // Keep partial resources owned for the subsequent explicit Close. Neither
    // an exception nor a failed open may strand global admission or reopen I/O.
    m_opened = false;
    m_session.Complete(m_lifecycleRequest, false);
    m_lifecycleFailed = true;
    m_lifecycle = Lifecycle::NONE;
    CAMLSession::EndNative(m_nativeLifecycleRequest);
    m_nativeLifecycleRequest.reset();
    HoldVideo(false);
    CLog::Log(LOGERROR, "p3i-transition t_us={} session={} request={} codec_op={} stage=exception execution_us={}",
              PLAYBACK_DIAGNOSTICS::NowUs(), diagnostic.id, m_lifecycleRequest.serial,
              static_cast<int>(operation), PLAYBACK_DIAGNOSTICS::NowUs() - executionStart);
    throw;
  }

  m_session.Complete(m_lifecycleRequest, m_opened);
  m_lifecycleFailed = !success;
  m_lifecycle = Lifecycle::NONE;
  CAMLSession::EndNative(m_nativeLifecycleRequest);
  m_nativeLifecycleRequest.reset();
  if (!success)
    HandoffVideoHold();
  const auto completed = m_session.Diagnostics();
  CLog::Log(success ? LOGINFO : LOGERROR,
            "p3i-transition t_us={} session={} epoch={} request={} codec_op={} stage=completed "
            "success={} execution_us={} qbuf={} drop={} qbuf_errors={} qbuf_us={} "
            "poll(ready/timeout/error/other/us)={}/{}/{}/{}/{}",
            PLAYBACK_DIAGNOSTICS::NowUs(), diagnostic.id, completed.epoch, m_lifecycleRequest.serial,
            static_cast<int>(operation), success, PLAYBACK_DIAGNOSTICS::NowUs() - executionStart,
            completed.qbufCalls, completed.dropCalls, completed.qbufErrors, completed.qbufUs,
            completed.pollReady, completed.pollTimeout, completed.pollError, completed.pollOther, completed.pollUs);
  return success;
}

void CAMLCodec::WaitForLifecycle()
{
  // Teardown retains the original codec and its ProcessInfo owner. No timeout
  // permits deletion. Presentation never needs the decoder's message loop to
  // relinquish a counted device operation. Call without renderer/GUI/pool locks.
  while (LifecyclePending())
  {
    const bool sessionIdle = m_session.Wait(m_lifecycleRequest, std::chrono::milliseconds(50));
    if (!ContinueLifecycle() && sessionIdle)
      // Another session or display/native owner can still be active. Do not
      // spin on this session's already-idle counter while retaining the request.
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

namespace
{
int LiveHEVCBorderScale(const CDVDStreamInfo& hints, int overrideScale, bool prefer1080p)
{
  if (overrideScale != 0)
    return overrideScale;

  const bool knownRateUpTo30 = !hints.vfr && hints.fpsrate > 0 && hints.fpsscale > 0 &&
                               hints.fpsrate <= 30LL * hints.fpsscale;
  return prefer1080p && hints.width == 3840 && knownRateUpTo30 ? 2 : 4;
}

bool IsLiveBorderSDR(const CDVDStreamInfo& hints, StreamHdrType originalHdrType)
{
  return originalHdrType == StreamHdrType::HDR_TYPE_NONE &&
      (hints.colorRange == AVCOL_RANGE_MPEG || hints.colorRange == AVCOL_RANGE_UNSPECIFIED) &&
      (hints.colorPrimaries == AVCOL_PRI_BT709 || hints.colorPrimaries == AVCOL_PRI_UNSPECIFIED) &&
      (hints.colorTransferCharacteristic == AVCOL_TRC_BT709 ||
       hints.colorTransferCharacteristic == AVCOL_TRC_UNSPECIFIED) &&
      (hints.colorSpace == AVCOL_SPC_BT709 || hints.colorSpace == AVCOL_SPC_UNSPECIFIED);
}

bool CanUseLiveHEVCBorders(const CDVDStreamInfo& hints,
                          StreamHdrType originalHdrType,
                          bool nativeDV,
                          bool nativeP7Borders)
{
  if (hints.codec != AV_CODEC_ID_HEVC || hints.interlaced)
    return false;

  const bool hdr10CompatibleDV = nativeDV &&
      (nativeP7Borders || (hints.dovi.dv_profile == 8 && hints.dovi.dv_bl_signal_compatibility_id == 1));
  return IsLiveBorderSDR(hints, originalHdrType) ||
         originalHdrType == StreamHdrType::HDR_TYPE_HDR10 || hdr10CompatibleDV;
}

unsigned int RequestLiveDecoderBorders(const CDVDStreamInfo& hints,
                                       StreamHdrType originalHdrType,
                                       bool nativeDV,
                                       bool frameL5,
                                       bool nativeP7Borders,
                                       bool liveFELWithL5Scan,
                                       bool h264Frame)
{
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  const bool h264 = hints.codec == AV_CODEC_ID_H264;
  const bool supported = h264
      ? h264Frame && !hints.interlaced && hints.orientation == 0 && hints.bitdepth == 8 &&
            hints.width <= 1920 && hints.height <= 1080 &&
            hints.hdrType == StreamHdrType::HDR_TYPE_NONE && IsLiveBorderSDR(hints, originalHdrType)
      : CanUseLiveHEVCBorders(hints, originalHdrType, nativeDV, nativeP7Borders);
  const char* statusPath = aml_subtitle_active_area_decoder_status_path(hints.codec);
  if (hints.width < 256 || hints.width > 3840 || hints.height < 256 || hints.height > 2176 ||
      !supported || !statusPath || access(statusPath, R_OK) != 0)
    return 0;
  if (!frameL5 && (!settings->GetBool(CSettings::SETTING_SUBTITLES_DETECTACTIVEAREA) ||
                  !settings->GetBool(CSettings::SETTING_SUBTITLES_LIVEACTIVEAREA) ||
                  (nativeDV && !liveFELWithL5Scan && aml_dv_detect_active_area_enabled())))
    return 0;
  // On Demand output can still be pending. Keep the configured L5 scan on P7.
  if (nativeP7Borders && !liveFELWithL5Scan &&
      settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_LEVEL5) &&
      settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_DV_DETECT_ACTIVE_AREA) &&
      !aml_dv_l5_override_active())
    return 0;
  unsigned int token;
  try
  {
    std::random_device random;
    token = std::uniform_int_distribution<unsigned int>(1, INT32_MAX)(random);
  }
  catch (const std::exception&)
  {
    return 0;
  }
  return aml_subtitle_active_area_enable_decoder_live(hints.subtitleProbeSource, token, frameL5,
                                                      liveFELWithL5Scan) ?
      token : 0;
}

bool LiveFELBordersEnabled()
{
  std::ifstream enabled("/sys/module/amvdec_h265/parameters/p3i_fel_borders");
  char value = 0;
  return (enabled >> value) && value == 'Y';
}

bool UseFrameL5(int width, int height, bool nativeL5, bool clamp)
{
  if ((width == 3840 && height == 2160) || (width == 1920 && height == 1080))
    return nativeL5 || clamp;

  // Cropped pictures supply edge evidence only. Keep the existing full-frame
  // restrictions for missing L5 fill and for the subtitle rectangle.
  const bool cropped = (width == 3840 && height < 2160) || (width == 1920 && height < 1080) ||
                       (height == 2160 && width < 3840) || (height == 1080 && width < 1920);
  return cropped && clamp && aml_dv_auto_letterbox_active() && aml_dv_auto_letterbox_additive();
}

bool LiveFrameL5Enabled()
{
  std::ifstream enabled("/sys/module/amdolby_vision/parameters/xbmc_live_frame_l5");
  char value = 0;
  return (enabled >> value) && value == 'Y' &&
         access("/sys/module/amvdec_h265/parameters/p3i_frame_l5_capable", R_OK) == 0;
}

bool SetMPEG2KeepProgressive(const char* path, bool enabled)
{
  unsigned long long control = 0;
  std::ifstream input(path);
  if (!(input >> control) || control > 0xffffffffULL)
    return false;
  input >> std::ws;
  if (!input.eof())
    return false;
  constexpr unsigned int KEEP_PROG_FRAME = 0x0040;
  const auto updated = enabled ? control | KEEP_PROG_FRAME : control & ~KEEP_PROG_FRAME;
  if (updated == control)
    return true;
  std::ofstream output(path);
  if (!(output << updated))
    return false;
  output.close();
  return !output.fail();
}
} // namespace

// cb1 needs the decoder's 1/4 copy (double write 3) to measure, enough ready
// pictures for its ~1 s lookahead (margin 26) and cb1_meas 17 (measure + publish
// each L1 to amdolby_vision); the kernel then puts it into the static RPU.
// The single-instance decoder reads module params at init: set them around it.
void CAMLCodec::Cb1Apply()
{
  static const std::pair<const char*, const char*> params[] = {
      {"/sys/module/amvdec_h265/parameters/double_write_mode", "3"},
      {"/sys/module/amvdec_h265/parameters/dynamic_buf_num_margin", "26"},
      {"/sys/module/amvdec_h265/parameters/cb1_meas", "17"},
      {"/sys/module/amdolby_vision/parameters/xbmc_dv_cb1_l1", "Y"},
  };
  if (!m_cb1Saved.empty())
    return;
  for (const auto& [path, value] : params)
  {
    CSysfsPath node{path};
    if (!node.Exists())
      continue;
    // Forced only when the current value is known, else it could never be restored.
    std::string saved = node.Get<std::string>().value_or("");
    if (saved.empty())
      continue;
    m_cb1Saved.emplace_back(path, std::move(saved));
    node.Set(std::string(value));
  }
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - HDR10 static RPU with per-picture L1 (cb1)");
}

void CAMLCodec::Cb1Restore()
{
  // Kernel first, so the static RPU stops looking up L1 before the decoder stops sending it.
  for (auto it = m_cb1Saved.rbegin(); it != m_cb1Saved.rend(); ++it)
    if (!it->second.empty())
      CSysfsPath(it->first, it->second);
  m_cb1Saved.clear();
}

bool CAMLCodec::OpenDecoderInternal()
{
  aml_video_fps_reset();
  // SetSpeed may already have selected buffering pause before the first packet
  // opens this decoder. Keep that speed through open and reopen.
  m_drain = false;
  m_stream_eof = false;
  m_inputEnded = false;
  m_no_data_since_reset = true;
  m_stillFrameDrain = {};
  m_cur_pts = DVD_NOPTS_VALUE;
  m_last_pts = DVD_NOPTS_VALUE;
  m_prev_last_pts = DVD_NOPTS_VALUE;
  m_felInputDts = DVD_NOPTS_VALUE;
  m_reorderQueue.clear();
  m_repairExcursionRun = 0;
  m_repairStartPictures = 0;
  m_vc1SkipConfirm = 0;
  m_vc1SkipRevert = false;
  m_vc1SkipHalf = 0;
  m_repairStartAnchorRun = 0;
  m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  m_repairStartAnchored = false;
  m_repairStartBehind = false;
  m_repairCatchup = false;
  m_repairStartVerifyRun = 0;
  m_outPtsRingPos = 0;
  m_outPtsRingCount = 0;
  m_dst_rect.SetRect(0, 0, 0, 0);
  CDVDStreamInfo &hints = m_hints;  // Fudge to avoid large chnage delta renaming hints to m_hints.
  m_state = 0;
  m_hints.pClock = hints.pClock;
  m_tp_last_frame = std::chrono::system_clock::now();
  m_decoder_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderTimeout;
  m_decoder_drain_timeout = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderDrainTimeout;
  m_decoder_bypass_buffer_ready = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderBypassBufferReady;
  m_decoder_buffer = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderBuffer;
  m_decoder_stream_buffer = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderStreamBuffer;
  m_decoder_minimum_buffer = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderMinimumBuffer;
  m_decoder_minimum_stream_buffer = CServiceBroker::GetSettingsComponent()->GetAdvancedSettings()->m_videoDecoderMinimumStreamBuffer;
  m_buffer_level_ready = false;
  m_dataLevel = 0.0f;

  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - Decoder settings: timeout: [{:d}s], drain timeout: [{:d}s], bypass buffer ready: [{:d}], buffer: [{:.1f}%], stream buffer: [{:.1f}%], minimum buffer: [{:.1f}%], minimum stream buffer: [{:.1f}%]",
    m_decoder_timeout,
    m_decoder_drain_timeout,
    m_decoder_bypass_buffer_ready,
    m_decoder_buffer,
    m_decoder_stream_buffer,
    m_decoder_minimum_buffer,
    m_decoder_minimum_stream_buffer);

  if (!OpenAmlVideo(hints))
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenDecoder - cannot open amlvideo device");
    return false;
  }

  m_decoderNeedsClose = true;
  ShowMainVideo(false);

  // Green-flash mask also covers playback startup (same decode-restart class):
  // assert the hold here, released after the first applied replacement.
  if (VideoRestartHoldWanted())
    HoldVideo(true);
  else
  {
    HoldVideo(false);
    aml_video_mute_controller().CancelHandoff();
  }

  am_packet_init(&am_private->am_pkt);
  // default stream type
  am_private->stream_type      = AM_STREAM_ES;
  // handle hints.
  am_private->video_width      = hints.width;
  am_private->video_height     = hints.height;
  am_private->video_codec_id   = hints.codec;
  am_private->video_codec_tag  = hints.codec_tag;

  am_private->video_pid        = -1;

  // handle video ratio
  AVRational video_ratio       = av_d2q(1, SHRT_MAX);
  //if (!hints.forced_aspect)
  //  video_ratio = av_d2q(hints.aspect, SHRT_MAX);
  am_private->video_ratio      = ((int32_t)video_ratio.num << 16) | video_ratio.den;
  am_private->video_ratio64    = ((int64_t)video_ratio.num << 32) | video_ratio.den;

  // handle video rate — UNIT_FREQ (96000) / fps gives the decoder tick count
  // per frame.  Common values:
  //   23.976fps → 4004,  24fps → 4000,  25fps → 3840,
  //   29.97fps  → 3203,  30fps → 3200,  50fps → 1920,  59.94fps → 1602
  am_private->video_rate = VideoRateFromHints(hints.fpsrate, hints.fpsscale);

  // Interlaced content reported at field rate needs converting to frame rate
  // for the decoder firmware.  video_rate <= 1920 means >~48 fields/s:
  //   PAL  50i:    1920 → 3840  (25fps)
  //   NTSC 59.94i: 1602 → 3203  (29.97fps)
  //   NTSC 60i:    1600 → 3200  (30fps)
  // Recalculate from source (fpsscale * 2) to avoid rounding error from
  // doubling the already-rounded field rate.  Gate on hints.interlaced to
  // avoid halving genuine progressive content (720p50, 1080p50, etc.).
  const bool isVc1Codec = (hints.codec == AV_CODEC_ID_VC1 || hints.codec == AV_CODEC_ID_WMV3);
  bool rateHalved = false;
  if ((hints.interlaced ||
       (isVc1Codec && (hints.codecOptions & CODEC_INTERLACED) == CODEC_INTERLACED)) &&
      am_private->video_rate <= 1920)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
    am_private->video_rate = VideoRateFromHints(hints.fpsrate, hints.fpsscale, 2);
    rateHalved = true;
  }
  // Keep the exact rational frame duration for VC-1/WMV3 timestamp repair.
  // video_rate quantises 30000/1001 to 3203 ticks at 96 kHz (33,364.58 us
  // instead of 33,366.67 us), which drifts ~3.75 ms/min on 29.97 fps streams.
  m_repairFrameDuration = 0.0;
  if (isVc1Codec && hints.fpsrate > 0 && hints.fpsscale > 0)
    m_repairFrameDuration = (rateHalved ? 2.0 : 1.0) * static_cast<double>(hints.fpsscale) *
                            DVD_TIME_BASE / static_cast<double>(hints.fpsrate);

  // SD H.264 in mp4/avi containers can report wrong fps due to unreliable
  // container-level timing metadata (60fps or 30fps instead of 23.976fps).
  // Gate on codec_tag != 0: mp4 ('avc1') and avi ('H264') set a FourCC,
  // while MKV/TS leave it at 0 and derive timing from the stream itself.
  if (hints.codec == AV_CODEC_ID_H264 && hints.codec_tag != 0 && hints.width <= 720)
  {
    // 59.94fps (video_rate 1602) → actually 23.976fps (video_rate 4004)
    if (am_private->video_rate == 1602)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
    // ~29.97-30fps (video_rate 3200-3210) → actually 23.976fps (video_rate 4004)
    else if (am_private->video_rate >= 3200 && am_private->video_rate <= 3210)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder video_rate exception");
      am_private->video_rate = 0.5f + (float)UNIT_FREQ * 1001 / 24000;
    }
  }

  // handle orientation
  am_private->video_rotation_degree = 0;
  if (hints.orientation == 90)
    am_private->video_rotation_degree = 1;
  else if (hints.orientation == 180)
    am_private->video_rotation_degree = 2;
  else if (hints.orientation == 270)
    am_private->video_rotation_degree = 3;
  // handle extradata
  am_private->video_format      = codecid_to_vformat(hints.codec);
  if ((am_private->video_format == VFORMAT_H264)
    && (hints.width > 1920 || hints.height > 1088)
    && (aml_support_h264_4k2k() == AML_HAS_H264_4K2K))
  {
    am_private->video_format = VFORMAT_H264_4K2K;
  }
  else if ((am_private->video_format == VFORMAT_H264) &&
          ((am_private->video_codec_tag == CODEC_TAG_AMVC) ||
           (am_private->video_codec_tag == CODEC_TAG_MVC1)))
  {
    am_private->video_format = VFORMAT_H264MVC;
  }
  switch (am_private->video_format)
  {
    default:
      am_private->extradata = hints.extradata;
      break;
    case VFORMAT_REAL:
    case VFORMAT_MPEG12:
      break;
  }

  if (am_private->stream_type == AM_STREAM_ES && am_private->video_codec_tag != 0)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_tag);
  if (am_private->video_codec_type == VIDEO_DEC_FORMAT_UNKNOW)
    am_private->video_codec_type = codec_tag_to_vdec_type(am_private->video_codec_id);

  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder "
    "hints.width({:d}), hints.height({:d}), hints.codec({:d}), hints.codec_tag({:d}), hints.bitdepth({:d})",
    hints.width, hints.height, hints.codec, hints.codec_tag, hints.bitdepth);
  // The AML VC-1 decoder's timestamps are not trustworthy - wrong enough to
  // hold a steady A/V desync, and after a delivery stall wrong by ten frames
  // and more in either direction. The repair replaces them with a clean chain
  // at the stream's nominal rate in GetPicture; without it VC-1 drifts out of
  // sync in a way seeking cannot fix. Frames are passed on in the order the
  // decoder delivers them. A window that re-sorted them by timestamp was
  // tried and reverted: with timestamps this unreliable the sort scrambles
  // correct frames, and it showed up as periodic hitching on titles that play
  // cleanly without it.
  //
  // Interlaced VC-1 needs one extra step first. The decoder's field output is
  // unusable downstream (slow motion, lost audio), so amvdec_vc1 is asked for
  // whole frames via its force_frameint parameter - its own parameter, read
  // only in its interlaced branch, so nothing else can be affected. The
  // demuxer's flag decides, because the old rate-based guard here compared
  // GetVideoFps() against 25.0 while the demuxer doubles interlaced rates
  // (1080i25 reports 50.0), so it never fired. An older amvdec_vc1 without
  // the parameter still emits fields, and those must not be touched at all.
  //
  // The setting turns the whole of this off together, so it stays a usable
  // A/B against an untouched decoder, and the parameter is not rewritten
  // behind the back of anyone testing the field branch by hand.
  const bool isVc1 = (m_hints.codec == AV_CODEC_ID_VC1 || m_hints.codec == AV_CODEC_ID_WMV3);
  const bool isInterlaced = (m_hints.codecOptions & CODEC_INTERLACED) == CODEC_INTERLACED;
  const bool repairWanted = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_COREELEC_AMLOGIC_VC1_REPAIR_TIMESTAMPS);

  struct ForceFrameintGuard
  {
    CAMLCodec* codec;
    bool armed = true;
    ~ForceFrameintGuard()
    {
      if (armed)
        codec->RestoreVc1ForceFrameint();
    }
  } forceFrameintGuard{this};

  bool decoderEmitsFrames = false;
  m_vc1RestoreForceFrameint = false;
  if (isVc1 && isInterlaced && repairWanted)
  {
    CSysfsPath forceFrameint{"/sys/module/amvdec_vc1/parameters/force_frameint"};
    if (forceFrameint.Exists())
    {
      // Leave field output alone if we cannot restore the original value.
      if (const auto previous = forceFrameint.Get<int>())
      {
        m_vc1PrevForceFrameint = *previous;
        m_vc1RestoreForceFrameint = true;
        try
        {
          forceFrameint.Set(1);
          decoderEmitsFrames = true;
        }
        catch (const std::exception& e)
        {
          CLog::Log(LOGERROR, "CAMLCodec::OpenDecoder - cannot set force_frameint: {}", e.what());
          RestoreVc1ForceFrameint();
        }
      }
    }
    else
    {
      CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - interlaced VC-1 but amvdec_vc1 has no "
                         "force_frameint; leaving the decoder's field output alone");
    }
  }

  m_repairTimestamps = isVc1 && repairWanted && (!isInterlaced || decoderEmitsFrames);
  if (isVc1)
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - VC-1 frame timing: {}",
              !repairWanted ? "repair disabled by setting, decoder output untouched"
              : !m_repairTimestamps
                  ? "decoder is emitting fields, left as it gave them"
                  : isInterlaced
                        ? "interlaced on the frame branch, timeline rebuilt at the nominal rate"
                        : "timeline rebuilt at the nominal rate");

  // Skipped frames are recognised from the picture header, which needs the
  // sequence header's INTERLACE flag. WMV3 (Simple/Main) has no such header
  // and is left as before; an in-band sequence header can still supply it,
  // see AddData.
  m_vc1Interlace = m_repairTimestamps
                       ? vc1_sequence_interlace(hints.extradata.GetData(),
                                                hints.extradata.GetSize(),
                                                hints.extradata.GetSize())
                       : -1;
  ClearVc1SkipSlots();
  RestartVc1Headers(hints);
  m_vc1HasPts = false;
  m_vc1DtsOnly = false;
  m_vc1DtsShifted = 0;
  m_vc1DtsAlignFrames = 0;
  m_vc1DtsLeadCount = 0;
  m_vc1DtsVerifyRemaining = 0;
  m_vc1DtsVerifyFrames = 0;
  m_vc1DtsRecoveryRemaining = 0;
  if (m_repairTimestamps)
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder - VC-1 skipped frames: {}",
              m_vc1Interlace < 0 ? "no Advanced Profile sequence header yet, not tracked"
                                 : "tracked, their gaps are kept in the timeline");

  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder hints.fpsrate({:d}), hints.fpsscale({:d}), video_rate({:d})",
    hints.fpsrate, hints.fpsscale, am_private->video_rate.load(std::memory_order_relaxed));
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder hints.aspect({:f}), video_ratio.num({:d}), video_ratio.den({:d})",
    hints.aspect, video_ratio.num, video_ratio.den);
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder hints.orientation({:d}), hints.forced_aspect({:d}), hints.extrasize({:d})",
    hints.orientation, hints.forced_aspect, hints.extradata.GetSize());

  std::string hdrType = CStreamDetails::HdrTypeToString(hints.hdrType);
  if (hdrType.size())
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder hdr type: {}", hdrType);

  // Written before the decoder starts, so the video layer sites the first frame by it.
  // Without an SPS in the extradata, AddData looks for one in the first packets.
  bool chromaLocSignalled;
  const int chromaLocType = CBitstreamConverter::GetChromaSampleLocType(
      hints.codec, hints.extradata.GetData(), hints.extradata.GetSize(), &chromaLocSignalled);
  m_chromaLocPackets =
      chromaLocType == CBitstreamConverter::CHROMA_LOC_NO_SPS ? CHROMA_LOC_MAX_PACKETS : 0;
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder chroma_sample_loc_type: {}{}",
            m_chromaLocPackets ? "SPS in-band" : std::to_string(chromaLocType),
            chromaLocType >= 0 && !chromaLocSignalled ? " (default)" : "");
  aml_set_chroma_loc_type(m_chromaLocPackets ? -1 : chromaLocType);
  if (hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
    CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder DOVI: version {:d}.{:d}, profile {:d}, el type {:d}",
      hints.dovi.dv_version_major, hints.dovi.dv_version_minor, hints.dovi.dv_profile, hints.dovi_el_type);

  m_processInfo.SetVideoDAR(hints.aspect);
  CLog::Log(LOGINFO, "CAMLCodec::OpenDecoder decoder timeout: {:d}s",
    m_decoder_timeout);

  // default video codec params
  am_private->gcodec.noblock     = 0;
  am_private->gcodec.video_pid   = am_private->video_pid;
  am_private->gcodec.video_type  = am_private->video_format;
  am_private->gcodec.stream_type = STREAM_TYPE_ES_VIDEO;
  am_private->gcodec.format      = am_private->video_codec_type;
  am_private->gcodec.width       = am_private->video_width;
  am_private->gcodec.height      = am_private->video_height;
  am_private->gcodec.rate        = am_private->video_rate;
  am_private->gcodec.ratio       = am_private->video_ratio;
  am_private->gcodec.ratio64     = am_private->video_ratio64;
  am_private->gcodec.param       = NULL;
  am_private->gcodec.dec_mode    = STREAM_TYPE_FRAME;
  am_private->gcodec.dv_enable   = 0;
  am_private->gcodec.video_path  = FRAME_BASE_PATH_AMLVIDEO_AMVIDEO;

  if (hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION)
    aml_dv_send_profile(hints.dovi.dv_profile);

  // Skip DV compositor activation for windowed playback to avoid HDMI handshakes
  // (e.g. trailer previews in skins toggling DV on/off for each clip).
  // options.fullscreen is the *request* to enter fullscreen — false on auto-play
  // queued items even though VideoFullScreen is still up, so also consult the
  // current GfxContext state. Persist the decision so close mirrors it exactly,
  // even if the setting or fullscreen state changes mid-playback.
  bool skipWindowed = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
      CSettings::SETTING_COREELEC_AMLOGIC_DV_SKIP_WINDOWED);
  bool isFullscreen = m_processInfo.IsFullscreen() ||
                      CServiceBroker::GetWinSystem()->GetGfxContext().IsFullScreenVideo();
  bool isScreensaver = CServiceBroker::GetAppComponents()
      .GetComponent<CApplicationPowerHandling>()->IsInScreenSaver();
  m_dvOpened = (isFullscreen || !skipWindowed || isScreensaver);

  // Stash coded geometry for the auto-letterbox L5 path before any DV-on apply.
  // Non-DV streams clear the native flag so a prior DV stream's geometry can't
  // leak into the override channel.
  aml_dv_set_active_area_geometry(hints.width, hints.height,
                                  hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION);

  m_dvSession.reset();
  if (m_dvOpened)
  {
    m_dvSession = std::make_shared<const unsigned char>(0);
    bool startupBlackout;
    {
      std::lock_guard<std::mutex> lock(m_videoHoldMutex);
      startupBlackout = m_videoHoldActive;
    }
    aml_dv_open(hints.hdrType, hints.bitdepth, hints.colorPrimaries, false, m_dvSession,
                m_originalSourceHdrType, startupBlackout);
    // The GUI may still be windowed while a fullscreen open is starting.
    // Genuine windowed playback has no refresh update to wait for.
    aml_dv_begin_startup_output_transition(m_dvSession, startupBlackout && isFullscreen);
    // Remember the transition even if it finishes before our first receipt
    // check, so display setup cannot consume the replacement-frame budget.
    std::lock_guard<std::mutex> lock(m_videoHoldMutex);
    m_videoHoldDVWaiting = m_videoHoldActive && aml_dv_output_transition_pending(m_dvSession);
  }

  const bool nativeDV = hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                        m_originalSourceHdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  const bool nativeP81 = nativeDV && am_private->originalP81;
  const bool nativeP7 = nativeDV && hints.dovi.dv_profile == 7 && !am_private->convertProfile7;
  const bool liveFEL = nativeP7 && hints.dovi_el_type == DOVIELType::TYPE_FEL &&
                       LiveFELBordersEnabled();
  const bool nativeP7Borders = liveFEL || (nativeP7 && hints.dovi_el_type == DOVIELType::TYPE_MEL);
  am_private->liveFELWithL5Scan = liveFEL && aml_dv_active_area_detection_requested();
  const bool nativeL5 = nativeP81 && aml_dv_live_frame_l5_eligible(m_dvSession);
  am_private->liveBorderToken = 0;
  am_private->liveFrameL5 =
      nativeP81 && UseFrameL5(hints.width, hints.height, nativeL5,
                              aml_dv_live_l5_clamp_eligible(m_dvSession)) &&
      LiveFrameL5Enabled();
  if (aml_subtitle_active_area_configure(hints.width, hints.height, nativeDV,
                                        !nativeDV || hints.dovi.dv_profile != 9,
                                        hints.subtitleProbeSource, hints.aspect, true,
                                        nativeP81, m_dvSession))
  {
    if (!nativeL5 || am_private->liveFrameL5)
      am_private->liveBorderToken =
          RequestLiveDecoderBorders(hints, m_originalSourceHdrType, nativeDV,
                                    am_private->liveFrameL5, nativeP7Borders,
                                    am_private->liveFELWithL5Scan,
                                    am_private->video_format == VFORMAT_H264 &&
                                        am_private->gcodec.dec_mode == STREAM_TYPE_FRAME);
    if (!am_private->liveBorderToken)
      aml_dv_detect_active_area_start(); // separately selected DV injection / non-DV geometry
  }

  // Now have the HDRType resolved, ok to set the transfer pq - so renderer can set the shaders as needed.
  aml_set_transfer_pq(hints.hdrType, hints.bitdepth);

  SetProcessInfoVideoDetails();

  // Setup Codec for DV Content
  bool fel = false;
  if ((hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION) && aml_is_dv_enable())
  {
    am_private->gcodec.dv_enable = 1;

    // Minimal BL vfm pipeline for progressive DV: strip ppmgr/deinterlace nodes
    // to reduce buffering/latency and improve pacing. Interlaced keeps deinterlace.
    if (!hints.interlaced)
      SetVfmMap("dvblpath", "dvbldec amlvideo amvideo");

    if (((hints.dovi.dv_profile == 4) || (hints.dovi.dv_profile == 7)) && (hints.dovi_el_type != DOVIELType::TYPE_MEL))
    {
      aml_dv_enable_fel();                              // Make sure enable fel is set.
      fel = true;
      am_private->gcodec.dec_mode = STREAM_TYPE_STREAM; // Use stream path if FEL
    }
  }

  aml_native_gui_set_video(hints.width > 1920 || hints.height > 1088, fel);

  // DEC_CONTROL_FLAG_DISABLE_FAST_POC
  CSysfsPath("/sys/module/amvdec_h264/parameters/dec_control", 4);

  // VC-1 used to force the deinterlacer on here (di_debug_flag0x10000), because
  // the decoder tags progressive VC-1 as VIDTYPE_PROGRESSIVE|VIDTYPE_VIU_FIELD
  // and nothing else in the pipeline consumed field-format buffers - without the
  // DI the stream barely presented frames at all. The DI recombined them, at the
  // cost of pipeline latency that lands after the frame is timestamped and shows
  // up as a fixed audio-ahead-of-video offset on VC-1 hardware decode.
  //
  // amvdec_vc1 now does a ge2d canvas copy in vvc1_vf_get() and hands over a
  // normal progressive canvas, which is what newer SoCs always did and what the
  // old comment here referred to. The DI is no longer needed, so it is no longer
  // forced on and its latency is no longer paid.
  //
  // This depends on the matching media_modules build. Against a kernel whose
  // amvdec_vc1 lacks the ge2d copy, VC-1 falls back to roughly one frame every
  // two to three seconds - that symptom means the two halves are out of step,
  // not that VC-1 decoding is broken. CloseDecoder still clears the flag for
  // VC-1 streams, so a value left set by an older build is cleared on the next
  // VC-1 close.

  switch(am_private->video_format)
  {
    default:
      break;
    case VFORMAT_MPEG4:
      am_private->gcodec.param = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | KEYFRAME_PTS_ONLY);
      break;
    case VFORMAT_H264MVC:
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      [[fallthrough]];
    case VFORMAT_H264:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_H264_4K2K:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_H264_4K2K;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      // h264 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
    case VFORMAT_REAL:
      am_private->stream_type = AM_STREAM_RM;
      am_private->gcodec.noblock = 1;
      am_private->gcodec.stream_type = STREAM_TYPE_RM;
      am_private->gcodec.ratio = 0x100;
      am_private->gcodec.ratio64 = 0;
      {
        static unsigned short tbl[9] = {0};
        if (VIDEO_DEC_FORMAT_REAL_8 == am_private->video_codec_type)
        {
          am_private->gcodec.extra = am_private->extradata.GetData()[1] & 7;
          tbl[0] = (((am_private->gcodec.width  >> 2) - 1) << 8)
                 | (((am_private->gcodec.height >> 2) - 1) & 0xff);
          unsigned int j;
          for (unsigned int i = 1; i <= am_private->gcodec.extra; i++)
          {
            j = 2 * (i - 1);
            tbl[i] = ((am_private->extradata.GetData()[8 + j] - 1) << 8) | ((am_private->extradata.GetData()[8 + j + 1] - 1) & 0xff);
          }
        }
        am_private->gcodec.param = &tbl;
      }
      break;
    case VFORMAT_VC1:
      // vc1 in an avi file
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)KEYFRAME_PTS_ONLY;
      am_private->gcodec.dec_mode = STREAM_TYPE_SINGLE;
      break;
    case VFORMAT_HEVC:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_HEVC;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      aml_hevc_nal_skip_policy((am_private->gcodec.dec_mode == STREAM_TYPE_STREAM) ? 1 : 2);
      break;
    case VFORMAT_VP9:
      am_private->gcodec.format = VIDEO_DEC_FORMAT_VP9;
      am_private->gcodec.param  = (void*)EXTERNAL_PTS;
      if (m_hints.ptsinvalid)
        am_private->gcodec.param = (void*)(EXTERNAL_PTS | SYNC_OUTSIDE);
      break;
  }
  am_private->gcodec.param = (void *)((std::uintptr_t)am_private->gcodec.param | (am_private->video_rotation_degree << 16));

  // translate from generic to firmware version dependent
  m_dll->codec_init_para(&am_private->gcodec, &am_private->vcodec);

  std::string config_data = GetHDRStaticMetadata();
  if (am_private->liveBorderToken)
  {
    if (!config_data.empty() && config_data.back() != ';')
      config_data += ';';
    config_data += "p3i_border_token:" + std::to_string(am_private->liveBorderToken) + ";";
    const auto settingsComponent = CServiceBroker::GetSettingsComponent();
    if (hints.codec == AV_CODEC_ID_HEVC &&
        LiveHEVCBorderScale(
            hints, settingsComponent->GetAdvancedSettings()->m_liveHEVCBorderScale,
            settingsComponent->GetSettings()->GetBool(
                CSettings::SETTING_SUBTITLES_LIVEACTIVEAREA1080P)) == 2)
      config_data += "p3i_border_scale:2;";
    if (am_private->liveFrameL5)
      config_data += "p3i_frame_l5:1;";
  }
  if (!config_data.empty())
  {
    am_private->vcodec.config_len = static_cast<int>(config_data.size());
    am_private->vcodec.config = (char*)malloc(config_data.size() + 1);
    if (!am_private->vcodec.config)
      return false;
    config_data.copy(am_private->vcodec.config, config_data.size());
    am_private->vcodec.config[am_private->vcodec.config_len] = '\0';
  }

  if (am_private->vcodec.dec_mode == STREAM_TYPE_SINGLE)
    SetVfmMap("default", "decoder ppmgr amlvideo deinterlace amvideo");

  m_dvBackendEpoch = m_dvSession ? aml_dv_backend_epoch() : 0;
  m_dvBackendSampleTime = 0;
  m_keepMPEG2Progressive = false;
  if (hints.codec == AV_CODEC_ID_MPEG1VIDEO || hints.codec == AV_CODEC_ID_MPEG2VIDEO)
  {
    const bool keep = CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
        CSettings::SETTING_VIDEOPLAYER_AMLMPEG2KEEPPROG);
    // Changing the setting takes effect at decoder open; reset retains this session policy.
    const bool applied = SetMPEG2KeepProgressive(
        "/sys/module/amvdec_mmpeg12/parameters/dec_control", keep);
    m_keepMPEG2Progressive = keep && applied;
    if (!applied && keep)
      CLog::Log(LOGWARNING, "CAMLCodec::OpenDecoder - MPEG-2 progressive control unavailable");
  }
  // The peak meter captures the decoded picture, which for HEVC 4K is only
  // compressed (double_write_mode 0x2000 -> 0 above 1080p) unless the decoder
  // also writes its 1/4 copy. The single-instance decoder ignores the
  // per-instance config, so set the module parameter around this decoder.
  const bool measurePeak = am_private->video_format == VFORMAT_HEVC &&
                           hints.hdrType == StreamHdrType::HDR_TYPE_HDR10 &&
                           aml_dv_hdr10_meas_peak_wanted();
  if (measurePeak)
  {
    CSysfsPath dw{"/sys/module/amvdec_h265/parameters/double_write_mode"};
    if (dw.Exists() && m_savedDoubleWrite.empty())
    {
      // Forced only when the current value is known, else it could never be restored.
      m_savedDoubleWrite = dw.Get<std::string>().value_or("");
      if (!m_savedDoubleWrite.empty())
        dw.Set(3);
    }
  }
  if (m_cb1 && am_private->video_format == VFORMAT_HEVC && !measurePeak)
    Cb1Apply();
  int ret = m_dll->codec_init(&am_private->vcodec);
  if (ret != CODEC_ERROR_NONE)
  {
    if (!m_savedDoubleWrite.empty())
    {
      CSysfsPath("/sys/module/amvdec_h265/parameters/double_write_mode", m_savedDoubleWrite);
      m_savedDoubleWrite.clear();
    }
    Cb1Restore();
    CLog::Log(LOGDEBUG, "CAMLCodec::OpenDecoder codec init failed, ret=0x{:x}", -ret);
    return false;
  }
  if (am_private->liveBorderToken)
    aml_dv_detect_active_area_start();

  am_private->dumpdemux = false;
  dumpfile_open(am_private);

  m_dll->codec_pause(&am_private->vcodec);

  m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, VIDEO_BUFFER_DELAY_MS);

  m_dll->codec_set_cntl_avthresh(&am_private->vcodec, AV_SYNC_THRESH);
  m_dll->codec_set_cntl_syncthresh(&am_private->vcodec, 0);
  // disable tsync, we are playing video disconnected from audio.
  CSysfsPath("/sys/class/tsync/enable", 0);

  am_private->am_pkt.codec = &am_private->vcodec;
  am_private->hdr_buf.size = 0;
  free(am_private->hdr_buf.data);
  am_private->hdr_buf.data = NULL;
  if (pre_header_feeding(am_private, &am_private->am_pkt) != PLAYER_SUCCESS && isVc1)
    return false;

  m_display_rect = CRect(0, 0, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iWidth, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iHeight);

  std::string strScaler;
  CSysfsPath ppscaler{"/sys/class/ppmgr/ppscaler"};
  if (ppscaler.Exists())
    strScaler = ppscaler.Get<std::string>().value();
  if (strScaler.find("enabled") == std::string::npos)     // Scaler not enabled, use screen size
    m_display_rect = CRect(0, 0, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iScreenWidth, CDisplaySettings::GetInstance().GetCurrentResolutionInfo().iScreenHeight);

  CSysfsPath("/sys/class/video/freerun_mode", 1);

  forceFrameintGuard.armed = false;
  // Retain the last successful mode if a reopen fails and has to be retried.
  m_dvStreamMode = am_private->gcodec.dv_enable && am_private->gcodec.dec_mode == STREAM_TYPE_STREAM;
  m_opened = true;
  if (measurePeak && !m_savedDoubleWrite.empty())
  {
    if (!m_peakMeter)
      m_peakMeter = std::make_unique<CAMLPeakMeter>();
    float masteringPeak = 0.0f;
    if (hints.masteringMetadata && hints.masteringMetadata->has_luminance)
      masteringPeak = static_cast<float>(av_q2d(hints.masteringMetadata->max_luminance));
    m_peakMeter->Start(hints.width, hints.height, masteringPeak);
  }
  // vcodec is open, update speed if it was
  // changed before VideoPlayer called OpenDecoder.
  SetSpeedInternal(m_speed);
  SetPollDevice(am_private->vcodec.cntl_handle);
  {
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    ++m_presentationGeneration;
    m_presentationActive = true;
  }
  return true;
}

bool CAMLCodec::OpenAmlVideo(const CDVDStreamInfo &hints)
{
  PosixFilePtr amlVideoFile = std::make_shared<PosixFile>();
  if (!amlVideoFile->Open("/dev/video10", O_RDONLY | O_NONBLOCK))
  {
    CLog::Log(LOGERROR, "CAMLCodec::OpenAmlVideo - cannot open V4L amlvideo device /dev/video10: {}", strerror(errno));
    return false;
  }

  m_amlVideoFile = amlVideoFile;
  m_defaultVfmMap = GetVfmMap("default");
  m_dvblpathVfmMap = GetVfmMap("dvblpath");

  return true;
}

std::string CAMLCodec::GetVfmMap(const std::string &name)
{
  std::string vfmMap;
  CSysfsPath map{"/sys/class/vfm/map"};
  if (map.Exists())
    vfmMap = map.Get<std::string>().value();
  std::vector<std::string> sections = StringUtils::Split(vfmMap, '\n');
  std::string sectionMap;
  for (size_t i = 0; i < sections.size(); ++i)
  {
    if (StringUtils::StartsWith(sections[i], name + " {"))
    {
      sectionMap = sections[i];
      break;
    }
  }

  int openingBracePos = sectionMap.find('{') + 1;
  sectionMap = sectionMap.substr(openingBracePos, sectionMap.size() - openingBracePos - 1);
  StringUtils::Replace(sectionMap, "(0)", "");

  return sectionMap;
}

void CAMLCodec::SetVfmMap(const std::string &name, const std::string &map)
{
  CSysfsPath vfm_map{"/sys/class/vfm/map"};
  if (vfm_map.Exists())
  {
    vfm_map.Set("rm " + name);
    vfm_map.Set("add " + name + " " + map);
  }
}

void CAMLCodec::CloseDecoderInternal()
{
  aml_dv_detect_active_area_stop();
  aml_subtitle_active_area_configure(0, 0, false, false, m_hints.subtitleProbeSource);
  aml_video_fps_reset();
  aml_set_chroma_loc_type(-1);
  CLog::Log(LOGINFO, "CAMLCodec::CloseDecoder");

  {
    // Wait for presentation already in flight, then reject buffered frames.
    // Release before teardown: DV/HDMI work can need locks held by the GUI.
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    m_presentationActive = false;
  }

  SetPollDevice(-1);

  int blackout_policy = aml_blackout_policy(1);

  // never leave vcodec ff/rw or paused.
  if (m_speed != DVD_PLAYSPEED_NORMAL)
  {
    //m_dll->codec_resume(&am_private->vcodec);
    m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  }
  if (m_peakMeter)
    m_peakMeter->Stop();
  aml_dv_tonemap_reset();
  m_dll->codec_close(&am_private->vcodec);
  dumpfile_close(am_private);
  m_opened = false;
  m_dataLevel = 0.0f;
  if (!m_savedDoubleWrite.empty())
  {
    CSysfsPath("/sys/module/amvdec_h265/parameters/double_write_mode", m_savedDoubleWrite);
    m_savedDoubleWrite.clear();
  }
  Cb1Restore();

  // Reset VC1 deinterlace workaround
  if (am_private->video_format == VFORMAT_VC1 && aml_get_cpufamily_id() <= AML_SC2)
    CSysfsPath("/sys/class/deinterlace/di0/debug", "di_debug_flag0x0");
  RestoreVc1ForceFrameint();

  am_packet_release(&am_private->am_pkt);
  am_private->extradata = {};
  free(am_private->vcodec.config);
  am_private->vcodec.config = nullptr;
  am_private->vcodec.config_len = 0;
  // return tsync to default so external apps work
  CSysfsPath("/sys/class/tsync/enable", 1);

  aml_dv_wait_video_off(m_decoder_timeout);

  // restore the saved system blackout_policy value
  aml_blackout_policy(blackout_policy);

  ShowMainVideo(false);

  CloseAmlVideo();

  if (m_dvOpened)
    aml_dv_close();
  m_dvOpened = false;
  aml_native_gui_set_video(false, false);
  m_dvSession.reset();
  m_decoderNeedsClose = false;
}

void CAMLCodec::CloseAmlVideo()
{
  m_amlVideoFile.reset();

  // Restore both maps unconditionally: the dvblpath override above is gated only
  // on !interlaced (not dec_mode), so FEL/stream DV also modifies it and must restore.
  SetVfmMap("default", m_defaultVfmMap);
  SetVfmMap("dvblpath", m_dvblpathVfmMap);

  m_amlVideoFile = NULL;
}

void CAMLCodec::Abort()
{
  m_abort = true;
}

// The decoder keeps its last pictures (the H.264 and HEVC reorder buffers)
// for the next input. At the end of the input it outputs them after the
// stream buffer is empty. If the session denies the decoder, the end of the
// input stays pending: each drain step sends the drain control again.
void CAMLCodec::SetInputEnded()
{
  if (m_inputEnded)
    return;
  if (LifecyclePending() && !ContinueLifecycle())
    return;
  auto operation = m_session.AcquireDecoder();
  if (!operation)
    return;
  if (!m_opened)
    return;
  // The shared HEVC parser needs read-ahead past the last EL access unit.
  // Only a real end of input permits stuffing. A seam or a temporary drain
  // can still be followed by packets without a decoder reset.
  if (!m_abort && !m_no_data_since_reset && m_hints.codec == AV_CODEC_ID_HEVC &&
      am_private->gcodec.dec_mode == STREAM_TYPE_STREAM && am_private->gcodec.dv_enable &&
      m_hints.dovi.dv_profile == 7 && m_hints.dovi_el_type == DOVIELType::TYPE_FEL &&
      !am_private->convertProfile7 && WriteHevcEnd(true))
    return;

  CLog::Log(LOGDEBUG, "CAMLCodec::SetInputEnded");
  m_dll->codec_set_eos(&am_private->vcodec, 1);
  m_inputEnded = true;
  // The wait for the last pictures starts now, also in a drain that started
  // without the end of the input
  m_tp_input_ended = m_tp_drain_start = std::chrono::system_clock::now();
}

void CAMLCodec::ResetInternal()
{
  m_abort = false;
  CLog::Log(LOGDEBUG, "CAMLCodec::Reset");

  if (!m_opened)
    return;
  if (m_peakMeter)
    m_peakMeter->Flush();

  // Green-flash mask: blank the video output across this decode restart so the
  // brief window where the decoder reallocs over the keeper-pinned frame isn't
  // shown. Read live so the settings take effect on the next seek; released on
  // an applied replacement frame (with a bounded fail-safe).
  if (std::exchange(m_resetHoldsVideo, true))
    HoldVideo(VideoRestartHoldWanted());

  SetPollDevice(-1);

  // restore the speed (some amcodec versions require this)
  if (m_speed != DVD_PLAYSPEED_NORMAL)
  {
    m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
  }
  m_dll->codec_pause(&am_private->vcodec);

  // Capture the old provider lifetime before the decoder reset invalidates it.
  aml_dv_backend_invalidate(m_dvSession);
  m_dvBackendEpoch = m_dvSession ? aml_dv_backend_epoch() : 0;
  m_dvBackendSampleTime = 0;
  // reset the decoder
  m_dll->codec_reset(&am_private->vcodec);
  if (m_inputEnded)
  {
    m_dll->codec_set_eos(&am_private->vcodec, 0);
    m_inputEnded = false;
  }
  m_dll->codec_set_video_delay_limited_ms(&am_private->vcodec, VIDEO_BUFFER_DELAY_MS);

  dumpfile_close(am_private);
  dumpfile_open(am_private);

  // re-init our am_pkt
  am_packet_release(&am_private->am_pkt);
  am_packet_init(&am_private->am_pkt);
  am_private->am_pkt.codec = &am_private->vcodec;
  pre_header_feeding(am_private, &am_private->am_pkt);

  // reset some interal vars
  m_cur_pts = DVD_NOPTS_VALUE;
  m_last_pts = DVD_NOPTS_VALUE;
  m_prev_last_pts = DVD_NOPTS_VALUE;
  m_felInputDts = DVD_NOPTS_VALUE;
  m_reorderQueue.clear();
  m_repairExcursionRun = 0;
  m_repairStartPictures = 0;
  m_vc1SkipConfirm = 0;
  m_vc1SkipRevert = false;
  m_vc1SkipHalf = 0;
  m_repairStartAnchorRun = 0;
  m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  m_repairStartAnchored = false;
  m_repairStartBehind = false;
  m_repairCatchup = false;
  m_repairStartVerifyRun = 0;
  m_vc1DtsShifted = 0;
  m_vc1DtsAlignFrames = 0;
  m_vc1DtsLeadCount = 0;
  m_vc1DtsVerifyRemaining = 0;
  m_vc1DtsVerifyFrames = 0;
  m_vc1DtsRecoveryRemaining = 0;
  ClearVc1SkipSlots();
  RestartVc1Headers(m_hints);
  m_outPtsRingPos = 0;
  m_outPtsRingCount = 0;
  m_state = 0;
  m_stream_eof = false;
  m_buffer_level_ready = false;
  m_dataLevel = 0.0f;
  m_no_data_since_reset = true;
  m_stillFrameDrain = {};

  SetSpeedInternal(m_speed);

  SetPollDevice(am_private->vcodec.cntl_handle);
  // A completed seek/reset gets a fresh geometry lifetime. The cancelled old
  // probe is joined before startup and old injection is cleared under this owner.
  const bool nativeDV = m_hints.hdrType == StreamHdrType::HDR_TYPE_DOLBYVISION &&
                        m_originalSourceHdrType == StreamHdrType::HDR_TYPE_DOLBYVISION;
  if (aml_subtitle_active_area_configure(m_hints.width, m_hints.height, nativeDV,
                                        !nativeDV || m_hints.dovi.dv_profile != 9,
                                        m_hints.subtitleProbeSource, m_hints.aspect, true,
                                        nativeDV && am_private->originalP81, m_dvSession))
  {
    if (am_private->liveBorderToken &&
        (am_private->liveFELWithL5Scan || am_private->liveFrameL5 || !nativeDV ||
         !aml_dv_detect_active_area_enabled()))
      aml_subtitle_active_area_enable_decoder_live(m_hints.subtitleProbeSource,
                                                   am_private->liveBorderToken,
                                                   am_private->liveFrameL5,
                                                   am_private->liveFELWithL5Scan);
    aml_dv_detect_active_area_start();
  }

  // The no-output watchdog measures from the completed reset: time spent in the
  // reset itself, its fence or the probe restart above (which first joins the old
  // probe, possibly blocked in a VFS read) must not count against the next interval.
  m_tp_last_frame = std::chrono::system_clock::now();
}

bool CAMLCodec::AddData(uint8_t *pData, size_t iSize, double dts, double pts,
                       bool allowInputPause)
{
  if (LifecyclePending() && !ContinueLifecycle())
    return false;
  auto operation = m_session.AcquireDecoder();
  if (!operation)
    return false;
  // The driver accounts for up to 127 bytes of alignment and padding in an int.
  if (iSize > INT_MAX - 127)
    return true;
  const double kodiDts = dts, kodiPts = pts; // for logging
  // Kodi's transport stream demuxer can start a stream up to half a second below zero. Carry every
  // timestamp on the decoder base from here, so the check-in, the decoder output and the repair
  // code below all work on the same timeline.
  dts = AML::PTS::ToDecoder(dts);
  pts = AML::PTS::ToDecoder(pts);
  // Classify before the extradata prepend below changes pData/iSize. Counted
  // only once the packet is fully written, so a rejected or resumed packet is
  // never counted twice.
  if (m_repairTimestamps && m_vc1Interlace < 0)
    m_vc1Interlace = vc1_sequence_interlace(pData, iSize, 64);
  Vc1Picture vc1Picture = m_repairTimestamps
                              ? vc1_picture_type(pData, iSize, m_vc1Interlace)
                              : Vc1Picture::UNKNOWN;
  if (m_repairTimestamps && m_hints.codec == AV_CODEC_ID_VC1)
    vc1_track_headers(pData, iSize, m_vc1Headers);
  // From here on a replaced skip is an ordinary P picture: the decoder outputs
  // it, so it keeps its timestamp and leaves no gap to step over.
  if (vc1Picture == Vc1Picture::SKIPPED && ReplaceVc1Skip(pData, iSize))
  {
    pData = m_vc1CopyPicture.data();
    iSize = m_vc1CopyPicture.size();
    vc1Picture = Vc1Picture::P;
  }
  int data_len, free_len;
  int chunk_size = calc_chunk_size(iSize);
  float new_buffer_level = GetBufferLevel(chunk_size, data_len, free_len);
  const bool streambuffer = am_private->gcodec.dec_mode == STREAM_TYPE_STREAM;
  const bool felStream = streambuffer && m_hints.codec == AV_CODEC_ID_HEVC &&
                         am_private->gcodec.dv_enable &&
                         m_hints.dovi_el_type == DOVIELType::TYPE_FEL;
  const bool timedFEL = felStream && !m_hints.ptsinvalid && dts != DVD_NOPTS_VALUE &&
                       std::isfinite(dts);
  constexpr double maxFELLead = DVD_MSEC_TO_TIME(VIDEO_BUFFER_DELAY_MS);
  const bool continuousFEL = timedFEL && m_felInputDts != DVD_NOPTS_VALUE &&
                             std::abs(dts - m_felInputDts) <= maxFELLead;
  const double decodedPts = static_cast<double>(m_cur_pts);
  // The elementary-stream parser used by FEL does not enforce the configured
  // delay limit. Apply it once decoder output reaches the current input timeline.
  // A seek or a DTS discontinuity starts a new timeline.
  const bool felBufferAhead = continuousFEL && DVD_IsNormalSpeed(m_speed) &&
                              m_cur_pts != DVD_NOPTS_VALUE &&
                              decodedPts >= m_felInputStartDts - maxFELLead &&
                              dts - decodedPts >= maxFELLead;
 
  if (!m_buffer_level_ready) {
    m_buffer_level_ready = m_decoder_bypass_buffer_ready ||
                           (streambuffer
                              ? new_buffer_level > m_decoder_stream_buffer
                              : new_buffer_level > m_decoder_buffer);

    m_minimum_buffer_level = streambuffer
                               ? m_decoder_minimum_stream_buffer
                               : m_decoder_minimum_buffer;
  }

  if (!m_opened || !pData || (!m_inputPending &&
      (free_len == 0 || new_buffer_level >= 100.0f ||
       (felStream && free_len < chunk_size) || felBufferAhead)))
  {
    CLog::Log(LOGDEBUG, LOGVIDEO,
      "CAMLCodec::{}: skip add data dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}", __FUNCTION__,
      data_len,
      free_len,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      kodiDts / DVD_TIME_BASE,
      kodiPts / DVD_TIME_BASE
    );
    return false;
  }

  if (!m_inputPending)
  {
    m_no_data_since_reset = false;

    if (m_chromaLocPackets > 0)
    {
      // Before the decoder gets this packet, so before its first frame is shown.
      bool signalled;
      const int type =
          CBitstreamConverter::GetChromaSampleLocType(m_hints.codec, pData, iSize, &signalled);
      if (type != CBitstreamConverter::CHROMA_LOC_NO_SPS)
      {
        CLog::Log(LOGINFO, "CAMLCodec::{}: in-band chroma_sample_loc_type: {}{}", __FUNCTION__,
                  type, type >= 0 && !signalled ? " (default)" : "");
        aml_set_chroma_loc_type(type);
        m_chromaLocPackets = 0;
      }
      else
        m_chromaLocPackets--;
    }

    if (am_private->hdr_buf.size > 0)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::{}: feed extradata on first frame. extradata size: {:d}", __FUNCTION__,
        am_private->hdr_buf.size);

      am_packet_t *pkt = &am_private->am_pkt;
      pkt->data = pData;
      pkt->data_size = iSize;
      pkt->avpkt.data = pkt->data;
      pkt->avpkt.size = pkt->data_size;

      av_buffer_unref(&pkt->avpkt.buf);
      int ret = av_grow_packet(&(pkt->avpkt), am_private->hdr_buf.size);
      if (ret < 0)
      {
        CLog::Log(LOGDEBUG, "CAMLCodec::{}: ERROR!!! grow_packet for apk failed.!!!", __FUNCTION__);
        return false;
      }

      pkt->data = pkt->avpkt.data;
      pkt->data_size = pkt->avpkt.size;

      memmove(pkt->data + am_private->hdr_buf.size, pkt->data, iSize);
      memcpy(pkt->data, am_private->hdr_buf.data, am_private->hdr_buf.size);

      iSize += am_private->hdr_buf.size;
      am_private->hdr_buf.size = 0;
      free(am_private->hdr_buf.data);
      am_private->hdr_buf.data = NULL;
    }
    else
    {
      am_private->am_pkt.data = pData;
      am_private->am_pkt.data_size = iSize;
    }

    am_private->am_pkt.newflag    = 1;
    am_private->am_pkt.isvalid    = 1;
    am_private->am_pkt.avduration = 0;

    // handle pts
    if (m_hints.ptsinvalid || pts == DVD_NOPTS_VALUE ||
        (m_repairTimestamps && vc1Picture == Vc1Picture::SKIPPED && (m_state & STATE_HASPTS) != 0))
      am_private->am_pkt.avpts = UINT64_0;
    else
    {
      am_private->am_pkt.avpts = pts;
      m_state |= STATE_HASPTS;
    }

    // handle dts
    if (dts == DVD_NOPTS_VALUE)
      am_private->am_pkt.avdts = am_private->am_pkt.avpts;
    else
    {
      am_private->am_pkt.avdts = dts;

      // For VC1 AML decoder uses PTS only on I-Frames
      if (am_private->am_pkt.avpts == UINT64_0 && (((size_t)am_private->gcodec.param) & KEYFRAME_PTS_ONLY))
        am_private->am_pkt.avpts = am_private->am_pkt.avdts;
    }

    // We use this to determine the fill state if no PTS is given
    if (m_cur_pts == DVD_NOPTS_VALUE)
    {
      // No PTS given -> use first DTS for AML ptsserver initialization
      if ((m_state & STATE_HASPTS) == 0)
        am_private->am_pkt.avpts = am_private->am_pkt.avdts;
    }

    // some formats need header/data tweaks.
    // the actual write occurs once in write_av_packet
    // and is controlled by am_pkt.newflag.
    const int headerStatus = set_header_info(am_private);
    if (headerStatus == PLAYER_NOMEM || headerStatus == PLAYER_FAILED)
    {
      am_private->am_pkt.isvalid = 0;
      return headerStatus != PLAYER_NOMEM; // Consume invalid input, retry allocation failures.
    }
  }

  // loop until we write all into codec, am_pkt.isvalid
  // will get set to zero once everything is consumed.
  // PLAYER_SUCCESS means all is ok, not all bytes were written.
  int loop = 0;
  bool write_failed = false;
  const auto pauseInput = [&] {
    if (!allowInputPause || m_processInfo.GetNewSpeed() != 0.0f ||
        m_processInfo.IsFrameAdvance())
      return false;
    // The wrapper pins the prepared packet until this cursor is consumed or
    // reset. Do not replay its PTS, headers or already written payload prefix.
    m_inputPending = true;
    m_wrFailActive = false;
    return true;
  };
  while (am_private->am_pkt.isvalid && loop < 100)
  {
    if (m_abort)
    {
      CLog::Log(LOGDEBUG, "CAMLCodec::{}: write loop aborted by flush", __FUNCTION__);
      return false;
    }

    if (pauseInput())
      return false;

    // abort on any errors.
    if (write_av_packet(am_private, &am_private->am_pkt) != PLAYER_SUCCESS)
    {
      write_failed = true;
      break;
    }

    if (am_private->am_pkt.isvalid)
      CLog::Log(LOGDEBUG, "CAMLCodec::{} Decode: write_av_packet looping", __FUNCTION__);
    loop++;
  }
  // A pause may arrive during the last blocking write. Completion still wins;
  // an incomplete paused packet must not fall through to decoder recovery.
  if (m_abort)
    return false;
  if (!write_failed && am_private->am_pkt.isvalid && pauseInput())
    return false;
  if (loop == 100 && am_private->am_pkt.isvalid)
  {
    // Decoder got stuck; Reset
    Reset();
    return false;
  }

  if (write_failed)
  {
    // Only EAGAIN preserves a resumable cursor in write_av_packet.
    m_inputPending = false;
    // Hard (non-EAGAIN) write/checkin failure: the codec device is rejecting
    // data outright, typically after a codec_reset raced a display mode switch
    // and left the vdec dead. Returning true here would report the packet as
    // consumed and silently discard it (~one per 2ms) -- across the 5s
    // GetPicture watchdog window that is ~100s of stream, onto which the
    // player then resyncs: the "playback jumps minutes ahead" bug. Return
    // false instead so VideoPlayerVideo requeues the packet, and escalate:
    // reset the decoder every 250ms of continued failure; only once the same
    // packet has failed for 2s is it given up, so a permanently dead codec
    // degrades to the old drop behavior instead of freezing playback forever.
    const auto now = std::chrono::steady_clock::now();
    if (!m_wrFailActive)
    {
      m_wrFailActive = true;
      m_tpWrFailStart = now;
      m_tpWrFailLastReset = now;
    }
    else if (now - m_tpWrFailStart > std::chrono::milliseconds(2000))
    {
      CLog::Log(LOGERROR, "CAMLCodec::{}: persistent codec write failure, dropping packet pts:{:.3f}",
        __FUNCTION__, kodiPts / DVD_TIME_BASE);
      m_wrFailActive = false;
      m_inputPending = false;
      return true;
    }
    else if (now - m_tpWrFailLastReset > std::chrono::milliseconds(250))
    {
      CLog::Log(LOGWARNING, "CAMLCodec::{}: codec write failing for {:d}ms, resetting decoder",
        __FUNCTION__, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
          now - m_tpWrFailStart).count()));
      Reset();
      m_tpWrFailLastReset = std::chrono::steady_clock::now();
    }
    usleep(RW_WAIT_TIME);
    return false;
  }
  m_inputPending = false;
  m_wrFailActive = false;
  if (m_repairTimestamps && vc1Picture != Vc1Picture::SKIPPED)
  {
    // Match what AddData actually checks in to amvdec_vc1: when m_hints.ptsinvalid
    // is latched on packet 0 (e.g. Matroska VC-1, where FFmpeg leaves I/P frames as
    // NOPTS and synthesises B-frame pts == dts), AddData discards pts and feeds DTS
    // via KEYFRAME_PTS_ONLY, so the stream remains DTS-only.
    if (!m_hints.ptsinvalid && pts != DVD_NOPTS_VALUE)
    {
      m_vc1HasPts = true;
      m_vc1DtsOnly = false;
    }
    else if (!m_vc1HasPts && dts != DVD_NOPTS_VALUE)
    {
      m_vc1DtsOnly = true;
    }
  }
  if (m_repairTimestamps && m_vc1Interlace >= 0)
    NoteVc1Input(static_cast<int>(vc1Picture), dts, pts);
  if (timedFEL && !continuousFEL)
    m_felInputStartDts = dts;
  m_felInputDts = timedFEL ? dts : DVD_NOPTS_VALUE;
  if (iSize > 50000)
    usleep(2000); // wait 2ms to process larger packets

  if (iSize > 0)
    CLog::Log(LOGDEBUG, LOGVIDEO,
      "CAMLCodec::{}: dl:{:d} fl:{:d} sz:{:d}({:d}) lv:{:.1f}% dts:{:.3f} pts:{:.3f}", __FUNCTION__,
      data_len + chunk_size,
      free_len - chunk_size,
      static_cast<unsigned int>(iSize),
      chunk_size,
      new_buffer_level,
      kodiDts / DVD_TIME_BASE,
      kodiPts / DVD_TIME_BASE
    );
  return true;
}

int CAMLCodec::PollFrame(const CAMLSession::Permit& permit)
{
  if (permit.IsControl() || permit.IsRetirement() || !m_session.Matches(permit, permit.Epoch()))
    return 0;
  std::unique_lock<std::mutex> lock(pollSyncMutex);
  if (m_pollDevice < 0)
    return 0;

  struct pollfd codec_poll_fd[1];
  codec_poll_fd[0].fd = m_pollDevice;
  codec_poll_fd[0].events = POLLOUT;
  codec_poll_fd[0].revents = 0;

  const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
  const auto now = diagnostics ? std::chrono::system_clock::now() :
                                std::chrono::system_clock::time_point{};
  const auto pollStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
  const int pollResult = poll(codec_poll_fd, 1, 50);
  lock.unlock();
  // Poll readiness is only pacing. The separate kernel receipt acknowledges
  // the replacement's register batch, including the paused first-frame case.
  CheckVideoHold();
  if (diagnostics)
    m_session.RecordPoll(pollResult, (codec_poll_fd[0].revents & POLLOUT) != 0,
                         PLAYBACK_DIAGNOSTICS::NowUs() - pollStart);
  g_aml_sync_event.Set();
  if (diagnostics)
  {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::system_clock::now() - now).count();
    CLog::Log(LOGDEBUG, LOGAVTIMING, "CAMLCodec::PollFrame elapsed:{:.3f}ms", elapsed / 1000.0);
  }
  // A timeout still provided a bounded wait. Errors and interrupted polls
  // cannot pace the independent presenter; it must use its timer fallback.
  return pollResult == 0 ||
         (pollResult > 0 && (codec_poll_fd[0].revents & POLLOUT) != 0 &&
          (codec_poll_fd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) == 0);
}

void CAMLCodec::SetPollDevice(int dev)
{
  std::lock_guard<std::mutex> lock(pollSyncMutex);
  m_pollDevice = dev;
}

uint64_t CAMLCodec::GetPresentationGeneration()
{
  std::lock_guard<std::mutex> lock(m_presentationMutex);
  return m_presentationGeneration;
}

int CAMLCodec::ReleaseFrame(const uint32_t index, uint64_t generation, const CAMLSession::Permit& permit, bool drop)
{
  if (permit.IsControl() || (permit.IsRetirement() && !drop) ||
      !m_session.Matches(permit, permit.Epoch()))
    return 0;
  std::lock_guard<std::mutex> lock(m_presentationMutex);
  if (!m_presentationActive || generation != m_presentationGeneration)
    return 0;

  int ret;
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  vbuf.index = index;

  if (!m_amlVideoFile)
    return 0;

  if (drop)
    vbuf.flags |= V4L2_BUF_FLAG_DONE;

  CLog::Log(LOGDEBUG, LOGVIDEO, "CAMLCodec::ReleaseFrame idx:{:d}, drop:{:d}", index, static_cast<int>(drop));

  const bool diagnostics = PLAYBACK_DIAGNOSTICS::Enabled();
  const auto qbufStart = diagnostics ? PLAYBACK_DIAGNOSTICS::NowUs() : 0;
  ret = m_amlVideoFile->IOControl(VIDIOC_QBUF, &vbuf);
  const int qbufError = errno;
  if (diagnostics)
    m_session.RecordQbuf(drop, ret, PLAYBACK_DIAGNOSTICS::NowUs() - qbufStart);
  if (ret < 0)
    CLog::Log(LOGERROR, "CAMLCodec::ReleaseFrame - VIDIOC_QBUF failed: {}", strerror(qbufError));
  else if (!drop)
  {
    // Both presenters arrive here with a current session/generation permit.
    // Associate the hold only with an actual successful non-drop submission;
    // rejected calls above and a failed/drop QBUF cannot discharge it.
    std::lock_guard<std::mutex> holdLock(m_videoHoldMutex);
    if (m_videoHoldActive && m_videoHoldProviderEpoch == 0)
    {
      VideoPresentation state;
      if (ReadVideoPresentation(state))
        m_videoHoldProviderEpoch = state.epoch;
    }
  }
  return ret;
}

float CAMLCodec::GetDataLevel() const
{
  return m_dataLevel;
}

float CAMLCodec::GetBufferLevel(int new_chunk, int &data_len, int &free_len)
{
  struct buf_status bs{};
  float level = 0.0f;
  m_dll->codec_get_vbuf_state(&am_private->vcodec, &bs);

  data_len = bs.data_len;
  free_len = bs.free_len;

  if (bs.free_len > 0)
  {
    if (bs.size)
      level = (float)((100.0f / (float)bs.size) * (bs.data_len + new_chunk));
  }
  else
    level = 100.0f;

  return level;
}

int CAMLCodec::DequeueBuffer()
{
  v4l2_buffer vbuf = v4l2_buffer();
  vbuf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

  int ret = (m_amlVideoFile->IOControl(VIDIOC_DQBUF, &vbuf) < 0) ? errno : 0;

  if (ret == 0)
  {
    uint64_t pts = static_cast<uint64_t>(static_cast<uint32_t>(vbuf.timestamp.tv_sec)) << 32;
    pts += static_cast<uint32_t>(vbuf.timestamp.tv_usec);

    CLog::Log(LOGDEBUG, LOGAVTIMING, "CAMLCodec::DequeueBuffer: pts:{:.3f} idx:{:d}",
              AML::PTS::FromDecoder(pts) / DVD_TIME_BASE, vbuf.index);

    // The pts history advances when a frame is handed over in GetPicture,
    // not here.
    AML_FRAME_L5::Bounds liveL5;
    if (am_private->liveFrameL5)
      liveL5 = AML_FRAME_L5::FromDequeue(vbuf.reserved2,
          {vbuf.timecode.frames, vbuf.timecode.seconds, vbuf.timecode.minutes,
           vbuf.timecode.hours, vbuf.timecode.userbits[0], vbuf.timecode.userbits[1],
           vbuf.timecode.userbits[2], vbuf.timecode.userbits[3]},
          vbuf.timecode.type, vbuf.timecode.flags);
    m_reorderQueue.push_back({pts, vbuf.index, vbuf.field == V4L2_FIELD_INTERLACED, liveL5});
  }
  else if (ret != EAGAIN)
  {
    CLog::Log(LOGERROR, "CAMLCodec::DequeueBuffer - VIDIOC_DQBUF failed: {}", strerror(ret));
  }

  return ret;
}

void CAMLCodec::ClearVc1SkipSlots()
{
  std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
  m_vc1DtsOutputs = 0;
  m_vc1DtsRemainder = 0.0;
  m_vc1PendingAnchor = UINT64_MAX;
  m_vc1SkipSlots.clear();
  m_vc1InputIndex = 0;
  m_vc1LastReorderIndex = UINT64_MAX;
}

void CAMLCodec::RestoreVc1ForceFrameint() noexcept
{
  if (!m_vc1RestoreForceFrameint)
    return;

  // Called from the open rollback guard as well as normal close.
  m_vc1RestoreForceFrameint = false;
  try
  {
    CSysfsPath("/sys/module/amvdec_vc1/parameters/force_frameint", m_vc1PrevForceFrameint);
  }
  catch (const std::exception& e)
  {
    CLog::Log(LOGERROR, "CAMLCodec - failed to restore force_frameint to {}: {}",
              m_vc1PrevForceFrameint, e.what());
  }
}

// The decoder starts from the extradata and drops everything up to the first I
// picture. Do the same here.
void CAMLCodec::RestartVc1Headers(const CDVDStreamInfo& hints)
{
  m_vc1HaveReference = false;
  m_vc1Headers = {};
  if (m_repairTimestamps && hints.codec == AV_CODEC_ID_VC1)
    vc1_track_headers(hints.extradata.GetData(), hints.extradata.GetSize(), m_vc1Headers);
}

// A skipped picture is also the new reference: the B pictures after it predict
// from it and from the picture it repeats. amvdec_vc1 discards the packet and
// keeps the older pair of references, so those B pictures blend in the scene
// before. Feed it a P picture that copies the reference instead.
bool CAMLCodec::ReplaceVc1Skip(const uint8_t* data, size_t size)
{
  if (!m_vc1HaveReference || m_vc1Interlace != 0 || !data)
    return false;
  // Keep the packet's framing, and any headers in front of the picture.
  size_t pos = 0;
  if (size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1)
  {
    pos = vc1_find_ebdu(data, size, 0x0D, 64);
    if (pos == SIZE_MAX)
      return false;
  }
  const std::vector<uint8_t> picture = vc1_copy_picture(m_vc1Headers, data + pos, size - pos);
  if (picture.empty())
    return false;
  // A resumed packet still points into this buffer. It is rebuilt from the same
  // packet and headers, so neither its bytes nor its address change.
  m_vc1CopyPicture.assign(data, data + pos);
  m_vc1CopyPicture.insert(m_vc1CopyPicture.end(), picture.begin(), picture.end());
  return true;
}

// Called once per VC-1 packet the decoder accepted, in decode order.
void CAMLCodec::NoteVc1Input(int picture, double dts, double pts)
{
  const auto type = static_cast<Vc1Picture>(picture);
  std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
  const uint64_t index = m_vc1InputIndex++;
  if (type == Vc1Picture::I)
    m_vc1HaveReference = true;
  if (type == Vc1Picture::FIELD)
    m_vc1LastReorderIndex = index;
  // After startup, a skipped reference picture is presented at the next
  // anchor DTS. B and BI pictures between the two do not advance the anchor.
  // Only accept the expected packet spacing, without crossing a discontinuity.
  if (m_vc1PendingAnchor != UINT64_MAX && type != Vc1Picture::B && type != Vc1Picture::BI)
  {
    const double frame = static_cast<double>(am_private->video_rate.load(std::memory_order_relaxed)) *
                         DVD_TIME_BASE / UNIT_FREQ;
    if ((type == Vc1Picture::I || type == Vc1Picture::P || type == Vc1Picture::SKIPPED) &&
        m_vc1DtsOnly && !m_vc1HasPts && !m_vc1SkipSlots.empty() &&
        m_vc1SkipSlots.back().index == m_vc1PendingAnchor && std::isfinite(dts) &&
        dts > m_vc1SkipSlots.back().pts && index - m_vc1PendingAnchor <= 4 &&
        std::abs(dts - m_vc1SkipSlots.back().pts - (index - m_vc1PendingAnchor) * frame) <
            0.25 * frame)
    {
      m_vc1SkipSlots.back().pts = static_cast<uint64_t>(dts);
    }
    m_vc1PendingAnchor = UINT64_MAX;
  }
  if (type != Vc1Picture::SKIPPED)
    return;

  // Keep the original input key for duplicate detection. The display time
  // of one skip can equal the input time of the following skip.
  const double slot = (pts != DVD_NOPTS_VALUE && std::isfinite(pts)) ? pts : dts;
  if (slot == DVD_NOPTS_VALUE || !std::isfinite(slot) || slot < 0.0)
    return;
  const uint64_t slotPts = static_cast<uint64_t>(slot);
  const uint64_t halfFrame = static_cast<uint64_t>(
      static_cast<double>(am_private->video_rate.load(std::memory_order_relaxed)) *
      DVD_TIME_BASE / UNIT_FREQ / 2.0);
  // A pause flush or resumed packet can feed the same skip again; keep one.
  for (const auto& s : m_vc1SkipSlots)
  {
    const uint64_t d = s.inputTime > slotPts ? s.inputTime - slotPts : slotPts - s.inputTime;
    if (d < halfFrame)
      return;
  }
  const bool reordered = m_vc1Interlace != 0 || m_vc1LastReorderIndex != UINT64_MAX;
  // Low-bitrate progressive VC-1 can queue a long sequence of repeats
  // before its first picture is displayed. A 32 s sequence with 354 skips
  // lost its first 98 slots at the old limit. Allow about 85 s at 12 skips/s
  // while bounding the queue and the work under the lock.
  const size_t maxSlots =
      m_hints.codec == AV_CODEC_ID_VC1 && !reordered ? 1024 : 256;
  while (m_vc1SkipSlots.size() >= maxSlots)
    m_vc1SkipSlots.pop_front();
  m_vc1SkipSlots.push_back({slotPts, index, reordered, slotPts});
  if (m_vc1DtsOutputs >= 32 && m_hints.codec == AV_CODEC_ID_VC1 && m_vc1DtsOnly &&
      !m_vc1HasPts && !reordered)
    m_vc1PendingAnchor = index;
}

// A one-picture HEVC menu clip can finish before the decoder releases its
// picture. Send EOS only while draining that clip, then allow bounded time for
// its output. One nonblocking write per poll keeps stop/flush responsive even
// when the driver repeatedly returns zero or EAGAIN.
bool CAMLCodec::DrainHevcStill(float bufferLevel)
{
  using State = StillFrameDrain::State;
  auto& still = m_stillFrameDrain;
  // ContinueDrain normally retries SetInputEnded before each output poll.
  // If that drain was interrupted, bound the wait here too. Keep the state
  // so new input still resets a parser that may contain part of the EOS.
  if (still.state == State::FEL_WRITING)
    return std::chrono::steady_clock::now() < still.deadline;
  if (!m_hints.stills || m_hints.codec != AV_CODEC_ID_HEVC || still.pictureEmitted)
    return false;

  if (still.state == State::IDLE && bufferLevel > 0.0f)
    return false;
  if (still.state == State::IDLE || still.state == State::WRITING)
    return WriteHevcEnd(false);
  if (still.state == State::WAITING && std::chrono::steady_clock::now() < still.deadline)
    return true;
  still.state = State::DONE;
  return false;
}

bool CAMLCodec::WriteHevcEnd(bool fel)
{
  using State = StillFrameDrain::State;
  auto& still = m_stillFrameDrain;
  const auto writing = fel ? State::FEL_WRITING : State::WRITING;
  const auto now = std::chrono::steady_clock::now();
  if (still.state != writing)
  {
    still.state = writing;
    still.attempts = still.bytesWritten = 0;
    still.deadline = now + std::chrono::milliseconds(100);
  }

  // Match the Amlogic HEVC input padding size. The single-picture path
  // still writes just the original six-byte end-of-sequence NAL.
  static constexpr uint8_t eosNal[StillFrameDrain::FEL_EOS_SIZE] = {0, 0, 0, 1, 0x48, 1, 0x80};
  const unsigned int size = fel ? sizeof(eosNal) : 6;
  if (now >= still.deadline || still.attempts >= 32)
  {
    CLog::Log(LOGWARNING, "CAMLCodec::WriteHevcEnd: EOS write timed out ({}/{} bytes)",
              still.bytesWritten, size);
    still.state = State::DONE;
    return false;
  }
  ++still.attempts;
  const unsigned int remaining = size - still.bytesWritten;
  // Normal codec input can be blocking. Change only this EOS write; codec
  // feeding and draining run on the same video thread.
  const int handle = am_private->vcodec.handle;
  const int flags = fcntl(handle, F_GETFL);
  if (flags < 0 || (!(flags & O_NONBLOCK) && fcntl(handle, F_SETFL, flags | O_NONBLOCK) < 0))
  {
    CLog::Log(LOGWARNING, "CAMLCodec::WriteHevcEnd: cannot make EOS write nonblocking");
    still.state = State::DONE;
    return false;
  }
  const int written = m_dll->codec_write(
      &am_private->vcodec, const_cast<uint8_t*>(eosNal) + still.bytesWritten, remaining);
  const int writeError = errno;
  if (!(flags & O_NONBLOCK) && fcntl(handle, F_SETFL, flags) < 0)
  {
    CLog::Log(LOGWARNING, "CAMLCodec::WriteHevcEnd: cannot restore codec write flags");
    still.state = State::DONE;
    return false;
  }
  if (written < 0 && writeError != EAGAIN && writeError != EINTR)
  {
    CLog::Log(LOGWARNING, "CAMLCodec::WriteHevcEnd: EOS write failed ({})", writeError);
    still.state = State::DONE;
    return false;
  }
  if (written > 0)
    still.bytesWritten += std::min(static_cast<unsigned int>(written), remaining);
  if (still.bytesWritten < size)
    return true;

  // FEL uses the normal post-codec_set_eos output wait.
  still.state = fel ? State::DONE : State::WAITING;
  still.deadline = now + std::chrono::milliseconds(250);
  return !fel;
}

CDVDVideoCodec::VCReturn CAMLCodec::GetPicture(VideoPicture& videoPicture)
{
  if (LifecyclePending() && !ContinueLifecycle())
    return CDVDVideoCodec::VC_NONE;
  auto operation = m_session.AcquireDecoder();
  if (!operation)
    return CDVDVideoCodec::VC_NONE;
  if (!m_opened)
    return CDVDVideoCodec::VC_ERROR;

  if (!m_dvBackendPaused)
  {
    aml_dv_backend_sample(m_dvSession, m_dvBackendEpoch, m_dvBackendSampleTime);
    aml_dv_tonemap_sample(m_tonemapSampleTime);
  }
  videoPicture.amlDVSession = m_dvSession;

  struct vdec_info vi = {};
  int ret = EAGAIN;
  int bufferedBytes, freeBytes;
  const float buffer_level = GetBufferLevel(0, bufferedBytes, freeBytes);
  m_dataLevel = buffer_level;
  // Startup detection intentionally stops presentation after the first picture.
  // Keep decoding admitted, but do not mistake that pause for a decoder stall.
  if (m_speed == DVD_PLAYSPEED_PAUSE &&
      aml_subtitle_active_area_startup_held(m_hints.subtitleProbeSource))
    m_tp_last_frame = std::chrono::system_clock::now();
  std::chrono::milliseconds elapsed_since_last_frame(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now()
    - m_tp_last_frame).count());

  // Fail-safe for the green-flash hold: never leave the output blanked
  // indefinitely. If no applied replacement is acknowledged within the cap,
  // release it (decode stuck / bad seek / EOF) so the screen recovers. The cap
  // tracks the "delay after refresh-rate change" setting (floored at 3s).
  CheckVideoHold();

  bool streambuffer(am_private->gcodec.dec_mode == STREAM_TYPE_STREAM);

  // Detect approaching EOF using playback position from DataCacheCore.
  // Use 5% of total duration (floor 30s, ceiling 180s) to handle both short
  // clips and long movies with early credit rolls.
  if (streambuffer && !m_stream_eof)
  {
    time_t start;
    int64_t current, min, max;
    m_dataCacheCore.GetPlayTimes(start, current, min, max);
    if (max > 0)
    {
      int64_t remaining = max - current;
      int64_t threshold = std::clamp(max / 20, static_cast<int64_t>(30000), static_cast<int64_t>(180000));
      if (remaining < threshold && remaining >= 0)
      {
        CLog::Log(LOGDEBUG, LOGVIDEO, "CAMLCodec::GetPicture: approaching EOF — remaining:{:d}ms threshold:{:d}ms, enabling stream EOF mode",
          remaining, threshold);
        m_stream_eof = true;
      }
    }
  }

  // Always try to dequeue a decoded frame when the decoder is ready.
  // The minimum buffer gate is checked separately only when no output frame is
  // available (EAGAIN), decoupling frame output from the input buffer level.
  // This prevents burst-gap stutter near EOF where the input buffer oscillates
  // around the minimum threshold while the decoder still has output frames ready.
  // A short disc still can finish below the startup threshold. Check for
  // decoded pictures during drain even when no more input can fill the buffer.
  const bool drainStill = m_drain && m_hints.stills && !m_no_data_since_reset && !m_abort;
  if ((m_buffer_level_ready || drainStill) && ((ret = DequeueBuffer()) == 0))
  {
    // Hand frames over in the order the decoder delivers them. Re-sorting by
    // timestamp was tried and reverted: the timestamps are the unreliable part
    // (see OpenDecoder), and sorting correct frames by garbage keys showed up
    // as periodic hitching.
    m_prev_last_pts = m_last_pts;
    m_last_pts = m_cur_pts;
    m_cur_pts = m_reorderQueue.front().pts;
    m_bufferIndex = m_reorderQueue.front().index;
    const bool interlaced = m_reorderQueue.front().interlaced;
    videoPicture.amlFrameL5 = m_reorderQueue.front().liveL5;
    m_reorderQueue.pop_front();

    videoPicture.iFlags = 0;
    videoPicture.mpeg2OutputMode = MPEG2OutputMode::UNKNOWN;
    if (m_keepMPEG2Progressive)
    {
      videoPicture.mpeg2OutputMode = interlaced ? MPEG2OutputMode::INTERLACED_FIELD :
                                               MPEG2OutputMode::PROGRESSIVE;
      if (interlaced)
        videoPicture.iFlags |= DVP_FLAG_INTERLACED;
    }

    // Frame mode: disable the minimum gate after the first frame (only needed for initial fill).
    // Stream mode: keep the gate active throughout playback.
    m_minimum_buffer_level = (streambuffer ? m_minimum_buffer_level : 0.0f);

    m_tp_last_frame = std::chrono::system_clock::now();

    // Calculate frame duration
    const double rate_duration =
        static_cast<double>(am_private->video_rate.load(std::memory_order_relaxed)) * DVD_TIME_BASE / UNIT_FREQ;
    const bool is_vc1 = (m_hints.codec == AV_CODEC_ID_VC1 || m_hints.codec == AV_CODEC_ID_WMV3);
    const bool pts_reversal = (m_last_pts != DVD_NOPTS_VALUE && m_cur_pts < m_last_pts);
    const double picture_duration = static_cast<double>(m_cur_pts - m_last_pts);

    // Corrupt-splice detection: the decoder outputs in display order, so a pts
    // that steps BACKWARDS onto a timestamp this decode session already output
    // is a broken splice (duplicate GOP / out-of-place keyframe), not a legal
    // reorder. Feeding such a GOP can knock the kernel presentation chain out
    // of step while every Kodi-side sync metric stays clean, so flag the
    // picture and let the video player run a recovery reseek. VC-1 excluded:
    // its interlaced modes emit legitimate out-of-order pts (handled below).
    if (pts_reversal && !is_vc1 && DVD_IsNormalSpeed(m_speed))
    {
      for (size_t i = 0; i < m_outPtsRingCount; i++)
      {
        if (m_outPtsRing[i] == m_cur_pts)
        {
          CLog::Log(LOGWARNING,
                    "CAMLCodec::GetPicture: corrupt stream: pts {:.3f} stepped backwards onto an "
                    "already-output timestamp (last {:.3f})",
                    AML::PTS::FromDecoder(m_cur_pts) / DVD_TIME_BASE,
                    AML::PTS::FromDecoder(m_last_pts) / DVD_TIME_BASE);
          videoPicture.iFlags |= DVP_FLAG_STREAM_CORRUPTION;
          break;
        }
      }

      // A corrupt region can also make the decoder emit a single frame with a
      // wild forward pts before the real sequence resumes behind it - the
      // reversal then lands on a never-output timestamp, so the duplicate
      // check above stays silent. Match the excursion shape instead: the
      // previous transition jumped abnormally far forward and this frame
      // steps back to a point inside that jump. Legal jumps (seeks, edition
      // switches) flush the decoder and clear this state first.
      if (!(videoPicture.iFlags & DVP_FLAG_STREAM_CORRUPTION) &&
          m_prev_last_pts != DVD_NOPTS_VALUE && m_last_pts > m_prev_last_pts &&
          m_cur_pts > m_prev_last_pts)
      {
        const uint64_t prevDelta = m_last_pts - m_prev_last_pts;
        if (prevDelta > 8 * static_cast<uint64_t>(rate_duration))
        {
          CLog::Log(LOGWARNING,
                    "CAMLCodec::GetPicture: corrupt stream: pts {:.3f} stepped backwards inside "
                    "a {:.0f}ms forward excursion (last {:.3f})",
                    AML::PTS::FromDecoder(m_cur_pts) / DVD_TIME_BASE, static_cast<double>(prevDelta) / 1000.0,
                    AML::PTS::FromDecoder(m_last_pts) / DVD_TIME_BASE);
          videoPicture.iFlags |= DVP_FLAG_STREAM_CORRUPTION;
        }
      }
    }
    m_outPtsRing[m_outPtsRingPos] = m_cur_pts;
    m_outPtsRingPos = (m_outPtsRingPos + 1) % m_outPtsRing.size();
    if (m_outPtsRingCount < m_outPtsRing.size())
      m_outPtsRingCount++;

    if (m_last_pts == DVD_NOPTS_VALUE)
    {
      videoPicture.iDuration = rate_duration;
    }
    else if (is_vc1 && m_repairTimestamps)
    {
      // The frames are already in display order by this point, so all that is
      // left is to stop trusting what the decoder says the time is and lay a
      // clean chain over them instead.
      //
      // Interlaced VC-1 never reaches here - it is excluded at open, see
      // OpenDecoder. Trickplay is excluded too, its jumps are real. Pause is
      // NOT: pausing flushes the decoder, which re-decodes
      // several seconds from the preceding keyframe, and all of that arrives
      // while the speed is still PAUSE. Letting those through unrepaired left
      // whichever frame landed last as the anchor for the rebuilt chain, which
      // put the timeline one to three frames adrift for good once playback
      // resumed - seeking cleared it only because the flush re-anchors.
      //
      // Only a step too large to be timestamp debris re-anchors the chain.
      // Post-stall burst drains produce excursions of four to twenty frames in
      // both directions - broken lookups, not seeks - and letting those keep
      // the decoder's value leaked them straight to the screen as raw gaps and
      // reversals. A real seek jumps by hundreds of frames at the least, so it
      // still escapes the bound and re-anchors as before.
      const bool repair_speed = DVD_IsNormalSpeed(m_speed) ||
                                (m_speed == DVD_PLAYSPEED_PAUSE);

      // Signed step, computed either side of the reversal: both timestamps are
      // unsigned, so picture_duration wraps to ~1.8e19 on a backwards step
      // rather than going negative, and comparing that against a threshold
      // would put every reversal in the discontinuity bucket.
      const double step = pts_reversal
                              ? -static_cast<double>(m_last_pts - m_cur_pts)
                              : static_cast<double>(m_cur_pts - m_last_pts);
      const double step_frames = step / rate_duration;

      // Debris oscillates - a negative excursion is followed by a positive
      // one, netting back onto the true timeline, with clean steps in
      // between. A real shift moves every subsequent frame the same way. So a
      // large step is flattened, but only for so long: a run of consecutive
      // out-of-band steps means the timeline itself moved, and the chain
      // re-anchors on the decoder's value rather than running offset forever.
      constexpr double TRUE_REORDER_FRAMES = 4.0;
      constexpr double REANCHOR_FRAMES = 32.0;
      constexpr size_t EXCURSION_RUN_LIMIT = 8;

      // Skipped frames (PTYPE 1111) repeat the previous picture and
      // amvdec_vc1 outputs nothing for them, so the decoder's step over one is
      // a whole extra frame per skip - and that step is real. Flattening it
      // ran the content around every skip at the wrong speed (Blu-ray VC-1
      // often interleaves skips for 12 fps motion, which then played at
      // double speed) until the lag grew past the band above and the chain
      // re-anchored, a visible freeze of up to half a second.
      //
      // AddData records each skip's slot. Where nothing around a skip
      // reorders, its slot is its display time, and the chain steps over it
      // exactly when the next nominal slot lands on it - the decoder's own
      // step is not consulted, because it carries the usual one-frame noise
      // and following it put the gap a frame early or late. A slot flagged
      // `reordered` (interlaced streams, see NoteVc1Input) may not be its
      // display time, so it is only honoured where a
      // forward step of whole frames confirms it and the slot lies within
      // that step; the same confirmed path also catches any slot the chain
      // went past without landing on. Nothing else is honoured: the decoder's
      // ordinary reorder debris is full of +3/-1 frame steps, and letting
      // those spend skips shifted the picture for seconds.
      constexpr double SKIP_STEP_TOLERANCE_FRAMES = 0.25;
      // At the start, amvdec_vc1 drops every picture before the first one it
      // takes for an I picture, and it can miss the stream's first I: the
      // openings of Valentine's Day and American History X lose 11 pictures
      // that way. The first picture out then carries 0 and the next one jumps
      // a second ahead. Flattening that jump left the whole chain behind the
      // pictures, and the skips in those openings kept resetting the
      // excursion run, so it only re-anchored 2.3 s in, as a visible 459 ms
      // jump. In the first pictures of a chain a sustained forward jump is
      // those dropped pictures, not timestamp debris; require two consecutive
      // consistent pictures before committing so a single bad decoder lookup
      // cannot re-base the chain ahead and force a backwards snap later.
      // The ordinary start-up debris reaches four frames (The Hangover's
      // opening steps +4 at its sixth picture); a drop of pictures is a
      // second or more. Eight unexplained frames keep clear of the first.
      constexpr uint32_t START_PICTURES = 8;
      constexpr uint32_t SKIP_START_WINDOW = 32;
      constexpr uint32_t SKIP_LAG_CONFIRM = 5;
      constexpr double SKIP_LAG_TOLERANCE = 0.1;
      constexpr double START_REANCHOR_FRAMES = 8.0;
      constexpr uint32_t START_REANCHOR_CONFIRM = 2;
      // Recorded skips explain their part of a step first: Three Kings opens
      // with an I picture and 23 skips, three times over, and those steps are
      // the skips. Only what is left over counts as dropped pictures.
      const bool startWindow = m_repairStartPictures < START_PICTURES || m_repairStartAnchorRun > 0;
      // Only progressive VC-1 with explicit PTS counts on for the skip lag check.
      const bool vc1SkipLag = m_hints.codec == AV_CODEC_ID_VC1 && m_vc1HasPts &&
                              m_vc1Interlace == 0 && !interlaced;
      if (m_repairStartPictures < START_PICTURES ||
          (vc1SkipLag && m_repairStartPictures <= SKIP_START_WINDOW))
        m_repairStartPictures++;

      constexpr uint32_t DTS_ALIGN_WINDOW = 16;
      // Adding a fractional microsecond step to an integer PTS used to
      // truncate it on every picture. Carry only consecutive rebuilt steps.
      const double repair_duration =
          (m_repairFrameDuration > 0.0 &&
           std::abs(m_repairFrameDuration - rate_duration) <= 0.01 * rate_duration)
              ? m_repairFrameDuration
              : rate_duration;
      const double fraction = m_vc1DtsRemainder;
      m_vc1DtsRemainder = 0.0;
      const auto advance = [&](uint32_t frames) -> uint64_t
      {
        const double delta = repair_duration * frames;
        if (interlaced || m_vc1DtsAlignFrames <= DTS_ALIGN_WINDOW)
          return m_last_pts + static_cast<uint64_t>(delta);
        const double whole = std::round(delta + fraction);
        m_vc1DtsRemainder = (delta + fraction) - whole;
        return m_last_pts + static_cast<uint64_t>(whole);
      };
      const uint64_t raw_pts = m_cur_pts;
      bool handledCatchup = false;
      if (m_repairCatchup)
      {
        if (!repair_speed || step_frames <= -REANCHOR_FRAMES || step_frames >= REANCHOR_FRAMES)
        {
          m_repairCatchup = false;
          m_repairStartAnchored = false;
          m_repairStartBehind = false;
          m_repairStartVerifyRun = 0;
        }
        else if (raw_pts <= m_last_pts)
        {
          const uint64_t catchupStep =
              static_cast<uint64_t>(std::max(1.0, rate_duration * 0.25));
          m_cur_pts = m_last_pts + catchupStep;
          m_repairExcursionRun = 0;
          handledCatchup = true;
        }
        else
        {
          m_repairCatchup = false;
          m_repairStartAnchored = false;
          m_repairStartBehind = false;
          m_repairStartVerifyRun = 0;
          m_repairExcursionRun = 0;
          if (raw_pts - m_last_pts <= static_cast<uint64_t>(rate_duration))
            handledCatchup = true; // accept raw_pts directly: strictly monotonic exact re-lock
        }
      }

      if (!handledCatchup)
      {
      uint32_t skipsKept = 0;
      uint64_t keptSlot = static_cast<uint64_t>(DVD_NOPTS_VALUE);
      if (repair_speed && step_frames > -REANCHOR_FRAMES && step_frames < REANCHOR_FRAMES)
      {
        std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
        if (m_vc1DtsOutputs < SKIP_START_WINDOW)
          ++m_vc1DtsOutputs;
        if (!m_vc1SkipSlots.empty())
        {
          // Slots more than a second behind both timelines are behind us.
          const uint64_t horizon = std::min(m_last_pts, raw_pts);
          constexpr uint64_t SKIP_SLOT_HORIZON = static_cast<uint64_t>(DVD_TIME_BASE);
          const uint64_t stale = horizon > SKIP_SLOT_HORIZON ? horizon - SKIP_SLOT_HORIZON : 0;
          m_vc1SkipSlots.erase(std::remove_if(m_vc1SkipSlots.begin(), m_vc1SkipSlots.end(),
                                              [stale](const Vc1SkipSlot& s)
                                              { return s.pts < stale; }),
                               m_vc1SkipSlots.end());

          const double half = 0.5 * rate_duration;
          const double next = static_cast<double>(m_last_pts) + rate_duration;

          // A slot belongs to the first chain slot at or after it: the window
          // runs from a quarter frame before to three quarters after, one
          // frame wide, so every slot maps to exactly one chain slot. It is
          // lopsided on purpose. The chain can sit later than the input
          // timestamps but not earlier: it anchors on the decoder's value of
          // the first picture, and Kodi shifts a stream back by its start
          // time and clamps the first packet up to zero. A stream starting
          // half a frame in (start_time 0.021 at 23.976) leaves the whole
          // chain half a frame after its skip slots, where a symmetric match
          // could not tell which chain slot a skip belongs to and placed some
          // a frame early. Re-anchors take the decoder's own, input-based
          // value, so they never put the chain earlier.
          const auto inWindow = [rate_duration](double want, uint64_t pts)
          {
            const double lead = want - static_cast<double>(pts);
            return lead >= -0.25 * rate_duration && lead < 0.75 * rate_duration;
          };

          // Exact: the next slot, and any run of skips straight after it.
          for (double want = next; skipsKept + 1 < REANCHOR_FRAMES; want += rate_duration)
          {
            auto it = std::find_if(m_vc1SkipSlots.begin(), m_vc1SkipSlots.end(),
                                   [want, &inWindow](const Vc1SkipSlot& s)
                                   { return !s.reordered && inWindow(want, s.pts); });
            if (it == m_vc1SkipSlots.end())
              break;
            if (skipsKept == 0)
              keptSlot = it->pts;
            m_vc1SkipSlots.erase(it);
            skipsKept++;
          }

          // Confirmed: reordered or passed-over slots inside a whole-frame step.
          const double whole = std::round(step_frames);
          if (skipsKept == 0 && whole >= 2.0 &&
              std::abs(step_frames - whole) < SKIP_STEP_TOLERANCE_FRAMES)
          {
            const double lo = static_cast<double>(m_last_pts) - 3.0 * half;
            const double hi = static_cast<double>(raw_pts) - half;
            const uint32_t room = static_cast<uint32_t>(whole) - 1;
            for (auto it = m_vc1SkipSlots.begin();
                 it != m_vc1SkipSlots.end() && skipsKept < room;)
            {
              const double slot = static_cast<double>(it->pts);
              // passed over: its window closed before the next chain slot
              const bool eligible = it->reordered || next - slot >= 0.75 * rate_duration;
              if (eligible && slot > lo && slot < hi)
              {
                it = m_vc1SkipSlots.erase(it);
                skipsKept++;
              }
              else
                ++it;
            }
          }
        }
      }

      // Every recorded skip between the chain and the decoder's value explains
      // a frame of the step, not only the ones the chain stepped over just
      // now: after a seek into Three Kings' 6549 s cluster the skips start one
      // picture after the chain, and counting only adjacent ones read the run
      // of 11 as dropped pictures.
      bool startCandidate = false;
      if (repair_speed && startWindow && step_frames < REANCHOR_FRAMES &&
          step_frames - (1.0 + skipsKept) >= START_REANCHOR_FRAMES)
      {
        std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
        const uint64_t from = m_last_pts;
        const uint64_t to = raw_pts;
        const auto skipsBetween = std::count_if(m_vc1SkipSlots.begin(), m_vc1SkipSlots.end(),
                                                [from, to](const Vc1SkipSlot& slot)
                                                { return slot.pts > from && slot.pts < to; });
        startCandidate = step_frames - (1.0 + skipsKept + static_cast<double>(skipsBetween)) >=
                         START_REANCHOR_FRAMES;
      }

      bool startReanchor = false;
      if (startCandidate)
      {
        if (m_repairStartAnchorRun == 0)
        {
          m_repairStartAnchorRun = 1;
          m_repairStartAnchorPts = raw_pts;
        }
        else
        {
          const double anchorStep =
              raw_pts >= m_repairStartAnchorPts
                  ? static_cast<double>(raw_pts - m_repairStartAnchorPts)
                  : -static_cast<double>(m_repairStartAnchorPts - raw_pts);
          size_t skipsSinceAnchor = 0;
          if (raw_pts > m_repairStartAnchorPts)
          {
            std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
            const uint64_t prev = m_repairStartAnchorPts;
            skipsSinceAnchor = static_cast<size_t>(std::count_if(
                m_vc1SkipSlots.begin(), m_vc1SkipSlots.end(),
                [prev, raw_pts](const Vc1SkipSlot& slot)
                { return slot.pts > prev && slot.pts < raw_pts; }));
          }
          const double anchorFrames = anchorStep / rate_duration;
          const bool consistent =
              anchorFrames > -TRUE_REORDER_FRAMES &&
              anchorFrames < TRUE_REORDER_FRAMES + static_cast<double>(skipsSinceAnchor);
          if (consistent)
          {
            m_repairStartAnchorRun++;
            m_repairStartAnchorPts = raw_pts;
          }
          else if (m_repairStartPictures < START_PICTURES)
          {
            m_repairStartAnchorRun = 1;
            m_repairStartAnchorPts = raw_pts;
          }
          else
          {
            m_repairStartAnchorRun = 0;
            m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
          }
        }
        if (m_repairStartAnchorRun >= START_REANCHOR_CONFIRM)
        {
          startReanchor = true;
          m_repairStartAnchorRun = 0;
          m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
        }
      }
      else
      {
        m_repairStartAnchorRun = 0;
        m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
      }

      if (startReanchor)
      {
        // Skips before the new anchor belong to the dropped pictures.
        std::lock_guard<std::mutex> lock(m_vc1SkipMutex);
        const uint64_t keepFrom = m_cur_pts > static_cast<uint64_t>(0.5 * rate_duration)
                                      ? m_cur_pts - static_cast<uint64_t>(0.5 * rate_duration)
                                      : 0;
        m_vc1SkipSlots.erase(std::remove_if(m_vc1SkipSlots.begin(), m_vc1SkipSlots.end(),
                                            [keepFrom](const Vc1SkipSlot& slot)
                                            { return slot.pts < keepFrom; }),
                             m_vc1SkipSlots.end());
      }

      if (startReanchor)
      {
        m_repairStartAnchored = true;
        m_repairStartVerifyRun = 0;
      }

      const double residual_frames = step_frames - static_cast<double>(skipsKept);
      const bool inBand =
          residual_frames > -TRUE_REORDER_FRAMES && residual_frames < TRUE_REORDER_FRAMES;
      if (startReanchor || inBand)
        m_repairExcursionRun = 0;
      else
        m_repairExcursionRun++;

      // Verify only consecutive in-band pictures. The general excursion
      // count includes forward spikes, so it cannot confirm a return behind
      // the startup anchor. Require two consecutive late lookups for that.
      const bool behind = m_repairStartAnchored && !startReanchor && repair_speed &&
                          step_frames > -REANCHOR_FRAMES && step_frames <= -TRUE_REORDER_FRAMES;
      const bool enterCatchup = behind && m_repairStartBehind;
      m_repairStartBehind = behind;
      if (m_repairStartAnchored && !startReanchor)
      {
        if (!inBand)
          m_repairStartVerifyRun = 0;
        else if (++m_repairStartVerifyRun >= EXCURSION_RUN_LIMIT)
          m_repairStartAnchored = false;
      }

      constexpr uint32_t DTS_LEAD_MAX_GAP = 6;
      // Allow sparse B-frames across P-only fades (Three Kings has its
      // second post-shift match 21 pictures later). Only verification can
      // extend beyond the 16-picture window for proposing a shift.
      constexpr uint32_t DTS_VERIFY_WINDOW = 24;
      constexpr uint8_t DTS_RECOVERY_MATCHES = 2;
      if (m_vc1DtsAlignFrames <= DTS_ALIGN_WINDOW)
        m_vc1DtsAlignFrames++;
      bool shiftedThisFrame = false;

      if (enterCatchup)
      {
        m_repairCatchup = true;
        m_repairExcursionRun = 0;
        m_vc1DtsVerifyRemaining = 0;
        m_vc1DtsVerifyFrames = 0;
        m_vc1DtsRecoveryRemaining = 0;
        const uint64_t catchupStep =
            static_cast<uint64_t>(std::max(1.0, rate_duration * 0.25));
        m_cur_pts = m_last_pts + catchupStep;
      }
      else if (startReanchor)
      {
        m_vc1DtsShifted = 0;
        m_vc1DtsAlignFrames = 0;
        m_vc1DtsLeadCount = 0;
        m_vc1DtsVerifyRemaining = 0;
        m_vc1DtsVerifyFrames = 0;
        m_vc1DtsRecoveryRemaining = 0;
        // Keep the decoder's value: the chain re-bases on it.
        CLog::Log(LOGDEBUG, LOGVIDEO,
                  "CAMLCodec::GetPicture: VC-1 start re-anchored on a {:.1f}-frame step to pts "
                  "{:.3f}",
                  step_frames, AML::PTS::FromDecoder(m_cur_pts) / DVD_TIME_BASE);
      }
      else if (m_vc1DtsRecoveryRemaining && skipsKept == 0 && repair_speed &&
               step_frames > -REANCHOR_FRAMES && step_frames < REANCHOR_FRAMES)
      {
        // Provisional DTS shift was not sustained by subsequent frames: recover
        // monotonically back onto the raw timeline without a backwards step.
        m_repairExcursionRun = 0;
        const double halfStep = std::max(1.0, rate_duration * 0.5);
        const double nextHalf = static_cast<double>(m_last_pts) + halfStep;
        if (static_cast<double>(raw_pts) >= nextHalf - 0.1 * rate_duration)
        {
          if (static_cast<double>(raw_pts) <= static_cast<double>(m_last_pts) + 1.1 * rate_duration)
          {
            m_cur_pts = std::max(
                m_last_pts + static_cast<uint64_t>(std::max(1.0, rate_duration * 0.25)), raw_pts);
            // A lone spike can land exactly on the rejected grid. Require
            // two consecutive accepted timestamps before leaving recovery.
            --m_vc1DtsRecoveryRemaining;
          }
          else
          {
            m_vc1DtsRecoveryRemaining = DTS_RECOVERY_MATCHES;
            m_cur_pts = m_last_pts + static_cast<uint64_t>(rate_duration);
          }
        }
        else
        {
          m_vc1DtsRecoveryRemaining = DTS_RECOVERY_MATCHES;
          m_cur_pts = m_last_pts + static_cast<uint64_t>(halfStep);
        }
      }
      else if (skipsKept > 0)
      {
        m_cur_pts = advance(1 + skipsKept);
        CLog::Log(LOGDEBUG, LOGVIDEO,
                  "CAMLCodec::GetPicture: VC-1 kept a {}-frame gap for skipped frame(s) at "
                  "pts {:.3f}",
                  skipsKept, AML::PTS::FromDecoder(m_cur_pts) / DVD_TIME_BASE);
      }
      else if (repair_speed &&
          (step_frames > -REANCHOR_FRAMES) && (step_frames < REANCHOR_FRAMES) &&
          (behind || m_repairExcursionRun <= EXCURSION_RUN_LIMIT))
      {
        m_cur_pts = advance(1);
        // DTS-only containers (e.g. VC-1 MKV) anchor on frame 0's DTS, which
        // sits 1-3 frames ahead of display time on I/P frames while B-frames
        // carry exact display time. Shift onto the confirmed B-frame lead within
        // the startup window and verify that subsequent frames sustain it.
        if (m_vc1DtsOnly && !behind && m_vc1DtsAlignFrames <= DTS_ALIGN_WINDOW)
        {
          const double lead =
              raw_pts > m_cur_pts ? static_cast<double>(raw_pts - m_cur_pts) : 0.0;
          if (lead >= 0.5 * rate_duration && lead < TRUE_REORDER_FRAMES * rate_duration &&
              static_cast<double>(m_vc1DtsShifted) + lead < TRUE_REORDER_FRAMES * rate_duration)
          {
            bool matched = false;
            uint64_t shift = 0;
            for (uint32_t i = 0; i < m_vc1DtsLeadCount; ++i)
            {
              if (m_vc1DtsAlignFrames - m_vc1DtsLeads[i].frame <= DTS_LEAD_MAX_GAP &&
                  std::abs(lead - static_cast<double>(m_vc1DtsLeads[i].lead)) <=
                      0.25 * rate_duration)
              {
                shift = (m_vc1DtsLeads[i].lead + static_cast<uint64_t>(lead)) / 2;
                matched = true;
                break;
              }
            }
            if (matched)
            {
              m_cur_pts += shift;
              m_vc1DtsShifted += shift;
              m_vc1DtsLeadCount = 0;
              m_repairExcursionRun = 0;
              m_vc1DtsVerifyRemaining = 2;
              m_vc1DtsVerifyFrames = 0;
              shiftedThisFrame = true;
              CLog::Log(LOGDEBUG, LOGVIDEO,
                        "CAMLCodec::GetPicture: VC-1 DTS anchor aligned +{:.1f}ms at pts {:.3f}",
                        static_cast<double>(shift) / 1000.0,
                        AML::PTS::FromDecoder(m_cur_pts) / DVD_TIME_BASE);
            }
            else
            {
              uint32_t writeIdx = m_vc1DtsLeadCount;
              for (uint32_t i = 0; i < m_vc1DtsLeadCount; ++i)
              {
                if (m_vc1DtsAlignFrames - m_vc1DtsLeads[i].frame > DTS_LEAD_MAX_GAP)
                {
                  writeIdx = i;
                  break;
                }
              }
              if (writeIdx == m_vc1DtsLeadCount && m_vc1DtsLeadCount < m_vc1DtsLeads.size())
                m_vc1DtsLeadCount++;
              if (writeIdx < m_vc1DtsLeads.size())
                m_vc1DtsLeads[writeIdx] = {static_cast<uint64_t>(lead), m_vc1DtsAlignFrames};
            }
          }
        }
      }
      else
      {
        // Re-anchored on the decoder's value - the chain re-bases here.
        m_repairExcursionRun = 0;
        m_repairStartAnchorRun = 0;
        m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
        m_repairStartAnchored = false;
        m_repairStartBehind = false;
        m_repairCatchup = false;
        m_repairStartVerifyRun = 0;
        m_vc1DtsShifted = 0;
        m_vc1DtsAlignFrames = 0;
        m_vc1DtsLeadCount = 0;
        m_vc1DtsVerifyRemaining = 0;
        m_vc1DtsVerifyFrames = 0;
        m_vc1DtsRecoveryRemaining = 0;
      }

      if (vc1SkipLag)
      {
        // The decoder can return a picture for a skip, with a stale timestamp
        // or the skip's own. The chain keeps the gap and counts the picture,
        // so each later raw timestamp matches the previous output. Five matches move the chain back one frame over two
        // shortened intervals. The move stays provisional until the next
        // open or reset. If five raw timestamps run a whole frame ahead with
        // no skip to explain them, the decoder is back on the old grid, so
        // move forward again the same way. Output stays monotonic either way.
        const auto rebuilt = [&](uint32_t frames)
        {
          return m_cur_pts > m_last_pts &&
                 std::abs(static_cast<double>(m_cur_pts - m_last_pts) - repair_duration * frames) <=
                     1.0;
        };
        const bool checkSkip = m_speed == DVD_PLAYSPEED_NORMAL && !startReanchor &&
                               !enterCatchup && step_frames > -REANCHOR_FRAMES &&
                               step_frames < REANCHOR_FRAMES;
        const uint64_t firstHalf = static_cast<uint64_t>(rate_duration * 0.5);
        if (m_vc1SkipHalf)
        {
          // Only finish on a rebuilt step. A seek or re-anchor replaces the grid.
          if (repair_speed && !startReanchor && !enterCatchup && rebuilt(1 + skipsKept))
          {
            const uint64_t secondHalf = static_cast<uint64_t>(rate_duration) - firstHalf;
            if (m_vc1SkipHalf < 0)
              m_cur_pts -= secondHalf;
            else
              m_cur_pts += secondHalf;
          }
          else
          {
            m_vc1SkipConfirm = 0;
            m_vc1SkipRevert = false;
          }
          m_vc1SkipHalf = 0;
        }
        else if (m_vc1SkipRevert)
        {
          if (checkSkip && !skipsKept && std::abs(step_frames - 2.0) < SKIP_LAG_TOLERANCE &&
              rebuilt(1))
          {
            if (--m_vc1SkipConfirm == 0)
            {
              m_cur_pts += firstHalf;
              m_vc1SkipHalf = 1;
              m_vc1SkipRevert = false;
              CLog::Log(LOGDEBUG, LOGVIDEO,
                        "CAMLCodec::GetPicture: VC-1 reverting startup skip lag correction at "
                        "pts {:.3f}",
                        AML::PTS::FromDecoder(raw_pts) / DVD_TIME_BASE);
            }
          }
          else
            m_vc1SkipConfirm = SKIP_LAG_CONFIRM;
        }
        else if (checkSkip && m_repairStartPictures <= SKIP_START_WINDOW && skipsKept == 1 &&
                 (step_frames <= -TRUE_REORDER_FRAMES ||
                  std::abs(static_cast<double>(raw_pts) - static_cast<double>(keptSlot)) <
                      SKIP_STEP_TOLERANCE_FRAMES * rate_duration))
          m_vc1SkipConfirm = SKIP_LAG_CONFIRM;
        else if (checkSkip && m_vc1SkipConfirm && !skipsKept &&
                 std::abs(step_frames) < SKIP_LAG_TOLERANCE)
        {
          if (--m_vc1SkipConfirm == 0 && rebuilt(1))
          {
            m_cur_pts -= firstHalf;
            m_vc1SkipHalf = -1;
            m_vc1SkipRevert = true;
            m_vc1SkipConfirm = SKIP_LAG_CONFIRM;
            CLog::Log(LOGDEBUG, LOGVIDEO,
                      "CAMLCodec::GetPicture: VC-1 correcting startup skip lag at pts {:.3f}",
                      AML::PTS::FromDecoder(raw_pts) / DVD_TIME_BASE);
          }
        }
        else
          m_vc1SkipConfirm = 0;
      }

      if (m_vc1DtsVerifyRemaining && !shiftedThisFrame)
      {
        // I/P frames can still carry earlier DTS. Require two later samples
        // on the proposed display grid, ignoring spikes in either direction.
        const double error = static_cast<double>(raw_pts) - static_cast<double>(m_cur_pts);
        if (std::abs(error) <= 0.35 * rate_duration)
          --m_vc1DtsVerifyRemaining;

        if (++m_vc1DtsVerifyFrames >= DTS_VERIFY_WINDOW && m_vc1DtsVerifyRemaining)
        {
          m_vc1DtsVerifyRemaining = 0;
          m_vc1DtsRecoveryRemaining = DTS_RECOVERY_MATCHES;
          m_vc1DtsAlignFrames = DTS_ALIGN_WINDOW + 1;
        }
      }
      }
      videoPicture.iDuration = repair_duration;
    }
    else if (pts_reversal)
    {
      // The uint64 subtraction above wraps a backwards step into a garbage
      // duration (dur:1.8e16ms in logs); use the nominal rate instead.
      videoPicture.iDuration = rate_duration;
    }
    else
    {
      // All other codecs: simple duration calculation
      videoPicture.iDuration = picture_duration;
    }

    videoPicture.dts = DVD_NOPTS_VALUE;
    videoPicture.pts = AML::PTS::FromDecoder(m_cur_pts);

    // Input DROP describes the packet currently being fed, not this asynchronous
    // output. Keep decoding references, but reject decoded preroll even after
    // later input has crossed the target or an eligible frame has been returned.
    // Codec check-in stores PTS as integer microseconds; compare in that same
    // representation while retaining the precise target for transport/bookkeeping.
    // Reverse scanning deliberately visits pictures before the last seek marker.
    if (m_speed >= DVD_PLAYSPEED_PAUSE && m_prerollTarget != DVD_NOPTS_VALUE &&
        (videoPicture.pts == DVD_NOPTS_VALUE || videoPicture.pts < std::trunc(m_prerollTarget)))
    {
      videoPicture.iFlags |= DVP_FLAG_DROPPED;
    }
    else
    {
      // Only eligible decoded availability can release an unsupported-route hold.
      // Supported routes still require accepted QBUF and display apply.
      VideoHoldDecoded();
    }

    const int infoResult = m_dll->codec_get_vdec_info(&am_private->vcodec, &vi);
    if (m_keepMPEG2Progressive && !interlaced)
    {
      if (infoResult == 0 && vi.frame_dur >= MIN_DECODER_VIDEO_RATE &&
          vi.frame_dur <= MAX_DECODER_VIDEO_RATE)
        videoPicture.iDuration = static_cast<double>(vi.frame_dur) * DVD_TIME_BASE / UNIT_FREQ;
      else
        videoPicture.mpeg2OutputMode = MPEG2OutputMode::UNKNOWN;
    }
    if (vi.ratio_control)
    {
      // Decoder output DAR can be rounded. Keep the live source aspect intact:
      // reset uses it to distinguish coded crops from anamorphic video.
      m_processInfo.SetVideoDAR(65536.0 / vi.ratio_control);
    }

    CLog::Log(LOGDEBUG, LOGVIDEO, "CAMLCodec::GetPicture: index: {:d}, pts: {:.3f}, dur:{:.3f}ms ar:{:.2f} elf:{:d}ms",
      m_bufferIndex, videoPicture.pts / DVD_TIME_BASE, videoPicture.iDuration / 1000, m_hints.aspect, elapsed_since_last_frame.count());

    videoPicture.stereoMode = m_hints.stereo_mode;
    if (videoPicture.stereoMode == "block_lr" && m_processInfo.GetVideoSettings().m_StereoInvert)
      videoPicture.stereoMode = "block_rl";
    else if (videoPicture.stereoMode == "block_rl" && m_processInfo.GetVideoSettings().m_StereoInvert)
      videoPicture.stereoMode = "block_lr";

    m_stillFrameDrain.pictureEmitted = true;
    return CDVDVideoCodec::VC_PICTURE;
  }
  // During drain, poll while the decoder still has data to process rather than
  // returning VC_EOF immediately — this lets remaining frames drain smoothly.
  // Keep polling if:
  //   1. Buffer has data AND we're within the initial drain timeout, OR
  //   2. Frames are still being produced (decoder is making progress).
  // Safety: VC_EOF once buffer is empty AND no frame within frametime*10,
  // or if decoder stalls for >frametime*10 after the initial timeout.
  else if (m_drain)
  {
    // Nothing was fed since the last codec_reset, so there is nothing to
    // drain — but a freshly-reset vdec (notably dual-layer FEL) can keep
    // reporting a stale non-zero buffer level without ever producing a
    // frame, riding out the full drain timeout below. That is the 5s of
    // black video + wrong-matrix (green) OSD on Back->replay: the stream
    // switch only proceeds (and the DV core only leaves playback IPT) once
    // this drain returns VC_EOF.
    if (m_no_data_since_reset)
    {
      m_reorderQueue.clear();
      m_repairExcursionRun = 0;
      m_repairStartPictures = 0;
      m_vc1SkipConfirm = 0;
      m_vc1SkipRevert = false;
      m_vc1SkipHalf = 0;
      m_repairStartAnchorRun = 0;
      m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
      m_repairStartAnchored = false;
      m_repairStartBehind = false;
      m_repairCatchup = false;
      m_repairStartVerifyRun = 0;
      ClearVc1SkipSlots();
      return CDVDVideoCodec::VC_EOF;
    }

    // A flush discards the remaining pictures. A wait for them up to the drain
    // timeout held the flush of a seek.
    if (m_abort)
      return CDVDVideoCodec::VC_BUFFER;

    if (DrainHevcStill(buffer_level))
      return CDVDVideoCodec::VC_NONE;

    auto drain_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now() - m_tp_drain_start);
    const int64_t poll_ms =
        (static_cast<int64_t>(am_private->video_rate.load(std::memory_order_relaxed)) * 10000 +
         UNIT_FREQ - 1) / UNIT_FREQ;
    // At the end of the input, the decoder outputs the kept pictures some time
    // after the end of stream, also after a pause or a gap in the input
    auto idle = elapsed_since_last_frame;
    if (m_inputEnded)
      idle = std::min(idle, std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now() - m_tp_input_ended));
    bool frames_flowing = idle < std::chrono::milliseconds(poll_ms);
    // The shared FEL parser can stop inside our zero padding. Once it has
    // read the entire EOS NAL, those bytes cannot produce more pictures.
    // Still give reordered output the full idle window after the last frame.
    if (m_inputEnded && !frames_flowing && ret == EAGAIN && m_stillFrameDrain.pictureEmitted &&
        m_stillFrameDrain.OnlyFelPadding(bufferedBytes))
      return CDVDVideoCodec::VC_EOF;

    if (buffer_level > 0.0f &&
        (drain_elapsed < std::chrono::seconds(m_decoder_drain_timeout) || frames_flowing))
      return CDVDVideoCodec::VC_NONE;
    // At the end of the input, the decoder outputs its last pictures after it
    // read the stream buffer
    if (m_inputEnded && frames_flowing &&
        drain_elapsed < std::chrono::seconds(m_decoder_drain_timeout))
      return CDVDVideoCodec::VC_NONE;
    return CDVDVideoCodec::VC_EOF;
  }
  // Decoder error. Keep this distinct from the no-output watchdog so the
  // player does not mistake an isolated dequeue failure for a liveness loop.
  else if (ret != EAGAIN)
  {
    CLog::Log(LOGERROR, "CAMLCodec::GetPicture: decoder dequeue failed ({:d}:{})", ret,
              strerror(ret));
    m_tp_last_frame = std::chrono::system_clock::now();
    return CDVDVideoCodec::VC_FLUSHED;
  }
  // No frame produced within the timeout period. VideoPlayerVideo tracks this
  // reason separately so a failed local reset can escalate to a parent reseek.
  else if (elapsed_since_last_frame > std::chrono::seconds(m_decoder_timeout))
  {
    CLog::Log(LOGERROR, "CAMLCodec::GetPicture: time elapsed since last frame: {:d}ms ({:d}:{})",
              elapsed_since_last_frame.count(), ret, strerror(ret));
    m_tp_last_frame = std::chrono::system_clock::now();
    return CDVDVideoCodec::VC_FLUSHED_TIMEOUT;
  }
  // No output frame available (EAGAIN): if buffer is below the minimum level
  // and we're not approaching EOF, return VC_BUFFER to trigger the buffering
  // indicator for slow/remote sources. Near EOF (m_stream_eof), bypass the gate
  // so frames drain smoothly instead of stuttering around the threshold.
  else if (!m_stream_eof && buffer_level < m_minimum_buffer_level)
    return CDVDVideoCodec::VC_BUFFER;
  // Frame mode: tight poll while HW buffer is healthy. Self-regulating —
  // buffer drains during VC_NONE (no data feeding), drops below 10%, then
  // VC_BUFFER feeds data and refills. Catches frames at vsync rate.
  if (!streambuffer && buffer_level > 10.0f)
    return CDVDVideoCodec::VC_NONE;
  return CDVDVideoCodec::VC_BUFFER;
}

void CAMLCodec::SetSpeed(int speed)
{
  // The player stops requesting pictures as soon as it consumes speed zero,
  // even if native speed admission is deferred. Publish only CPU cache state.
  const bool paused = speed == DVD_PLAYSPEED_PAUSE;
  if (m_dvBackendPaused != paused)
  {
    aml_dv_backend_pause(m_dvSession, paused);
    m_dvBackendPaused = paused;
    if (!paused)
      m_dvBackendSampleTime = 0;
  }
  if (!m_opened)
  {
    m_speed = speed;
    m_speedPending = false;
    return;
  }
  m_requestedSpeed = speed;
  m_speedPending = true;
  auto permit = m_session.AcquireDecoder();
  if (!permit)
    return;
  SetSpeedInternal(speed);
  m_speedPending = false;
}

void CAMLCodec::SetSpeedInternal(int speed)
{
  if (m_speed == speed)
    return;

  CLog::Log(LOGDEBUG, "CAMLCodec::SetSpeed, speed({:d})", speed);

  // update internal vars regardless
  // of if we are open or not.
  m_speed = speed;

  if (!m_opened)
    return;

  switch(speed)
  {
    case DVD_PLAYSPEED_PAUSE:
      //m_dll->codec_pause(&am_private->vcodec);
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      break;
    case DVD_PLAYSPEED_NORMAL:
      //m_dll->codec_resume(&am_private->vcodec);
      m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
      m_tp_last_frame = std::chrono::system_clock::now();
      break;
    default:
      // tempo is normal playback at a different clock speed: decode every frame
      if (DVD_IsTempoSpeed(speed))
      {
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_NONE);
        m_tp_last_frame = std::chrono::system_clock::now();
        break;
      }
      //m_dll->codec_resume(&am_private->vcodec);
      if ((am_private->video_format == VFORMAT_H264) || (am_private->video_format == VFORMAT_H264_4K2K))
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_FFFB);
      else
        m_dll->codec_set_cntl_mode(&am_private->vcodec, TRICKMODE_I);
      break;
  }
}

void CAMLCodec::ShowMainVideo(const bool show)
{
  static int saved_disable_video = -1;

  int disable_video = show ? 0:1;
  if (saved_disable_video == disable_video)
    return;

  // INFO on purpose: disable_video=1 blanks the video plane — the timestamp of
  // this write vs the black-screen onset is a primary diagnostic for the FEL
  // black-with-audio reports (plane hidden but first frame never arrives).
  CLog::Log(LOGINFO, "CAMLCodec::ShowMainVideo - video plane {} (disable_video={})",
            show ? "show" : "hide", disable_video);
  CSysfsPath("/sys/class/video/disable_video", disable_video);
  saved_disable_video = disable_video;
}

// Master toggle, optionally narrowed to Dolby Vision streams by the DV-only
// sub-setting; the seek-edge settle only runs inside an engaged hold, so this
// gates both. m_hints references the codec's live stream info, valid at both
// the OpenDecoder and Reset call sites.
bool CAMLCodec::VideoRestartHoldWanted() const
{
  const auto settings = CServiceBroker::GetSettingsComponent()->GetSettings();
  if (!settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE))
    return false;
  if (settings->GetBool(CSettings::SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE_DV_ONLY) &&
      m_hints.hdrType != StreamHdrType::HDR_TYPE_DOLBYVISION)
    return false;
  return true;
}

// Blank or release the whole video output across a decode (re)start so the brief
// green flash — the decoder reusing the still-displayed frame buffer — isn't
// shown. Uses an owned solid-black VENC test pattern after composition
// (no HDMI AVMUTE, DV-tunnel safe), the only stage that reliably catches the flash
// (a plane-disable loses the restart race). Release requires a current provider's
// applied replacement receipt on supported routes. Confirmed unsupported routes
// retain legacy decoded-frame release, without claiming display acknowledgement.
// Timeout and explicit cancellation remain available for uncertain/failed routes.
void CAMLCodec::HoldVideo(bool hold)
{
  std::lock_guard<std::mutex> lock(m_videoHoldMutex);
  if (hold)
  {
    // Refresh the fail-safe window on every restart so rapid seeks keep the
    // hold asserted. Invalidate the previous submission even if already held.
    // Cap = the user's "delay after refresh-rate change" (the dominant startup
    // first-frame delay; the setting is in tenths of a second), floored at 3s so
    // it can't fire during a legitimately slow seek/FEL first frame.
    m_videoHoldProviderEpoch = 0;
    m_videoHoldDecodedEpoch = 0;
    m_videoHoldStart = std::chrono::steady_clock::now();
    m_videoHoldDVWaiting = aml_dv_output_transition_pending(m_dvSession);
    m_videoHoldTimeoutMs = std::max(3000,
        CServiceBroker::GetSettingsComponent()->GetSettings()->GetInt(
            "videoscreen.delayrefreshchange") * 100);
    if (m_videoHoldActive)
      return;
    m_videoMuteOwner = aml_video_mute_controller().Acquire();
    m_videoHoldActive = true;
    // Opt-in seek-edge settle: let the encoder blanking actually reach the wire
    // before the caller resets the decoder. The VENC mute engages a vsync or two
    // after the sysfs write; codec_reset can otherwise scan out a torn first
    // restart frame into that gap (the ~1-2 frame green seam at the seek edge —
    // an outlier stream whose first restart frame lands inside the window). It
    // costs ~1-2 frames of black per seek, so it is gated behind its own
    // sub-setting (default off); the mute alone covers most streams. Bounded by
    // the display rate (covers 24p) so it can never hang on a stalled vblank.
    int settleMs = 0;
    if (CServiceBroker::GetSettingsComponent()->GetSettings()->GetBool(
            CSettings::SETTING_COREELEC_AMLOGIC_VIDEO_RESTART_MUTE_SETTLE))
    {
      const double fps = CServiceBroker::GetWinSystem()->GetGfxContext().GetFPS();
      settleMs = 2 * ((fps > 1.0) ? static_cast<int>(1000.0 / fps) : 20);
      std::this_thread::sleep_for(std::chrono::milliseconds(settleMs));
    }
    CLog::Log(LOGDEBUG, "CAMLCodec::HoldVideo - hold ({}ms settle)", settleMs);
  }
  else
    ReleaseVideoHoldLocked();
}

bool CAMLCodec::ReadVideoPresentation(VideoPresentation& state)
{
  state = {};
  unsigned int version = 0;
  std::ifstream route("/sys/class/video/presentation_route_state");
  if (route.is_open())
  {
    unsigned int support = 0;
    uint64_t generation = 0, applied = 0;
    std::string values;
    if (!std::getline(route, values) ||
        values.find_first_not_of("0123456789 \t\r") != std::string::npos)
      return false;
    std::istringstream fields(values);
    if (!(fields >> version >> state.epoch >> generation >> support >> applied) || version != 1 ||
        state.epoch == 0 || support > 2 || (support != 0 && generation == 0))
      return false;
    fields >> std::ws;
    route >> std::ws;
    if (!fields.eof() || !route.eof())
      return false;
    state.route = static_cast<VideoPresentationRoute>(support);
    if (state.route == VideoPresentationRoute::SUPPORTED && generation != 0 &&
        applied == generation)
      state.applied = state.epoch;
    return true;
  }

  // Older receipt kernels remain strict. A zero, missing or malformed receipt
  // cannot prove either completion or an unsupported route.
  std::ifstream legacy("/sys/class/video/presentation_state");
  return (legacy >> version >> state.epoch >> state.applied) && version == 1 && state.epoch != 0;
}

void CAMLCodec::VideoHoldDecoded()
{
  std::lock_guard<std::mutex> lock(m_videoHoldMutex);
  if (!m_videoHoldActive)
    return;
  const bool outputReady = VideoHoldDVReady();
  if (!m_videoHoldActive)
    return;
  VideoPresentation state;
  if (ReadVideoPresentation(state))
  {
    if (m_videoHoldDecodedEpoch == 0)
      m_videoHoldDecodedEpoch = state.epoch;
    if (outputReady && state.epoch == m_videoHoldDecodedEpoch &&
        state.route == VideoPresentationRoute::UNSUPPORTED)
      ReleaseVideoHoldLocked("legacy unsupported route");
  }
}

void CAMLCodec::ReleaseVideoHoldLocked(const char* reason)
{
  if (!m_videoHoldActive)
    return;
  m_videoHoldActive = false;
  m_videoHoldDVWaiting = false;
  m_videoHoldProviderEpoch = 0;
  m_videoHoldDecodedEpoch = 0;
  aml_video_mute_controller().Release(std::exchange(m_videoMuteOwner, {}));
  CLog::Log(LOGDEBUG, "CAMLCodec::HoldVideo - release ({})", reason);
}

void CAMLCodec::HandoffVideoHold()
{
  std::lock_guard<std::mutex> lock(m_videoHoldMutex);
  if (!m_videoHoldActive)
    return;
  // A failed startup or reopen can still leave the display resetting. Allow
  // that reset plus one normal hold budget for the GUI to take over.
  aml_video_mute_controller().Handoff(m_videoMuteOwner,
      std::chrono::steady_clock::now() + std::chrono::milliseconds(m_videoHoldTimeoutMs + 3000));
  m_videoMuteOwner.reset();
  m_videoHoldActive = false;
  m_videoHoldDVWaiting = false;
  m_videoHoldProviderEpoch = 0;
  m_videoHoldDecodedEpoch = 0;
}

void CAMLCodec::CheckVideoHold()
{
  std::lock_guard<std::mutex> lock(m_videoHoldMutex);
  if (!m_videoHoldActive)
    return;
  if (!VideoHoldDVReady())
    return;
  const auto held = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - m_videoHoldStart);
  if (held.count() > m_videoHoldTimeoutMs)
  {
    ReleaseVideoHoldLocked("timeout");
    return;
  }
  if (m_videoHoldProviderEpoch != 0 || m_videoHoldDecodedEpoch != 0)
  {
    VideoPresentation state;
    if (!ReadVideoPresentation(state))
      return;
    if (state.route == VideoPresentationRoute::UNSUPPORTED &&
        state.epoch == m_videoHoldDecodedEpoch)
      ReleaseVideoHoldLocked("legacy unsupported route");
    else if (state.epoch == m_videoHoldProviderEpoch && state.applied == state.epoch)
      ReleaseVideoHoldLocked("applied replacement");
  }
}

bool CAMLCodec::VideoHoldDVReady()
{
  if (aml_dv_output_transition_pending(m_dvSession))
  {
    m_videoHoldDVWaiting = true;
    // Separate bounded transition recovery from replacement-frame recovery.
    // Allow the existing 3s background engage fallback plus the normal hold
    // budget. No receipt (including unsupported-route DQBUF) may release while
    // this transition is pending; an abandoned transition still cannot hang.
    if (std::chrono::steady_clock::now() - m_videoHoldStart >
        std::chrono::milliseconds(m_videoHoldTimeoutMs + 3000))
      ReleaseVideoHoldLocked("DV output timeout");
    return false;
  }
  if (m_videoHoldDVWaiting)
  {
    m_videoHoldDVWaiting = false;
    m_videoHoldStart = std::chrono::steady_clock::now();
    // Keep the sole paused frame's eligibility. Completion of display setup
    // adds a gate, not a requirement to decode or submit another frame.
  }
  return true;
}

void CAMLCodec::SetVideoRect(const CRect &SrcRect, const CRect &DestRect, uint64_t generation, const CAMLSession::Permit& permit)
{
  if (!m_session.Matches(permit, permit.Epoch()))
    return;
  std::lock_guard<std::mutex> lock(m_presentationMutex);
  if (!m_presentationActive || generation != m_presentationGeneration)
    return;

  // this routine gets called every video frame
  // and is in the context of the renderer thread so
  // do not do anything stupid here.
  bool update = false;

  // video rate adjustment.
  unsigned int video_rate = GetDecoderVideoRate();
  if (video_rate > 0 && video_rate != am_private->video_rate)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect: decoder fps has changed, video_rate adjusted from {:d} to {:d}", am_private->video_rate.load(std::memory_order_relaxed), video_rate);
    am_private->video_rate = video_rate;
  }

  // video view mode
  int view_mode = m_processInfo.GetVideoSettings().m_ViewMode;
  if (m_view_mode != view_mode)
  {
    m_view_mode = view_mode;
    update = true;
  }

  // GUI stereo mode/view.
  RENDER_STEREO_MODE guiStereoMode = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoMode();
  if (m_guiStereoMode != guiStereoMode)
  {
    m_guiStereoMode = guiStereoMode;
    update = true;
  }
  RENDER_STEREO_VIEW guiStereoView = CServiceBroker::GetWinSystem()->GetGfxContext().GetStereoView();
  if (m_guiStereoView != guiStereoView)
  {
    // left/right/top/bottom eye,
    // this might change every other frame.
    // we do not care but just track it.
    m_guiStereoView = guiStereoView;
  }

  // dest_rect
  CRect dst_rect = DestRect;
  // handle orientation
  switch (am_private->video_rotation_degree)
  {
    case 0:
    case 2:
      break;

    case 1:
    case 3:
      {
        float scale = static_cast<float>(dst_rect.Height()) / dst_rect.Width();
        int diff = (int) ((dst_rect.Height()*scale - dst_rect.Width()) / 2);
        dst_rect = CRect(DestRect.x1 - diff, DestRect.y1, DestRect.x2 + diff, DestRect.y2);
      }

  }

  if (m_dst_rect != dst_rect)
  {
    m_dst_rect  = dst_rect;
    update = true;
  }

  RESOLUTION video_res = CServiceBroker::GetWinSystem()->GetGfxContext().GetVideoResolution();
  if (m_video_res != video_res)
  {
    m_video_res = video_res;
    update = true;
  }

  if (!update)
  {
    // mainvideo 'should' be showing already if we get here, make sure.
    ShowMainVideo(true);
    return;
  }

  CRect gui, display;

  const RESOLUTION_INFO& video_res_info = CDisplaySettings::GetInstance().GetResolutionInfo(video_res);
  display = m_display_rect = CRect(0, 0, video_res_info.iScreenWidth, video_res_info.iScreenHeight);
  gui = CRect(0, 0, video_res_info.iWidth, video_res_info.iHeight);

  if (gui != display)
  {
    float xscale = display.Width() / gui.Width();
    float yscale = display.Height() / gui.Height();
    dst_rect.x1 *= xscale;
    dst_rect.x2 *= xscale;
    dst_rect.y1 *= yscale;
    dst_rect.y2 *= yscale;
  }

  if (m_guiStereoMode == RENDER_STEREO_MODE_MONO)
  {
    std::string videoStereoMode = m_processInfo.GetVideoStereoMode();
    if (videoStereoMode == "left_right" || videoStereoMode == "right_left")
      dst_rect.x2 *= 2.0f;
    else if (videoStereoMode == "top_bottom" || videoStereoMode == "bottom_top")
      dst_rect.y2 *= 2.0f;
  }
  else if (m_guiStereoMode == RENDER_STEREO_MODE_SPLIT_VERTICAL)
  {
    dst_rect.x2 *= 2.0f;
  }
  else if (m_guiStereoMode == RENDER_STEREO_MODE_SPLIT_HORIZONTAL)
  {
    dst_rect.y2 *= 2.0f;
  }
  else if (m_guiStereoMode == RENDER_STEREO_MODE_HARDWAREBASED)
  {
    // 3D frame packed output: get the screen height from the graphic context
    // (will work in fullscreen mode only)
    RESOLUTION_INFO info = CServiceBroker::GetWinSystem()->GetGfxContext().GetResInfo();
    dst_rect.y2 = info.iHeight * 2 + info.iBlanking;
  }

  if (aml_display_support_3d())
  {
    int mvc_view_mode = 3;
    switch (am_private->video_format)
    {
      case VFORMAT_H264MVC:
        {
          mvc_view_mode = m_processInfo.GetVideoStereoMode() == "block_lr" ? 3 : 2;
          switch (m_guiStereoMode)
          {
            case RENDER_STEREO_MODE_HARDWAREBASED:
              aml_set_3d_video_mode(MODE_3D_ENABLE | MODE_3D_FA, true, mvc_view_mode);
              break;
            case RENDER_STEREO_MODE_SPLIT_VERTICAL:
              aml_set_3d_video_mode(MODE_3D_OUT_LR | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
              break;
            case RENDER_STEREO_MODE_SPLIT_HORIZONTAL:
              aml_set_3d_video_mode(MODE_3D_OUT_TB | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
              break;
            default:
              aml_set_3d_video_mode(MODE_3D_TO_2D_R | MODE_3D_FA | MODE_3D_ENABLE, false, mvc_view_mode);
              break;
          }
          break;
        }
      default:
        aml_set_3d_video_mode(MODE_3D_DISABLE, false, mvc_view_mode);
        break;
    }
  }

#if 1
  std::string s_dst_rect = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)dst_rect.x1, (int)dst_rect.y1,
    (int)dst_rect.Width(), (int)dst_rect.Height());
  std::string s_m_dst_rect = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)m_dst_rect.x1, (int)m_dst_rect.y1,
    (int)m_dst_rect.Width(), (int)m_dst_rect.Height());
  std::string s_display = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)m_display_rect.x1, (int)m_display_rect.y1,
    (int)m_display_rect.Width(), (int)m_display_rect.Height());
  std::string s_gui = StringUtils::Format("{:d},{:d},{:d},{:d}",
    (int)gui.x1, (int)gui.y1,
    (int)gui.Width(), (int)gui.Height());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:display({})", s_display.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:gui({})", s_gui.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_dst_rect({})", s_m_dst_rect.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:dst_rect({})", s_dst_rect.c_str());
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_guiStereoMode({:d})", m_guiStereoMode);
  CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect:m_guiStereoView({:d})", m_guiStereoView);
#endif

  // goofy 0/1 based difference in aml axis coordinates.
  // fix them.
  dst_rect.x2--;
  dst_rect.y2--;

  char video_axis[256] = {};
  sprintf(video_axis, "%d %d %d %d", (int)dst_rect.x1, (int)dst_rect.y1, (int)dst_rect.x2, (int)dst_rect.y2);

  int screen_mode = CDisplaySettings::GetInstance().IsNonLinearStretched() ? 4 : 1;

  CSysfsPath("/sys/class/video/axis", video_axis);
  CSysfsPath("/sys/class/video/screen_mode", screen_mode);

  // we only get called once gui has changed to something
  // that would show video playback, so show it.
  ShowMainVideo(true);
}

void CAMLCodec::RefreshDecoderRate(const CAMLSession::Permit& permit)
{
  if (permit.IsRetirement() || permit.IsControl() || !m_session.Matches(permit, permit.Epoch()))
    return;
  std::lock_guard<std::mutex> lock(m_presentationMutex);
  if (!m_presentationActive)
    return;
  // video rate adjustment.
  unsigned int video_rate = GetDecoderVideoRate();
  if (video_rate > 0 && video_rate != am_private->video_rate)
  {
    CLog::Log(LOGDEBUG, "CAMLCodec::SetVideoRect: decoder fps has changed, video_rate adjusted from {:d} to {:d}", am_private->video_rate.load(std::memory_order_relaxed), video_rate);
    am_private->video_rate = video_rate;
  }

}

void CAMLCodec::SetVideoRate(int videoRate)
{
  if (am_private && videoRate > 0)
    am_private->video_rate.store(static_cast<unsigned int>(videoRate), std::memory_order_relaxed);
}

unsigned int CAMLCodec::GetDecoderVideoRate()
{
  // Both private callers hold m_presentationMutex and a counted session
  // permit (presentation or main control). Reset/close cannot mutate the codec
  // or poll device until those permits drain. Do not take pollSyncMutex here:
  // another session's PollFrame can hold it across a 50 ms device poll.
  if (!m_opened || !DVD_IsNormalSpeed(m_speed.load(std::memory_order_relaxed)) ||
      m_pollDevice < 0)
    return 0;

  struct vdec_info vi = {};
  if (m_dll->codec_get_vdec_info(&am_private->vcodec, &vi) != 0)
    return 0;

  // frame_dur is u32: a negative firmware result can arrive near UINT_MAX.
  // Invalid/unknown values leave the established stream rate untouched. Units
  // remain decoder frame ticks; interlaced hint conversion is done at open.
  if (vi.frame_dur < MIN_DECODER_VIDEO_RATE || vi.frame_dur > MAX_DECODER_VIDEO_RATE)
    return 0;
  return vi.frame_dur;
}

std::string CAMLCodec::GetHDRStaticMetadata()
{
  std::stringstream stream;
  std::string config_data;

  switch(am_private->video_format)
  {
    // add static HDR metadata for VP9 content
    case VFORMAT_VP9:
      if (m_hints.masteringMetadata)
      {
        // for more information, see CTA+861.3-A standard document
        static const double MAX_CHROMATICITY = 50000;
        static const double MAX_LUMINANCE = 10000;
        stream << "HDRStaticInfo:1";
        stream << ";mR.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mR.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[0][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mG.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[1][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mB.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->display_primaries[2][1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.x:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[0]) * MAX_CHROMATICITY + 0.5);
        stream << ";mW.y:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->white_point[1]) * MAX_CHROMATICITY + 0.5);
        stream << ";mMaxDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->max_luminance) * MAX_LUMINANCE + 0.5);
        stream << ";mMinDL:" << static_cast<int>(av_q2d(m_hints.masteringMetadata->min_luminance) * MAX_LUMINANCE + 0.5);
        if (m_hints.contentLightMetadata)
        {
          stream << ";mCLLPresent:1";
          stream << ";mMaxCLL:" << m_hints.contentLightMetadata->MaxCLL;
          stream << ";mMaxFALL:" << m_hints.contentLightMetadata->MaxFALL;
        }
        if (m_hints.colorTransferCharacteristic != AVCOL_TRC_UNSPECIFIED)
          stream << ";mTransfer:" << static_cast<int>(m_hints.colorTransferCharacteristic);
        config_data = stream.str();
      }
      break;
    case VFORMAT_AV1:
      stream << "av1_max_pic_w:" << m_hints.width;
      stream << ";av1_max_pic_h:" << m_hints.height;
      stream << ";";
      [[fallthrough]];
    case VFORMAT_H264:
      [[fallthrough]];
    case VFORMAT_H264_4K2K:
      config_data = stream.str();
      break;
    default:
      break;
  }
  if (!config_data.empty())
    CLog::Log(LOGDEBUG, "CAMLCodec::GetHDRStaticMetadata - Created the following config: {}", config_data);
  return config_data;
}
