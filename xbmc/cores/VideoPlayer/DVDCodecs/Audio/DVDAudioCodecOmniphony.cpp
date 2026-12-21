/*
 *  Copyright (C) 2026-present Team CoreELEC (https://coreelec.org)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DVDAudioCodecOmniphony.h"

#include "DVDAudioCodecFFmpeg.h"
#include "DVDCodecs/DVDCodecs.h"
#include "DVDStreamInfo.h"
#include "OmniphonyConfig.h"
#include "OmniphonyPcmSource.h"
#include "ServiceBroker.h"
#include "cores/AudioEngine/Omniphony/OmniphonyCache.h"
#include "cores/AudioEngine/Omniphony/OmniphonyHrtf.h"
#include "cores/AudioEngine/Omniphony/OmniphonyRoom.h"
#include "cores/AudioEngine/Omniphony/OmniphonyTool.h"
#include "cores/AudioEngine/Utils/AEUtil.h"
#include "cores/VideoPlayer/Interface/DemuxPacket.h"
#include "cores/VideoPlayer/Process/ProcessInfo.h"
#include "dialogs/GUIDialogKaiToast.h"
#include "filesystem/Directory.h"
#include "filesystem/File.h"
#include "filesystem/SpecialProtocol.h"
#include "guilib/LocalizeStrings.h"
#include "settings/Settings.h"
#include "settings/SettingsComponent.h"
#include "threads/SystemClock.h"
#include "utils/StreamUtils.h"
#include "utils/StringUtils.h"
#include "utils/URIUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <signal.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{
constexpr uint8_t OP_OPEN = 1;
constexpr uint8_t OP_FEED = 2;
constexpr uint8_t OP_FLUSH = 3;
constexpr uint8_t OP_RESET = 4;
constexpr uint8_t OP_CLOSE = 5;

//! The helper writes this only after all drain output has crossed the pipe.
constexpr const char* OMNI_FLUSH_MARK = "flush";

//! A drain is bounded so a broken helper cannot park the audio thread at EOF.
constexpr unsigned int OMNI_FLUSH_TIMEOUT_MS = 5000;

constexpr size_t OMNI_HDR_LEN = 16;

/*!
 * \brief The helper's answer to OP_RESET, which is also the boundary in its
 * output between the timeline being left and the one being joined.
 *
 * The helper writes a packet's audio in full before it reads the next command,
 * so everything ahead of this status frame was rendered from where the film
 * used to be and everything behind it from where it now is, with no overlap -
 * it says so itself at the OP_RESET case. Matched by its text rather than by
 * its status code, which every successful command shares.
 */
constexpr const char* OMNI_RESET_MARK = "reset epoch=";

//! The helper renders to stereo; anything else means we misunderstood it.
constexpr unsigned int OMNI_OUT_CHANNELS = 2;

//! Longest stderr line kept whole. A longer one is logged in pieces rather
//! than buffered without bound.
constexpr size_t OMNI_DIAG_LINE_MAX = 4096;

//! Reads of the helper's stderr per pump pass, so a helper that writes a lot
//! of it cannot keep the pump away from its audio.
constexpr int OMNI_DIAG_READS_PER_PASS = 16;

//! Beyond this the helper is not keeping up and we stop queueing for it rather
//! than growing without bound.
constexpr size_t OMNI_MAX_PENDING = 4u << 20;

//! How long one wait inside AddData may take. Bounded because the audio thread
//! cannot service a flush or a seek while it is in here, and generous enough to
//! cover one access unit of the heaviest codec on a badly loaded box.
constexpr unsigned int OMNI_FEED_BUDGET_MS = 100;

//! One slice of that wait. Short enough that a helper which answers promptly is
//! never held back by the granularity.
constexpr int OMNI_PUMP_SLICE_MS = 20;

//! How long the pump thread sits in poll() with nothing to do. It only matters
//! when there is neither output to read nor input to write, so all it bounds is
//! how late a command queued by another thread starts being written.
constexpr int OMNI_PUMP_IDLE_MS = 20;

/*!
 * \brief How far ahead of the player the render is allowed to work.
 *
 * The reserve exists to cover the dips, and the dips are short. Sampling the
 * helper's own CPU once a second across twenty-one TrueHD titles puts the
 * render at 0.67 of a core in the median title and 0.72 at the ninetieth
 * percentile, so on nearly all of them the work has somewhere to go. Two are
 * the exception, sitting at or just past a whole core, and no size of reserve
 * helps those: a renderer with nothing left over has nothing to refill with.
 * Something over a second covers the dips with room to refill afterwards.
 * Larger would not cover more - a renderer that is short on average empties
 * any reserve eventually - and it would put more audio between a seek and what
 * is heard.
 *
 * Wherever there is that surplus, this limit is what stops the reserve
 * growing, on TrueHD as much as on Dolby Digital Plus. Of TrueHD that only
 * became true with the refill in GetData. One packet in per block out merely
 * matches the player's own rate, so it holds the reserve wherever it happens
 * to land instead of filling it - and where it landed on TrueHD was near empty
 * for the length of a film.
 *
 * Do not read the pump thread's own throughput as the render's cost. It sleeps
 * once the bank is full, so it reads about one times realtime whatever the
 * render is doing; that is what made an earlier draft of this comment quote a
 * figure of 0.65 that measured nothing.
 *
 * Feeding stops here rather than rendering: the helper is left with nothing
 * queued, so it idles instead of running on into audio nobody has asked for.
 */
constexpr unsigned int OMNI_BANK_MS = 1500;

/*!
 * \brief Input queued for a helper that has stopped taking it.
 *
 * The bank alone is not enough of a brake. Once it is full the helper stops
 * reading, and what the player keeps feeding piles up here instead - and
 * reaching OMNI_MAX_PENDING is fatal, it breaks the helper and drops the film
 * onto the software decoder. A tenth of that is where waiting starts, so the
 * fatal limit is never the one that arrives first.
 */
constexpr size_t OMNI_FEED_QUEUE_MAX = OMNI_MAX_PENDING / 10;

/*!
 * \brief The same limit, in time.
 *
 * Bytes alone say nothing about how long the queue lasts. OMNI_FEED_QUEUE_MAX
 * is over five seconds of 640 kbit/s E-AC3, as much or more of Dolby Digital,
 * and a small part of that of a lossless stream, and all of it is audio the
 * renderer works through ahead of anything asked of it later - the reserve
 * overshot to six seconds on such a stream while the player waited out a
 * refresh-rate change. The queue is there to keep the renderer busy while the
 * reserve refills, not to be a reserve of its own, so a second of it is
 * plenty; whichever limit is reached first applies. Only audio whose length
 * can be told counts here, so a stream that cannot be timed is held to the
 * byte limit as before.
 */
constexpr unsigned int OMNI_FEED_QUEUE_MS = 1000;

/*!
 * \brief Empty answers GetData may give between two served blocks.
 *
 * The ratio of input to output while the reserve is refilling: two empty
 * answers per block puts in twice what goes out. Also the bound on how long
 * the sink can be given nothing - see GetData.
 */
constexpr unsigned int OMNI_REFILL_YIELDS = 2;

/*!
 * \brief How far below OMNI_FEED_QUEUE_MAX and OMNI_FEED_QUEUE_MS counts as
 * "the helper has room".
 *
 * A quarter of the feed threshold, of both of them. Below it the helper is
 * close to running out of input and can absorb more; at or above it, it
 * already has a backlog and feeding harder would only wait in AwaitRoom.
 */
constexpr size_t OMNI_REFILL_ROOM_DIVISOR = 4;

/*!
 * \brief How far below OMNI_FEED_QUEUE_MAX and OMNI_FEED_QUEUE_MS counts as a
 * backlog the helper does not need adding to.
 *
 * Half the feed threshold, of both of them. At or above it GetData stops
 * asking for packets and lets the reserve go out at the sink's pace - see
 * there for why that, and not holding the reserve, is what a backlog calls for.
 *
 * Half rather than anything closer to the threshold because feeding starts
 * again from below it, and a packet fed from there has to land short of
 * AwaitRoom's wait. On the object path a packet is an access unit or a few,
 * kilobytes each. On the decoded path it is whatever one frame decodes to, as
 * float, and a long lossless frame is the most of that - 4096 samples of eight
 * channels is 128 KB and 85 ms - against the 205 KB and 500 ms left above the
 * mark. A frame larger still is held back by DrainStaging's own brake at the
 * threshold, which leaves at most one OMNI_PCM_WRITE_FRAMES chunk to wait for.
 */
constexpr size_t OMNI_BACKLOG_DIVISOR = 2;

/*!
 * \brief How often GetData reports the reserve to the debug log.
 *
 * Nothing outside this codec reads GetBufferSize, and the only other reading
 * is the one priming prints, so between the start of a film and its end the
 * reserve is otherwise invisible. What it is doing is the first question any
 * report of stuttering asks - see the line itself for what the two numbers
 * separate - and a second is slow enough to cost nothing against a stream that
 * asks for a block twelve hundred times in one.
 */
constexpr unsigned int OMNI_RESERVE_LOG_MS = 1000;

/*!
 * \brief Sample-frames of decoded PCM in one write to the helper.
 *
 * The object path's write size chooses itself - one access unit, whatever that
 * comes to. Decoded PCM has no such unit, so it needs a number, and this one is
 * about 21 ms: 48 KB at twelve channels, comfortably under the helper's 1 MiB
 * payload cap, and small enough that the feed budget is never spent inside a
 * single write.
 *
 * Chunks need not fall on a sample-frame boundary and after a header they do
 * not, since the header is fourteen bytes plus one per channel. The bridge
 * parses a byte stream and buffers whatever is left over, so a split anywhere
 * is the case it is built for.
 */
constexpr size_t OMNI_PCM_WRITE_FRAMES = 1024;

/*!
 * \brief The most the pump thread will hold before it stops reading the helper.
 *
 * Nothing should ever reach this: feeding stops at OMNI_BANK_MS, so the
 * helper runs out of work long before. It is here because the pump thread runs
 * whether or not anyone is collecting from it, and a codec that stopped
 * collecting - the player parked in the sink for several seconds is the case
 * that prompted all of this - must not be able to grow this without bound.
 *
 * A frame count rather than a duration, because the pump thread has no rate to
 * consult: it is the one part of this that runs before and beneath the codec's
 * choice. Ten seconds at 48 kHz and five at 96, both far past anything the
 * feed limits allow to be reached.
 */
constexpr size_t OMNI_PUMP_HOLD_FRAMES = static_cast<size_t>(OMNI_DEFAULT_RATE) * 10;

/*!
 * \brief Rendered audio to bank before letting the player have any.
 *
 * Half a second, because the sink is already holding some. ActiveAE reports
 * totalcache 0.800 and CVideoPlayerAudio starts the clock once it is about
 * three fifths full, so roughly half a second of audio is downstream of this
 * before a single frame is heard. Priming adds to that rather than replacing
 * it, and the two together are what covers the warm-up.
 *
 * It used to be a full second. Field logs across eighteen playbacks then
 * showed the bank reaching zero within the first four seconds of most of them
 * and playback continuing undisturbed, which is the sink doing its half of the
 * job - so the second half of that second was buying startup delay and not
 * much else.
 */
constexpr unsigned int OMNI_PRIME_MS = 500;

/*!
 * \brief The same, for a seek, where less is needed.
 *
 * Most of what a cold start pays for is one-off and survives a seek: the helper
 * process, the engine loaded into it, the HRIR set, the allocated buffers and
 * the pages behind them. orender_reset flushes decoder and renderer state and
 * keeps everything else, so a seek faces no warm-up. Banking a full second
 * again would put the whole cold-start delay on every scrub.
 *
 * What a seek does face is the passage it lands in, with nothing banked. It
 * throws the reserve away, and the reserve only comes back as fast as the
 * helper outruns the sink - which in a heavy passage it barely does. Across one
 * session every one of nine seeks restarted on 150 ms with the helper's queue
 * at its limit and then ran on about 5 ms for seconds; the two that landed
 * where the helper was running short stuttered until the next seek, while full
 * plays crossed the same passages with the reserve barely touched. Priming is
 * the one moment the helper banks ahead whatever its surplus, since the clock
 * is held until it is done, so it is where a seek gets its cushion. 250 ms is a
 * hundred more than that session had, for about a tenth of a second more
 * before playback resumes - priming 150 ms there took 157 to 204 ms.
 */
constexpr unsigned int OMNI_PRIME_MS_SEEK = 250;

//! The longest priming may hold playback. A helper that cannot fill the bank in
//! this long is not going to, and silence is worse than starting short.
constexpr unsigned int OMNI_PRIME_TIMEOUT_MS = 2500;

/*!
 * \brief The longest the helper has to answer a reset.
 *
 * Separate from the priming timeout, which it comes before: until the latest
 * reset is answered everything the helper renders belongs to the position
 * being left and is dropped, so the renderer cannot yet be judged on what it
 * produces. Timing priming from the seek instead is what made a seek behind a
 * full queue fall back to software decoding - the helper was busy, not broken,
 * and answered a tenth of a second after it had been given up on. Once the
 * answer is in, priming gets its full allowance. A helper that takes longer
 * than this to answer at all is stuck, and is treated as one.
 */
constexpr unsigned int OMNI_RESET_TIMEOUT_MS = 5000;

/*!
 * \brief The longest GetFormat waits for the engine to report its rate.
 *
 * Once per stream at most, and only where the answer matters - see SettleRate.
 * The report follows the first decoded frame, which is well inside this; the
 * bound is for an engine too old to make it at all.
 */
constexpr unsigned int OMNI_RATE_SETTLE_MS = 1000;

/*!
 * \brief How long the helper is given to build the engine and answer OPEN.
 *
 * Separate from the priming timeout above, and much longer, because it bounds
 * something else entirely: not how fast the renderer keeps up, but how long it
 * takes to exist. The engine builds its head model at the rate it is opened at,
 * and only 48 kHz is free - that is the rate the measured set is stored at, so
 * resampling it is skipped. Every other rate resamples 836 directions and
 * reconstructs each one's minimum phase, four transforms apiece. Measured on a
 * desktop: 215 ms at 48 kHz against 502 at 44.1, 841 at 96 and 1518 at 192; an
 * S922X is about five times slower again, which is the 1.1 s this takes there
 * at 48 kHz and several seconds at anything else.
 *
 * Charged against the priming budget - which is what happened before this
 * existed - the engine spent the whole of it being built, no audio was ever
 * rendered inside it, and every stream that was not 48 kHz fell back to
 * software decoding. Priming is armed after this returns, so what it measures
 * is the renderer keeping up, which is what it is for.
 *
 * Ten seconds is not a target, it is the point at which a helper that has
 * neither answered nor died is assumed hung. A stream pays this once, at open.
 */
constexpr unsigned int OMNI_OPEN_TIMEOUT_MS = 10000;

//! How often that wait looks for the acknowledgement. Short enough not to add
//! meaningfully to an open, long enough not to spin.
constexpr int OMNI_OPEN_POLL_MS = 50;

/*!
 * \brief How long a helper that has answered once may leave its input
 * waiting while it neither reads it nor writes anything back.
 *
 * A helper that dies is seen at once: its pipes close. One that has stopped
 * without leaving keeps them open - an engine aborting on a failed
 * allocation while the kernel writes out its memory takes tens of seconds
 * to go - and until it does, the queue grows, the sink runs dry and the
 * film plays on without sound. A working helper reads its input as it
 * comes and answers every feed; its slow work, a room or an HRTF grid, is
 * built beside the decode, not in it. The clock runs only while the helper
 * owes something - input is queued and there is room for its output - and
 * stops at the first byte either way. Ten seconds, the open's bound, is the
 * point at which it is taken for gone.
 */
constexpr unsigned int OMNI_STALL_TIMEOUT_MS = 10000;

/*!
 * \brief The helper's acknowledgement that the engine is built and the bridge
 * is loaded - "open codec=... rate=... engine=...", which it writes only after
 * orender_create has returned.
 *
 * Matched by text for the reason OMNI_RESET_MARK is: the status code is shared
 * with every other successful command. The helper's own failure messages for
 * this command begin "OPEN", capitalised, so they cannot be mistaken for it -
 * and they do not need to be, because a helper that refuses an open exits, and
 * the pipe closing is what ends the wait.
 */
constexpr const char* OMNI_OPEN_MARK = "open ";

/*!
 * \brief Level the render is asked for, in dB, before the downmix correction.
 *
 * Before the correction is the whole of the point: this is not the gain the
 * engine receives. WriteConfig subtracts OMNI_NORMALIZED_DOWNMIX_DB from it
 * whenever Kodi is normalising its own stereo fold, which is the default, so
 * -3 here reaches the renderer as -12.5 for a 5.1 film. Reading this number as
 * the render gain overstates it by 9.5 dB and makes the headroom look far worse
 * than it is - which is a mistake worth naming, because it has been made.
 *
 * Two channel-count terms move it further still, and in the other direction for
 * a narrow source: a stereo album gets neither the downmix match, there being no
 * downmix, nor the summing match a wide layout gets, so the same -3 reaches the
 * renderer as about +1.8. See WriteConfig, where both terms are derived. This
 * default is the number for 5.1, where both terms are zero by construction.
 *
 * Chosen to match that fold rather than to satisfy the limiter: what this
 * render has to sound like is Kodi's own downmix of the same film, at the same
 * loudness, so that turning the feature on is not also turning the volume up.
 *
 * The limiter below is the wrong thing to rely on, so the headroom is checked
 * rather than assumed. CAELimiter has no attack: the sample that exceeds full
 * scale is the sample the gain drops on, instantly, and it then holds 25ms and
 * releases over 100. A gain step that abrupt is broadband distortion, worst at
 * the top of the band. So it is meant to catch the rare transient, not to run
 * the level.
 *
 * Six Atmos streams rendered through this configuration at the gain this
 * default actually produces peaked at -5.27, -11.27, -9.04, -7.21, -6.49 and
 * +0.84 dBFS. Only the last goes over at all, on 0.006% of its samples - a
 * demo-disc torture clip, and the rare transient the limiter exists for. On
 * the device the limiter has not been seen to engage at this setting.
 *
 * Turning "maintain original volume" on removes the correction from both this
 * path and the matrix downmix together, so both sit 9.5 dB hotter and both are
 * likelier to reach their limiter. That is what the setting means, and the two
 * paths moving together is the reason to match the fold in the first place.
 *
 * Only the fallback for a settings component that is not there: the number
 * normally comes from the setting, whose default is the same.
 */
constexpr double OMNI_LEVEL_DB = -3.0;

//! The range the level setting declares - see settings.xml.
constexpr double OMNI_LEVEL_MIN_DB = -20.0;
constexpr double OMNI_LEVEL_MAX_DB = 10.0;

/*!
 * \brief The LFE's level in the headphones, in dB over the level a main
 * channel's bass reaches each ear with: the engine's binaural_lfe_gain_db.
 *
 * +10 dB by default, the engine's own: the LFE channel is mixed 10 dB down to
 * be played 10 dB up in its band, which a subwoofer's calibration adds on
 * loudspeakers and the engine adds itself over headphones, after a 120 Hz
 * low-pass. The setting moves it either way because it is the one level a
 * listener cannot compensate for anywhere else - there is no LFE speaker on a
 * pair of headphones to turn up, and the level control above moves the whole
 * render together.
 *
 * The range is the engine's, so whatever the slider says reaches the render
 * as it is. Half-decibel steps: the finer end of what is audible on this one
 * channel, and the slider can still be dragged to a particular value.
 *
 * Only the fallback for a settings component that is not there: the number
 * normally comes from the setting, whose default is the same.
 */
constexpr double OMNI_LFE_DB = 10.0;

//! The range the LFE setting declares - see settings.xml.
constexpr double OMNI_LFE_MIN_DB = -20.0;
constexpr double OMNI_LFE_MAX_DB = 15.0;

/*!
 * \brief The echo of a Custom Room against its direct sound: the engine's
 * brir_room_level_db.
 *
 * 0 dB by default, the engine's own: the room as it was measured. A room is
 * chosen for how it sounds, and rooms differ in how wet they are, so no
 * offset suits them all; 0 is the one level that is right for every room by
 * definition. A measured listening room is often wetter than the HRTF path's
 * own: the centre loudspeaker's direct sound is 4.4 dB over the rest of its
 * response in the IoSR room and 7.7 dB in BBC R&D's System G, against
 * 16.8 dB through the synthetic room, heard over headphones as dialogue
 * pushed back. The help suggests -6 dB for that, which brings those two to
 * 9.8 and 13.5 dB, near the synthetic room.
 *
 * The engine scales what each ear receives after its direct sound, above
 * 150 Hz only, when it loads the room: the direct sound and the room's bass
 * stay as measured, nothing is spent per sample, and a prepared room is not
 * prepared again for a new level. Whole-decibel steps over the engine's range.
 *
 * Only the fallback for a settings component that is not there: the number
 * normally comes from the setting, whose default is the same.
 */
constexpr double OMNI_ROOM_LEVEL_DB = 0.0;

//! The range the room echo setting declares - see settings.xml.
constexpr double OMNI_ROOM_LEVEL_MIN_DB = -30.0;
constexpr double OMNI_ROOM_LEVEL_MAX_DB = 6.0;

//! Defaults matching settings.xml, used only when the settings component is
//! not there to ask.
constexpr double OMNI_DISTANCE_M = 2.0;
constexpr double OMNI_DISTANCE_MIN_M = 1.0;
constexpr double OMNI_DISTANCE_MAX_M = 6.0;
constexpr int OMNI_REVERB_PERCENT = 10;

//! The room presets - see RoomFor. Order matches the options in settings.xml.
enum RoomPreset
{
  ROOM_OFF = 0,
  ROOM_SMALL = 1,
  ROOM_MEDIUM = 2,
  ROOM_LARGE = 3,
};

//! Shoebox dimensions in metres; a zero width means no room simulation.
struct Room
{
  double width;
  double depth;
  double height;
};

/*!
 * \brief The shoebox each preset stands for.
 *
 * Three rooms rather than a pair of dimension sliders, because what a listener
 * can judge is whether the space sounds right, not whether it is 4.2 m across.
 * Carried over unchanged from the in-process renderer, where they were tuned.
 */
const Room& RoomFor(int preset)
{
  static const Room rooms[] = {
      {0.0, 0.0, 0.0}, // off
      {3.0, 3.5, 2.4}, // small
      {4.0, 5.0, 2.7}, // medium
      {6.0, 8.0, 3.2}, // large
  };
  if (preset < ROOM_OFF || preset > ROOM_LARGE)
    preset = ROOM_MEDIUM;
  return rooms[preset];
}

void PutU32(uint8_t* p, uint32_t v)
{
  std::memcpy(p, &v, sizeof(v));
}

uint32_t GetU32(const uint8_t* p)
{
  uint32_t v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

int64_t GetI64(const uint8_t* p)
{
  int64_t v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

// Move a descriptor clear of the standard range so the dup2() that installs it
// as the helper's stdin or stdout cannot be asked to duplicate a descriptor onto
// itself: dup2(fd, fd) reports success but does nothing, and in particular does
// not clear FD_CLOEXEC, which would leave the helper execing with the stream we
// meant to give it already closed. Only reachable when Kodi itself was started
// with stdin or stdout closed, but it fails silently when it is.
bool MoveClearOfStdio(int& fd)
{
  while (fd >= 0 && fd <= STDERR_FILENO)
  {
    const int moved = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (moved < 0)
      return false;
    close(fd);
    fd = moved;
  }
  return true;
}

// How far the child sweeps when closing what it inherited. Read here, in the
// parent: between fork() and exec() in a process with other threads running,
// only async-signal-safe calls are allowed, and getrlimit is not one of them
// while close() is. The clamp bounds the sweep - it is one cheap syscall per
// descriptor and the ceiling is the only thing deciding how many.
int InheritedFdCeiling()
{
  constexpr rlim_t sweepLimit = 65536;
  struct rlimit lim;
  if (getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur != RLIM_INFINITY &&
      lim.rlim_cur > static_cast<rlim_t>(STDERR_FILENO + 1))
    return static_cast<int>(std::min<rlim_t>(lim.rlim_cur, sweepLimit));

  return 4096;
}

} // namespace

//==============================================================================
// CHelper
//==============================================================================

CDVDAudioCodecOmniphony::CHelper::CHelper() : CThread("OmniphonyPump")
{
}

CDVDAudioCodecOmniphony::CHelper::~CHelper()
{
  Stop();
}

bool CDVDAudioCodecOmniphony::CHelper::Start(const std::string& exe)
{
  int toChild[2];
  int fromChild[2];
  int errFromChild[2];
  // Close-on-exec from the moment they exist. Created without it these ends are
  // themselves inheritable, and setting the flag afterwards leaves a window in
  // which another thread's fork carries them off - this process forks from more
  // than one place.
  if (pipe2(toChild, O_CLOEXEC) != 0)
    return false;
  if (pipe2(fromChild, O_CLOEXEC) != 0)
  {
    close(toChild[0]);
    close(toChild[1]);
    return false;
  }
  // The helper's stderr, which is where the engine and its bridges report what
  // they could not decode. Inherited, it would reach Kodi's own stderr - the
  // journal on this image - and never kodi.log, where a listener asking why a
  // DTS:X stream lost its heights would look.
  if (pipe2(errFromChild, O_CLOEXEC) != 0)
  {
    close(toChild[0]);
    close(toChild[1]);
    close(fromChild[0]);
    close(fromChild[1]);
    return false;
  }

  // Only the three ends the child re-homes onto stdin, stdout and stderr need
  // this; the ends the parent keeps are never dup2()'d.
  if (!MoveClearOfStdio(toChild[0]) || !MoveClearOfStdio(fromChild[1]) ||
      !MoveClearOfStdio(errFromChild[1]))
  {
    close(toChild[0]);
    close(toChild[1]);
    close(fromChild[0]);
    close(fromChild[1]);
    close(errFromChild[0]);
    close(errFromChild[1]);
    return false;
  }

  const int fdCeiling = InheritedFdCeiling();

  const pid_t pid = fork();
  if (pid < 0)
  {
    close(toChild[0]);
    close(toChild[1]);
    close(fromChild[0]);
    close(fromChild[1]);
    close(errFromChild[0]);
    close(errFromChild[1]);
    return false;
  }

  if (pid == 0)
  {
    // dup2 clears FD_CLOEXEC on the descriptor it creates, so these three are
    // the only ones that survive the exec below.
    if (dup2(toChild[0], STDIN_FILENO) < 0 || dup2(fromChild[1], STDOUT_FILENO) < 0 ||
        dup2(errFromChild[1], STDERR_FILENO) < 0)
      _exit(127);

    // Everything else this process inherited goes here, the pipe originals
    // included. The helper decodes audio and speaks over stdin and stdout; it
    // has no use for the rest, and holding any of it does real damage. Kodi
    // opens the Amlogic video devices without close-on-exec, so a helper
    // launched mid-playback - which is what an audio stream change does - keeps
    // the running video decoder referenced. Kodi's own close then frees
    // nothing, the decoder it builds to replace it waits two seconds for a
    // resource the old one still owns, gives up with EBUSY, and every write to
    // the half-built replacement fails: video stops while audio plays on.
    // Sweeping the range is deliberate. Closing named devices instead would
    // mean naming them, and the numbers move between launches.
    for (int fd = STDERR_FILENO + 1; fd < fdCeiling; ++fd)
      close(fd);

    // A helper that inherited Kodi's SIGPIPE disposition would survive us
    // closing the pipe; restore the default so it dies with the read end.
    signal(SIGPIPE, SIG_DFL);
    execl(exe.c_str(), exe.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }

  close(toChild[0]);
  close(fromChild[1]);
  close(errFromChild[1]);
  m_pid = pid;
  m_in = toChild[1];
  m_out = fromChild[0];
  m_err = errFromChild[0];
  m_errLine.clear();
  fcntl(m_in, F_SETFL, O_NONBLOCK);
  fcntl(m_out, F_SETFL, O_NONBLOCK);
  fcntl(m_err, F_SETFL, O_NONBLOCK);

  // Last, so the loop cannot see a half-built helper. Everything it touches is
  // set above and nothing changes it again until Stop has joined the thread.
  Create();
  return true;
}

void CDVDAudioCodecOmniphony::CHelper::Reap()
{
  if (m_pid <= 0)
    return;

  // Give it a moment to leave on its own, then insist. Either way the child is
  // waited for, so nothing is left as a zombie.
  for (int i = 0; i < 50; ++i)
  {
    int status = 0;
    const pid_t r = waitpid(m_pid, &status, WNOHANG);
    if (r == m_pid || (r < 0 && errno == ECHILD))
    {
      m_pid = -1;
      return;
    }
    usleep(2000);
  }

  kill(m_pid, SIGKILL);
  int status = 0;
  waitpid(m_pid, &status, 0);
  m_pid = -1;
}

void CDVDAudioCodecOmniphony::CHelper::Stop()
{
  // Before the descriptors go: the loop polls them, and a closed descriptor is
  // reused by the next thing this process opens.
  StopThread(true);

  if (m_in >= 0)
  {
    // Closing our write end is what tells the helper to leave; it treats a
    // clean end of stdin as a shutdown rather than an error.
    close(m_in);
    m_in = -1;
  }
  Reap();
  if (m_out >= 0)
  {
    close(m_out);
    m_out = -1;
  }
  // After Reap, so whatever the helper said on its way out - a panic, the
  // reason it refused a stream - is already in the pipe and nothing can block.
  // The final drain closes the descriptor.
  if (m_err >= 0)
    DrainDiagnostics(true);
  m_queue.Clear();
  m_acc.clear();
  m_ready = Rendered{};
  m_readyFrames = 0;
}

bool CDVDAudioCodecOmniphony::CHelper::Send(uint8_t op, const void* payload, size_t len, double us)
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  return SendLocked(op, payload, len, us);
}

bool CDVDAudioCodecOmniphony::CHelper::SendLocked(uint8_t op,
                                                  const void* payload,
                                                  size_t len,
                                                  double us)
{
  if (m_broken || m_in < 0)
    return false;
  if (m_queue.Bytes() + OMNI_HDR_LEN + len > OMNI_MAX_PENDING)
  {
    m_broken = true;
    return false;
  }

  uint8_t hdr[OMNI_HDR_LEN] = {'O', 'M', 'N', 'C'};
  hdr[4] = op;
  hdr[5] = 0;
  hdr[6] = 0;
  hdr[7] = 0;
  PutU32(hdr + 8, static_cast<uint32_t>(len));
  PutU32(hdr + 12, 0);

  const auto kind = op == OP_FEED    ? COmniphonyCommandQueue::Kind::Audio
                    : op == OP_RESET ? COmniphonyCommandQueue::Kind::Reset
                                     : COmniphonyCommandQueue::Kind::Control;
  m_queue.Push(kind, hdr, OMNI_HDR_LEN, static_cast<const uint8_t*>(payload), len, us);

  // Counted here, where a reset is queued, rather than at the seek that caused
  // it: this is the only place that knows one actually went out. A reset the
  // caller asked for but that was refused above must not arm the drop, or
  // nothing would ever clear it - see ParseFrames.
  if (op == OP_RESET)
    ++m_resets;

  return true;
}

bool CDVDAudioCodecOmniphony::CHelper::ParseFrames()
{
  std::unique_lock<CCriticalSection> lock(m_lock);

  size_t off = 0;
  bool produced = false;
  while (m_acc.size() - off >= OMNI_HDR_LEN)
  {
    const uint8_t* h = m_acc.data() + off;
    if (std::memcmp(h, "OMNI", 4) == 0)
    {
      const uint32_t frames = GetU32(h + 4);
      const size_t bytes = static_cast<size_t>(frames) * OMNI_OUT_CHANNELS * sizeof(float);
      if (m_acc.size() - off < OMNI_HDR_LEN + bytes)
        break;
      // A block of no frames is the helper saying a packet decoded to nothing.
      // Queuing it would hand CVideoPlayerAudio a frame it divides by.
      if (frames)
      {
        const int64_t pts = GetI64(h + 8);

        // Stale exactly while a reset we sent has not been answered yet - see
        // m_resets. The boundary is a mark in the stream rather than anything
        // inferred from these timestamps, so a seek taken before the first
        // block, or a second one taken before the first has been answered, is
        // the same case as any other and needs no reasoning of its own.
        if (m_resets == 0)
        {
          // Copy rather than cast: a status payload carries an arbitrary byte
          // count, so the block after one starts wherever that count leaves it
          // and the samples need not be float-aligned. Reading them through a
          // float* would be undefined however well it happens to work here.
          const size_t oldSize = m_ready.pcm.size();
          m_ready.pcm.resize(oldSize + static_cast<size_t>(frames) * OMNI_OUT_CHANNELS);
          std::memcpy(m_ready.pcm.data() + oldSize, h + OMNI_HDR_LEN, bytes);
          m_ready.frames.push_back(frames);
          m_ready.enginePts.push_back(pts);
          m_readyFrames += frames;
          produced = true;
        }
      }
      off += OMNI_HDR_LEN + bytes;
    }
    else if (std::memcmp(h, "OMNS", 4) == 0)
    {
      const uint32_t len = GetU32(h + 8);
      if (m_acc.size() - off < OMNI_HDR_LEN + len)
        break;
      std::string message(reinterpret_cast<const char*>(h + OMNI_HDR_LEN), len);

      // Consume the boundary in the pump thread, before any new audio or
      // metadata is accepted. Reports before the last pending RESET describe
      // the discarded timeline just as surely as its audio blocks do.
      if (m_resets && StringUtils::StartsWith(message, OMNI_RESET_MARK))
        --m_resets;
      if (m_resets == 0 || !StringUtils::StartsWith(message, "stream "))
        m_messages.emplace_back(std::move(message));

      off += OMNI_HDR_LEN + len;
    }
    else
    {
      // A private protocol between our own processes: resynchronising here
      // would silently accept corruption, so this is fatal instead.
      m_broken = true;
      return false;
    }
  }

  if (off)
    m_acc.erase(m_acc.begin(), m_acc.begin() + off);
  if (produced)
    m_produced.Set();
  return true;
}

void CDVDAudioCodecOmniphony::CHelper::DrainDiagnostics(bool final)
{
  const auto logLine = [](std::string line)
  {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    // The level is read once, from the start of the line, and kept for every
    // piece of a line too long to log whole.
    const int level = OmniphonyHelperLogLevel(line);
    for (size_t at = 0; at < line.size(); at += OMNI_DIAG_LINE_MAX)
      CLog::Log(level, "CDVDAudioCodecOmniphony: helper stderr: {}",
                line.substr(at, OMNI_DIAG_LINE_MAX));
  };

  bool closed = false;
  for (int reads = 0; reads < OMNI_DIAG_READS_PER_PASS || final; ++reads)
  {
    char buf[4096];
    const ssize_t got = read(m_err, buf, sizeof(buf));
    if (got < 0 && errno == EINTR)
      continue;
    if (got <= 0)
    {
      // End of file is the helper having exited; stdout reports that too, and
      // is what marks the helper broken. Anything else but "nothing yet" is an
      // error on a pipe that cannot recover either.
      closed = got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK);
      break;
    }

    m_errLine.append(buf, static_cast<size_t>(got));
    size_t start = 0;
    for (size_t nl = m_errLine.find('\n'); nl != std::string::npos;
         nl = m_errLine.find('\n', start))
    {
      logLine(m_errLine.substr(start, nl - start));
      start = nl + 1;
    }
    m_errLine.erase(0, start);

    // An unterminated line is held only up to the limit; past it, what has
    // arrived is logged now and the rest follows as later pieces.
    if (m_errLine.size() > OMNI_DIAG_LINE_MAX)
    {
      const size_t whole = m_errLine.size() - m_errLine.size() % OMNI_DIAG_LINE_MAX;
      logLine(m_errLine.substr(0, whole));
      m_errLine.erase(0, whole);
    }
  }

  if (closed || final)
  {
    logLine(m_errLine);
    m_errLine.clear();
    close(m_err);
    m_err = -1;
  }
}

void CDVDAudioCodecOmniphony::CHelper::Process()
{
  // Since when the helper has owed something and done nothing about it - see
  // OMNI_STALL_TIMEOUT_MS - and whether it has answered at all yet.
  auto owedSince = std::chrono::steady_clock::now();
  bool answered = false;

  // Both directions every time round: the helper blocks on its own writes, so
  // pushing input without draining output is how this deadlocks.
  while (!m_bStop && !m_broken)
  {
    bool haveWork;
    bool room;
    {
      std::unique_lock<CCriticalSection> lock(m_lock);
      haveWork = m_in >= 0 && m_queue.Bytes() > 0;
      room = m_readyFrames < OMNI_PUMP_HOLD_FRAMES;
    }

    const auto now = std::chrono::steady_clock::now();
    if (!answered || !haveWork || !room)
      owedSince = now;
    else if (now - owedSince > std::chrono::milliseconds(OMNI_STALL_TIMEOUT_MS))
    {
      CLog::Log(LOGERROR,
                "CDVDAudioCodecOmniphony: the helper has neither read its input nor answered "
                "for {} s",
                OMNI_STALL_TIMEOUT_MS / 1000);
      m_broken = true;
      break;
    }

    struct pollfd fds[3];
    int n = 0;

    // Read whenever there is anything, unlike stdout below. Diagnostics are
    // never backpressure: a helper blocked on a full stderr pipe would stop
    // decoding for a reason nobody could see.
    int errIdx = -1;
    if (m_err >= 0)
    {
      errIdx = n;
      fds[n].fd = m_err;
      fds[n].events = POLLIN;
      fds[n].revents = 0;
      n++;
    }

    // Not reading is how the helper is told to stop: its pipe fills, its write
    // blocks, and it stops decoding until there is somewhere to put the result.
    int outIdx = -1;
    if (room)
    {
      outIdx = n;
      fds[n].fd = m_out;
      fds[n].events = POLLIN;
      fds[n].revents = 0;
      n++;
    }

    int inIdx = -1;
    if (haveWork)
    {
      inIdx = n;
      fds[n].fd = m_in;
      fds[n].events = POLLOUT;
      fds[n].revents = 0;
      n++;
    }

    if (n == 0)
    {
      // Nothing to wait on at all - the hold is full and there is nothing to
      // send. Sleep the same slice poll would have.
      CThread::Sleep(std::chrono::milliseconds(OMNI_PUMP_IDLE_MS));
      continue;
    }

    const int rc = poll(fds, n, OMNI_PUMP_IDLE_MS);
    if (rc < 0)
    {
      if (errno == EINTR)
        continue;
      m_broken = true;
      break;
    }
    if (rc == 0)
      continue;

    if (errIdx >= 0 && (fds[errIdx].revents & (POLLIN | POLLHUP | POLLERR)))
      DrainDiagnostics(false);

    if (outIdx >= 0 && (fds[outIdx].revents & POLLIN))
    {
      uint8_t buf[65536];
      const ssize_t got = read(m_out, buf, sizeof(buf));
      if (got > 0)
      {
        answered = true;
        owedSince = std::chrono::steady_clock::now();
        m_acc.insert(m_acc.end(), buf, buf + got);
        if (!ParseFrames())
          break;
      }
      else if (got == 0)
      {
        m_broken = true; // the helper closed stdout: it has gone
        break;
      }
      else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
      {
        m_broken = true;
        break;
      }
    }
    else if (outIdx >= 0 && (fds[outIdx].revents & (POLLHUP | POLLERR)))
    {
      m_broken = true;
      break;
    }

    if (inIdx >= 0 && (fds[inIdx].revents & POLLOUT))
    {
      std::unique_lock<CCriticalSection> lock(m_lock);
      const ssize_t put = write(m_in, m_queue.Data(), m_queue.Bytes());
      if (put > 0)
      {
        m_queue.Written(static_cast<size_t>(put));
        owedSince = std::chrono::steady_clock::now();
      }
      else if (put < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
      {
        m_broken = true;
        break;
      }
    }
    else if (inIdx >= 0 && (fds[inIdx].revents & (POLLHUP | POLLERR)))
    {
      m_broken = true;
      break;
    }
  }

  // Whoever is waiting on a block is waiting for one that is never coming.
  if (m_broken)
    m_produced.Set();
}

bool CDVDAudioCodecOmniphony::CHelper::Collect(Rendered& out, int timeoutMs)
{
  if (timeoutMs > 0)
  {
    bool wait;
    {
      std::unique_lock<CCriticalSection> lock(m_lock);
      wait = m_ready.frames.empty() && !m_broken;
    }
    if (wait)
      m_produced.Wait(std::chrono::milliseconds(timeoutMs));
  }

  std::unique_lock<CCriticalSection> lock(m_lock);
  if (!m_ready.frames.empty())
  {
    out.pcm.insert(out.pcm.end(), m_ready.pcm.begin(), m_ready.pcm.end());
    out.frames.insert(out.frames.end(), m_ready.frames.begin(), m_ready.frames.end());
    out.enginePts.insert(out.enginePts.end(), m_ready.enginePts.begin(), m_ready.enginePts.end());
    // Emptied, not replaced: this happens several times a second and the
    // storage it has grown into is exactly the storage it needs next time.
    m_ready.pcm.clear();
    m_ready.frames.clear();
    m_ready.enginePts.clear();
    m_readyFrames = 0;
  }
  return !m_broken;
}

size_t CDVDAudioCodecOmniphony::CHelper::Queued()
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  return m_queue.Bytes();
}

double CDVDAudioCodecOmniphony::CHelper::QueuedUs()
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  return m_queue.Us();
}

bool CDVDAudioCodecOmniphony::CHelper::ResetPending()
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  return m_resets > 0;
}

unsigned int CDVDAudioCodecOmniphony::CHelper::ReportedRate()
{
  // Read the way AddData reads it, from the same status line.
  std::unique_lock<CCriticalSection> lock(m_lock);
  for (auto msg = m_messages.rbegin(); msg != m_messages.rend(); ++msg)
  {
    const size_t rateAt = msg->find("rate=");
    if (msg->find("objects=") != std::string::npos && rateAt != std::string::npos)
      return static_cast<unsigned int>(std::atoi(msg->c_str() + rateAt + 5));
  }
  return 0;
}

bool CDVDAudioCodecOmniphony::CHelper::Resync()
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  m_ready.pcm.clear();
  m_ready.frames.clear();
  m_ready.enginePts.clear();
  m_readyFrames = 0;
  m_messages.clear();

  /*
   * The queue and the arming happen here, under the lock that just emptied the
   * bank, because the three are one operation and the pump thread is running.
   *
   * Sent separately - clear, drop the lock, then queue - there is a window in
   * between where the bank is empty and m_resets is still zero, and the pump
   * takes that lock every time it parses. A block arriving in that window is
   * from the old position, is accepted because nothing is armed yet, and is
   * still queued when the seek completes: the listener hears a fragment of
   * where they just left. Small window, ordinary occurrence - the pump runs
   * continuously and the caller does several things between the two.
   *
   * The audio still waiting to be written goes too, before the reset joins the
   * queue rather than after it. The helper answers a reset only once it has
   * decoded and rendered everything queued ahead of it, and all of that would
   * be dropped on arrival here. Behind a full queue that was seconds: a
   * 640 kbit/s E-AC3 stream fills OMNI_FEED_QUEUE_MAX with five of them, which
   * an S922X took 2.6s to render - longer than priming waits - so a seek taken
   * while it was full fell back to software decoding with the renderer working
   * flat out on audio nobody would hear. A reset still unsent is superseded by
   * this one, and was counted when it was queued, so it is uncounted here.
   */
  m_resets -= m_queue.DropStale();
  return SendLocked(OP_RESET, nullptr, 0);
}

std::vector<std::string> CDVDAudioCodecOmniphony::CHelper::TakeMessages()
{
  std::unique_lock<CCriticalSection> lock(m_lock);
  std::vector<std::string> taken;
  taken.swap(m_messages);
  return taken;
}

//==============================================================================
// CDVDAudioCodecOmniphony
//==============================================================================

CDVDAudioCodecOmniphony::CDVDAudioCodecOmniphony(CProcessInfo& processInfo)
  : CDVDAudioCodec(processInfo), m_processInfo(processInfo)
{
}

CDVDAudioCodecOmniphony::~CDVDAudioCodecOmniphony()
{
  Dispose();
}

std::string CDVDAudioCodecOmniphony::HelperPath()
{
  return CSpecialProtocol::TranslatePath("special://xbmcbin/omniphony/omniphony-helper");
}

std::string CDVDAudioCodecOmniphony::LayoutPath()
{
  // Twelve spatialized positions. Only consulted in cascaded mode - direct
  // convolves the objects themselves and never looks at a layout, which is why
  // its cost was identical across two different layouts when measured.
  return CSpecialProtocol::TranslatePath("special://xbmcbin/omniphony/cascade-12.yaml");
}

std::string CDVDAudioCodecOmniphony::ConfigPath()
{
  // Beside the cache of HRTF sets and rooms, in the directory this feature
  // already owns. It once sat in special://temp, which put a YAML file next to kodi.log
  // and had at least one person read it as a log; the folder name says whose
  // it is.
  //
  // Kodi's own and not a file to edit: it is made whole from the settings
  // every time a stream opens, and written only when that makes it differ -
  // the settings rarely change between films, and this is the box's flash.
  // The file a listener edits is config.yaml beside it, which nothing here
  // writes; the two are merged into a third beside them, effective.yaml - see
  // ListenerOverride.
  return CSpecialProtocol::TranslatePath("special://profile/omniphony/render.yaml");
}

std::string CDVDAudioCodecOmniphony::EffectivePath()
{
  // Kodi's too, and not a file to edit either: render.yaml with the
  // listener's config.yaml over it, written only when what it says changes
  // and there only while it is what plays.
  return CSpecialProtocol::TranslatePath("special://profile/omniphony/effective.yaml");
}

namespace
{
/*!
 * \brief Show one of this codec's notifications.
 *
 * Led in, because the skin scrolls a long line from the moment the toast
 * appears, while it is still sliding into view: the first few characters
 * of the text itself would be gone before anyone could read them. Kept
 * short for the same reason - the toast stays until the line has scrolled.
 */
void Notify(CGUIDialogKaiToast::eMessageType type, int caption, const std::string& text)
{
  CGUIDialogKaiToast::QueueNotification(type, g_localizeStrings.Get(caption), ">>>>>> " + text);
}

//! Write \p text to \p path unless it already says exactly that: most opens
//! write what the last one did, and this is the box's flash.
bool WriteIfChanged(const std::string& path, const std::string& text)
{
  if (FILE* f = fopen(path.c_str(), "rb"))
  {
    std::string was(text.size() + 1, '\0');
    const size_t got = fread(was.data(), 1, was.size(), f);
    fclose(f);
    if (got == text.size() && was.compare(0, got, text) == 0)
      return true;
  }

  FILE* f = fopen(path.c_str(), "wb");
  if (!f)
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: cannot write {}", path);
    return false;
  }
  const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
  return fclose(f) == 0 && ok;
}

//! A local file's whole text, when it is no larger than \p max.
bool ReadSmallFile(const std::string& path, size_t max, std::string& text, std::string& why)
{
  FILE* f = fopen(path.c_str(), "rb");
  if (!f)
  {
    why = "cannot read " + path + ": " + std::strerror(errno);
    return false;
  }
  text.assign(max + 1, '\0');
  const size_t got = fread(text.data(), 1, text.size(), f);
  fclose(f);
  if (got > max)
  {
    why = "config.yaml is larger than the " + std::to_string(max) + " bytes read";
    return false;
  }
  text.resize(got);
  return true;
}
} // namespace

std::string OmniphonyYamlQuote(const std::string& value)
{
  std::string quoted = value;
  StringUtils::Replace(quoted, "'", "''");
  return "'" + quoted + "'";
}

std::string OmniphonyRenderYaml(const OmniphonyRenderChoices& choices,
                                const std::string& bridge,
                                double levelDb)
{
  // Paths single-quoted: a file name can hold anything a double-quoted
  // scalar would read as an escape - see OmniphonyYamlQuote.
  std::string yaml = "render:\n";
  yaml += "  bridge_path: " + OmniphonyYamlQuote(bridge) + "\n";
  yaml += "  master_gain: " + StringUtils::Format("{:.2f}", levelDb) + "\n";
  // The LFE's level in the headphones, over a main channel's bass: the
  // engine low-passes the LFE at 120 Hz and plays it this much above the
  // mains in each ear, through a room's LFE loudspeakers too - see
  // OMNI_LFE_DB. Written at the engine's default as well, so the file states
  // the level outright instead of leaning on the engine's default matching
  // ours.
  yaml += "  binaural_lfe_gain_db: " + StringUtils::Format("{:.1f}", choices.lfeDb) + "\n";
  // No placement section. With none, the engine places every family's fixed
  // channels on the sphere when the output is headphones - the only output
  // this codec renders - and routes LFE and LFE2 direct, as the LFE: a
  // channel with no bed entry keeps the engine's own choice, which for those
  // two labels is not to spatialize. An entry would only restate that, and
  // one without `spatialize: false` would pan the LFE like a main channel.
  // Writing the legacy virtual_bed key instead would migrate to generic
  // Manual and override the sphere.
  // Deliberately off: it is a one-way reduction of the master gain that never
  // comes back, so one loud transient would quieten everything after it. The
  // limiter in GetData does this job instead, and releases.
  yaml += "  auto_gain: false\n";
  // Where objects are panned onto loudspeakers - cascaded, and a room's
  // measured ones: VBAP that also weighs how far inside the loudspeakers an
  // object sits, so an object crossing the room moves through it rather than
  // jumping across. The direct path places each object itself and does not
  // read it. The gain ramps are left to the engine, whose default is per
  // sample.
  yaml += "  render_backend: volumetric\n";
  yaml += "  binaural:\n";
  yaml += "    output_mode: binaural\n";
  if (choices.cascade)
    yaml += "    mode: cascaded\n";
  // An object's position is a point of the room cube, whose front corners
  // are where L and R stand. Read straight off the cube, an object there is
  // heard at 45 degrees while the L and R channels beside it are at 30, and a
  // top corner 35 degrees up where the top speakers are at 45; on the
  // listener's sphere each such place is heard where its speaker stands, as
  // Cascade and a room already hear them. The engine reads it on the direct
  // path only, so it is written whatever the mode.
  yaml += "    sphere_coordinates: true\n";
  // A room renders in place of the head model, on its own loudspeakers -
  // what it was measured with is in the measurement. The prepared file is
  // what makes that so from the start: the engine reads its loudspeakers when
  // it is built, and names no layout of its own for the stream. Everything
  // below still applies while the room loads, and if it cannot be read: the
  // engine renders the same loudspeakers through the embedded set meanwhile,
  // and the synthetic room and the rest are that set's.
  if (!choices.room.empty())
  {
    yaml += "    hrir_source: brir\n";
    yaml += "    brir_sofa_path: " + OmniphonyYamlQuote(choices.room) + "\n";
  }
  else if (!choices.hrtf.empty())
  {
    yaml += "    hrir_source: sofa\n";
    yaml += "    hrtf_sofa_path: " + OmniphonyYamlQuote(choices.hrtf) + "\n";
    // The set's finished grids, one per stream rate ({khz}), with the
    // equalisation written below: the 48 kHz one built when the set was
    // chosen, any other by the first stream at its rate.
    if (!choices.hrtfGrid.empty())
    {
      yaml += "    hrtf_grid_cache:\n";
      yaml += "      path: " + OmniphonyYamlQuote(choices.hrtfGrid) + "\n";
      yaml += "      diffuse_field_eq: true\n";
    }
  }
  else
  {
    yaml += "    hrir_source: saf\n";
  }
  // The embedded set's finished grids, one per stream rate ({khz}), with the
  // equalisation written below. Every response starts on that set: the set
  // itself, a room's direct path while the room loads, a listener's set
  // while its own grid is built. The engine builds that grid before the
  // first block; read from here, it takes milliseconds rather than hundreds.
  if (!choices.kemarGrid.empty())
  {
    yaml += "    kemar_grid_cache:\n";
    yaml += "      path: " + OmniphonyYamlQuote(choices.kemarGrid) + "\n";
    yaml += "      diffuse_field_eq: true\n";
  }
  // The room's echo against its direct sound - see OMNI_ROOM_LEVEL_DB. Only
  // with the room chosen here, like everything else of a room: one named in
  // the listener's config.yaml plays at the level that file gives, or as
  // measured.
  if (!choices.room.empty())
    yaml += "    brir_room_level_db: " + StringUtils::Format("{:.1f}", choices.roomLevelDb) + "\n";
  yaml += "    unit_scale_m: " + StringUtils::Format("{:.2f}", choices.distanceM) + "\n";
  // Not exposed: the head model and the wall absorption are not things a
  // listener can judge by ear in isolation, and the tuned values are better
  // than a guess. The same reasoning the in-process renderer used.
  yaml += "    head_radius_m: 0.0875\n";
  yaml += "    air_absorption: true\n";
  // A measured set carries the colouration of the head it was measured on -
  // the engine puts the embedded KEMAR's own diffuse-field response at 9 dB
  // between 300 Hz and 12 kHz. A loudspeaker listener's ears imprint that on
  // everything and the brain discounts it; on headphones it is heard on top of
  // the listener's own, as timbre rather than as space. Dividing the set by
  // that response is the standard remedy, and the engine leaves it off only
  // because it cannot know it is feeding headphones. This path always is.
  //
  // Free, and safe for the level: the filter is folded into every kernel at
  // build time rather than run per sample, both ears get the same one so every
  // interaural difference survives intact, and it is applied before the set is
  // level-normalised - so the loudness the binaural level setting is matched
  // against does not move.
  yaml += "    diffuse_field_eq: true\n";

  const Room& r = RoomFor(choices.roomPreset);
  if (r.width <= 0.0)
  {
    yaml += "    reflections:\n";
    yaml += "      enabled: false\n";
  }
  else
  {
    yaml += "    reflections:\n";
    yaml += "      enabled: true\n";
    yaml += "      room_width_m: " + StringUtils::Format("{:.2f}", r.width) + "\n";
    yaml += "      room_depth_m: " + StringUtils::Format("{:.2f}", r.depth) + "\n";
    yaml += "      room_height_m: " + StringUtils::Format("{:.2f}", r.height) + "\n";
    yaml += "      level: 0.5\n";
  }

  // Reverb is the tail, reflections are the room; the tail without the room
  // sounds like an effect rather than a place, so it follows the room away.
  if (choices.reverbPercent <= 0 || r.width <= 0.0)
  {
    yaml += "    reverb:\n";
    yaml += "      enabled: false\n";
  }
  else
  {
    yaml += "    reverb:\n";
    yaml += "      enabled: true\n";
    yaml += "      level: " + StringUtils::Format("{:.2f}", choices.reverbPercent / 100.0) + "\n";
    yaml += "      rt60_s: 0.35\n";
    yaml += "      predelay_ms: 20\n";
  }
  return yaml;
}

/*!
 * \brief Emit the engine's config for this stream.
 *
 * The engine takes its render parameters from a YAML file, and the C ABI has no
 * runtime equivalent for most of them: orender_set_option takes only the few
 * keys a host has to change on a live renderer - the decode thread, where the
 * listener is - and none of the render's. So a setting that is going to reach
 * the renderer has to be written here, before the helper opens it.
 *
 * The file is owned completely and written as text. The listener's own
 * config.yaml is merged over it afterwards - see ListenerOverride. \p yaml
 * receives what was written.
 */
bool CDVDAudioCodecOmniphony::WriteConfig(const std::string& bridge, std::string& yaml) const
{
  /*
   * One setting, two terms that depend on the channel count, so that -3 dB
   * means the same loudness whatever the film turns out to be.
   *
   * What this render has to sound like is Kodi's own stereo fold of the same
   * material, at the same loudness, so that turning the feature on is not also
   * turning the volume up.
   *
   * The first term matches Kodi's downmix normalisation: with "maintain
   * original volume" off the matrix downmix is normalised, a measured 9.5 dB
   * quieter for 5.1 to stereo. None of that reaches here - the flag goes to a
   * resampler this path does not use - so it is applied to the render instead.
   * Matching it is also what keeps the limiter idle: left at full level against
   * a normalised downmix the render would sit 9.5 dB hot and the limiter would
   * be working on almost every film rather than on the rare transient.
   *
   * The second term matches the render's own summing gain, which grows with the
   * source count where a normalised fold does not - but only downwards, for
   * layouts wider than the reference. Below it the term was an extrapolation
   * and listening went against it, so a narrow layout takes the first term
   * alone and lands exactly where 5.1 does.
   *
   * Both are derived in OmniphonyPcmLevelMatch, which is where the rules and
   * their limits are written out and where they are tested. Only the layout is
   * decided here, and only the PCM path has one to offer: the object path's
   * loudness follows the object count, which nothing knows at open and which no
   * channel formula describes, so it keeps exactly the behaviour it has always
   * had - the full normalisation match, no summing term.
   *
   * The layout comes from the decoder rather than from the demuxer's hint. It
   * is still only what is known before anything has been decoded, which is all
   * the engine's config can be written from, but ffmpeg has already reconciled
   * the hint's mask and count by then and defaulted a layout where the mask was
   * missing. Where even that is unknown the match falls back to the reference
   * layout, which is also the correction the object path always takes.
   */
  uint64_t sourceMask = 0;
  int sourceChannels = 0;
  if (m_pcm)
    m_pcm->OpenLayout(sourceMask, sourceChannels);

  const OmniphonyLevelMatch match = OmniphonyPcmLevelMatch(sourceMask, sourceChannels);
  const double matchA = match.downmixDb;
  const double matchB = match.summingDb;

  // The level was clamped to the range the setting declares when the stream
  // opened - see Open. The two match terms are applied after the clamp,
  // because they are corrections rather than anything a listener chose.
  double level = m_choices.levelDb + matchB;
  if (!m_choices.maintainVolume)
    level -= matchA;

  if (m_pcm)
    CLog::Log(LOGDEBUG,
              "CDVDAudioCodecOmniphony: {} source channels, level {:.2f} dB "
              "(downmix match {:.2f}, summing match {:+.2f})",
              sourceChannels, level, matchA, matchB);

  yaml = OmniphonyRenderYaml(m_choices, bridge, level);

  // The cache creates this directory too, but only when a custom response is
  // actually chosen - which most streams will not have done.
  const std::string dir = "special://profile/omniphony/";
  if (!XFILE::CDirectory::Exists(dir) && !XFILE::CDirectory::Create(dir))
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: could not create {}", dir);
    return false;
  }

  return WriteIfChanged(ConfigPath(), yaml);
}

std::string CDVDAudioCodecOmniphony::ListenerOverride(const std::string& base,
                                                      bool& layoutSet,
                                                      bool& decodeThreadSet,
                                                      bool& cascade)
{
  /*
   * Read where it is at each open - nothing here writes it - so an edit is
   * heard from the next stream, or the next re-open at a stream's own rate.
   * Merged here, whole or not at all, and refused here for what Kodi owns;
   * whether every key exists and every value is in range is the engine's
   * check, in the helper, which plays render.yaml when it refuses the merge.
   * Either refusal is said once, as the stream starts.
   */
  layoutSet = false;
  decodeThreadSet = false;
  cascade = false;
  m_overrideRoom.clear();
  m_overrideOwnResponse = false;
  const std::string user = "special://profile/omniphony/config.yaml";
  const std::string effective = EffectivePath();
  if (!XFILE::CFile::Exists(user))
  {
    XFILE::CFile::Delete(effective);
    return "";
  }

  std::string text, why;
  OmniphonyListenerConfig merged;
  if (ReadSmallFile(CSpecialProtocol::TranslatePath(user), OMNI_LISTENER_CONFIG_MAX, text, why))
  {
    std::string dir = CSpecialProtocol::TranslatePath("special://profile/omniphony/");
    URIUtils::RemoveSlashAtEnd(dir);
    merged = OmniphonyMergeListenerConfig(base, text, dir);
  }
  else
  {
    merged.status = OmniphonyListenerConfig::Status::Rejected;
    merged.reason = why;
  }

  // A room file named directly is read at every start: past a size, only a
  // prepared one, which Kodi makes when the file is chosen as the room.
  constexpr int64_t rawRoomMax = 64 * 1024 * 1024;
  if (merged.status == OmniphonyListenerConfig::Status::Applied && !merged.room.empty())
  {
    struct __stat64 st = {};
    if (XFILE::CFile::Stat(merged.room, &st) == 0 && st.st_size > rawRoomMax &&
        !ActiveAE::COmniphonyRoom::IsPrepared(merged.room))
    {
      merged.status = OmniphonyListenerConfig::Status::Rejected;
      merged.reason = StringUtils::Format(
          "render.binaural.brir_sofa_path: {} is a {} MB SOFA file; choose it as the room "
          "(BRIR) in the settings so that it is prepared once",
          merged.room, st.st_size / 1000000);
    }
  }

  if (merged.status == OmniphonyListenerConfig::Status::Rejected)
  {
    CLog::Log(LOGWARNING, "CDVDAudioCodecOmniphony: config.yaml not applied: {}", merged.reason);
    NotifyOverride(StringUtils::Format(g_localizeStrings.Get(39365), merged.reason));
  }
  if (merged.status != OmniphonyListenerConfig::Status::Applied ||
      !WriteIfChanged(effective, merged.yaml))
  {
    XFILE::CFile::Delete(effective);
    return "";
  }
  layoutSet = merged.layoutSet;
  decodeThreadSet = merged.decodeThreadSet;
  cascade = merged.cascade;
  m_overrideRoom = merged.room;
  m_overrideOwnResponse = merged.ownResponse;
  return effective;
}

const char* CDVDAudioCodecOmniphony::CodecId(const CDVDStreamInfo& hints)
{
  switch (hints.codec)
  {
    // AC-3 is deliberately absent. Dolby Atmos needs E-AC-3's joint object
    // coding or TrueHD's object metadata, so plain Dolby Digital cannot carry
    // an object for the bridge to find - and where the bridge can offer
    // nothing ffmpeg cannot, ffmpeg is the decoder with twenty years of
    // conformance testing behind it. Both paths reach the same renderer
    // through the same call, so nothing about the placement changes either way.
    case AV_CODEC_ID_EAC3:
      return "eac3";
    case AV_CODEC_ID_TRUEHD:
      return "truehd";

    /*
     * DTS is the one where the codec is not enough to answer, because only
     * some of it can carry an object.
     *
     * DTS-HD MA remains here because the bridge decodes its lossless XLL asset
     * and is also the only path that can discover and unfold an Auro carrier,
     * whose height layer is hidden in the lossless samples rather than named by
     * its container. That it declares no objects is immaterial: only unfolding
     * recovers those height channels.
     * DTS:X may be carried by MA or HRA, however, and opening-time probing gives
     * HRA with a detected spatial extension its own profile below. Detection is
     * the routing fact: a form the bridge cannot yet decode must remain visible
     * there as a decoder defect, not be silently relabelled and sent elsewhere.
     *
     * Plain HRA remains with ffmpeg. Its profile says only that a lossy HD
     * extension exists, not that it contains DTS:X, and ffmpeg handles HRA
     * extension combinations more broadly. Core, ES, 96/24 and Express likewise
     * have no detected spatial layer to justify choosing this decoder.
     *
     * The profile is the demuxer's, read from the extension substream's asset
     * descriptor, and Kodi already trusts it for the "DTS-HD MA X" it puts on
     * screen. An unknown profile stays with ffmpeg; absence of a detected
     * spatial profile is not proof that no spatial extension exists.
     */
    case AV_CODEC_ID_DTS:
      switch (hints.profile)
      {
        case AV_PROFILE_DTS_HD_MA:
        case AV_PROFILE_DTS_HD_MA_X:
        case AV_PROFILE_DTS_HD_MA_X_IMAX:
        case AV_PROFILE_DTS_HD_HRA_X:
        case AV_PROFILE_DTS_HD_MA_AURO3D:
          return "dts";
        default:
          return nullptr;
      }

    default:
      return nullptr;
  }
}

bool CDVDAudioCodecOmniphony::StartHelper(CDVDStreamInfo& hints)
{
  // The object bridge needs the codec to interpret undecoded bytes. The PCM
  // bridge needs the original codec for a different reason: it already gets
  // exact channel labels in OPCM, while input_codec selects the upstream
  // Dolby/DTS/PCM placement family. Keep that fact in OPEN/configuration rather
  // than consuming OPCM's reserved byte or changing its wire format.
  const char* codec = m_pcm ? OmniphonyPcmCodecId(hints.codec) : CodecId(hints);
  if (!m_pcm && !codec)
    return false;

  const std::string exe = HelperPath();
  if (access(exe.c_str(), X_OK) != 0)
  {
    CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: no helper at {}", exe);
    return false;
  }

  m_helper = std::make_unique<CHelper>();
  if (!m_helper->Start(exe))
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: could not start {}", exe);
    m_helper.reset();
    return false;
  }

  const std::string dir = CSpecialProtocol::TranslatePath("special://xbmcbin/omniphony");
  // One bridge per codec family: DTS has its own, TrueHD and E-AC-3 share
  // the Dolby one.
  const std::string bridge =
      dir + (m_pcm                            ? "/libpcm_bridge.so"
             : std::strcmp(codec, "dts") == 0 ? "/libharletty_dts_bridge.so"
                                              : "/libharletty_dolby_bridge.so");
  std::string base;
  if (!WriteConfig(bridge, base))
  {
    m_helper.reset();
    return false;
  }

  // The listener's config.yaml over render.yaml, when it applies: the helper
  // plays it in place of render.yaml once the engine has checked it.
  bool layoutSet = false;
  bool decodeThreadSet = false;
  bool cascade = false;
  const std::string effective = ListenerOverride(base, layoutSet, decodeThreadSet, cascade);

  // The settings' HRTF set, when it is what plays and has to be made ready
  // as the stream starts - copied into the cache again, or with no grid for
  // this rate yet, which the engine builds meanwhile and which can take long
  // enough to be heard: said once a stream, at the rate it opens at.
  if (!m_hrtfNoticed && !m_choices.hrtf.empty() && !(!effective.empty() && m_overrideOwnResponse))
  {
    std::string grid = m_choices.hrtfGrid;
    StringUtils::Replace(grid, "{khz}", std::to_string(m_rate / 1000));
    if (m_hrtfCopiedAgain || (!grid.empty() && !XFILE::CFile::Exists(grid)))
    {
      m_hrtfNoticed = true;
      Notify(
          CGUIDialogKaiToast::Info, 39309,
          StringUtils::Format(g_localizeStrings.Get(39378), URIUtils::GetFileName(m_hrtfChosen)));
    }
  }

  std::string open = "lib=" + dir + "/liborender.so\n" + "bridge=" + bridge + "\n" +
                      "config=" + ConfigPath() + "\n" + "rate=" + std::to_string(m_rate) + "\n";
  if (codec)
    open += "codec=" + std::string(codec) + "\n";
  if (m_mode == RenderMode::Cascade)
    open += "layout=" + LayoutPath() + "\n";
  // While config.yaml plays, its layout is what the merge renders on: one it
  // sets, which the one named above would otherwise win over; Kodi's twelve
  // when it turns cascade on without one; none when it turns cascade off.
  // Kodi's choice of decode thread gives way to theirs too: live has the
  // engine follow the config. Only then - a config.yaml the engine refuses
  // leaves render.yaml's session.
  if (!effective.empty())
  {
    open += "override=" + effective + "\n";
    open += "override_layout=" + std::string(!layoutSet && cascade ? LayoutPath() : "") + "\n";
    if (decodeThreadSet)
      open += "override_decode_thread=live\n";
  }

  // A new helper reports its own delay, and until it has there is none: a
  // room it renders is still loading.
  m_latencyUs = 0.0;

  // A helper that has just started has been given nothing, has rendered
  // nothing, and its bridge is waiting for a header - whichever bridge it is.
  // A PCM stream's header went to the helper this one replaces, if any (a
  // re-open with a room prepared again, or at the stream's own rate), so it
  // goes again, ahead of the next samples.
  ArmRecovery();
  m_headerSent = false;
  m_staging.clear();
  if (m_pcm)
    m_pcm->ResendHeader();

  const size_t before = m_out.frames.size();
  if (!m_helper->Send(OP_OPEN, open.data(), open.size()) || !AwaitOpen())
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: the helper refused to open the stream");
    m_helper.reset();
    return false;
  }
  AnchorNewBlocks(before);

  // Only now, because until the engine exists there is nothing to prime and
  // nothing that could have filled the bank - see OMNI_OPEN_TIMEOUT_MS. Callers
  // that primed before starting the helper are re-armed rather than
  // contradicted: this is the same size, measured from a sensible moment.
  StartPriming(FramesFor(OMNI_PRIME_MS));
  return true;
}

bool CDVDAudioCodecOmniphony::AwaitOpen()
{
  /*
   * Wait for the helper to say the engine is up, rather than assume it.
   *
   * Nothing here is impatient for its own sake: the wait exists because the
   * thing after it is timed, and timing the engine's construction as though it
   * were the renderer failing to keep up is what made every rate but 48 kHz
   * unusable. See OMNI_OPEN_TIMEOUT_MS for the measurements.
   *
   * Collect is what does the waiting, because its event is the one the pump
   * thread sets. It waits for audio rather than for a status frame, so this
   * polls rather than blocks once - the acknowledgement is noticed within a
   * poll interval of arriving, and any audio that came with it is collected on
   * the way past rather than left for the next call.
   */
  // Braces, not parentheses: with parentheses this declares a function taking a
  // std::chrono::milliseconds rather than a deadline, and the next line stops
  // compiling. The rest of Kodi spells this form the same way.
  XbmcThreads::EndTime<> deadline{std::chrono::milliseconds(OMNI_OPEN_TIMEOUT_MS)};
  for (;;)
  {
    // False means the helper died or broke the protocol. A refused open is one
    // of the ways that happens - the helper reports and exits - so this is the
    // path a bad bridge path or an unreadable config arrives on, and the
    // messages drained below are what say which.
    const bool alive = m_helper->Collect(m_out, OMNI_OPEN_POLL_MS);

    bool opened = false;
    for (const auto& msg : m_helper->TakeMessages())
    {
      CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: helper: {}", msg);
      ReadOverrideReport(msg);
      if (StringUtils::StartsWith(msg, OMNI_OPEN_MARK))
        opened = true;
    }
    // After the drain, not before: a helper that answered and then died still
    // answered, and its message is worth having in the log either way.
    if (opened)
      return true;
    if (!alive)
      return false;

    if (deadline.IsTimePast())
    {
      CLog::Log(LOGERROR,
                "CDVDAudioCodecOmniphony: the helper has not opened the stream after {}ms",
                OMNI_OPEN_TIMEOUT_MS);
      return false;
    }
  }
}

int CDVDAudioCodecOmniphony::FramesFor(unsigned int ms) const
{
  return static_cast<int>(static_cast<uint64_t>(m_rate) * ms / 1000);
}

unsigned int CDVDAudioCodecOmniphony::ChooseRate(int hinted, bool objects)
{
  // A hint below the narrowest rate anything sane uses is the demuxer saying
  // nothing, not saying something small.
  const unsigned int rate = hinted >= static_cast<int>(OMNI_MIN_RATE)
                                ? static_cast<unsigned int>(hinted)
                                : OMNI_DEFAULT_RATE;
  if (rate <= OMNI_MAX_RATE)
    return rate;

  // Above the ceiling only a path that can resample may take the stream. The
  // object path cannot: it hands the bridge undecoded bitstream and has no
  // opportunity to change the rate of what comes out.
  return objects ? 0 : OMNI_MAX_RATE;
}

bool CDVDAudioCodecOmniphony::RateAgrees()
{
  if (m_rateChecked)
    return true;
  m_rateChecked = true;

  /*
   * The engine was opened at the demuxer's word and the bridge decodes at the
   * stream's, so this is the one place the two can be compared - and it has to
   * be, because a disagreement is not an error anywhere downstream. Nothing
   * refuses it, nothing logs it; the film simply plays at the wrong speed, for
   * its whole length, with no clue as to why. Falling back costs the listener
   * the binaural render and gives them a film at the right speed, which is not
   * a close call.
   *
   * Asked of the first complete access unit, which is the earliest the parser
   * has read a header, and only then: a stream that changes rate mid-file
   * would have to be re-opened rather than refused, and re-opening cannot
   * change the format ActiveAE was already given.
   *
   * Only for the two the parser answers for. TrueHD is read straight out of
   * the major sync - 44100 or 48000 shifted by the rate field, so a 96 or 192
   * kHz master is reported as itself - and E-AC-3's fscod is the stream's own
   * rate too. DTS is deliberately not asked, because the parser cannot answer
   * for it: SyncDTS reads the core's sync word, while the MA and positively
   * detected HRA DTS:X presentations that reach this path decode their
   * extension substream. Comparing the two would call a correct extension rate
   * a mismatch and drop exactly the soundtracks this exists for.
   */
  const auto type = m_parser.GetDataType();
  if (type != CAEStreamInfo::STREAM_TYPE_TRUEHD && type != CAEStreamInfo::STREAM_TYPE_EAC3)
    return true;

  const unsigned int actual = m_parser.GetSampleRate();
  if (actual == 0 || actual == m_rate)
    return true;

  CLog::Log(LOGWARNING,
            "CDVDAudioCodecOmniphony: the renderer was opened at {}Hz and the stream is {}Hz - the "
            "render would run at the wrong speed",
            m_rate, actual);
  return false;
}

void CDVDAudioCodecOmniphony::ArmRecovery()
{
  /*
   * Re-arm the no-output backstop, which every reset of the bridge must do.
   *
   * These two say "the renderer has been given audio and has produced none",
   * and GetData falls back when priming expires with both of them true. Latched
   * for the life of the helper they would answer for the film's opening seconds
   * and nothing after: a stream that plays, is seeked, and is then rejected for
   * every packet from the new position would be silent to the end, because
   * something had once rendered. A reset is exactly the boundary where that
   * history stops describing the present, so it is where the question is asked
   * again. The helper resets its own counterpart on the same command.
   */
  m_fed = false;
  m_rendered = false;
}

void CDVDAudioCodecOmniphony::AnchorNewBlocks(size_t before)
{
  if (m_pendingPts == DVD_NOPTS_VALUE || before >= m_out.enginePts.size())
    return;

  // The engine counts in microseconds and so does DVD time, so the engine's
  // number crosses into Kodi's units unchanged.
  m_anchor = m_pendingPts - static_cast<double>(m_out.enginePts[before]);
  m_pendingPts = DVD_NOPTS_VALUE;
}

bool CDVDAudioCodecOmniphony::DropRendered()
{
  // The pump thread holds a reserve of its own and keeps filling it, so
  // clearing only what has reached here would leave a second of the old
  // position queued up behind it. Resync is also what sends the OP_RESET, so
  // that emptying the bank and telling the helper to stop filling it cannot be
  // interleaved with the pump - see there. A caller with no helper has nothing
  // to reset and nothing to fail.
  const bool reset = m_helper ? m_helper->Resync() : true;
  m_resetDeadline.Set(std::chrono::milliseconds(OMNI_RESET_TIMEOUT_MS));

  // These fields describe decoded frames from the discarded timeline. Clear
  // the visible input row now; new frames will publish their own description.
  m_objectCount = -1;
  m_bed.clear();
  m_sourceLabel.clear();
  m_input.clear();
  m_processInfo.SetOmniphonyInput({});
  m_infoDirty = true;

  m_out = CHelper::Rendered{};
  m_pcmConsumed = 0;
  // Every caller either restarts the helper or seeks it, and both restart the
  // engine's sample counter - so an anchor onto the old count is meaningless
  // and a held demux timestamp belongs to audio that will never arrive.
  m_anchor = DVD_NOPTS_VALUE;
  m_pendingPts = DVD_NOPTS_VALUE;
  // Every caller that goes on parsing resets the parser alongside; the PCM path
  // has none, and counts what it stages from here.
  m_timeline.Reset();
  m_parsed = 0;
  // Every caller has just emptied the renderer, so the bank has to be rebuilt
  // before the clock is allowed to run against it again. The cold-start size is
  // the safe default; Reset lowers it straight after, being the warm case.
  StartPriming(FramesFor(OMNI_PRIME_MS));
  return reset;
}

void CDVDAudioCodecOmniphony::StartPriming(int frames)
{
  m_priming = true;
  m_primeFrames = frames;
  m_primeDeadline.Set(std::chrono::milliseconds(OMNI_PRIME_TIMEOUT_MS));
}

bool CDVDAudioCodecOmniphony::Collect(int timeoutMs)
{
  const size_t had = m_out.frames.size();
  if (!m_helper->Collect(m_out, timeoutMs))
    return false;
  // Latched until the bridge is next reset, not for the life of the helper:
  // what reads it asks whether the renderer is working *now*, and a reset is
  // where "now" starts again. See GetData, and ArmRecovery.
  if (m_out.frames.size() > had)
    m_rendered = true;
  AnchorNewBlocks(had);
  return true;
}

bool CDVDAudioCodecOmniphony::AwaitRoom()
{
  // CVideoPlayerAudio has exactly one throttle: it waits for the next demux
  // packet only as long as the sink already has audio to play (its Process()
  // passes m_audioSink.GetCacheTime() as the message queue timeout). A
  // synchronous decoder fills that sink on the way past, so the wait paces the
  // whole player. This codec answers later than it is asked, so on an empty
  // sink the wait is zero, the demuxer is drained as fast as storage allows,
  // and the helper is buried - in the field its queue reached OMNI_MAX_PENDING
  // in under a second and object audio died. Waiting here puts the throttle
  // back where the sink cannot.
  //
  // What it waits for is the input queue, and only the input queue. Waiting
  // for a block - one back per access unit in, which is what this did first -
  // matched the two rates exactly, and that turned out to be the problem: it
  // also stopped the renderer ever getting ahead, because the player only
  // feeds at the speed it plays. Whole films ran with nothing banked and every
  // dip in render rate audible.
  //
  // A full bank is not waited for at all - see AddData. It drains through
  // GetData, on this same thread, so a wait for it here could only ever wait
  // out the budget.
  XbmcThreads::EndTime<> budget{std::chrono::milliseconds(OMNI_FEED_BUDGET_MS)};
  while (QueueBeyond(1) && !budget.IsTimePast())
  {
    if (!Collect(OMNI_PUMP_SLICE_MS))
      return false;
  }
  return true;
}

bool CDVDAudioCodecOmniphony::QueueBeyond(unsigned int divisor)
{
  return m_helper->Queued() > OMNI_FEED_QUEUE_MAX / divisor ||
         m_helper->QueuedUs() > OMNI_FEED_QUEUE_MS * 1000.0 / divisor;
}

void CDVDAudioCodecOmniphony::UpdateName()
{
  /*
   * CVideoPlayerAudio hands GetName() to CProcessInfo::SetAudioDecoderName,
   * which is what Player.Process(audiodecoder) shows. It answers the one
   * question that label asks - which decoder is running - and nothing else:
   * what the stream turned out to carry and how it is being rendered are
   * separate facts with infolabels of their own, and crowding them into this
   * one produced names like "omniphony-truehd-direct-15obj" that no other
   * decoder in Kodi resembles.
   *
   * The suffix is the ffmpeg decoder's own name rather than a table of our
   * own, so that "om-dca" and "ff-dca" are provably the same stream decoded
   * two ways. Taking it from ffmpeg is what makes that true by construction:
   * a table here would be a second spelling to keep in step, and it is the
   * decoder name rather than the codec name that differs (DTS decodes as
   * "dca"), which is exactly the sort of detail a hand-written table gets
   * wrong.
   */
  const AVCodec* decoder = m_hints ? avcodec_find_decoder(m_hints->codec) : nullptr;
  // Open() refuses anything ffmpeg has no decoder for - on the PCM path by
  // failing to open one - so the fallbacks below cannot be reached in practice.
  // They are here because concatenating a null pointer onto a std::string is
  // undefined, which is too sharp an edge to leave unguarded.
  const char* codec = decoder ? decoder->name : (m_hints ? CodecId(*m_hints) : nullptr);
  m_codecName = std::string("om-") + (codec ? codec : "?");
}

std::string OmniphonyDescribeHrir(const std::string& hrir)
{
  // These follow the setting's own option labels 39326, 39327 and 39345 -
  // Built-in HRTF (HRIR), Custom HRTF (HRIR), Custom Room (BRIR) - by the kind
  // of response each convolves with, but they are written out rather than
  // taken from them. The setting is translated and this screen is not, and a
  // label that changed language while everything around it stayed English
  // would look like a bug rather than a courtesy.
  //
  // What the engine is convolving with, not what was chosen: a custom file it
  // could not load, or a room still loading or refused, reads Built-in HRIR,
  // because that is what is heard.
  if (hrir == "saf")
    return "Built-in HRIR";
  if (hrir == "sofa")
    return "Custom HRIR";
  if (hrir == "brir")
    return "Custom BRIR";
  return {};
}

std::string OmniphonyDescribeRender(const std::string& path)
{
  // As the settings' own names put it - Direct, Cascade, Room - with the
  // count of loudspeakers after the two that pan onto them, written out for
  // the reason the response row's are.
  const size_t colon = path.find(':');
  const std::string kind = path.substr(0, colon);
  const std::string count = colon == std::string::npos ? std::string() : path.substr(colon + 1);
  const bool counted =
      !count.empty() && count.size() <= 3 &&
      std::all_of(count.begin(), count.end(), [](char c) { return c >= '0' && c <= '9'; });
  if (kind == "direct" && colon == std::string::npos)
    return "Direct";
  if (kind == "cascade" && counted)
    return "Cascade " + count;
  if (kind == "room" && counted)
    return "Room " + count;
  return {};
}

bool OmniphonyStatusField(const std::string& msg, const std::string& key, std::string& value)
{
  const std::string marker = " " + key + "=";
  const size_t at = msg.find(marker);
  if (at == std::string::npos)
    return false;
  const size_t from = at + marker.size();
  const size_t end = msg.find(' ', from);
  value = msg.substr(from, end == std::string::npos ? std::string::npos : end - from);
  return true;
}

double OmniphonyLatencyUs(uint64_t samples, unsigned int rate)
{
  return rate ? static_cast<double>(samples) * DVD_TIME_BASE / rate : 0.0;
}

OmniphonyOverrideAck OmniphonyReadOverrideAck(const std::string& ack)
{
  OmniphonyOverrideAck result;
  std::string status;
  if (!OmniphonyStatusField(ack, "override", status))
    return result;

  using Status = OmniphonyOverrideAck::Status;
  if (status == "applied")
    result.status = Status::Applied;
  else if (status == "rejected")
    result.status = Status::Rejected;
  return result;
}

void CDVDAudioCodecOmniphony::ReadHrirReport(const std::string& msg)
{
  // "stream ... hrir=sofa brir=none latency=0 ...": one word each, ended by a
  // space. A line without hrir=, anything but a stream report, changes
  // nothing.
  if (!StringUtils::StartsWith(msg, "stream "))
    return;
  std::string hrir;
  if (!OmniphonyStatusField(msg, "hrir", hrir))
    return;

  // Samples at the rate the engine runs at, which is this stream's: a re-open
  // at another rate is a new helper, which reports its own.
  std::string latency;
  if (OmniphonyStatusField(msg, "latency", latency))
  {
    const double us = OmniphonyLatencyUs(std::strtoull(latency.c_str(), nullptr, 10), m_rate);
    if (us != m_latencyUs)
    {
      CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: the render is {} samples late ({:.0f} us)",
                latency, us);
      m_latencyUs = us;
    }
  }

  if (hrir != m_hrir)
  {
    m_hrir = std::move(hrir);
    m_infoDirty = true;
  }

  // A room the engine refused - of a format it does not read, an update that
  // prepares rooms differently, or damaged - is prepared again from its file
  // while the built-in set plays: the settings' room, which Kodi keeps. One
  // config.yaml names itself is the listener's file, and is only reported.
  std::string brir;
  if (OmniphonyStatusField(msg, "brir", brir) && brir == "failed")
  {
    if (m_overrideApplied && !m_overrideRoom.empty() && m_overrideRoom != m_choices.room)
    {
      CLog::Log(LOGWARNING,
                "CDVDAudioCodecOmniphony: the room named in config.yaml, {}, could not be loaded",
                m_overrideRoom);
      NotifyOverride(
          StringUtils::Format(g_localizeStrings.Get(39366), URIUtils::GetFileName(m_overrideRoom)));
    }
    else if (!m_roomChosen.empty())
      PrepareRoomAgain();
  }

  // How the session renders, whatever chose it - see PublishRenderInfo.
  std::string render;
  if (OmniphonyStatusField(msg, "render", render) && render != m_renderPath)
  {
    m_renderPath = std::move(render);
    m_infoDirty = true;
  }
}

void CDVDAudioCodecOmniphony::PrepareRoomAgain()
{
  if (m_roomRepairAsked)
  {
    if (m_roomRepairPlaying)
    {
      m_roomRepairPlaying = false;
      CLog::Log(LOGWARNING,
                "CDVDAudioCodecOmniphony: the room of '{}' prepared again is refused too - "
                "built-in set",
                m_roomChosen);
      Notify(
          CGUIDialogKaiToast::Warning, 39309,
          StringUtils::Format(g_localizeStrings.Get(39375), URIUtils::GetFileName(m_roomChosen)));
    }
    return;
  }
  m_roomRepairAsked = true;

  if (!XFILE::CFile::Exists(m_roomChosen))
  {
    CLog::Log(LOGWARNING,
              "CDVDAudioCodecOmniphony: the room of '{}' cannot be used and the file is gone - "
              "built-in set",
              m_roomChosen);
    Notify(CGUIDialogKaiToast::Warning, 39309,
           StringUtils::Format(g_localizeStrings.Get(39363), URIUtils::GetFileName(m_roomChosen)));
    return;
  }

  CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: preparing the room of '{}' again", m_roomChosen);
  Notify(CGUIDialogKaiToast::Info, 39309,
         StringUtils::Format(g_localizeStrings.Get(39374), URIUtils::GetFileName(m_roomChosen)));
  m_roomRepaired = 0;
  m_roomPreparer = ActiveAE::COmniphonyRoom::Preparer(
      ActiveAE::COmniphonyRoom::AgainPath(m_roomChosen), m_roomChosen);
  m_roomRepair = std::thread(
      [this, chosen = m_roomChosen, tool = m_roomPreparer.get(), epoch = m_pickEpoch]
      {
        using Again = ActiveAE::COmniphonyRoom::Again;
        switch (ActiveAE::COmniphonyRoom::PrepareAgain(chosen, *tool, epoch))
        {
          case Again::Prepared:
            m_roomRepaired = 1;
            break;
          case Again::Picked:
            m_roomRepaired = 2;
            break;
          case Again::Failed:
            m_roomRepaired = -1;
            break;
        }
      });
}

bool CDVDAudioCodecOmniphony::TakeRoomRepair()
{
  const int repaired = m_roomRepaired.exchange(0);
  if (repaired == 0)
    return true;
  if (m_roomRepair.joinable())
    m_roomRepair.join();
  m_roomPreparer.reset();
  if (repaired < 0)
  {
    Notify(CGUIDialogKaiToast::Warning, 39309,
           StringUtils::Format(g_localizeStrings.Get(39375), URIUtils::GetFileName(m_roomChosen)));
    return true;
  }
  // The room was picked in the settings while it was prepared again, or
  // since it was put in place - the result waits here until the next packet,
  // which a pause can hold back: what is in the cache is the pick's, which
  // the next stream plays. This one keeps the built-in set rather than
  // restart on a room it did not choose.
  if (repaired == 2 ||
      ActiveAE::COmniphonyCache::PickedSince(
          ActiveAE::COmniphonyCache::File(ActiveAE::COmniphonyCache::Name(m_roomChosen), ".room"),
          m_pickEpoch))
    return true;

  // The helper is restarted with the room, as for a re-open at the stream's
  // own rate: what it has rendered so far goes with it, heard as a gap once.
  // Not while config.yaml chooses the response: the room is ready for the
  // next stream, and nothing this one hears would change.
  m_choices.room = ActiveAE::COmniphonyRoom::RoomPath(m_roomChosen);
  if (!RoomInPlay())
  {
    CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: the room is prepared; config.yaml chooses the "
                       "response, so the stream is not restarted");
    return true;
  }
  m_roomRepairPlaying = true;
  CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: the room is prepared - restarting with it");
  if (ReopenAs(m_rate))
    return true;
  FallBack("could not restart the renderer with the room prepared again");
  return false;
}

void CDVDAudioCodecOmniphony::StopRoomRepair()
{
  if (m_roomPreparer)
    m_roomPreparer->Cancel();
  if (m_roomRepair.joinable())
    m_roomRepair.join();
  m_roomPreparer.reset();
  m_roomRepaired = 0;
}

void CDVDAudioCodecOmniphony::NotifyOverride(const std::string& text)
{
  // At most one per stream: a rate re-open would otherwise repeat it.
  if (m_overrideNoticed)
    return;
  m_overrideNoticed = true;
  Notify(CGUIDialogKaiToast::Warning, 39364, text);
}

void CDVDAudioCodecOmniphony::ReadOverrideReport(const std::string& msg)
{
  /*
   * A notification only when the listener's file did not do what they wrote
   * it to: the merge refused by the engine, with its reason. "applied" is the
   * file working, and the render row says so. The helper sends the reason on
   * the line after its acknowledgement, which may arrive here a call later
   * than the acknowledgement does, so the refusal waits for it. What Kodi
   * refuses itself never reaches the helper - see ListenerOverride.
   */
  if (StringUtils::StartsWith(msg, OMNI_OPEN_MARK))
  {
    const OmniphonyOverrideAck ack = OmniphonyReadOverrideAck(msg);
    const bool applied = ack.status == OmniphonyOverrideAck::Status::Applied;
    if (applied != m_overrideApplied)
    {
      m_overrideApplied = applied;
      m_infoDirty = true;
    }
    if (applied)
      CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: config.yaml applied");
    // Now that what plays is known: the settings' room, gone from the cache,
    // is prepared again only if it is what this stream would hear.
    if (m_roomRepairPending)
    {
      m_roomRepairPending = false;
      if (RoomInPlay())
        PrepareRoomAgain();
      else
        CLog::Log(LOGINFO,
                  "CDVDAudioCodecOmniphony: the room of '{}' is gone from the cache, "
                  "but config.yaml chooses the response - not prepared now",
                  m_roomChosen);
    }
    return;
  }

  constexpr const char* error = "override_error ";
  if (StringUtils::StartsWith(msg, error))
  {
    const std::string reason = msg.substr(std::strlen(error));
    CLog::Log(LOGWARNING, "CDVDAudioCodecOmniphony: config.yaml not applied: {}", reason);
    NotifyOverride(StringUtils::Format(g_localizeStrings.Get(39365), reason));
  }
}

namespace
{
/*
 * The engine's own spelling of the overhead positions, as the helper packs
 * them (CHANNEL_LABELS in omniphony-helper.c). Matching on the engine's names
 * rather than translating into Kodi's enum keeps this row and the wire from
 * disagreeing, which is the same reason the helper borrows those names in the
 * first place.
 *
 * Without regard to case, because the PCM path names the same positions the
 * way Kodi does - "TFL" for "Tfl" - and no floor position is spelled like a
 * height in either.
 */
bool IsHeightLabel(const std::string& label)
{
  static constexpr const char* HEIGHTS[] = {"Tfl", "Tfr", "Tsl", "Tsr", "Tbl", "Tbr", "Tfc",
                                            "Tc",  "Lh",  "Rh",  "Ch",  "Lhs", "Rhs"};
  return std::any_of(std::begin(HEIGHTS), std::end(HEIGHTS), [&label](const char* height)
                     { return StringUtils::EqualsNoCase(label, height); });
}

bool IsLfeLabel(const std::string& label)
{
  return label == "LFE" || label == "LFE2";
}
} // namespace

std::string OmniphonyDescribeSpatialBed(const std::string& bed, int objectCount)
{
  unsigned int floor = 0;
  unsigned int lfe = 0;
  unsigned int heights = 0;
  for (std::string& label : StringUtils::Split(bed, ","))
  {
    StringUtils::Trim(label);
    if (label.empty())
      continue;
    if (IsHeightLabel(label))
      heights++;
    else if (IsLfeLabel(label))
      lfe++;
    else
      floor++;
  }

  // A layout number has to sit on a floor: "7.1", and "7.1.4" once there are
  // heights above it. A bed with no floor channel has no such number, and the
  // LFE-only bed an Atmos mix hands over is exactly that - "0.1" is not a
  // layout anyone writes.
  const bool layout = floor > 0;

  std::string out;
  if (objectCount > 0 && layout)
  {
    // With objects the bed is the context and the count is the news, so the
    // bed is written the compact way a layout is written everywhere else and
    // the objects follow it: "7.1.4 + 5 Objects".
    out = std::to_string(floor) + "." + std::to_string(lfe);
    if (heights > 0)
      out += "." + std::to_string(heights);
  }
  else
  {
    // Nothing overhead and no layout to write means there is nothing here the
    // caller's plain label list does not already say - see the header.
    if (heights == 0)
      return {};

    // Without objects the heights are the news, so they are spelled out rather
    // than folded into a third number: "7.1 + 4 Heights" says a quartet was
    // placed, where "7.1.4" reads as a speaker layout the room is expected to
    // have. Also the form a floorless bed falls back to, which cannot be
    // written as a layout at all.
    if (layout)
      out = std::to_string(floor) + "." + std::to_string(lfe) + " + ";
    out += std::to_string(heights);
    out += heights == 1 ? " Height" : " Heights";
  }

  if (objectCount > 0)
  {
    out += " + " + std::to_string(objectCount);
    out += objectCount == 1 ? " Object" : " Objects";
  }
  return out;
}

std::string OmniphonyDescribeSourceLabel(const std::string& sourceLabel)
{
  const auto isLayout = [](const std::string& value, size_t minimumParts, size_t maximumParts) {
    size_t parts = 1;
    bool digit = false;
    for (const char c : value)
    {
      if (c == '.')
      {
        if (!digit)
          return false;
        digit = false;
        ++parts;
      }
      else if (c >= '0' && c <= '9')
        digit = true;
      else
        return false;
    }
    return digit && parts >= minimumParts && parts <= maximumParts;
  };

  constexpr const char* auro = "DTS-HD MA + Auro-3D ";
  if (StringUtils::StartsWith(sourceLabel, auro))
  {
    const std::string layout = sourceLabel.substr(std::strlen(auro));
    return isLayout(layout, 2, 2) ? "Auro " + layout : std::string{};
  }

  constexpr const char* dtsx = " + DTS:X ";
  const size_t dtsxAt = sourceLabel.find(dtsx);
  if (dtsxAt == std::string::npos)
    return {};

  const std::string carrier = sourceLabel.substr(0, dtsxAt);
  if (carrier != "DTS-HD MA" && carrier != "DTS-HD HRA")
    return {};

  const std::string layout = sourceLabel.substr(dtsxAt + std::strlen(dtsx));
  const size_t plusAt = layout.find('+');
  if (plusAt != std::string::npos)
  {
    const std::string bed = layout.substr(0, plusAt);
    const std::string objects = layout.substr(plusAt + 1);
    if (!isLayout(bed, 2, 3) || objects.empty() ||
        !std::all_of(objects.begin(), objects.end(),
                     [](char c) { return c >= '0' && c <= '9'; }))
      return {};

    if (std::all_of(objects.begin(), objects.end(), [](char c) { return c == '0'; }))
      return {};
    return bed + " + " + objects + (objects == "1" ? " Object" : " Objects");
  }

  if (!isLayout(layout, 3, 3))
    return {};
  const size_t heightAt = layout.rfind('.');
  const std::string bed = layout.substr(0, heightAt);
  const std::string heights = layout.substr(heightAt + 1);
  if (std::all_of(heights.begin(), heights.end(), [](char c) { return c == '0'; }))
    return {};

  return bed + " + " + heights + (heights == "1" ? " Height" : " Heights");
}

int OmniphonyHelperLogLevel(const std::string& line)
{
  // "[2026-09-23T10:00:00Z WARN  harletty_bridge] ...": the level is the word
  // after the timestamp, padded to five characters.
  if (StringUtils::StartsWith(line, "["))
  {
    const size_t space = line.find(' ');
    const size_t end = line.find(']');
    if (space != std::string::npos && end != std::string::npos && space < end)
    {
      const std::string level = line.substr(space + 1, end - space - 1);
      if (StringUtils::StartsWith(level, "ERROR"))
        return LOGERROR;
      if (StringUtils::StartsWith(level, "WARN"))
        return LOGWARNING;
      if (StringUtils::StartsWith(level, "INFO") || StringUtils::StartsWith(level, "DEBUG") ||
          StringUtils::StartsWith(level, "TRACE"))
        return LOGDEBUG;
    }
  }
  return LOGWARNING;
}

std::string CDVDAudioCodecOmniphony::InputDescription() const
{
  /*
   * Describe only what is spatial about what the renderer has actually
   * decoded. Before its first report, a source label, spatial bed or object
   * count would all be guesses; and a plain channel layout is already said by
   * VideoPlayer.AudioChannels, which counts the source rather than the render.
   * Empty in both cases lets a skin fall back to its ordinary codec/layout
   * rows. Once a report arrives, a recognized source label is the most specific
   * answer, then a height-carrying bed, then the live object count over a
   * plain bed.
   *
   * The PCM path is held to the same rule. Its labels are the ones sent to the
   * bridge, in wire order, and a layout with heights among them is named the
   * way a bed is - "7.1 + 4 Heights" - while a 5.1 or a 7.1 says nothing, as
   * the same soundtrack does on the bitstream path. They remain empty until
   * the first frame, the earliest point at which they are truthful.
   */
  if (m_pcm)
    return OmniphonyDescribeSpatialBed(OmniphonyPcmDescribe(m_pcm->Labels()), 0);

  // A recognized decoded source label is more specific than arithmetic derived
  // from the bed. Other labels name only the codec row Kodi already shows and
  // deliberately fall through to the spatial-bed description.
  const std::string named = OmniphonyDescribeSourceLabel(m_sourceLabel);
  if (!named.empty())
    return named;

  // A bed with heights in it is a whole presentation and is worth naming on its
  // own, objects or not: a DTS:X stream can carry a floor and a height quartet
  // and no objects at all, and "nothing" is the wrong thing to say about twelve
  // placed channels. A bed with nothing overhead has nothing of its own to add
  // and still waits for a positive count, which is what the fall-through below
  // is for.
  const std::string spatial = OmniphonyDescribeSpatialBed(m_bed, m_objectCount);
  if (!spatial.empty())
    return spatial;

  if (m_objectCount <= 0)
    return {};

  // English, not a localised string, because the whole player process screen is
  // English: it sits beside "om-truehd", "48000" and "RAW, RAW, RAW", and not
  // one of the Player.Process labels in CPlayerGUIInfo is translated. A
  // translated word here would be the only one on the panel.
  std::string input;
  if (!m_bed.empty())
  {
    // "LFE + 15 Objects". The helper packs the bed without spaces so that it
    // cannot be mistaken for the end of the status line; they go back in here.
    //
    // Bed first, objects last, which is the order the height form above reads
    // in and the order the renderer lays the channels out. Both rows on the
    // screen then end with the same word, and the count a listener is looking
    // for sits in the same place whichever soundtrack is playing.
    std::string bed = m_bed;
    StringUtils::Replace(bed, ",", ", ");
    input = bed + " + ";
  }
  input += std::to_string(m_objectCount);
  input += m_objectCount == 1 ? " Object" : " Objects";
  return input;
}

void CDVDAudioCodecOmniphony::PublishRenderInfo()
{
  // Building the strings is the part worth avoiding, and it only has to happen
  // when something changed: the open, the object count arriving, a new helper.
  if (m_infoDirty)
  {
    m_infoDirty = false;
    m_input = InputDescription();
    // As the engine renders, which config.yaml can have chosen in place of
    // the settings; nothing until it has said, like the response row. A room
    // is named by its loudspeakers, as Cascade is by its virtual ones, so a
    // room still loading reads Cascade on the room's own until it convolves.
    m_render = OmniphonyDescribeRender(m_renderPath);
    m_sofa = OmniphonyDescribeHrir(m_hrir);
  }

  /*
   * Writing them, though, happens on every block, because something else
   * empties them behind our back.
   *
   * CDataCacheCore::ResetAudioCache() assigns a default-constructed struct over
   * the whole of the audio player info, and ActiveAE calls it from Configure()
   * whenever the internal format changes - which is exactly what opening this
   * stream does. The order is fixed and unfavourable: this codec hands over its
   * first block and publishes, the player then opens the sink with that block's
   * format, ActiveAE reconfigures and wipes, and only afterwards - once the
   * sink is three quarters full - does CVideoPlayerAudio publish the decoder
   * name and channel count. So the stock fields come back and anything
   * published once, earlier, does not.
   *
   * Re-publishing each block is the cheap half of the fix and the honest one:
   * it heals from that reset without this codec having to know when it
   * happened, and from any other wipe nobody has found yet. Four short string
   * assignments under an uncontended lock, thirty or so times a second, against
   * a render that costs a third of a core.
   */
  m_processInfo.SetOmniphonyInput(m_input);
  m_processInfo.SetOmniphonyRender(m_render);
  m_processInfo.SetOmniphonySofa(m_sofa);
  // A row of its own, because config.yaml can change anything the others
  // say, and a listener comparing two renders should be able to tell that
  // one of them had it.
  m_processInfo.SetOmniphonyConfig(m_overrideApplied ? "config" : "");
}

bool CDVDAudioCodecOmniphony::ReopenAs(unsigned int rate)
{
  if (!m_hints)
    return false;

  if (m_helper)
  {
    m_helper->Stop();
    m_helper.reset();
  }
  DropRendered();
  m_parser.Reset();
  m_backlog.clear();

  /*
   * Everything the rate is true of has to move with it.
   *
   * The helper is told it in the OPEN payload, and the other three are what the
   * rest of this class derives from it: the format ActiveAE will be given, the
   * limiter's idea of how long a millisecond is, and - through FramesFor - the
   * bank and priming sizes. Leaving any of them behind would swap one
   * wrong-speed bug for a subtler one.
   *
   * Before the format has been published nothing downstream has seen the old
   * rate; after it, the next block carries the new one and CVideoPlayerAudio
   * reopens its sink on the change. See OmniphonyRateCheck, which is the only
   * route to a caller passing a different rate.
   */
  if (rate != m_rate)
  {
    CLog::Log(LOGINFO,
              "CDVDAudioCodecOmniphony: the renderer was opened at {}Hz and the stream decodes at "
              "{}Hz - restarting at the stream's own rate",
              m_rate, rate);
    m_rate = rate;
    m_format.m_sampleRate = m_rate;
    m_limiter.SetSamplerate(m_rate);
    m_limiter.Reset();
  }

  /*
   * RateAgrees keeps its answer across this, deliberately.
   *
   * It asks the parser about the stream, and neither of those changes when the
   * helper restarts - so re-asking could only ever repeat itself, except in the
   * one case where it would not: after a rate re-open the parser still reads
   * the header it always read, and comparing that against the rate the engine
   * has just corrected us to would call the corrected rate a mismatch and fall
   * back. That is the two checks contradicting each other, and the engine wins
   * it - a decoded frame beats a parsed header, which is the whole reason the
   * engine is asked at all.
   */

  if (!StartHelper(*m_hints))
    return false;

  // The screen shows what the helper reports, and this is a new helper.
  m_infoDirty = true;
  return true;
}

bool CDVDAudioCodecOmniphony::Open(CDVDStreamInfo& hints, CDVDCodecOptions& options)
{
  /*
   * The routing, and the only place it happens.
   *
   * A codec the bridge can decode keeps the object path, byte for byte as it
   * was. Anything else is decoded here and sent as labelled PCM - which is
   * every codec ffmpeg has a decoder for, so the refusal below is ffmpeg's
   * rather than ours, and a stream it cannot decode falls through to the
   * factory's next candidate exactly as it did before.
   *
   * The objects setting is the second half of the test rather than a switch of
   * its own. Turning it off does not turn binaural off for an Atmos film; it
   * says place the channels this soundtrack was mixed into and skip the objects
   * - which is the consistent reading of a master that is still on, and the
   * cheaper render for a device that cannot keep up with the objects.
   *
   * The rate is the third condition, and it belongs to the object path alone.
   * Both paths reach the same renderer through the same call, so neither is
   * better at placing sound; what differs is that only the PCM path can change
   * a stream's rate. A source above the ceiling therefore has to come down
   * here, where there is a resampler to bring it, rather than there, where the
   * engine would be told one rate while the bridge decoded at another. Below
   * it the object path starts at the demuxer's rate and verifies the decoder's
   * reported rate before the format is published, reopening when necessary.
   */
  bool objects = true;
  if (const auto settings = CServiceBroker::GetSettingsComponent())
    objects = settings->GetSettings()->GetBool(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYOBJECTS);

  const bool objectCodec = objects && CodecId(hints) != nullptr;
  m_rate = objectCodec ? ChooseRate(hints.samplerate, true) : 0;

  if (m_rate == 0)
  {
    m_rate = ChooseRate(hints.samplerate, false);
    auto pcm = std::make_unique<COmniphonyPcmSource>(m_processInfo, m_rate);
    if (!pcm->Open(hints, options))
      return false;
    m_pcm = std::move(pcm);
  }

  m_hints = std::make_unique<CDVDStreamInfo>(hints);
  m_mode = RenderMode::Direct;
  m_objectCount = -1;
  m_bed.clear();
  m_sourceLabel.clear();
  m_parser.Reset();
  // Kept through every Reset, so a restart mid-stream resyncs on this family
  // alone - see OmniphonySyncFamily.
  m_parser.SetSyncFamily(OmniphonySyncFamily(objectCodec ? CodecId(hints) : nullptr));
  m_backlog.clear();
  m_rateChecked = false;
  m_rateSettled = false;
  m_formatPublished = false;
  DropRendered();
  m_failed = false;
  m_drained = false;
  m_reportedFallback = false;
  m_limiter.SetSamplerate(m_rate);
  m_limiter.Reset();

  // What this stream renders with, read once - see OmniphonyRenderChoices.
  // The defaults are the settings' own, for a settings component that is not
  // there to ask.
  m_choices = OmniphonyRenderChoices{};
  m_hrtfChosen.clear();
  m_hrtfCopiedAgain = false;
  m_hrtfNoticed = false;
  StopRoomRepair();
  m_roomChosen.clear();
  m_roomRepairAsked = false;
  m_roomRepairPending = false;
  m_roomRepairPlaying = false;
  // Before the files are read from the settings: a pick of either from here
  // on is newer than what this stream was given, and nothing it makes again
  // in the background replaces it - see ActiveAE::COmniphonyCache::Pick.
  m_pickEpoch = ActiveAE::COmniphonyCache::PickEpoch();
  if (const auto settings = CServiceBroker::GetSettingsComponent())
  {
    const auto& s = settings->GetSettings();

    // Clamped to the ranges the settings declare rather than trusted: a
    // profile written before one existed takes the declared default, but a
    // hand-edited one need not be in range.
    m_choices.roomPreset = s->GetInt(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYROOM);
    m_choices.distanceM = std::clamp(s->GetNumber(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYDISTANCE),
                                     OMNI_DISTANCE_MIN_M, OMNI_DISTANCE_MAX_M);
    m_choices.reverbPercent =
        std::clamp(s->GetInt(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYREVERB), 0, 100);
    m_choices.levelDb = std::clamp(s->GetNumber(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYLEVEL),
                                   OMNI_LEVEL_MIN_DB, OMNI_LEVEL_MAX_DB);
    m_choices.maintainVolume = s->GetBool(CSettings::SETTING_AUDIOOUTPUT_MAINTAINORIGINALVOLUME);
    // The LFE level is deliberately not folded into the level. That one matches
    // the render to Kodi's own stereo fold and moves the whole mix; this one
    // changes the LFE against the rest of it, which is the only reason to have
    // a second number at all.
    m_choices.lfeDb = std::clamp(s->GetNumber(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYLFE),
                                 OMNI_LFE_MIN_DB, OMNI_LFE_MAX_DB);
    m_choices.roomLevelDb =
        std::clamp(s->GetNumber(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYROOMLEVEL),
                   OMNI_ROOM_LEVEL_MIN_DB, OMNI_ROOM_LEVEL_MAX_DB);

    const int response = s->GetInt(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTFMODE);

    /*
     * Cascading, only because the listener asked for it. It is worth having as
     * a switch because cascading is the cheaper mode for the object counts we
     * actually see - measured 0.430 against 0.470 on this hardware. The render
     * has had headroom to spare since the decoder and the renderer were tuned
     * and decoding moved to a thread of its own, so this is a choice of sound
     * now rather than a rescue, but a box that does struggle still has it.
     *
     * Never for a stream decoded here. Its channel bed is at most 7.1.4, twelve
     * sources, which is what Cascade would reduce anything to anyway, so Direct
     * is the same work without the panning error. Never with a room either,
     * which brings its own loudspeakers: a layout named here would replace
     * them.
     */
    if (!m_pcm && response != ActiveAE::OMNI_HRTF_ROOM &&
        s->GetBool(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYCASCADE))
      m_mode = RenderMode::Cascade;
    m_choices.cascade = m_mode == RenderMode::Cascade;

    /*
     * The HRTF set as the cache keeps it - see ActiveAE::COmniphonyHrtf: the
     * copy made when the file was chosen, made again if it has gone since,
     * and its grids, which the engine builds for a rate it has none for -
     * which StartHelper tells the listener of. With the file gone too, or no
     * longer a set, the built-in set plays and the listener is told why.
     */
    const std::string chosen = response == ActiveAE::OMNI_HRTF_PERSONAL
                                   ? s->GetString(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYHRTF)
                                   : std::string();
    ActiveAE::COmniphonyHrtf::Copy copy;
    m_choices.hrtf = ActiveAE::COmniphonyHrtf::ForStream(chosen, copy, m_pickEpoch);
    if (!m_choices.hrtf.empty())
    {
      m_choices.hrtfGrid = ActiveAE::COmniphonyHrtf::GridPath(chosen);
      m_hrtfChosen = chosen;
      m_hrtfCopiedAgain = copy == ActiveAE::COmniphonyHrtf::Copy::Again;
    }
    else if (!chosen.empty() && copy != ActiveAE::COmniphonyHrtf::Copy::Picked)
      Notify(
          CGUIDialogKaiToast::Warning, 39309,
          StringUtils::Format(g_localizeStrings.Get(
                                  copy == ActiveAE::COmniphonyHrtf::Copy::Refused ? 39379 : 39373),
                              URIUtils::GetFileName(chosen)));
    // The grid every response starts on - see ActiveAE::COmniphonyCache.
    m_choices.kemarGrid = ActiveAE::COmniphonyCache::BuiltInGridPath();

    /*
     * The room as the cache keeps it - see ActiveAE::COmniphonyRoom: prepared
     * when the file was chosen. Never prepared here when it is there, however
     * the engine finds it; one gone from the cache, or one the engine refuses
     * (see ReadHrirReport), is prepared again in the background while the
     * built-in set plays, and played once it is ready.
     */
    if (response == ActiveAE::OMNI_HRTF_ROOM)
      m_roomChosen = s->GetString(CSettings::SETTING_AUDIOOUTPUT_OMNIPHONYBRIR);
    if (!m_roomChosen.empty())
    {
      const std::string room = ActiveAE::COmniphonyRoom::RoomPath(m_roomChosen);
      if (XFILE::CFile::Exists(room))
      {
        m_choices.room = room;
        ActiveAE::COmniphonyCache::Touch(room);
      }
      else
        m_roomRepairPending = true;
    }
  }

  /*
   * The cache above decides which file the engine is offered; whether it
   * could load it is the engine's to say. So the head model row says nothing
   * until the engine reports what it is convolving with - see ReadHrirReport.
   */
  m_hrir.clear();
  m_renderPath.clear();
  m_sofa.clear();
  m_overrideApplied = false;
  m_overrideNoticed = false;
  m_infoDirty = true;

  if (!StartHelper(hints))
    return false;

  m_format.m_dataFormat = AE_FMT_FLOAT;
  m_format.m_sampleRate = m_rate;
  m_format.m_channelLayout = CAEChannelInfo(AE_CH_LAYOUT_2_0);
  m_format.m_frameSize = sizeof(float) * OMNI_OUT_CHANNELS;

  UpdateName();
  // The mode is named here because nothing else in the log carries it: GetName
  // reaches the screen but never the log, so a log from the field could not be
  // read for which mode it ran in. The codec name comes from UpdateName rather
  // than from CodecId, which is null for everything the PCM path carries.
  CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: rendering {} to headphones out of process, {}",
            m_pcm ? m_codecName + " (decoded here)" : m_codecName + " objects",
            !m_choices.room.empty()         ? "room " + m_choices.room
            : m_mode == RenderMode::Cascade ? std::string("cascade-12")
                                            : std::string("direct"));
  return true;
}

void CDVDAudioCodecOmniphony::Dispose()
{
  StopRoomRepair();
  if (m_helper)
  {
    m_helper->Send(OP_CLOSE, nullptr, 0);
    m_helper->Stop();
    m_helper.reset();
  }
  if (m_pcm)
  {
    m_pcm->Dispose();
    m_pcm.reset();
  }
  if (m_fallback)
  {
    m_fallback->Dispose();
    m_fallback.reset();
  }
  m_staging.clear();
  free(m_buffer);
  m_buffer = nullptr;
  m_bufferSize = 0;
  m_dataSize = 0;
  m_backlog.clear();
  DropRendered();

  // Nothing is being rendered any more, so the three omniphony rows go away.
  // Safe to do unconditionally even when this teardown is the one caused by a
  // replacement codec opening: PublishRenderInfo waits for a block to be handed
  // out, and the replacement cannot have handed one out before this runs.
  ClearRenderInfo();
}

void CDVDAudioCodecOmniphony::ClearRenderInfo()
{
  // The cached copies as well as the screen, so that a later publish cannot put
  // back a description of a render that has stopped.
  m_infoDirty = false;
  m_input.clear();
  m_render.clear();
  m_hrir.clear();
  m_renderPath.clear();
  m_sofa.clear();
  m_overrideApplied = false;
  m_processInfo.SetOmniphonyInput({});
  m_processInfo.SetOmniphonyRender({});
  m_processInfo.SetOmniphonySofa({});
  m_processInfo.SetOmniphonyConfig({});
}

void CDVDAudioCodecOmniphony::FallBack(const char* why)
{
  if (m_failed)
    return;
  m_failed = true;

  CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: {} - falling back to software decode", why);

  if (m_helper)
  {
    // The helper's own account of what went wrong, which is otherwise lost:
    // Stop() takes the pipe with it, and nothing else drains these. On a
    // protocol disagreement this is the line that says which one.
    for (const auto& msg : m_helper->TakeMessages())
      CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: helper: {}", msg);
    m_helper->Stop();
    m_helper.reset();
  }
  DropRendered();
  m_staging.clear();
  // After DropRendered, which arms it: the software decoder fills the sink at
  // its own pace and there is no render left here to bank.
  m_priming = false;

  /*
   * On the PCM path the replacement is already here, already open on this
   * stream, and already holding the frame that provoked the switch.
   *
   * That is the whole reason this codec derives its source from
   * CDVDAudioCodecFFmpeg rather than owning one. Handing it over costs no
   * second decoder, no re-open, and - because COmniphonyPcmSource::GetData
   * serves a retained frame before receiving another - not one frame of audio
   * at the moment the listener is switched across. The caller must not offer
   * the packet again if this decoder has already taken it; AddPcmData carries
   * that argument.
   */
  if (m_pcm)
  {
    m_fallback = std::move(m_pcm);
    return;
  }

  // The player has no way to swap a codec on request, so the replacement lives
  // here. It is fed the demux packets, not our framed ones, because that is
  // what it expects.
  if (!m_hints)
    return;
  auto ffmpeg = std::make_unique<CDVDAudioCodecFFmpeg>(m_processInfo);
  CDVDCodecOptions options;
  if (ffmpeg->Open(*m_hints, options))
    m_fallback = std::move(ffmpeg);
  else
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: the software decoder would not open either");
}

bool CDVDAudioCodecOmniphony::DrainStaging()
{
  if (m_staging.empty())
    return true;

  const size_t frame = m_pcm ? std::max<size_t>(m_pcm->FrameSize(), 1) : 1;
  const size_t chunk = frame * OMNI_PCM_WRITE_FRAMES;

  size_t sent = 0;
  while (sent < m_staging.size())
  {
    /*
     * The brake, and the only reason this can return with work left over.
     *
     * Sending regardless would not remove the limit, it would move it: the
     * bytes would pile up in the helper's own input queue instead, where
     * OMNI_MAX_PENDING is fatal rather than merely full. Left here they cost
     * nothing and are sent as soon as the helper has taken what it has.
     */
    if (QueueBeyond(1))
      break;

    // The header, where one leads the staging, is counted as samples: a few
    // bytes, against the thousand frames of a chunk.
    const size_t len = std::min(chunk, m_staging.size() - sent);
    const double us = m_pcm && m_pcm->Rate() > 0
                          ? static_cast<double>(len / frame) * 1000000.0 / m_pcm->Rate()
                          : 0.0;
    if (!m_helper->Send(OP_FEED, m_staging.data() + sent, len, us))
      return false;
    m_fed = true;
    sent += len;
  }

  if (sent == m_staging.size())
    m_staging.clear();
  else if (sent)
    m_staging.erase(m_staging.begin(), m_staging.begin() + sent);
  return true;
}

bool CDVDAudioCodecOmniphony::RestartBridge()
{
  CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: the stream changed shape - describing it again");

  /*
   * What is staged was converted for the geometry the bridge is about to stop
   * expecting, so it cannot be sent: after the reset those bytes would be read
   * as a header. The resampler's tail goes with it - Convert has already
   * replaced the resampler by the time a new header appears, so there is
   * nothing of the old one left to drain. That is a fraction of a millisecond
   * at a change of stream geometry.
   */
  m_staging.clear();

  // The bank goes for the same reason a seek's does: OP_RESET restarts the
  // engine's sample counter, so every timestamp already banked describes a
  // clock that will not exist a moment from now, and the anchor with them.
  const bool reset = DropRendered();
  ArmRecovery();
  m_headerSent = false;
  return reset;
}

bool CDVDAudioCodecOmniphony::StagePcm()
{
  for (;;)
  {
    std::vector<uint8_t> pcm;
    double pts = DVD_NOPTS_VALUE;
    if (!m_pcm->Convert(pcm, pts))
    {
      // False means both "the decoder has nothing ready" and "this stream
      // cannot be rendered", and only the second is an answer to anything.
      return !m_pcm->Unsupported();
    }

    if (m_pcm->HeaderPending())
    {
      // A header when one has already gone out is the stream changing shape
      // under us - a different layout, rate or sample format out of the same
      // decoder. The bridge parses one header and then streams, so it has to be
      // told to expect another before it can be given one.
      if (m_headerSent && !RestartBridge())
        return false;

      const std::vector<uint8_t>& header = m_pcm->Header();
      m_staging.insert(m_staging.end(), header.begin(), header.end());
      m_pcm->TakeHeader();
      m_headerSent = true;

      // The layout the screen shows comes from these labels, so the row is
      // rebuilt exactly when they are - at the first frame, and at any change
      // of geometry after it.
      m_infoDirty = true;
    }

    /*
     * The decoded frame's timestamp, not the packet's.
     *
     * A decoder answers later than it is asked - it holds packets while it has
     * nothing to emit and emits several from one - so the packet timestamp
     * reaching AddData describes input rather than the output about to be
     * staged. The anchor pairs a demuxer timestamp with the engine's own clock
     * and has to be exact, which is why m_anchor is taken once; taking it from
     * the wrong end of the decoder would put the audio clock ahead of the
     * picture by the decoder's latency for the rest of the film.
     *
     * The rest of the condition is the object path's, unchanged and for its
     * reason: a demux timestamp only describes the block coming out when
     * nothing is in flight between them, which is true once per stream and
     * once per seek.
     */
    if (pts != DVD_NOPTS_VALUE && m_pendingPts == DVD_NOPTS_VALUE && m_anchor == DVD_NOPTS_VALUE)
      m_pendingPts = pts;

    // Gaps are followed as the object path follows them, a block standing for
    // an access unit - see COmniphonyTimeline. Its timestamp is its own, so it
    // marks exactly the bytes it is fed as.
    const size_t frames = pcm.size() / std::max<size_t>(m_pcm->FrameSize(), 1);
    if (frames > 0)
    {
      m_timeline.Mark(m_parsed, pts);
      m_timeline.Feed(m_parsed, static_cast<double>(frames) * 1000000.0 / m_pcm->Rate());
      m_parsed += pcm.size();
    }

    m_staging.insert(m_staging.end(), pcm.begin(), pcm.end());
  }
}

bool CDVDAudioCodecOmniphony::AddPcmData(const DemuxPacket& packet)
{
  /*
   * The order of what follows is the whole of the no-replay contract.
   *
   * AddData's false means "this packet was not consumed, offer it again", and
   * CVideoPlayerAudio does exactly that. On the object path the refusal is
   * decided before the parser has touched anything, so it is always true. Here
   * ffmpeg takes the packet the moment it is offered, and a refusal afterwards
   * would have the player replay audio that was already decoded - not when
   * something goes wrong, but on every bank-full event during ordinary
   * playback. So everything that can refuse happens before the decoder is
   * offered anything, and nothing after it is allowed to refuse.
   */
  if (!DrainStaging())
  {
    FallBack("the helper stopped accepting data");
    return m_fallback ? m_fallback->AddData(packet) : false;
  }

  // Still holding audio the helper had no room for. Nothing of this packet has
  // been touched, so refusing it here is the honest kind.
  if (!m_staging.empty())
    return false;

  if (!m_priming && GetBufferSize() >= FramesFor(OMNI_BANK_MS))
    return false;

  /*
   * From here the packet is inside the decoder, so every exit reports whether
   * ffmpeg took it and none of them re-offers it. That is safe even when the
   * exit is a fallback, because on this path FallBack hands over this very
   * decoder: whatever it swallowed, the fallback is holding.
   */
  const bool consumed = m_pcm->AddData(packet);

  if (!StagePcm())
  {
    const bool refused = m_pcm->Unsupported();
    FallBack(refused ? "this stream cannot be rendered binaurally"
                     : "the helper stopped accepting data");
    return consumed;
  }

  if (!DrainStaging())
  {
    FallBack("the helper stopped accepting data");
    return consumed;
  }

  // Only if the helper has stopped taking what it is being sent - the brake for
  // the case the bank cannot catch, see AwaitRoom.
  if (!AwaitRoom())
  {
    FallBack("the helper died mid-stream");
    return consumed;
  }

  // Logged, and read for the head model and nothing else. There are no objects
  // to count on this path.
  for (const auto& msg : m_helper->TakeMessages())
  {
    CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: helper: {}", msg);
    ReadHrirReport(msg);
    ReadOverrideReport(msg);
  }

  return consumed;
}

bool CDVDAudioCodecOmniphony::AddData(const DemuxPacket& packet)
{
  if (m_fallback)
    return m_fallback->AddData(packet);
  // Nothing is left to decode this: the helper has gone and FallBack found no
  // software decoder to replace it. Refusing would have the player offer the
  // packet again forever, and hold the whole stream behind it; taking it lets
  // the film play on without sound.
  if (m_failed || !m_helper)
    return true;
  if (!TakeRoomRepair())
    return m_fallback ? m_fallback->AddData(packet) : true;

  /*
   * Input after an end of stream: the stream had not ended.
   *
   * CVideoPlayer sends GENERAL_EOF whenever a demuxer read comes back empty,
   * then goes on reading for as long as the players still hold data.
   * CDVDDemuxFFmpeg returns no packet at all for any read error but
   * EAGAIN/EINTR, so a source read that times out or fails and then recovers
   * is an end of stream followed by more of the stream. A seek does not get here: its GENERAL_FLUSH
   * resets this codec, and CVideoPlayerAudio::Flush drops an end of stream
   * still queued from before it.
   *
   * On the PCM path Drain() cannot be taken back where it stands. It hands
   * ffmpeg its end-of-stream packet, and avcodec_send_packet refuses everything
   * after that until the decoder is flushed - every packet is taken and
   * dropped, and the sound stays off until the next seek. A field log showed
   * forty seconds of that, nothing reaching the helper while the picture waited
   * on audio that never started. So there the drain is treated as the
   * discontinuity it turned out to be, and everything restarts the way a seek
   * restarts it.
   *
   * The object path has nothing to restart. The engine "stays usable
   * afterwards, so a host may drain and keep pushing" (orender_drain), and
   * what is banked is still the audio that comes next. Only the flag goes, so
   * that the stream's real end drains it again.
   */
  if (m_drained && packet.pData && packet.iSize > 0)
  {
    CLog::Log(LOGINFO, "CDVDAudioCodecOmniphony: input resumed after the end of the stream{}",
              m_pcm ? " - restarting the decoder" : "");
    if (!m_pcm)
    {
      m_drained = false;
    }
    else
    {
      Reset();
      if (m_fallback)
        return m_fallback->AddData(packet);
      if (m_failed || !m_helper)
        return true;
    }
  }

  // Take what the pump thread has rendered since the last call, so the decision
  // below is made against the bank as it stands and not as it was.
  if (!Collect(0))
  {
    FallBack("the helper died mid-stream");
    return m_fallback ? m_fallback->AddData(packet) : false;
  }

  // The player came back with something to give. GetData's empty answer is
  // what sent it, and this is the answer to whether that worked - see there.
  m_fedSinceYield = true;

  // Everything above is common to both paths - the fallback, the bank, the
  // clock. What a packet turns into is where they part.
  if (m_pcm)
    return AddPcmData(packet);

  /*
   * The bank is full - refuse the packet rather than wait for room.
   *
   * It only empties through GetData, which the player calls on this same
   * thread, so a wait here would be a wait for something that cannot happen
   * until this returns. Refusing is the player's own idiom for a decoder with
   * nowhere to put more: CVideoPlayerAudio puts the packet back, comes round
   * through GetData and the sink, and offers it again once it has taken some
   * audio off us. That is also what makes the reserve possible - the wait it
   * replaces is what used to hold the render down to the speed of playback.
   *
   * Not while priming, where nothing is handed over at all and refusing would
   * leave the player with neither audio nor anywhere to put the packet. The
   * bank cannot reach this while priming anyway: priming ends at
   * OMNI_PRIME_MS, which is the smaller number.
   */
  if (!m_priming && GetBufferSize() >= FramesFor(OMNI_BANK_MS))
    return false;

  /*
   * Held until blocks actually come back, then stamped onto the first of them -
   * and only while there is no anchor yet.
   *
   * That last part is what makes it truthful. A demux timestamp only describes
   * the block coming out if nothing is in flight between them, which is true
   * exactly once per stream and once per seek. With a reserve there is always
   * a second or more in flight afterwards, so a timestamp taken later reads
   * that far ahead of the audio it gets stamped on. Anchoring off one of those
   * put the audio clock 2.15 seconds ahead of the picture at the first frame
   * of every film.
   */
  if (packet.pts != DVD_NOPTS_VALUE && m_pendingPts == DVD_NOPTS_VALUE &&
      m_anchor == DVD_NOPTS_VALUE)
    m_pendingPts = packet.pts;

  // Reassemble complete access units the way the passthrough codec does, then
  // hand them straight to the helper. Anything the parser could not consume
  // stays here until the rest of it arrives.
  const uint8_t* data = packet.pData;
  int size = packet.iSize;
  if (!data || size <= 0)
    return true;

  // The packet starts after everything the parser has taken and whatever is
  // still waiting for it.
  m_timeline.Mark(m_parsed + m_backlog.size(), packet.pts);

  if (!m_backlog.empty())
  {
    m_backlog.insert(m_backlog.end(), data, data + size);
    data = m_backlog.data();
    size = static_cast<int>(m_backlog.size());
  }

  int offset = 0;
  while (offset < size)
  {
    m_dataSize = m_bufferSize;
    const unsigned int used = m_parser.AddData(const_cast<uint8_t*>(data) + offset, size - offset,
                                               &m_buffer, &m_dataSize);
    m_bufferSize = std::max(m_bufferSize, m_dataSize);
    if (used == 0)
      break;
    offset += static_cast<int>(used);
    m_parsed += used;

    if (m_dataSize)
    {
      if (!RateAgrees())
      {
        FallBack("the stream is not at the rate the renderer was opened at");
        return m_fallback ? m_fallback->AddData(packet) : false;
      }
      const double us = OmniphonyAccessUnitUs(m_parser.GetStreamInfo());
      if (!m_helper->Send(OP_FEED, m_buffer, m_dataSize, us))
      {
        FallBack("the helper stopped accepting data");
        return m_fallback ? m_fallback->AddData(packet) : false;
      }
      m_fed = true;
      // The unit just framed is the last thing to have left the parser, so it
      // ends where what the parser still holds begins.
      const uint64_t end = m_parsed - m_parser.GetBufferSize();
      m_timeline.Feed(end - m_dataSize, us);
    }
  }

  if (offset < size)
  {
    std::vector<uint8_t> rest(data + offset, data + size);
    m_backlog.swap(rest);
  }
  else
  {
    m_backlog.clear();
  }

  // Only if the helper has stopped taking what it is being sent - the brake for
  // the case the bank cannot catch, see AwaitRoom.
  if (!AwaitRoom())
  {
    FallBack("the helper died mid-stream");
    return m_fallback ? m_fallback->AddData(packet) : false;
  }

  for (const auto& msg : m_helper->TakeMessages())
  {
    CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: helper: {}", msg);

    // Before the object gate below: the head model is reported on the same
    // line whether or not the frame carried objects.
    ReadHrirReport(msg);
    ReadOverrideReport(msg);

    // "stream objects=N spatial=S channels=C bed=L,R,LFE", sent whenever what
    // the engine is being handed changes. Not once: the ABI is explicit that
    // the object state is "a live, observable fact about the stream" that "may
    // flip in either direction mid-stream and must not be latched", and
    // orender_object_count reports the last rendered frame rather than the
    // stream. Reading only the first report is what made a resumed film show
    // nothing - see below.
    const size_t at = msg.find("objects=");
    if (at == std::string::npos)
      continue;

    const int objects = std::atoi(msg.c_str() + at + 8);

    /*
     * The rate the engine actually decoded at, read before anything else on
     * this line and acted on before anything else can skip it.
     *
     * Position is load-bearing. Everything below returns early for a report
     * carrying no objects, and a report carrying no objects is exactly the
     * shape of the stream this exists for: a DTS-HD MA track whose 96 kHz XLL
     * extension is plain multichannel rather than DTS:X reports objects=0 for
     * its whole length. Parsed after that early return, the rate on the one
     * stream that most needs it would never be read.
     *
     * Absent from an older helper's line, which leaves the rate alone - the
     * same way an absent bed= leaves m_bed empty rather than being treated as
     * a broken message.
     */
    const size_t rateAt = msg.find("rate=");
    if (rateAt != std::string::npos)
    {
      const auto reported = static_cast<unsigned int>(std::atoi(msg.c_str() + rateAt + 5));
      if (reported != 0)
        m_rateSettled = true;
      switch (OmniphonyRateCheck(reported, m_rate, m_pcm != nullptr, m_formatPublished))
      {
        case OmniphonyRateVerdict::Agrees:
          break;

        case OmniphonyRateVerdict::NotOnPcmPath:
          CLog::Log(LOGERROR,
                    "CDVDAudioCodecOmniphony: the engine decoded {}Hz from PCM this codec "
                    "resampled to {}Hz - the two cannot disagree, so this is a bug here",
                    reported, m_rate);
          break;

        case OmniphonyRateVerdict::Unrenderable:
          CLog::Log(LOGWARNING,
                    "CDVDAudioCodecOmniphony: the stream decodes at {}Hz, outside the {}-{}Hz this "
                    "path can render",
                    reported, OMNI_MIN_RATE, OMNI_MAX_RATE);
          FallBack("the stream decodes at a rate this path cannot render");
          return m_fallback ? m_fallback->AddData(packet) : false;

        case OmniphonyRateVerdict::Midstream:
          // Re-opened exactly as below. The next block carries the new rate
          // and CVideoPlayerAudio reopens its sink for it; the reserve goes
          // with the old helper, which is heard as a gap once.
          CLog::Log(LOGWARNING,
                    "CDVDAudioCodecOmniphony: the stream moved to {}Hz after the render had "
                    "started at {}Hz - re-opening at the new rate",
                    reported, m_rate);
          [[fallthrough]];

        case OmniphonyRateVerdict::Retune:
          // Restart, then leave the rest of these messages to the helper that
          // has just been replaced. They describe an engine that no longer
          // exists.
          if (!ReopenAs(reported))
          {
            FallBack("could not restart the renderer at the stream's own rate");
            return m_fallback ? m_fallback->AddData(packet) : false;
          }
          return true;
      }
    }

    /*
     * The decoded presentation label. Read before the zero gate because Auro
     * and bed-only DTS:X may report no objects for their whole length. It is a
     * live ABI field: source_label= followed immediately by the next field
     * explicitly clears a previous value rather than leaving stale metadata.
     *
     * The helper replaces spaces with underscores so this field can remain in
     * the middle of the status line. An older helper omits it, which preserves
     * the empty default and leaves the description to the bed below.
     */
    const size_t sourceLabelAt = msg.find("source_label=");
    if (sourceLabelAt != std::string::npos)
    {
      const size_t from = sourceLabelAt + 13;
      const size_t end = msg.find(' ', from);
      std::string sourceLabel = msg.substr(from, end == std::string::npos ? end : end - from);
      StringUtils::Replace(sourceLabel, '_', ' ');
      if (sourceLabel != m_sourceLabel)
      {
        m_sourceLabel = std::move(sourceLabel);
        m_infoDirty = true;
      }
    }

    // Last on the line and free of spaces by construction, so the rest of the
    // line is the whole value. Absent from an older helper, which is why its
    // absence leaves m_bed empty rather than being treated as a broken message:
    // the object count on its own is still worth showing.
    //
    // Read before the zero gate below, and kept across it. None of that gate's
    // reasoning is about the bed: the two zeros it separates are both about
    // whether a count can be trusted yet, and a bed the engine has laid out is
    // equally true either way. A presentation that carries a floor and a height
    // quartet and no objects reports zero forever, and its bed is the only
    // thing there is to say about it.
    const size_t bedAt = msg.find("bed=");
    if (bedAt != std::string::npos)
    {
      std::string bed = msg.substr(bedAt + 4);
      StringUtils::Trim(bed);
      if (bed != m_bed)
      {
        m_bed = std::move(bed);
        m_infoDirty = true;
      }
    }

    /*
     * Zero is not "this soundtrack has no objects". It is "the frame just
     * rendered carried no object metadata", which the engine supports
     * deliberately - bed-only and pre-metadata frames render through the
     * channel path - and which is exactly what the first frames after a
     * mid-film resume tend to be. Treating that first zero as the answer left
     * the label empty for the rest of the film.
     *
     * So a zero report is not evidence of anything and is passed over. A
     * soundtrack that genuinely carries no objects reports zero forever,
     * m_objectCount stays -1, and InputDescription says nothing about objects -
     * which is the same outcome by a route that cannot be confused with "we
     * asked too early". It may still name the bed, which was read above and is
     * not what this gate is about.
     *
     * All of that holds only until objects have actually been seen. After that,
     * "we asked too early" has stopped being available as an explanation: the
     * engine has rendered objects, and a zero now is it saying it no longer is.
     * A stream that drops back to a plain bed - a switch of presentation, or
     * simply the object-free stretch of one - would otherwise leave the screen
     * reporting the count from whenever objects were last carried, for as long
     * as they are not. So the count is dropped, and the screen returns to
     * saying nothing, which is what a bed-only stream should say.
     */
    if (objects <= 0)
    {
      // Positive only when a report actually carried objects - see above, this
      // is the whole difference between the two zeros.
      if (m_objectCount > 0)
      {
        m_objectCount = -1;
        m_infoDirty = true;
      }
      continue;
    }

    m_objectCount = objects;

    m_infoDirty = true;
  }

  return true;
}

void CDVDAudioCodecOmniphony::GetData(DVDAudioFrame& frame)
{
  if (m_fallback)
  {
    m_fallback->GetData(frame);

    // CVideoPlayerAudio publishes the decoder name and the channel count once,
    // when the stream first syncs, and has no message for "the codec you are
    // holding just became a different one". Without this the screen goes on
    // reporting binaural object audio while ffmpeg decodes a plain
    // multichannel downmix - which is exactly how this failure was first
    // described. The format is only true once ffmpeg has decoded something,
    // hence here rather than where the swap happens.
    if (frame.nb_frames)
    {
      if (!m_reportedFallback)
      {
        m_reportedFallback = true;
        // Those rows describe a binaural render that has stopped
        // happening, and nothing else is going to take them down.
        ClearRenderInfo();
      }
      // Every block, not once, and for the reason PublishRenderInfo gives:
      // swapping to the software decoder changes the output format, so ActiveAE
      // reconfigures and empties the whole audio player info - and this is
      // mid-film, long past the one sync transition where CVideoPlayerAudio
      // would have written the decoder name again. Published once, the screen
      // would go blank shortly after the swap instead of naming ffmpeg.
      m_processInfo.SetAudioDecoderName(m_fallback->GetName());
      m_processInfo.SetAudioChannels(frame.format.m_channelLayout);
    }
    return;
  }

  frame.nb_frames = 0;

  // FallBack stopped the helper and found no software decoder to take over, so
  // there is nothing to collect from - see AddData.
  if (!m_helper)
    return;

  // This is the call that keeps the bank topped up once AddData starts refusing
  // packets: from then until the player has taken enough audio, it is the only
  // one being made.
  if (!Collect(0))
  {
    FallBack("the helper died mid-stream");
    return;
  }

  // Hold everything back until the bank is full. The player reads this as "no
  // audio yet" and leaves the clock stopped, which is exactly the point.
  if (m_priming)
  {
    // The allowance starts once the helper has answered the latest reset -
    // see OMNI_RESET_TIMEOUT_MS. Until then nothing it renders is kept, so an
    // empty bank says nothing about the renderer, and the deadline is held
    // back rather than allowed to run out on a helper that is only busy.
    if (m_helper->ResetPending())
    {
      if (m_resetDeadline.IsTimePast())
      {
        FallBack("the helper did not answer a reset");
        return;
      }
      m_primeDeadline.Set(std::chrono::milliseconds(OMNI_PRIME_TIMEOUT_MS));
      m_fedSinceYield = false;
      return;
    }

    // Empty answers too, and counted as such for the reason the refill below
    // gives - priming that runs out of patience on a thin bank drops straight
    // into that test, and it must not read a feed from before all this.
    if (GetBufferSize() < m_primeFrames && !m_primeDeadline.IsTimePast())
    {
      m_fedSinceYield = false;
      return;
    }
    m_priming = false;

    /*
     * Priming that expires with a partial bank is a renderer that is slow.
     * Priming that expires with nothing at all, from a helper that has been
     * given audio and has never handed a single block back, is a renderer that
     * is not working - and without this that is silence for the length of the
     * film, because the test below returns and the player waits for audio that
     * is never coming.
     *
     * Both halves of that are load-bearing. A stream whose picture starts
     * before its sound reaches this with nothing rendered too, and it is
     * perfectly healthy - it has simply not been asked to render anything yet.
     *
     * It is the backstop for a disagreement neither side can report. The helper
     * calls a rejected packet a decode error and carries on, which is right for
     * a damaged file; a bridge refusing every packet it is given looks exactly
     * the same from there, until you notice that nothing has ever come out. The
     * helper now says so itself when it can (see its FEED handler), and this
     * catches whatever it cannot - including an engine that accepts everything
     * and renders nothing.
     */
    if (m_fed && !m_rendered && GetBufferSize() == 0)
    {
      FallBack("the renderer produced no audio at all");
      return;
    }

    CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: primed {}ms of render{}",
              GetBufferSize() * 1000 / static_cast<int>(m_rate),
              m_primeDeadline.IsTimePast() ? " (gave up waiting for more)" : "");
  }

  // What the reserve is doing, once a second - see OMNI_RESERVE_LOG_MS. The two
  // numbers are the pair that tells the failure modes apart, and neither is
  // much use without the other: a short reserve with an empty helper queue is a
  // feed that is not keeping the renderer busy, where a short reserve with a
  // full one is a renderer that cannot keep up with the feed. A reserve sitting
  // at OMNI_BANK_MS is the healthy case and means AddData is refusing packets,
  // which is what is meant to bound it.
  //
  // Above the early return below on purpose, so a reserve that has run dry
  // still reports rather than going quiet exactly when it matters.
  if (m_reserveLogged.IsTimePast())
  {
    m_reserveLogged.Set(std::chrono::milliseconds(OMNI_RESERVE_LOG_MS));
    CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: reserve {}ms of {}, helper queue {}kB ({}ms)",
              GetBufferSize() * 1000 / static_cast<int>(m_rate), OMNI_BANK_MS,
              m_helper ? m_helper->Queued() / 1024 : 0,
              m_helper ? static_cast<int>(m_helper->QueuedUs() / 1000.0) : 0);
  }

  // Nothing rendered yet - an empty answer all the same, and one the player
  // cannot tell from a deliberate one, so it has to be recorded as one. Left
  // unrecorded it would be the deliberate yield below that pays: that yield
  // would find m_fedSinceYield still set from before this return and send the
  // player back for a packet it has already been sent back for.
  //
  // Which is only free while the player has one to give. This return leaves
  // CVideoPlayerAudio without a frame, so its next read of the message queue is
  // the full-timeout, normal-priority one - the only shape whose MSGQ_TIMEOUT
  // branch reaches the stall test, the others turning back at "if (priority)
  // continue". A dry demux queue then times out, and the yield below would fire
  // on the GetData that branch makes before the test, withholding the first
  // block rendered since the drought began at exactly the moment the player is
  // deciding whether the stream has stalled.
  if (m_out.frames.empty())
  {
    m_fedSinceYield = false;
    return;
  }

  /*
   * Hand back nothing once, so the player goes and fetches a packet.
   *
   * CVideoPlayerAudio has one loop and two ways round it. A packet it takes
   * off the message queue is fed here and then drained: ProcessDecoderOutput
   * pushes what comes back into the sink, and while that keeps succeeding the
   * loop sets onlyPrioMsgs, which means priority-only messages and a zero
   * timeout - so it does not come back for another packet at all. It only
   * returns to the queue once ProcessDecoderOutput answers false, which is to
   * say once this codec hands out nothing.
   *
   * For a synchronous decoder that is exactly right: one packet in, one block
   * out, and the false comes after every block. This one answers later than it
   * is asked and holds a reserve, so the same loop drains the whole reserve
   * into a sink that accepts it at the speed it plays, feeding the helper
   * nothing for as long as that takes. It is a sawtooth, and it is in every
   * instrumented playback there is, demos and films alike: the player empties
   * its demux queue into the feed in one burst until AwaitRoom stops it, goes
   * quiet for seconds - four of them, in one film, with the reserve falling
   * from 539ms to 10ms across the gap - and comes back only once the reserve
   * has run out. Nothing about the bank stopped it: a gap runs until the
   * reserve is gone, so the reserve across one is falling towards empty rather
   * than climbing to the OMNI_BANK_MS that would have made AddData refuse a
   * packet. What held the feeding off was never this codec.
   *
   * So the codec has to send it back, and how often decides everything. An
   * empty answer costs the sink nothing - the player fetches a packet, feeds
   * it, and comes straight back for this block - so the ratio of empty answers
   * to served blocks is the ratio of input rate to output rate.
   *
   * One for one only holds the reserve where it is. A TrueHD access unit and a
   * rendered block are both 40 samples, so alternating puts in exactly what
   * goes out: the reserve stops falling, and it can never grow. That is the
   * mistake this had for a while, and AwaitRoom had already named it - matching
   * the two rates "turned out to be the problem: it also stopped the renderer
   * ever getting ahead, because the player only feeds at the speed it plays".
   * Across seventeen instrumented playbacks the reserve reached OMNI_BANK_MS
   * exactly seven times, every one of them the priming overshoot in the first
   * seconds, and from there every playback was flat or falling. A title that
   * primed high stayed clean; one knocked down to 700ms early sat at 700ms for
   * the rest of the film and stuttered, the same file that had been faultless
   * the run before.
   *
   * So while the reserve is short and the helper has room for more, more than
   * one empty answer may follow a block: input then runs ahead of output and
   * the reserve fills. OMNI_REFILL_YIELDS of them puts in twice what goes out.
   * It is self-limiting from both ends. The helper only converts input into
   * reserve as fast as it renders, so the surplus lands in its input queue, and
   * once that is no longer low the allowance drops back to one. At the other
   * end the reserve reaches OMNI_BANK_MS, this stops firing, and AddData's
   * refusal takes over.
   *
   * And once the helper has a real backlog - OMNI_BACKLOG_DIVISOR - it drops
   * to none, and the reserve is spent. One empty answer per block looks like
   * holding the reserve steady, and so it does, but only by tying every block
   * the sink is given to a packet the player must first hand over, and at a
   * helper that is falling behind that packet is the one AwaitRoom makes wait
   * for room. Kodi could then pass audio on no faster than the helper took it
   * in, so a renderer running short had the sink running as short, and the
   * second banked for that sat untouched beside it - whole minutes of a
   * session stuttered that way, every correction landing while the helper's
   * queue sat at the threshold, and most of them with close to a second still
   * banked. Answering with blocks instead keeps the player in its own
   * priority-only loop, taking audio at the pace the sink plays it, and the
   * reserve covers the shortfall for as long as it lasts. Nothing is refused: the player is
   * simply not sent back for a packet the helper has no use for yet, holding
   * as it does hundreds of milliseconds of work already. Its queue drains back
   * below the mark as it renders, feeding resumes one for one, and it settles
   * there - never near enough AwaitRoom's threshold for a feed to wait - until
   * the helper recovers and the queue falls to where refilling starts. What
   * this cannot do is make a renderer faster than it is: a shortfall that
   * outlasts the reserve is still heard, only later by however long the
   * reserve held out against it.
   *
   * The allowance is also what bounds the starvation this had in its first
   * shape. Answering empty on every call - which is what re-arming per feed
   * did - trades a feed for an empty answer with no block in between, and the
   * sink is given nothing at all until the reserve fills. Counting the empty
   * answers since the last block caps that at OMNI_REFILL_YIELDS in a row.
   *
   * And none of it fires when the player has nothing to give. An empty answer
   * only buys anything if the player answers it with a packet; if its demux
   * queue is empty it instead waits on the message queue for as long as the
   * sink has audio left - CVideoPlayerAudio passes GetCacheTime() as the
   * timeout, which AwaitRoom relies on as the player's one throttle - and that
   * is a wait for nothing while this codec sits on a reserve the sink could
   * have had. m_fedSinceYield is the answer to "did the last empty answer bring
   * a packet back": while it does, keep going; when it stops, serve, and let
   * the reserve cover the drought it was banked for. It also keeps the empty
   * answer out of the one path in CVideoPlayerAudio::Process that can mark the
   * stream stalled, which is reached only on a message queue that timed out -
   * that is to say only when nothing was fed. Which holds only if every empty
   * answer clears the flag, the one above for an unrendered bank included:
   * leave one uncounted and the next call reads a feed that arrived before it,
   * and yields on a player that has since gone quiet.
   */
  unsigned int allowance = 0;
  if (m_helper && !QueueBeyond(OMNI_BACKLOG_DIVISOR))
    allowance = QueueBeyond(OMNI_REFILL_ROOM_DIVISOR) ? 1 : OMNI_REFILL_YIELDS;
  if (m_yieldsSinceServe < allowance && m_fedSinceYield &&
      GetBufferSize() < FramesFor(OMNI_BANK_MS))
  {
    ++m_yieldsSinceServe;
    m_fedSinceYield = false;
    return;
  }

  const uint32_t frames = m_out.frames.front();
  const size_t samples = static_cast<size_t>(frames) * OMNI_OUT_CHANNELS;
  if (m_out.pcm.size() - m_pcmConsumed < samples)
    return;

  // From here ActiveAE has been given a format, so a later change of rate is
  // one the player has to follow. See m_formatPublished.
  m_formatPublished = true;

  frame.passthrough = false;
  frame.format = m_format;
  frame.framesize = m_format.m_frameSize;
  frame.nb_frames = frames;
  frame.framesOut = 0;
  frame.planes = 1;
  frame.bits_per_sample = CAEUtil::DataFormatToBits(m_format.m_dataFormat);
  frame.duration = (static_cast<double>(frames) * DVD_TIME_BASE) / m_rate;

  /*
   * Copied out of the bank rather than pointed at inside it.
   *
   * What CVideoPlayerAudio does with frame.data[0] is hold it across several
   * passes: CAudioSinkAE::AddPackets can take part of a block, and the rest is
   * offered again later from the same pointer, with AddData called in between.
   * So the pointer has to outlive anything that moves the bank - and by then
   * everything moves it. Collect appends to m_out.pcm, which reallocates; the
   * reclaim below erases from its front, which shifts every byte after it. In
   * the field the first of those was a segfault inside the sink's own memcpy,
   * every time, and the second was silent - it played whatever had shifted
   * into place.
   *
   * One buffer, reused: GetData is only called once the player has finished
   * with the last frame, which is what the nb_frames <= framesOut test in
   * CVideoPlayerAudio::ProcessDecoderOutput means, so nothing is ever reading
   * this while it is being written.
   */
  const float* const src = m_out.pcm.data() + m_pcmConsumed;
  m_handout.assign(src, src + samples);

  // Keep the render inside full scale before anyone downstream sees it - see
  // m_limiter.
  float* const block = m_handout.data();
  float* plane[AE_CH_MAX] = {block};
  for (uint32_t i = 0; i < frames; ++i)
  {
    const unsigned int at = i * OMNI_OUT_CHANNELS;
    const float gain = m_limiter.Run(plane, OMNI_OUT_CHANNELS, at, false);
    if (gain != 1.0f)
    {
      block[at] *= gain;
      block[at + 1] *= gain;
    }
  }
  frame.data[0] = reinterpret_cast<uint8_t*>(block);

  // The engine's own timestamp, moved onto the demuxer's timeline. It counts
  // output samples, so consecutive blocks are exactly their duration apart and
  // nothing here has to accumulate anything - except where the source itself
  // jumped, which the timeline hands over when the count gets there. Less the
  // render's own delay, which is the one thing the count does not know: what
  // comes out at a sample went in that much earlier - see m_latencyUs.
  const double shift = m_timeline.Take(static_cast<double>(m_out.enginePts.front()));
  if (m_anchor != DVD_NOPTS_VALUE)
    m_anchor += shift;
  frame.hasTimestamp = m_anchor != DVD_NOPTS_VALUE;
  frame.pts = frame.hasTimestamp
                  ? m_anchor + static_cast<double>(m_out.enginePts.front()) - m_latencyUs
                  : static_cast<double>(DVD_NOPTS_VALUE);

  // A block is on its way out, so this codec is unambiguously the one being
  // heard - which is the condition PublishRenderInfo waits for. Every block
  // rather than only on a change, because the screen is emptied behind us; see
  // PublishRenderInfo.
  PublishRenderInfo();

  m_pcmConsumed += samples;
  m_out.frames.erase(m_out.frames.begin());
  m_out.enginePts.erase(m_out.enginePts.begin());

  // Reclaim once the consumed head is worth moving, rather than on every block.
  if (m_pcmConsumed > (1u << 18))
  {
    m_out.pcm.erase(m_out.pcm.begin(), m_out.pcm.begin() + m_pcmConsumed);
    m_pcmConsumed = 0;
  }

  // A block reached the player, so the allowance above starts again.
  m_yieldsSinceServe = 0;
}

void CDVDAudioCodecOmniphony::Drain()
{
  if (m_fallback)
  {
    m_fallback->Drain();
    return;
  }
  if (m_drained || m_failed || !m_helper)
    return;

  m_drained = true;
  // GetData's deliberate empty answers exist only to solicit more demux input.
  // EOF guarantees none is coming, so serve every drained block directly.
  m_fedSinceYield = false;
  // A short stream may end before the normal reserve target is reached. EOF is
  // proof that no more input is coming, so withholding its tail for the
  // priming deadline would only add silence.
  m_priming = false;

  XbmcThreads::EndTime<> deadline{std::chrono::milliseconds(OMNI_FLUSH_TIMEOUT_MS)};

  if (m_pcm)
  {
    // First empty FFmpeg itself. The helper's FLUSH can only drain samples that
    // have crossed into the renderer, so sending it before delayed decoder
    // frames and staged OPCM would turn a correct bridge drain into a truncated
    // PCM stream.
    if (!StagePcm() || !m_pcm->AddData(DemuxPacket()) || !StagePcm())
    {
      CLog::Log(LOGERROR,
                "CDVDAudioCodecOmniphony: could not drain the PCM decoder at end of stream");
      return;
    }

    for (;;)
    {
      std::vector<uint8_t> tail;
      if (deadline.IsTimePast() || !m_pcm->DrainResampler(tail))
      {
        CLog::Log(LOGERROR,
                  "CDVDAudioCodecOmniphony: could not drain the PCM resampler at end of stream");
        return;
      }
      if (tail.empty())
        break;
      m_staging.insert(m_staging.end(), tail.begin(), tail.end());
    }

    while (!m_staging.empty() && !deadline.IsTimePast())
    {
      if (!DrainStaging() || !Collect(OMNI_PUMP_SLICE_MS))
      {
        CLog::Log(LOGERROR,
                  "CDVDAudioCodecOmniphony: helper died while accepting end-of-stream PCM");
        return;
      }
    }
    if (!m_staging.empty())
    {
      CLog::Log(LOGERROR,
                "CDVDAudioCodecOmniphony: helper did not accept all end-of-stream PCM in {}ms",
                OMNI_FLUSH_TIMEOUT_MS);
      return;
    }
  }

  if (!m_helper->Send(OP_FLUSH, nullptr, 0))
  {
    CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: could not send the end-of-stream flush");
    return;
  }

  bool acknowledged = false;
  while (!deadline.IsTimePast() && !acknowledged)
  {
    const bool alive = Collect(OMNI_PUMP_SLICE_MS);

    for (const auto& msg : m_helper->TakeMessages())
    {
      CLog::Log(LOGDEBUG, "CDVDAudioCodecOmniphony: helper: {}", msg);
      if (StringUtils::StartsWith(msg, OMNI_FLUSH_MARK))
      {
        acknowledged = true;
        continue;
      }

      // A drain-only first frame can be the first truthful stream report.
      // Preserve the same live head-model, source-label, bed and object
      // information AddData consumes so a short stream's tail has the right
      // description.
      ReadHrirReport(msg);
      ReadOverrideReport(msg);
      const size_t at = msg.find("objects=");
      if (at == std::string::npos)
        continue;
      const int objects = std::atoi(msg.c_str() + at + 8);

      // It can also be the first report of the decoded rate. AddData would
      // re-open at a disagreeing one, but the input has ended and cannot be
      // offered again, so the most this can do is say the tail is off speed.
      const size_t rateAt = msg.find("rate=");
      if (rateAt != std::string::npos)
      {
        const auto reported = static_cast<unsigned int>(std::atoi(msg.c_str() + rateAt + 5));
        if (OmniphonyRateCheck(reported, m_rate, m_pcm != nullptr, m_formatPublished) !=
            OmniphonyRateVerdict::Agrees)
          CLog::Log(LOGWARNING,
                    "CDVDAudioCodecOmniphony: the end of the stream decoded at {}Hz, but the "
                    "render is at {}Hz and there is no input left to re-open with - the tail "
                    "plays at the wrong speed",
                    reported, m_rate);
      }

      const size_t sourceLabelAt = msg.find("source_label=");
      if (sourceLabelAt != std::string::npos)
      {
        const size_t from = sourceLabelAt + 13;
        const size_t end = msg.find(' ', from);
        std::string sourceLabel = msg.substr(from, end == std::string::npos ? end : end - from);
        StringUtils::Replace(sourceLabel, '_', ' ');
        if (sourceLabel != m_sourceLabel)
        {
          m_sourceLabel = std::move(sourceLabel);
          m_infoDirty = true;
        }
      }

      const size_t bedAt = msg.find("bed=");
      if (bedAt != std::string::npos)
      {
        std::string bed = msg.substr(bedAt + 4);
        StringUtils::Trim(bed);
        if (bed != m_bed)
        {
          m_bed = std::move(bed);
          m_infoDirty = true;
        }
      }

      if (objects > 0)
      {
        if (objects != m_objectCount)
        {
          m_objectCount = objects;
          m_infoDirty = true;
        }
      }
      else if (m_objectCount > 0)
      {
        m_objectCount = -1;
        m_infoDirty = true;
      }
    }

    if (!alive && !acknowledged)
    {
      CLog::Log(LOGERROR, "CDVDAudioCodecOmniphony: helper died while draining at end of stream");
      return;
    }
  }

  if (!acknowledged)
    CLog::Log(LOGERROR,
              "CDVDAudioCodecOmniphony: helper did not finish the end-of-stream flush in {}ms",
              OMNI_FLUSH_TIMEOUT_MS);
}

void CDVDAudioCodecOmniphony::Reset()
{
  if (m_fallback)
  {
    m_fallback->Reset();
    return;
  }

  m_drained = false;

  m_parser.Reset();
  m_backlog.clear();

  if (m_pcm)
  {
    // Flushes ffmpeg and drops the resampler, which re-arms the header: what
    // that resampler is holding belongs to where the film used to be, and the
    // bridge is about to be reset and will want describing again.
    m_pcm->Reset();
    m_staging.clear();
    m_headerSent = false;
  }

  // Empties the bank and resets the helper as one operation - see Resync.
  // Nothing is collected here on purpose: whatever the helper is still holding
  // belongs to the old position, and the pump thread has already been told to
  // throw it away as it arrives.
  const bool reset = DropRendered();
  StartPriming(FramesFor(OMNI_PRIME_MS_SEEK));
  // The reset above returns the bridge to expecting a header, so whether the
  // renderer works is an open question again - see ArmRecovery.
  ArmRecovery();
  // A seek is a discontinuity: carrying the limiter's attack/hold/release
  // across it would attenuate the new position because of a peak in the old.
  m_limiter.Reset();

  if (!reset)
    FallBack("the helper did not survive a seek");
}

AEAudioFormat CDVDAudioCodecOmniphony::GetFormat()
{
  // Before the fallback is asked, because settling can be what creates it.
  if (!m_fallback)
    SettleRate();
  if (m_fallback)
    return m_fallback->GetFormat();
  return m_format;
}

void CDVDAudioCodecOmniphony::SettleRate()
{
  /*
   * PAPlayer asks for the format once, after its first packets, and plays the
   * whole track at the answer: unlike CVideoPlayerAudio it has no way to follow
   * a change later. On the object path that answer is the demuxer's rate until
   * the engine has decoded a frame and said otherwise, and for DTS-HD MA with a
   * 96 kHz extension the demuxer's rate is the core's 48 - a track played at
   * half speed. So once a packet has gone in, and before anything has come
   * out, the question waits for the engine's report, and a rate that disagrees
   * is followed here rather than in AddData, the same way.
   *
   * Nothing waits where nothing could be learned. Before any packet the engine
   * has nothing to report - which is when CVideoPlayerAudio asks, at open -
   * once a block has been handed over the player has had its answer, and the
   * PCM path resamples to the rate it opened at.
   */
  if (m_rateSettled || m_formatPublished || m_pcm || !m_helper || !m_fed)
    return;
  // Once per stream: an engine too old to report a rate is not waited for twice.
  m_rateSettled = true;

  XbmcThreads::EndTime<> budget{std::chrono::milliseconds(OMNI_RATE_SETTLE_MS)};
  unsigned int reported = 0;
  while ((reported = m_helper->ReportedRate()) == 0 && !budget.IsTimePast())
  {
    // A helper that died is AddData's and GetData's to fall back from.
    if (!Collect(OMNI_PUMP_SLICE_MS))
      return;
  }

  // An agreeing report stays queued for AddData, which reads the rest of the
  // line. One that disagrees belongs to an engine about to be replaced.
  switch (OmniphonyRateCheck(reported, m_rate, m_pcm != nullptr, m_formatPublished))
  {
    case OmniphonyRateVerdict::Retune:
      if (!ReopenAs(reported))
        FallBack("could not restart the renderer at the stream's own rate");
      break;

    case OmniphonyRateVerdict::Unrenderable:
      CLog::Log(LOGWARNING,
                "CDVDAudioCodecOmniphony: the stream decodes at {}Hz, outside the {}-{}Hz this "
                "path can render",
                reported, OMNI_MIN_RATE, OMNI_MAX_RATE);
      FallBack("the stream decodes at a rate this path cannot render");
      break;

    default:
      break;
  }
}

int CDVDAudioCodecOmniphony::GetBufferSize()
{
  if (m_fallback)
    return m_fallback->GetBufferSize();
  return static_cast<int>((m_out.pcm.size() - m_pcmConsumed) / OMNI_OUT_CHANNELS);
}
