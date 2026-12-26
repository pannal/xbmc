/*
 *  Copyright (C) 2011-2018 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "windowing/Resolution.h"
#include "utils/StreamDetails.h"

extern "C" {
#include <libavutil/pixfmt.h>
}

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>
namespace DETECTOR_PLAYBACK { struct Binding; }

enum AML_DEVICE_TYPE
{
  AML_DEVICE_TYPE_UNINIT   = -2,
  AML_DEVICE_TYPE_UNKNOWN  = -1,
  AML_DEVICE_TYPE_M1,
  AML_DEVICE_TYPE_M3,
  AML_DEVICE_TYPE_M6,
  AML_DEVICE_TYPE_M8,   // S802
  AML_DEVICE_TYPE_M8B,  // S805
  AML_DEVICE_TYPE_M8M2  // S812
};

enum AML_DISPLAY_AXIS_PARAM
{
  AML_DISPLAY_AXIS_PARAM_X = 0,
  AML_DISPLAY_AXIS_PARAM_Y,
  AML_DISPLAY_AXIS_PARAM_WIDTH,
  AML_DISPLAY_AXIS_PARAM_HEIGHT
};

enum AML_SUPPORT_H264_4K2K
{
  AML_SUPPORT_H264_4K2K_UNINIT = -1,
  AML_NO_H264_4K2K,
  AML_HAS_H264_4K2K,
  AML_HAS_H264_4K2K_SAME_PROFILE
};

enum DV_MODE : int
{
  DV_MODE_ON = 0,
  DV_MODE_ON_DEMAND,
  DV_MODE_OFF
};

enum DV_TYPE : int
{
  DV_TYPE_DISPLAY_LED = 0,
  DV_TYPE_PLAYER_LED_LLDV,
  DV_TYPE_PLAYER_LED_HDR,
  DV_TYPE_VS10_ONLY,
  DV_TYPE_PLAYER_LED_HDR2
};

enum DV_COLORIMETRY : int
{
  DV_COLORIMETRY_AMLOGIC = 0,
  DV_COLORIMETRY_BT2020NC,
  DV_COLORIMETRY_REMOVE
};

#define AML_GXBB    0x1F
#define AML_GXL     0x21
#define AML_GXM     0x22
#define AML_G12A    0x28
#define AML_G12B    0x29
#define AML_SM1     0x2B
#define AML_SC2     0x32

#define FLAG_FORCE_CVM          (unsigned int)(0x0001)
#define FLAG_FORCE_DOVI_LL      (unsigned int)(0x4000)
#define FLAG_FORCE_RGB_OUTPUT   (unsigned int)(0x8000)
#define FLAG_TOGGLE_FRAME       (unsigned int)(0x80000000)

#define DOLBY_VISION_LL_DISABLE (unsigned int)(0)
#define DOLBY_VISION_LL_YUV422  (unsigned int)(1)
#define DOLBY_VISION_LL_RGB444  (unsigned int)(2)

#define DOLBY_VISION_FOLLOW_SOURCE     (unsigned int)(1)
#define DOLBY_VISION_FORCE_OUTPUT_MODE (unsigned int)(2)

#define DOLBY_VISION_OUTPUT_MODE_IPT        (unsigned int)(0)
#define DOLBY_VISION_OUTPUT_MODE_IPT_TUNNEL (unsigned int)(1)
#define DOLBY_VISION_OUTPUT_MODE_HDR10      (unsigned int)(2)
#define DOLBY_VISION_OUTPUT_MODE_SDR10      (unsigned int)(3)
#define DOLBY_VISION_OUTPUT_MODE_SDR8       (unsigned int)(4)
#define DOLBY_VISION_OUTPUT_MODE_BYPASS     (unsigned int)(5)

int  aml_get_cpufamily_id();
bool aml_display_is_widescreen();
bool aml_display_support_hdr_pq();
bool aml_display_support_hdr_hlg();
bool aml_display_support_hdr10plus();
bool aml_display_support_dv();
bool aml_display_support_dv_ll();
bool aml_display_support_dv_std();
bool aml_display_support_3d();
bool aml_display_support_12bit(int force_cs = 0);
bool aml_support_hevc();
bool aml_support_hevc_4k2k();
bool aml_support_hevc_8k4k();
bool aml_support_hevc_10bit();
AML_SUPPORT_H264_4K2K aml_support_h264_4k2k();
bool aml_support_vp9();
bool aml_support_av1();
bool aml_support_dolby_vision();
// Cached native initialization result; never reads sysfs from settings callers.
bool aml_dv_new_backend_available();
// Cached at Setup: new backend available and the kernel has the SDR route node.
bool aml_dv_new_sdr_route_available();
// DV types the SDR route is offered for; the setting keeps its value when hidden.
bool aml_dv_sdr_new_backend_type_ok(int type);
bool aml_dv_graphics_stability_supported();
void aml_dv_apply_graphics_stability();
bool aml_dv_source_format_supported();
void aml_dv_apply_source_format();
// Enables automatic eligible routing; caller holds native Setup admission.
void aml_dv_enable_new_backend();
// CPU-only GUI accessors; bounded sampling belongs to the admitted AML decoder.
std::string aml_dv_backend_label();
std::string aml_dv_source_format_label();
std::string aml_dv_backend_available_label();
void aml_dv_backend_invalidate(const std::shared_ptr<const void>& session);
// Explicit speed-zero pause retains a fresh observation; resume requires sampling.
void aml_dv_backend_pause(const std::shared_ptr<const void>& session, bool paused);
uint64_t aml_dv_backend_epoch();
void aml_dv_backend_sample(const std::shared_ptr<const void>& session,
                           uint64_t baseline, int64_t& lastSample);
bool aml_dolby_vision_enabled();
std::string aml_dv_output_mode_to_string(unsigned int mode);
std::string aml_dv_mode_to_string(enum DV_MODE mode);
std::string aml_dv_type_to_string(enum DV_TYPE type);
void aml_dv_set_vs10_mode(unsigned int mode, StreamHdrType hdrType, bool hardwareDecoder);
void aml_dv_wait_video_off(int timeout);
int aml_blackout_policy(int new_blackout);
// colour_mode: the output mode to choose the HDMI colour for, when it is not mode.
unsigned int aml_dv_on(unsigned int mode, bool force_hdmi = false, int colour_mode = -1);
void aml_dv_off(bool skip_hdmi_update = false, bool restore_vs10_colour = false);
// Push the L5-related sysfs flags from current Kodi settings. Called from
// aml_dv_on() at playback start, and from CDolbyVisionAML::OnSettingChanged
// so per-folder override.ini writes that mutate L5 settings take effect mid-
// playback instead of waiting for the next aml_dv_on().
void aml_dv_apply_l5_sysfs();
// Diagnostic: snapshot full DV/HDMI/fb0 kernel state + Kodi cached state to
// debug log. Already called at every DV state transition (dv_on, dv_off,
// dv_open, dv_close, set_vs10_mode, xbmc_osd). Exposed so CVideoSyncAML can
// also trigger one when it detects a vsync ioctl stall — that captures
// post-transition drift the existing transition snapshots can't see.
void aml_dv_dump_state(const char* tag);
void aml_end_display_diagnostics_pump();

// Lightweight HDMI-TX link-state watchdog for the GUI/menu path. The richer
// aml_dv_dump_state() only fires on DV transitions, and the vsync-stall
// snapshot only runs while the RefClock playback thread is alive — so a sink
// that drops sync while sitting in the menus (no playback) leaves no trace in
// the log. Call this from the per-frame present hook: it self-throttles to
// ~1Hz and only logs when the link state changes (LOGWARNING on a degrade,
// LOGINFO otherwise) — quiet when stable, loud the moment the link drops.
enum class AMLHDMILinkSample
{
  SKIPPED,
  UNCHANGED,
  CHANGED
};
AMLHDMILinkSample aml_hdmi_link_probe(const char* ctx);

// Fresh result for one admitted native operation. Never cached or published globally:
// a new operation must read again, including after display replacement or wake.
struct AMLDVCapability
{
  enum class Status { UNAVAILABLE, UNSUPPORTED, INVALID, READY };
  Status status{Status::UNAVAILABLE};
  bool Valid() const { return status == Status::READY; }
  int dv_ver_i{0};
  int dv_len_i{0};
  int dv_max_v1_i{0};
  int dv_max_v2_i{0};
  int dv_rx_i{0};
  int dv_ry_i{0};
  int dv_gx_i{0};
  int dv_gy_i{0};
  int dv_bx_i{0};
  int dv_by_i{0};
  std::string dv_vsvdb_s;
  std::string edid_pnpid;
};
// Caller owns native admission. Pending work must not call this or reuse an old result.
AMLDVCapability aml_read_dv_cap();
unsigned int aml_dv_dolby_vision_mode();
// swDecoded: true when the caller is the software/GLES render path (no AML hardware
// video layer / VD1). Such streams cannot use VS10 conversion — see aml_dv_open().
// originalSourceHdrType is captured before bitstream metadata conversion. Its
// conservative default prevents callers without provenance selecting a new backend.
// startupBlackout opts a masked native-DV decoder into coordinated output startup.
void aml_dv_open(StreamHdrType hdrType, unsigned int bitDepth, AVColorPrimaries colorPrimaries = AVCOL_PRI_UNSPECIFIED, bool swDecoded = false, std::shared_ptr<const void> session = {}, StreamHdrType originalSourceHdrType = StreamHdrType::HDR_TYPE_NONE, bool startupBlackout = false);
// This playback's metadata is no longer the title's own: the driver goes on without
// what is for native DV only. No-op unless session is the one that is open.
void aml_dv_clear_source_native(const std::shared_ptr<const void>& session);
void aml_dv_close();
bool aml_dv_playback_active();
// Hold DV_MODE_ON_DEMAND's DV output across the decoder closes of a Blu-ray
// disc session's segment swaps; false releases it (DV off if no decoder is open).
void aml_dv_set_disc_hold(bool hold);
// A disc session's first DV engage, or a native-DV startup covered by blackout,
// deferred by aml_dv_open() until the mode set: called right before it (atModeSet),
// and after the resolution update as
// a fallback when no mode set happens. No-op when nothing is deferred.
void aml_dv_engage_deferred_disc(bool atModeSet, const std::shared_ptr<const void>& session = {});
// CPU-only eligibility snapshot. Effects revalidate the exact identity after admission.
void aml_dv_cancel_deferred_session(const std::shared_ptr<const void>& session);
bool aml_dv_deferred_disc_pending(const std::shared_ptr<const void>& session, bool staleOnly);
// CPU-only blackout gate. Completion requires successful DV programming and a
// display-ready renderer continuation; neither is physical HDMI acknowledgement.
bool aml_dv_output_transition_pending(const std::shared_ptr<const void>& session);
void aml_dv_complete_output_transition(const std::shared_ptr<const void>& session);
void aml_dv_begin_startup_output_transition(const std::shared_ptr<const void>& session,
                                          bool startupBlackout);
// Last resort, polled per GUI frame: engage a deferral no mode set took up.
void aml_dv_engage_stale_deferred_disc(const std::shared_ptr<const void>& session);
void aml_dv_set_osd_max(int max);
void aml_dv_set_osd_brightness(int nits);
void aml_dv_set_hdr10_osd_brightness(int nits);
int  aml_dv_sdr_boost_param();
void aml_dv_set_sdr_source_max_nits(int value);
void aml_dv_set_sdr_keep_ext(bool keep);
void aml_dv_set_sdr_new_backend(bool enable);
void aml_dv_set_target_min_lum(int value);
bool aml_is_dv_enable();
void aml_dv_display_trigger();
void aml_hdr10plus_vsif_hold(bool hold);
void aml_dv_display_auto_now();
void aml_dv_start();
// Restore the GUI IPT output mode after playback truly ended. All guard
// checks (DV_MODE_ON, dv enabled, NOT playback-active, not already IPT) run
// inside the DV-core critical section so the decision and the off->on cycle
// are atomic vs a concurrent aml_dv_open() — a queued restore that lost the
// race to a new playback no-ops instead of cycling over the live stream.
// Returns true when a restore cycle actually ran. reason = log tag.
bool aml_dv_restore_gui_ipt(const char* reason);
void aml_dv_wait_for_pipeline();
void aml_dv_set_subtitles(bool visible);
void aml_dv_set_xbmc_osd(bool playerDebugVisible);
void aml_set_disc_menu_visible(bool visible);
bool aml_dv_use_active_area();
int aml_dv_l5_subs_signal_mode();
// Geometry publication is separate from DV injection and bound to source lifetime.
std::shared_ptr<const void> aml_subtitle_active_area_source();
// Only FFmpeg demux stream indexes can be matched by the file scanner.
std::shared_ptr<const void> aml_subtitle_active_area_source(int streamIndex, int codec);
bool aml_subtitle_active_area_configure(int width, int height, bool nativeDV, bool allowProbe,
                                      const std::shared_ptr<const void>& expectedSource,
                                      double displayAspect = 0.0, bool usesAMLVideoPlane = false,
                                      bool nativeP81 = false,
                                      const std::shared_ptr<const void>& dvSession = {});
const char* aml_subtitle_active_area_decoder_status_path(int codec);
bool aml_subtitle_active_area_enable_decoder_live(const std::shared_ptr<const void>& expectedSource,
                                                 unsigned int token, bool frameL5,
                                                 bool liveFELWithL5Scan = false);
// The serialized software reset has retired the old decode call; its next
// output (including EOF) now belongs to a fresh route with the same geometry.
void aml_subtitle_active_area_reset(const std::shared_ptr<const void>& expectedSource);
// CPU-only cancellation; pure same-source seek/reset may retain accepted file geometry.
// restartProbe preserves a startup hold until the replacement route is admitted.
void aml_subtitle_active_area_invalidate(bool preserveGeometry = false, bool restartProbe = false);
bool aml_subtitle_native_dv();
// The default exposes only conservative geometry. Only subtitle placement may
// opt into the separate estimate; it is never evidence for native L5 or cropping.
bool aml_subtitle_detect_active_area_get(int width, int height, uint16_t& top,
    uint16_t& bottom, uint16_t& left, uint16_t& right, bool allowSubtitleEstimate = false,
    bool* preferLiveFEL = nullptr);
bool aml_dv_get_l5_override(uint16_t& top, uint16_t& bottom, uint16_t& left, uint16_t& right);
bool aml_dv_detect_active_area_enabled();
bool aml_dv_active_area_detection_requested();
bool aml_dv_l5_clamp_supported();
bool aml_dv_live_l5_clamp_eligible(const std::shared_ptr<const void>& session);
bool aml_dv_live_frame_l5_eligible(const std::shared_ptr<const void>& session);
// Invariant all-scene native detection may supersede authored L5. Manual wins.
bool aml_dv_detect_active_area_override_get(int width, int height, uint16_t& top,
    uint16_t& bottom, uint16_t& left, uint16_t& right);
bool aml_dv_detect_active_area_stable();
void aml_dv_detect_active_area_get(uint16_t& top, uint16_t& bottom, uint16_t& left, uint16_t& right);
// State 2 retains its legacy name/API value; it means variable or uncertain framing.
enum DvDetectState { DV_DETECT_FAILED = 0, DV_DETECT_SKIP_NON16X9 = 1,
                     DV_DETECT_SKIP_IMAX = 2, DV_DETECT_OK = 3,
                     DV_DETECT_SKIPPED = 4, DV_DETECT_INACTIVE = 5,
                     DV_DETECT_RUNNING = 6, DV_DETECT_TIMED_OUT = 7 };
int aml_dv_detect_active_area_state();
void aml_dv_detect_set_file(const std::string& path);
uint64_t aml_dv_detect_set_playback_file(const std::string& path, bool skip,
    std::shared_ptr<DETECTOR_PLAYBACK::Binding> binding = {});
void aml_detector_end_playback(uint64_t playback);
// Startup hold is selection-bound and independent of the DV-only status label.
void aml_subtitle_active_area_startup_begin(uint64_t pm4kStartupToken = 0);
// Bit 0: subtitle detection; bit 1: native DV L5 detection for this selection.
int aml_subtitle_active_area_startup_modes(const std::shared_ptr<const void>& expectedSource);
void aml_subtitle_active_area_startup_set_video_ready(const std::shared_ptr<const void>& expectedSource,
                                                    bool ready);
bool aml_subtitle_active_area_startup_external_pending(const std::shared_ptr<const void>& expectedSource);
// Requested waiting is distinct from the pause after initial video synchronization.
void aml_subtitle_active_area_startup_set_held(const std::shared_ptr<const void>& expectedSource,
                                             bool held);
// The callback only applies the player's buffering pause (no GUI/I/O/native
// admission). Eligibility and held publication share the source lock.
bool aml_subtitle_active_area_startup_try_hold(const std::shared_ptr<const void>& expectedSource,
                                             const std::function<void()>& pause);
bool aml_subtitle_active_area_startup_held(const std::shared_ptr<const void>& expectedSource);
// Resolve a route that cannot start a probe; a running scan keeps its hold.
void aml_subtitle_active_area_startup_admitted(const std::shared_ptr<const void>& expectedSource);
bool aml_subtitle_active_area_startup_pending(const std::shared_ptr<const void>& expectedSource);
bool aml_subtitle_active_area_startup_progress(const std::shared_ptr<const void>& expectedSource,
                                             int& completed, int& total);
void aml_subtitle_active_area_startup_complete(const std::shared_ptr<const void>& expectedSource);
void aml_dv_detect_active_area_start();
void aml_dv_detect_active_area_stop();
// True when coreelec.amlogic.dolbyvision.level5.override is set to ANY value
// (including "0,0,0,0" — a legitimate override meaning "treat the stream as
// having no bars / full active frame"). Empty / unparseable = inactive.
// Used to short-circuit the active-area detect path and to gate the kernel-
// side xbmc_force_l5_override flag.
bool aml_dv_l5_override_active();

// Push the L5 active-area override to the amdolby_vision kernel module so
// the TV sees the override values in the outgoing RPU. Writes the four
// xbmc_override_l5_* params plus the xbmc_force_l5_override flag (which
// makes the kernel substitute regardless of source RPU L5 state). Called
// from aml_dv_on() at playback start and from CDolbyVisionAML::OnSettingChanged
// when the override key changes mid-playback.
void aml_dv_apply_l5_override_sysfs();

// Stash the current stream's coded geometry + native-DV flag for the
// auto-letterbox L5 path (coreelec.amlogic.dolbyvision.l5.auto.letterbox).
// Called at codec Open(); pass nativeDV=false for non-DV streams to clear.
void aml_dv_set_active_area_geometry(int width, int height, bool nativeDV);

// True when the auto-letterbox L5 path is reacting to the current stream:
// native DV, L5 + auto-letterbox enabled, no manual L5 override set, and the
// coded frame is non-16:9 (cropped). Gates the kernel substitution master and
// feeds synthesised offsets into aml_dv_apply_l5_override_sysfs().
bool aml_dv_auto_letterbox_active();

// Fetch the synthesised auto-letterbox L5 offsets for the current stream.
// Returns false (outputs 0) when the path is not reacting (same gating as
// aml_dv_auto_letterbox_active()). For surfacing the values in player info.
bool aml_dv_auto_letterbox_get(uint16_t& top, uint16_t& bottom,
                               uint16_t& left, uint16_t& right);

// Plausibility watch for the auto-letterbox path. Some cropped encodes carry a
// source L5 that was authored against the uncropped frame, so it already is the
// crop; composing it additively with our synthesised gap would double the bars
// and crop real picture. Samples the per-frame source L5 for up to a minute and
// drops back to a replacing override when both channels are describing the same
// bars. Started from aml_dv_on(), stopped from aml_dv_off(); the verdict is
// cleared per stream by aml_dv_set_active_area_geometry().
void aml_dv_auto_letterbox_watch_start();
void aml_dv_auto_letterbox_watch_stop();
bool aml_dv_retire_background_work();

// False once the watch above has ruled out additive composition for the current
// stream, i.e. the auto-letterbox offsets replace source L5 instead of adding to
// it. Mirrors the kernel's xbmc_l5_override_additive flag; player info uses it
// to display what the sink actually receives.
bool aml_dv_auto_letterbox_additive();
enum DV_MODE aml_dv_mode();
enum DV_TYPE aml_dv_type();
unsigned int aml_vs10_by_setting(const std::string setting);
void aml_dv_send_md_levels();
void aml_dv_send_hdr10_data();
unsigned int aml_gui_dv_output_mode();
bool aml_hdr10_metadata_limits_supported();
void aml_apply_hdr10_metadata_limits();
// The kernel can refresh infoframes instead of a modeset when the HDMI timing is unchanged.
bool aml_seamless_mode_refresh_supported();
void aml_apply_seamless_mode_refresh();
// Values of SETTING_COREELEC_AMLOGIC_HDR10_SEAMLESS_SWITCHING.
enum HDR10_SEAMLESS_MODE
{
  HDR10_SEAMLESS_OFF = 0,
  // SDR is sent as BT.2020 so both directions can stay native. Other saved values are off.
  HDR10_SEAMLESS_ON = 1,
};
bool aml_hdr10_seamless_transitions_supported();
// The BT.2020 SDR output that seamless switching needs (am_vecm sdr_bt2020_out) is available.
bool aml_sdr_bt2020_out_supported();
void aml_apply_hdr10_seamless_transitions();
// Signal HDR10 before the first frame. The kernel keeps the screen black (and HDMI audio muted)
// for its legacy HDR entry hold, hdr_mute_frame frames, after the HDR10 video starts.
// Whether the stream's output stays plain HDR10, never DV, VS10 or HDR10+ to DV conversion.
bool aml_hdr10_prearm_plain_route(StreamHdrType hdrType);
// Seamless switching sends SDR as BT.2020 and the kernel has the pre-arm node.
bool aml_hdr10_prearm_enabled();
// Returns an ownership token (0: not armed) for aml_hdr10_prearm_cancel(token).
uint64_t aml_hdr10_prearm();
void aml_hdr10_prearm_cancel(uint64_t token);
// Unconditional cancel, e.g. when the setting is turned off.
void aml_hdr10_prearm_cancel();
void aml_dv_send_el_type();
void aml_dv_send_profile(int dvprofile);
void aml_set_chroma_loc_type(int type);
void set_vsvdb_payload_ver(enum DV_TYPE dv_type, int max_lum_nits_value, int source_max_pq,
                           const AMLDVCapability& cap);
void aml_dv_refresh_vsvdb_live();
void CalculateVSVDBPayload(const AMLDVCapability& cap);
void CalculateVSVDBPayload_2(const AMLDVCapability& cap);
void aml_dv_enable_fel();
void aml_hevc_nal_skip_policy(const int value);
void aml_set_transfer_pq(StreamHdrType hdrType, unsigned int bitDepth);
// The decision aml_set_transfer_pq made at the last decoder/renderer open.
// Unlike the graphic context's flag, a renderer flush does not clear it.
bool aml_transfer_pq_at_open();
// Whether the DV core was engaged when aml_set_transfer_pq last ran.
bool aml_dv_core_at_open();
bool aml_has_frac_rate_policy();
class CAMLVideoMute;
CAMLVideoMute& aml_video_mute_controller();
void aml_set_audio_passthrough(bool passthrough);
void aml_set_3d_video_mode(unsigned int mode, bool framepacking_support, int view_mode);
bool aml_mode_to_resolution(const char *mode, RESOLUTION_INFO *res);
bool aml_get_native_resolution(RESOLUTION_INFO *res);
bool aml_set_native_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name, const int stereo_mode, bool force_mode_switch);
bool aml_is_vesa_resolution(int width, int height);
bool aml_probe_resolutions(std::vector<RESOLUTION_INFO> &resolutions);
bool aml_set_display_resolution(const RESOLUTION_INFO &res, std::string framebuffer_name, bool force_mode_switch);
bool aml_display_mode_changing(const RESOLUTION_INFO &res);
void aml_handle_scale(const RESOLUTION_INFO &res);
// Playback properties used to decide whether to suspend the native GUI on kernel 4.9.
void aml_native_gui_set_video(bool above1080p, bool fel);
void aml_native_gui_set_vnc_viewers(bool connected);
bool aml_native_gui_needs_update(RESOLUTION res, bool fromGraphicsPump = false);
void aml_native_gui_prepare(RESOLUTION res);
void aml_native_gui_prepare_failed();
// inside the admitted display transaction, before the window is recreated
void aml_native_gui_commit();
bool aml_native_gui_size_changing();
// called by the GUI present path (main thread) to show the OSD again
void aml_native_gui_osd_present(bool swapped);
void aml_native_gui_playback_stopped();
void aml_handle_display_stereo_mode(const int stereo_mode);
void aml_enable_freeScale(const RESOLUTION_INFO &res);
void aml_disable_freeScale();
bool aml_set_framebuffer_resolution(const RESOLUTION_INFO& res, const std::string& framebuffer_name);
bool aml_set_framebuffer_resolution(unsigned int width,
                                    unsigned int height,
                                    const std::string& framebuffer_name);
bool aml_read_reg(const std::string &reg, uint32_t &reg_val);
bool aml_has_capability_ignore_alpha();
bool aml_set_reg_ignore_alpha();
bool aml_unset_reg_ignore_alpha();
// Reset label history/drop hold at actual AML decoder replacement.
void aml_video_fps_reset();
std::string aml_video_fps_info();
std::string aml_video_fps_drop();
unsigned int aml_dv_video_processor_mode();
void aml_toogle_video_freerun_mode();
void aml_set_audio_ddr_urgent(bool enable);
void aml_reset_audio_from_vs10_change();
void aml_reset_audio_from_player_open();
void aml_reset_audio_from_player_pause();
void aml_reset_audio_from_window_home();
void aml_reset_audio_from_play_from_beginning();
void aml_reset_audio_from_play_from_resume();
void aml_kodi_set_cd_cs(int cd_cs_type, unsigned int output_mode);
void aml_kodi_reset_cd_cs();
