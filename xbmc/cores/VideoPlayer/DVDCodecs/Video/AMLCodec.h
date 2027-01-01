/*
 *  Copyright (C) 2005-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "DVDVideoCodec.h"
#include "AMLSession.h"
#include "cores/VideoPlayer/DVDStreamInfo.h"
#include "cores/IPlayer.h"
#include "windowing/Resolution.h"
#include "rendering/RenderSystem.h"
#include "utils/AMLPeakMeter.h"
#include "utils/BitstreamConverter.h"
#include "utils/Geometry.h"

#include <array>
#include <utility>
#include <vector>
#include <memory>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

typedef struct am_private_t am_private_t;

class DllLibAmCodec;

class PosixFile;
typedef std::shared_ptr<PosixFile> PosixFilePtr;

class CProcessInfo;

struct vpp_pq_ctrl_s {
	unsigned int length;
	union {
		void *ptr;/*point to pq_ctrl_s*/
		long long ptr_length;
	};
};

struct pq_ctrl_s {
	unsigned char sharpness0_en;
	unsigned char sharpness1_en;
	unsigned char dnlp_en;
	unsigned char cm_en;
	unsigned char vadj1_en;
	unsigned char vd1_ctrst_en;
	unsigned char vadj2_en;
	unsigned char post_ctrst_en;
	unsigned char wb_en;
	unsigned char gamma_en;
	unsigned char lc_en;
	unsigned char black_ext_en;
	unsigned char chroma_cor_en;
	unsigned char reserved;
};

#define _VE_CM  'C'
#define AMVECM_IOC_S_PQ_CTRL  _IOW(_VE_CM, 0x69, struct vpp_pq_ctrl_s)
#define AMVECM_IOC_G_PQ_CTRL  _IOR(_VE_CM, 0x6a, struct vpp_pq_ctrl_s)

// The fields of the progressive Advanced Profile headers that decide which
// syntax elements a P picture carries. Follows the packets as they are fed.
struct AMLVc1Headers
{
  bool sequence = false; // usable: Advanced Profile, 4:2:0, not INTERLACE
  bool entry = false; // an entry point after that sequence header
  bool postproc = false;
  bool pulldown = false;
  bool tfcntr = false;
  bool finterp = false;
  bool panscan = false;
  bool extendedMv = false;
  bool vstransform = false;
  uint8_t hrdBuckets = 0;
  uint8_t dquant = 0;
  uint8_t quantizer = 0;
  unsigned int sequenceRows = 0; // macroblock rows
  unsigned int rows = 0;
};

class CAMLCodec
{
public:
  CAMLCodec(CProcessInfo& processInfo,
            CDVDStreamInfo& hints,
            StreamHdrType originalSourceHdrType,
            bool convertProfile7);
  virtual ~CAMLCodec();

  struct CaptureSource
  {
    std::shared_ptr<CAMLCodec> codec;
    uint64_t epoch{0};
    CAMLSession::Permit Acquire() const
    {
      std::lock_guard<std::mutex> lock(s_captureMutex);
      // The device reads the current global video output. A GUI callback may
      // have replaced it since the snapshot; never substitute the new session.
      if (!codec || s_captureCodec.lock() != codec)
        return {};
      auto permit = codec->AcquirePresentation(epoch);
      if (permit)
        return permit;
      return codec->AcquireMainControl(epoch, true);
    }
  };
  static CaptureSource GetCaptureSource();
  static void SetCaptureSource(const std::shared_ptr<CAMLCodec>& codec);

  bool          OpenDecoder();
  // Per-picture L1 (cb1) for an HDR10 stream converted to the static DV RPU.
  void          SetCb1(bool value) { m_cb1 = value; }
  // The caller retains captured owners until lifecycle completion. The prefix
  // runs once on the admitted close owner, before decoder/native teardown.
  bool          CloseDecoder(std::function<void()> beforeClose = {});
  // A reset without the video hold keeps the shown picture until the next one
  bool          Reset(bool holdVideo = true);
  bool          ReopenDecoder();
  bool          UsesDolbyVisionStream() const { return m_dvStreamMode; }
  bool          ContinueLifecycle();
  bool IsPresentationPermit(const CAMLSession::Permit& permit, uint64_t epoch) const
  {
    return m_session.Matches(permit, epoch);
  }
  bool          LifecycleFailed() const { return m_lifecycleFailed; }
  bool          LifecyclePending() const { return m_lifecycle != Lifecycle::NONE; }
  void          WaitForLifecycle();
  bool IsOperationInvalidated(uint64_t epoch) const { return m_session.IsInvalidated(epoch); }
  CAMLSession::DiagnosticSnapshot GetDiagnostics() const { return m_session.Diagnostics(); }
  uint64_t      GetOperationEpoch() const { return m_session.Epoch(); }
  CAMLSession::Permit AcquirePresentation(uint64_t epoch, bool retirement = false)
  {
    return m_session.Acquire(epoch, retirement);
  }
  CAMLSession::OwnerTransfer RequestPresentationOwner(std::thread::id owner)
  { return m_session.RequestOwner(owner); }
  bool AcceptPresentationOwner(const CAMLSession::OwnerTransfer& request, bool wait = false)
  { return m_session.AcceptOwner(request, wait); }
  bool CancelPresentationOwner(const CAMLSession::OwnerTransfer& request)
  { return m_session.CancelOwner(request); }
  CAMLSession::Permit AcquireMainControl(uint64_t epoch, bool wait = false)
  { return m_session.AcquireControl(epoch, wait); }
  void RetainProcessInfo(std::shared_ptr<const void> lifetime)
  { m_processInfoLifetime = std::move(lifetime); }
  void          Abort();

  // The title's own DV metadata was replaced with its converted HDR10+. Decode
  // thread only, before the first packet this applies to; holds until close.
  void          SetSourceConverted();
  bool          AddData(uint8_t *pData, size_t size, double dts, double pts,
                        bool allowInputPause = false);
  bool          HasPendingInput() const { return m_inputPending; }
  CDVDVideoCodec::VCReturn GetPicture(VideoPicture& videoPicture);

  void          SetSpeed(int speed);
  void SetPrerollTarget(double target) { m_prerollTarget = target; }
  // The drain timeout counts from the start of the drain
  void          SetDrain(bool drain){if (drain && !m_drain) m_tp_drain_start = std::chrono::system_clock::now(); m_drain = drain;};
  void          SetStreamEOF(bool eof){m_stream_eof = eof;};
  void          SetInputEnded();
  bool InputEnded() const
  {
    return m_inputEnded || m_stillFrameDrain.state == StillFrameDrain::State::FEL_WRITING;
  }
  void          SetVideoRect(const CRect &SrcRect, const CRect &DestRect, uint64_t generation, const CAMLSession::Permit& permit);
  void          SetVideoRate(int videoRate);
  void RefreshDecoderRate(const CAMLSession::Permit& permit);
  int           GetOMXPts() const { return static_cast<int>(m_cur_pts); }
  double        GetPts() const { return static_cast<double>(m_cur_pts); }
  uint32_t      GetBufferIndex() const { return m_bufferIndex; };
  static float  OMXPtsToSeconds(int omxpts);
  static int    OMXDurationToNs(int duration);
  int           GetAmlDuration() const;
  float         GetDataLevel() const;
  int           ReleaseFrame(const uint32_t index, uint64_t generation, const CAMLSession::Permit& permit, bool bDrop = false);
  uint64_t      GetPresentationGeneration();

  int           PollFrame(const CAMLSession::Permit& permit);

private:
  enum class Lifecycle { NONE, OPEN, RESET, REOPEN, CLOSE };
  bool BeginLifecycle(Lifecycle operation, std::function<void()> beforeClose = {});
  bool OpenDecoderInternal();
  void CloseDecoderInternal();
  void ResetInternal();
  void SetPollDevice(int device);
  static std::mutex s_captureMutex;
  static std::weak_ptr<CAMLCodec> s_captureCodec;
  std::shared_ptr<const void> m_processInfoLifetime;
  CAMLSession m_session;
  std::shared_ptr<const void> m_dvSession; // native lifecycle owner; copied under decoder admission
  uint64_t m_dvBackendEpoch{0};
  int64_t m_dvBackendSampleTime{0};
  bool m_dvBackendPaused{false};
  Lifecycle m_lifecycle{Lifecycle::NONE};
  CAMLSession::Request m_lifecycleRequest;
  std::shared_ptr<CAMLSession::NativeRequest> m_nativeLifecycleRequest;
  std::function<void()> m_beforeClose;
  bool m_lifecycleFailed{false};
  bool m_speedPending{false};
  bool m_inputPending{false}; // prepared packet retained across a user pause
  double m_prerollTarget{DVD_NOPTS_VALUE};
  int m_requestedSpeed{0};
  void SetSpeedInternal(int speed);

  void          ShowMainVideo(const bool show);
  // Hide video output across a decode (re)start (startup / seek flush) until the
  // applied replacement frame, or a decoded frame on explicitly unsupported
  // routes, masking the brief green flash.
  void          HoldVideo(bool hold);
  void          HandoffVideoHold();
  void          CheckVideoHold();
  void          VideoHoldDecoded();
  bool          VideoHoldDVReady(); // caller holds m_videoHoldMutex
  void          ReleaseVideoHoldLocked(const char* reason = "cancel");
  enum class VideoPresentationRoute
  {
    UNKNOWN,
    SUPPORTED,
    UNSUPPORTED,
  };
  struct VideoPresentation
  {
    uint64_t epoch = 0;
    uint64_t applied = 0;
    VideoPresentationRoute route = VideoPresentationRoute::UNKNOWN;
  };
  static bool   ReadVideoPresentation(VideoPresentation& state);
  // Whether the hold should engage for this stream: the master toggle above,
  // optionally narrowed to Dolby Vision streams (…restart.mute.dvonly). Gating
  // the hold also gates the seek-edge settle inside HoldVideo.
  bool          VideoRestartHoldWanted() const;
  bool          OpenAmlVideo(const CDVDStreamInfo &hints);
  void          CloseAmlVideo();
  std::string   GetVfmMap(const std::string &name);
  void          SetVfmMap(const std::string &name, const std::string &map);
  float         GetBufferLevel(int new_chunk, int &data_len, int &free_len);
  int           DequeueBuffer();
  bool DrainHevcStill(float bufferLevel);
  bool WriteHevcEnd(bool fel);
  void ClearVc1SkipSlots();
  void NoteVc1Input(int picture, double dts, double pts);
  unsigned int  GetDecoderVideoRate();
  std::string   GetHDRStaticMetadata();

  std::string   intToFourCCString(unsigned int value);
  std::string   GetDoViCodecFourCC(unsigned int codec_tag);
  void          SetProcessInfoVideoDetails();

  DllLibAmCodec   *m_dll;
  bool             m_opened;
  bool             m_dvStreamMode{false};
  bool             m_decoderNeedsClose{false};
  // Buffered frames can outlive CloseDecoder. Drain their presentation calls
  // before teardown, then reject them even if this codec is reopened by a reset.
  // Never hold this mutex across decoder/DV teardown or graphics-lock acquisition.
  std::mutex       m_presentationMutex;
  bool             m_presentationActive = false;
  uint64_t         m_presentationGeneration = 0;
  bool             m_drain = false;
  bool             m_stream_eof = false;
  // The decoder knows that no input follows until a reset
  bool             m_inputEnded = false;
  // The next reset blanks the video output (see HoldVideo)
  bool             m_resetHoldsVideo = true;
  // True between a codec_reset and the next AddData: nothing is drainable in
  // that state, see the m_drain branch in GetPicture.
  bool             m_no_data_since_reset = false;
  struct StillFrameDrain
  {
    static constexpr unsigned int FEL_EOS_SIZE = 16 * 1024;
    static constexpr unsigned int FEL_EOS_NAL_SIZE = 7;

    enum class State
    {
      IDLE,
      WRITING,
      FEL_WRITING,
      WAITING,
      DONE
    };
    State state = State::IDLE;
    bool pictureEmitted = false;
    unsigned int bytesWritten = 0;
    unsigned int attempts = 0;
    std::chrono::steady_clock::time_point deadline;

    bool OnlyFelPadding(int bytes) const
    {
      return state == State::DONE && bytesWritten == FEL_EOS_SIZE && bytes > 0 &&
             static_cast<unsigned int>(bytes) <= FEL_EOS_SIZE - FEL_EOS_NAL_SIZE;
    }
  };
  StillFrameDrain m_stillFrameDrain;
  // Green-flash mask state (coreelec.amlogic.video.restart.mute): the whole video
  // output is blanked (aml_video_mute, VENC black) across a decode (re)start until
  // an applied replacement frame, then released. Decoder and presenter overlap.
  std::mutex       m_videoHoldMutex;
  std::shared_ptr<const void> m_videoMuteOwner;
  bool             m_videoHoldActive = false;
  bool             m_videoHoldDVWaiting = false;
  uint64_t         m_videoHoldProviderEpoch = 0;
  uint64_t         m_videoHoldDecodedEpoch = 0;
  int              m_videoHoldTimeoutMs = 3000;
  std::chrono::steady_clock::time_point m_videoHoldStart;
  am_private_t    *am_private;

  std::atomic<int> m_speed; // Decoder speed writes overlap presentation rate queries.
  uint64_t         m_cur_pts;
  double m_felInputDts{DVD_NOPTS_VALUE};
  double m_felInputStartDts{DVD_NOPTS_VALUE};
  uint64_t         m_last_pts;
  uint64_t         m_prev_last_pts; // pts before m_last_pts (excursion detection)

  // Decoded frames queued between DequeueBuffer and GetPicture, handed over
  // in the order the decoder delivered them.
  struct DecodedFrame
  {
    uint64_t pts;
    uint32_t index;
    bool interlaced;
    AML_FRAME_L5::Bounds liveL5;
  };
  std::deque<DecodedFrame> m_reorderQueue;
  // Consecutive timeline-rebuild steps outside the true-reorder band; a run
  // long enough means the timeline really moved and the chain re-anchors.
  size_t m_repairExcursionRun = 0;
  // Pictures since the repaired VC-1 chain started or was reset (capped), see
  // GetPicture.
  uint32_t m_repairStartPictures = 0;
  // Progressive VC-1 skip lag check, see GetPicture: confirmations left,
  // whether a correction can still be reverted, and the pending half frame
  // (-1 back, +1 forward).
  uint32_t m_vc1SkipConfirm = 0;
  bool m_vc1SkipRevert = false;
  int8_t m_vc1SkipHalf = 0;
  // Consecutive startup pictures confirming a sustained forward shift before
  // re-basing the repaired chain, and the previous candidate's raw decoder PTS.
  uint32_t m_repairStartAnchorRun = 0;
  uint64_t m_repairStartAnchorPts = static_cast<uint64_t>(DVD_NOPTS_VALUE);
  // True after a startup re-anchor until EXCURSION_RUN_LIMIT in-band pictures
  // confirm it is permanent; if the decoder returns behind the chain sooner,
  // recovery advances monotonically in catch-up mode instead of snapping back.
  bool m_repairStartAnchored = false;
  bool m_repairCatchup = false;
  bool m_repairStartBehind = false;
  uint32_t m_repairStartVerifyRun = 0;
  // Replace the decoder's timestamps with a clean chain at the nominal rate
  // (coreelec.amlogic.vc1_repair_timestamps) - they are not trustworthy, see
  // OpenDecoder.
  bool m_repairTimestamps = false;
  bool m_vc1RestoreForceFrameint = false;
  int m_vc1PrevForceFrameint = 0;
  void RestoreVc1ForceFrameint() noexcept;
  bool m_vc1HasPts = false;
  bool m_vc1DtsOnly = false;
  uint64_t m_vc1DtsShifted = 0;
  uint32_t m_vc1DtsAlignFrames = 0;
  struct Vc1DtsLead
  {
    uint64_t lead = 0;
    uint32_t frame = 0;
  };
  std::array<Vc1DtsLead, 16> m_vc1DtsLeads{};
  uint32_t m_vc1DtsLeadCount = 0;
  uint32_t m_vc1DtsVerifyRemaining = 0;
  uint32_t m_vc1DtsVerifyFrames = 0;
  uint8_t m_vc1DtsRecoveryRemaining = 0;
  // VC-1 skipped frames (PTYPE 1111) fed to the decoder and not yet passed by
  // the output. amvdec_vc1 emits no picture for a skipped frame, so its slot
  // must be left empty in the rebuilt chain, and the chain steps over it
  // exactly. On interlaced streams (or once a field picture is seen) slots are
  // flagged `reordered` and only honoured where the decoder's own step
  // confirms them. Fed by AddData, consumed by GetPicture, hence the lock.
  // See NoteVc1Input and GetPicture.
  struct Vc1SkipSlot
  {
    uint64_t pts;
    uint64_t index; // input packet ordinal
    bool reordered;
    uint64_t inputTime;
  };
  std::mutex m_vc1SkipMutex;
  std::deque<Vc1SkipSlot> m_vc1SkipSlots;
  unsigned m_vc1DtsOutputs = 0;
  double m_repairFrameDuration = 0.0;
  double m_vc1DtsRemainder = 0.0;
  uint64_t m_vc1PendingAnchor = UINT64_MAX;
  uint64_t m_vc1InputIndex = 0;
  uint64_t m_vc1LastReorderIndex = UINT64_MAX;
  // INTERLACE from the Advanced Profile sequence header: -1 unknown (no skip
  // detection), 0 progressive, 1 interlaced (picture headers lead with FCM).
  int m_vc1Interlace = -1;
  void RestartVc1Headers(const CDVDStreamInfo& hints);
  bool ReplaceVc1Skip(const uint8_t* data, size_t size);
  AMLVc1Headers m_vc1Headers;
  bool m_vc1HaveReference = false; // an I picture was fed since the last reset
  std::vector<uint8_t> m_vc1CopyPicture; // stays valid while a write is pending
  bool m_keepMPEG2Progressive = false;
  // HDR10 measured scene peak: decoder double write saved/forced, its meter.
  std::string m_savedDoubleWrite;
  int64_t m_tonemapSampleTime{0};
  std::unique_ptr<CAMLPeakMeter> m_peakMeter;
  // cb1: decoder/kernel module params saved (path, value) and forced while open.
  bool m_cb1 = false;
  std::vector<std::pair<std::string, std::string>> m_cb1Saved;
  void Cb1Apply();
  void Cb1Restore();
  // Recently output (display-order) pts, for corrupt-splice detection: a pts
  // that steps backwards onto a value already output is a broken splice
  // (duplicate GOP / out-of-place keyframe), not a legal reorder.
  std::array<uint64_t, 8> m_outPtsRing{};
  size_t           m_outPtsRingPos = 0;
  size_t           m_outPtsRingCount = 0;
  uint32_t         m_bufferIndex;

  CRect            m_dst_rect;
  CRect            m_display_rect;

  int              m_view_mode = -1;
  RENDER_STEREO_MODE m_guiStereoMode = RENDER_STEREO_MODE_OFF;
  RENDER_STEREO_VIEW m_guiStereoView = RENDER_STEREO_VIEW_OFF;
  RESOLUTION       m_video_res = RES_INVALID;

  static const unsigned int STATE_PREFILLED  = 1;
  static const unsigned int STATE_HASPTS     = 2;

  unsigned int m_state;

  PosixFilePtr     m_amlVideoFile;
  std::string      m_defaultVfmMap;
  std::string      m_dvblpathVfmMap;

  static std::atomic_flag  m_pollSync;
  int m_pollDevice{-1};
  // Packets AddData still searches for an in-band SPS when the extradata held
  // none, so the chroma location is known before the decoder gets the stream.
  static constexpr int CHROMA_LOC_MAX_PACKETS = 32;
  std::atomic<int> m_chromaLocPackets{0};
  static double m_ttd;

  CDVDStreamInfo  &m_hints;         // Reference as values can change.
  StreamHdrType m_originalSourceHdrType; // From before bitstream conversion; HDR10 if that replaced the title's DV.
  CProcessInfo    &m_processInfo;
  CDataCacheCore  &m_dataCacheCore;

  int m_decoder_timeout;
  int m_decoder_drain_timeout;
  bool m_decoder_bypass_buffer_ready;
  float m_decoder_buffer;
  float m_decoder_stream_buffer;
  float m_decoder_minimum_buffer;
  float m_decoder_minimum_stream_buffer;

  std::chrono::time_point<std::chrono::system_clock> m_tp_last_frame;
  std::chrono::time_point<std::chrono::system_clock> m_tp_drain_start;
  std::chrono::time_point<std::chrono::system_clock> m_tp_input_ended;

  // Hard (non-EAGAIN) codec-write failure escalation, see AddData: the packet
  // is retried by the player, the decoder reset periodically, and only after a
  // bounded window is the packet given up so a permanently dead codec cannot
  // stall playback forever.
  bool             m_wrFailActive = false;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailStart;
  std::chrono::time_point<std::chrono::steady_clock> m_tpWrFailLastReset;

  bool            m_buffer_level_ready;
  float           m_minimum_buffer_level;
  // Input buffer level sampled by an admitted GetPicture(); GetDataLevel() never touches the device.
  std::atomic<float> m_dataLevel{0.0f};
  bool            m_dvOpened = false;
  std::atomic_bool m_abort{false};
};
