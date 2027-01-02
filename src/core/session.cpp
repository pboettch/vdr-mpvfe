// SPDX-License-Identifier: GPL-2.0-or-later
#include "session.h"

#include <algorithm>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <thread>

namespace vdrfe {

namespace {

// how long one I-frame stands for in trick play: 12 frames at 25 fps
constexpr int64_t kIFrameShow = 12 * 3600;
constexpr int64_t kPtsMask   = (int64_t(1) << 33) - 1;  // 33 bit PTS
// Before the first picture of a new stream the position reported lies this
// far before the frame VDR is expected to send first: VDR's cut mark frame
// (EndPts) can be a B-frame shown before the I-frame VDR resumes at, or its
// first PTS an audio one. VDR's FindIndex() only knows frames sent since
// the flush, so it still finds the first one.
constexpr int64_t kBeforeFirst = 2 * 90000;
// Limits for values from the server, well beyond real ones: VDR's trick
// speeds end at 63, and a FLUSH is meant to wait a moment (still pictures:
// 60 ms).
constexpr int kMaxTrickSpeed = 64;
constexpr int kMaxFlushMs    = 2000;

// set while the data thread handles an in-band control line
thread_local bool in_band_line = false;

// Is `codec` an entry of the comma separated list?
bool has_codec(const std::string &list, const std::string &codec)
{
  size_t start = 0;
  for (;;) {
    size_t comma = list.find(',', start);
    if (list.compare(start, comma == std::string::npos ? std::string::npos : comma - start,
                     codec) == 0)
      return true;
    if (comma == std::string::npos)
      return false;
    start = comma + 1;
  }
}

bool starts_with(const std::string &s, const char *prefix)
{
  return s.compare(0, std::strlen(prefix), prefix) == 0;
}

std::string arg_of(const std::string &s, const char *cmd)
{
  size_t n = std::strlen(cmd);
  return s.size() > n ? s.substr(n) : std::string();
}

} // namespace

Session::Session(IPlayer &player, SendFn send, LogFn log)
    : player_(player), send_(std::move(send)), log_(std::move(log))
{
}

void Session::log(int level, const std::string &m) const
{
  if (log_)
    log_(level, m);
}

void Session::reset()
{
  {
    std::lock_guard<std::mutex> lk(mutex_);
    discard_index_  = 0;
    curpos_         = 0;
    clock_on_       = false;
    clock_gen_      = 0;
    clock_speed_    = 1000;
    clock_sent_gen_ = UINT64_MAX;
    stream_started_ = false;
    ts_mode_        = false;
    format_known_   = false;
    need_psi_       = false;
    player_pes_     = false;
    last_stc_       = -1;
    still_          = false;
    push_until_     = {};
    push_hold_until_ = {};
    last_push_      = {};
    last_key_       = {};
    config_sent_at_ = {};
    rtt_us_         = -1;
    held_answers_   = 0;
    player_.set_stream_format(false);
    audio_pid_      = -1;
    psi_.clear();
    retime_.stop();
    silent_.stop();
    restart_locked();
  }
  {
    std::lock_guard<std::mutex> lk(osd_mutex_);
    osd_.clear();
  }
  player_.osd_changed();
  config_done_ = false;
  live_        = false;
  paused_      = false;
  trick_speed_ = 1;
}

void Session::discard(uint64_t index)
{
  std::lock_guard<std::mutex> lk(mutex_);
  if (index <= discard_index_) {
    if (index != discard_index_)
      log(2, "ignoring delayed DISCARD " + std::to_string(index));
    return;
  }
  discard_index_ = index;
  clock_gen_     = index;
  stats_.discards++;
  restart_locked();
}

void Session::restart_locked(const std::vector<uint8_t> &prefix)
{
  still_data_.clear();
  still_data_gen_ = 0;
  gen_            = player_.restart_stream(prefix);
  need_psi_       = true;   // if the new data is TS (decided on arrival)
  stream_started_ = false;  // live TV is TS, old recordings PES: check again
  gen_pts_        = -1;
  audio_reported_ = false;  // again with the new stream's first audio packet
  psi_.forget_active_audio();
  retime_.reset_timeline();
  silent_.reset();
  push_hold_until_ = {};  // the flush has arrived: positions are fresh again
}

void Session::set_passthrough(const std::string &codecs)
{
  std::lock_guard<std::mutex> lk(mutex_);
  passthrough_ = codecs;
}

std::string Session::stc_push_line(std::chrono::steady_clock::time_point now)
{
  bool tight, held = false, flushed = false;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    // a DISCARD, not any new stream (a stream reopened after a still
    // picture is no flush of the server's)
    bool flush = stats_.discards != held_discards_;
    if (held_answers_ > 0 && !flush &&
        now >= last_key_ + std::chrono::milliseconds(kKeyPushHoldMs)) {
      held_answers_ = 0;  // no flush within the key hold: they were answered
    }
    if (held_answers_ > 0 && (flush || (now >= held_until_ && !held_one_sent_))) {
      // after the flush each one, else one: a request the server read the
      // key for (VDR's Empty() asks before it flushes) may be among them,
      // the others were answered by pushed lines and wait for the flush
      held_answers_--;
      held    = true;
      flushed = flush;
      held_one_sent_ = held_one_sent_ || !flushed;
    } else if (held_answers_ > 0 || now >= push_until_ || now < push_hold_until_) {
      return {};
    }
    tight = tight_;
  }
  if (held) {
    // The flush has arrived: the position after it (before the first new
    // picture), safe whichever request takes it. Or no flush came in time:
    // the position now, as the answer would have been.
    int64_t stc = current_stc(tight);
    log(2, std::string("held position answer sent ") +
               (flushed ? "after the flush" : "without a flush") + ": " + std::to_string(stc));
    return "STC " + std::to_string(stc);
  }
  // never push the old position after a flush: the plugin takes any STC
  // line as the answer to its next request
  bool fresh = false;
  int64_t stc = current_stc(tight, &fresh);
  if (!fresh)
    return {};
  std::lock_guard<std::mutex> lk(mutex_);
  stats_.stc_pushes++;
  last_push_ = now;
  return "STC " + std::to_string(stc);
}

bool Session::note_stc_poll(std::chrono::steady_clock::time_point now)
{
  auto &oldest = stc_polls_[stc_poll_count_ % kTightPolls];
  bool tight   = stc_poll_count_ >= kTightPolls &&
               now - oldest <= std::chrono::milliseconds(kTightPollMs);
  oldest = now;
  stc_poll_count_++;
  return tight;
}

void Session::key_sent(std::chrono::steady_clock::time_point now)
{
  std::lock_guard<std::mutex> lk(mutex_);
  push_hold_until_ = now + std::chrono::milliseconds(kKeyPushHoldMs);
  last_key_        = now;
}

void Session::config_sent(std::chrono::steady_clock::time_point now)
{
  std::lock_guard<std::mutex> lk(mutex_);
  config_sent_at_ = now;
  rtt_us_         = -1;
}

bool Session::answered_by_push(std::chrono::steady_clock::time_point now) const
{
  using std::chrono::microseconds;
  using std::chrono::milliseconds;
  if (rtt_us_ < 0 || now >= push_hold_until_)
    return false;  // round trip unknown, or no key since the last flush
  // Sent before the server read the key: it arrives within a round trip
  // of the key; one sent after the server read it (VDR asks for the
  // position on most keys before it flushes) a few ms of VDR's key handling
  // later. No threshold separates them always. Holding one too many costs
  // only time (one held answer goes out without a flush, see
  // stc_push_line), answering one too many can freeze replay: err on the
  // long side.
  if (now - last_key_ >= microseconds(rtt_us_ + std::max(1000, rtt_us_ / 8)))
    return false;
  // lines pushed up to the key (every kStcPushMs while pushing)
  return last_push_ + milliseconds(20) >= last_key_ && last_push_ <= last_key_;
}

void Session::wait_for_stream_data()
{
  if (in_band_line || player_.stc() >= 0)
    return;  // the data thread itself, or a picture is on screen
  std::unique_lock<std::mutex> lk(mutex_);
  if (!format_known_ || retime_.active() || gen_pts_ >= 0 || waited_gen_ == gen_)
    return;
  waited_gen_  = gen_;
  uint64_t gen = gen_;
  auto t0      = std::chrono::steady_clock::now();
  bool got     = data_cv_.wait_for(lk, std::chrono::milliseconds(kFirstDataWaitMs),
                                   [&] { return gen_ != gen || gen_pts_ >= 0; });
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
  log(2, got ? "position request right after a flush: the new data came " +
                   std::to_string(ms) + " ms later"
             : "position request right after a flush: no new data within " +
                   std::to_string(kFirstDataWaitMs) + " ms");
}

int64_t Session::current_stc(bool tight_polling, bool *fresh)
{
  int64_t stc = player_.stc();
  if (fresh)
    *fresh = true;
  std::lock_guard<std::mutex> lk(mutex_);
  if (tight_polling && retime_.active() && retime_.last_picture().second >= 0) {
    // VDR has reached the start (or end) of the recording and waits for
    // the frontend to show the last picture: it plays on when the first
    // frame is reported, or at the reported picture once the position has
    // not moved for 3 s. The pictures it still has buffered trickle out
    // (about one HD I-frame in 4 s) and mpv shows each only after the
    // next one has started, so the picture on screen stays put for
    // seconds, far from the start. Report the newest picture received:
    // VDR plays on from the earliest point it has sent (lessons.md).
    if (tight_logged_gen_ != gen_) {
      tight_logged_gen_ = gen_;
      log(2, "server polls the position in a tight loop (start or end of the "
             "recording): reporting the newest trick picture received");
    }
    last_stc_ = retime_.last_picture().second;
    return last_stc_;
  }
  if (retime_.has_timeline()) {
    int64_t o = retime_.original_for(stc);
    if (o >= 0)
      stc = o;
  }
  // After a flush nothing is on screen until the first new picture. VDR
  // 2.8 then may compare every STC with the frame at the last cut mark
  // (EndPts, "Pause at last mark" / "Skip edited parts"): Play at that
  // mark sends the mark's frame and asks before sending more, so any
  // position at or after the mark pauses replay for good before a picture
  // of the new stream was shown. Report one kBeforeFirst before the frame
  // expected first: the first PTS of the new data once it is here, else
  // the last position (VDR resumes at the frame closest to it). Outside
  // trick play only; 0 would be a jump to the start (lessons.md).
  if (stc < 0) {
    if (retime_.active())
      return last_stc_;
    if (gen_pts_ >= 0) {
      if (first_pts_logged_gen_ != gen_) {
        first_pts_logged_gen_ = gen_;
        log(2, "no picture of the new stream shown yet: reporting a position "
               "before its first one");
      }
      last_stc_ = gen_pts_;  // where it will be once that picture is shown
    } else if (fresh) {
      *fresh = false;  // only the old position: never pushed unasked
    }
    if (last_stc_ < 0)
      return last_stc_;
    return (last_stc_ - kBeforeFirst) & kPtsMask;
  }
  last_stc_ = stc;
  return stc;
}

std::string Session::clock_line(std::chrono::steady_clock::time_point now)
{
  uint64_t gen;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!clock_on_)
      return {};
    gen = gen_;
  }
  int64_t stc = player_.stc();
  std::lock_guard<std::mutex> lk(mutex_);
  if (stc < 0)
    return {};  // nothing of this stream on screen: the server knows better
  // A DISCARD came in meanwhile: stc is the old stream's position, and
  // reported under the new generation it held the server's PACE back
  // (the plugin took the client for seconds behind).
  if (gen != gen_)
    return {};
  if (retime_.has_timeline()) {
    int64_t o = retime_.original_for(stc);
    if (o < 0)
      return {};
    stc = o;
  }
  stc &= kPtsMask;
  bool due = clock_sent_gen_ != clock_gen_ || clock_sent_speed_ != clock_speed_ ||
             (clock_speed_ == 0 && stc != clock_sent_pts_) ||
             now - clock_sent_at_ >= std::chrono::milliseconds(kClockReportMs);
  if (!due)
    return {};
  clock_sent_gen_   = clock_gen_;
  clock_sent_pts_   = stc;
  clock_sent_speed_ = clock_speed_;
  clock_sent_at_    = now;
  return "CLOCK " + std::to_string(clock_gen_) + " " + std::to_string(stc) + " " +
         std::to_string(clock_speed_) + " 0";
}

void Session::apply_trick_speed(int speed, bool backwards)
{
  // xineliboutput semantics:  0 = pause, +-1 = normal,
  // n > 1 = slow (each frame shown n times), n < -1 = fast (every n'th frame)
  trick_speed_ = speed;
  paused_      = (speed == 0);
  double s;
  bool trick = backwards;
  if (speed == 0)
    s = 0;
  else if (speed == 1 || speed == -1)
    s = 1;
  else if (speed > 1)
    s = 1.0 / speed;
  else {
    s     = -speed;
    trick = true;
  }
  // "Backwards" marks I-frame-only trick play (xineliboutput sends it for
  // fast forward too, after a flush): the timestamps are meaningless and
  // get rewritten; every picture is shown 12 frames / speed (as xine did).
  bool iframes = false, iframe_audio = false;
  if (backwards && speed != 0 && speed != 1 && speed != -1) {
    int vpid = -1;
    bool h264 = false;
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto &es : psi_.streams())
      if (es.is_video()) {
        vpid = es.pid;
        h264 = es.stream_type == 0x1b;
        break;
      }
    if (ts_mode_ ? vpid >= 0 : format_known_) {
      // PES streams (old recordings): all video PES, MPEG-1/2 only
      int64_t interval = speed < 0 ? kIFrameShow / -speed : kIFrameShow * speed;
      retime_.start(ts_mode_ ? vpid : -1, interval, ts_mode_ && h264);
      iframes = true;
      s       = 1;
      // passthrough: silence on the selected AC-3 / E-AC-3 track (TS only)
      silent_.stop();
      for (const auto &es : psi_.streams()) {
        if (!ts_mode_ || es.pid != audio_pid_)
          continue;
        if (es.stream_type == 0x81 && has_codec(passthrough_, "ac3"))
          silent_.start(es.pid, false);
        else if (es.stream_type == 0x87 && has_codec(passthrough_, "eac3"))
          silent_.start(es.pid, true);
      }
      iframe_audio = silent_.active();
    } else {
      log(2, "I-frame trick mode without known video PID");
    }
  } else if (speed != 0) {
    // keep the timeline until the next flush: GETSTC still needs it
    std::lock_guard<std::mutex> lk(mutex_);
    retime_.stop();
    silent_.stop();
  } else {
    std::lock_guard<std::mutex> lk(mutex_);
    iframes      = retime_.active();  // paused in trick mode
    iframe_audio = iframes && silent_.active();
  }
  player_.set_playback(s, trick, iframes, iframe_audio);
  {
    // I-frame trick play: the position is the picture, it does not run
    std::lock_guard<std::mutex> lk(mutex_);
    clock_speed_ = iframes ? 0 : int(s * 1000 + 0.5);
  }
  if (iframes && !iframe_mode_) {
    // VDR flushes (DISCARD) right before TRICKSPEED, so the stream was
    // reopened with the probe settings of normal play: reopen it once more
    // (still empty) so the demuxer probes for the I-frame trickle
    std::lock_guard<std::mutex> lk(mutex_);
    restart_locked();
  }
  iframe_mode_ = iframes;
}

void Session::handle_line(const std::string &line)
{
  log(3, "<- " + line);
  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (rtt_us_ < 0 && config_sent_at_ != std::chrono::steady_clock::time_point{}) {
      rtt_us_ = int(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - config_sent_at_).count());
      log(2, "round trip to the server: " + std::to_string(rtt_us_ / 1000.0) + " ms");
    }
  }
  int i1 = 0, i2 = 0, i3 = 0;
  int64_t l1 = 0;
  uint64_t u1 = 0;

  if (starts_with(line, "DISCARD ")) {
    if (std::sscanf(line.c_str() + 8, "%" SCNu64 " %d", &u1, &i1) >= 1)
      discard(u1);

  } else if (starts_with(line, "STREAMPOS ")) {
    if (std::sscanf(line.c_str() + 10, "%" SCNu64, &u1) == 1) {
      std::lock_guard<std::mutex> lk(mutex_);
      curpos_        = u1;
      discard_index_ = u1;
      restart_locked();
    }

  } else if (starts_with(line, "TOKEN ")) {
    std::sscanf(line.c_str() + 6, "%d", &token_);

  } else if (starts_with(line, "SYNC")) {
    send_("RESULT " + std::to_string(token_) + " 1");

  } else if (starts_with(line, "GETSTC")) {
    auto now   = std::chrono::steady_clock::now();
    bool tight = note_stc_poll(now);
    bool hold;
    {
      std::lock_guard<std::mutex> lk(mutex_);
      hold = answered_by_push(now);
      if (hold) {
        if (held_answers_++ == 0) {
          held_discards_ = stats_.discards;
          held_until_ = last_key_ + std::chrono::microseconds(rtt_us_) +
                        std::chrono::milliseconds(kDeferredAnswerMs);
          held_one_sent_ = false;
        }
        stats_.stc_held++;
      }
    }
    if (hold) {
      log(2, "position request sent before the key reached the server, already answered "
             "by a pushed line: the answer waits for the flush");
    } else {
      wait_for_stream_data();
      send_("STC " + std::to_string(current_stc(tight)));
    }
    {
      std::lock_guard<std::mutex> lk(mutex_);
      tight_      = tight;
      push_until_ = now + std::chrono::milliseconds(kStcPushWindowMs);
      stats_.stc_polls++;
    }
    if (on_stc_poll)
      on_stc_poll();

  } else if (starts_with(line, "FLUSH ")) {
    int timeout = 0, frame = 0;
    uint64_t offset = 0;
    std::sscanf(line.c_str() + 6, "%d %" SCNu64 " %d", &timeout, &offset, &frame);
    timeout = std::clamp(timeout, 0, kMaxFlushMs);
    // wait until all data up to `offset` has been received
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
    for (;;) {
      {
        std::lock_guard<std::mutex> lk(mutex_);
        if (curpos_ >= offset)
          break;
      }
      if (std::chrono::steady_clock::now() >= deadline)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    {
      // still picture (VDR's Goto while paused): STILL 1 comes before the
      // picture and FLUSH after it; end the stream now that it is in, so
      // that mpv shows it (it holds the last picture back until more data
      // follows, and none will)
      std::lock_guard<std::mutex> lk(mutex_);
      if (still_ && stream_started_ && ended_gen_ != gen_) {
        ended_gen_ = gen_;
        log(2, "still picture complete: ending the stream to show it");
        player_.end_stream(gen_);
      }
    }
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now()).count();
    int r = player_.drain(int(std::max<int64_t>(5, left)));
    send_("RESULT " + std::to_string(token_) + " " + std::to_string(r));

  } else if (starts_with(line, "TRICKSPEED ")) {
    if (std::sscanf(line.c_str() + 11, "%d", &i1) == 1)
      apply_trick_speed(std::clamp(i1, -kMaxTrickSpeed, kMaxTrickSpeed), line.find("Back") != std::string::npos);

  } else if (starts_with(line, "STILL ")) {
    // xineliboutput's StillPicture: STILL 1, the picture (three times), FLUSH
    if (std::sscanf(line.c_str() + 6, "%d", &i1) == 1) {
      std::lock_guard<std::mutex> lk(mutex_);
      still_ = i1 != 0;
    }

  } else if (starts_with(line, "LIVE ")) {
    if (std::sscanf(line.c_str() + 5, "%d", &i1) == 1) {
      live_ = i1 != 0;
      player_.set_live(live_);
    }

  } else if (starts_with(line, "NOVIDEO ")) {
    if (std::sscanf(line.c_str() + 8, "%d", &i1) == 1)
      player_.set_no_video(i1 != 0);

  } else if (starts_with(line, "VOLUME ")) {
    if (std::sscanf(line.c_str() + 7, "%d", &i1) == 1)
      player_.set_volume(i1);

  } else if (starts_with(line, "AUDIODELAY ")) {
    // xineliboutput: value in ms
    if (std::sscanf(line.c_str() + 11, "%d", &i1) == 1)
      player_.set_audio_delay_ms(i1);

  } else if (starts_with(line, "DEINTERLACE ")) {
    std::string m = arg_of(line, "DEINTERLACE ");
    player_.set_deinterlace(!(m.empty() || m == "none"));

  } else if (starts_with(line, "BLANK")) {
    // sent in-band right after DISCARD when the picture should go black
    std::lock_guard<std::mutex> lk(mutex_);
    restart_locked();

  } else if (starts_with(line, "CONFIG END")) {
    config_done_ = true;

  } else if (line == "EXT" || starts_with(line, "EXT ")) {
    // the extensions the server enabled (answer to our EXT request)
    std::lock_guard<std::mutex> lk(mutex_);
    clock_on_ = (" " + line + " ").find(" CLOCK ") != std::string::npos;
    log(2, "server extensions:" + line.substr(3));

  } else if (starts_with(line, "CLOCKGEN ")) {
    // the stream generation at the time we were configured (we missed its DISCARD)
    if (std::sscanf(line.c_str() + 9, "%" SCNu64, &u1) == 1) {
      std::lock_guard<std::mutex> lk(mutex_);
      if (u1 > clock_gen_)
        clock_gen_ = u1;
    }

  } else if (starts_with(line, "VERSION ")) {
    server_version_ = arg_of(line, "VERSION ");

  } else if (starts_with(line, "GRAB ")) {
    send_("GRAB " + std::to_string(token_) + " 0");

  } else if (starts_with(line, "PLAYFILE") || starts_with(line, "GETLENGTH") ||
             starts_with(line, "GETPOS") || starts_with(line, "GETAUTOPLAYSIZE")) {
    // media player (files streamed from the server) is not supported yet
    if (starts_with(line, "PLAYFILE "))
      log(1, "media player not supported: " + line);
    send_("RESULT " + std::to_string(token_) + " -1");

  } else if (starts_with(line, "POLL")) {
    send_("POLL 100");

  } else {
    // Settings meant for xine (post plugins, equalizer, overscan, SCR
    // tuning, ...) and informational messages.
    static const char *ignored[] = {
      "AUDIOCOMPRESSION", "AUDIOSURROUND", "SPEAKERS", "EQUALIZER", "POST ",
      "OVERSCAN", "VIDEO_PROPERTIES", "SCR ", "HDMODE", "CLEAR", "MASTER",
      "AUDIOSTREAM", "SPUSTREAM", "SUBSTREAM", "EVENT ", "EXTSUBSIZE", "SUBTITLES",
      "VO_ASPECT", "SEEK ",
    };
    for (auto *ig : ignored)
      if (starts_with(line, ig))
        return;
    log(1, "unknown control message: " + line);
  }
  (void)i2;
  (void)i3;
  (void)l1;
}

void Session::handle_osd(OsdCommand &&cmd)
{
  bool changed;
  std::string err;
  {
    std::lock_guard<std::mutex> lk(osd_mutex_);
    changed = osd_.apply(cmd, &err);
  }
  {
    std::lock_guard<std::mutex> lk(mutex_);
    stats_.osd_cmds++;
  }
  if (!err.empty())
    log(1, err);
  if (changed)
    player_.osd_changed();
}

void Session::handle_frame(DataFrame &&f)
{
  if (f.stream == kSidControl) {
    // in-band control message: "CMD\r\n\0"
    std::string s(f.payload.begin(), f.payload.end());
    size_t e = s.find_first_of("\r\n");
    if (e != std::string::npos)
      s.resize(e);
    while (!s.empty() && s.back() == '\0')
      s.pop_back();
    if (!s.empty()) {
      in_band_line = true;  // a GETSTC here must not wait for data
      handle_line(s);
      in_band_line = false;
    }
    return;
  }
  if (f.stream != kSidVdr)
    return;  // PIP / padding not supported

  uint64_t gen;
  std::vector<uint8_t> psi, silence;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    stats_.frames++;
    if (f.pos < discard_index_) {
      stats_.dropped++;
      return;
    }
    curpos_ = f.pos + f.payload.size();
    stats_.bytes += f.payload.size();
    if (!f.payload.empty()) {
      last_data_ = std::chrono::steady_clock::now();
      if (ended_gen_ == gen_) {
        // the stream was ended to show its last pictures, but more came
        std::vector<uint8_t> prefix;
        if (still_data_gen_ == gen_)
          prefix.swap(still_data_);
        log(2, std::string("data after the end of the stream: reopening") +
                   (prefix.empty() ? "" : " with the still picture before it"));
        restart_locked(prefix);
      }
    }
    if (!stream_started_ && !f.payload.empty()) {
      stream_started_ = true;
      PayloadKind k   = classify_payload(f.payload.data(), f.payload.size());
      if (k != PayloadKind::Unknown) {
        bool ts = k == PayloadKind::TransportStream;
        if (ts != ts_mode_ || !format_known_)
          log(2, ts ? "stream format: MPEG-TS" : "stream format: MPEG-PES");
        ts_mode_      = ts;
        format_known_ = true;
        if (player_pes_ != !ts) {
          // the player opened this (still empty) stream for the other
          // format: tell it and open it again
          player_pes_ = !ts;
          player_.set_stream_format(player_pes_);
          restart_locked();
          stream_started_ = true;
        }
      }
      if (!ts_mode_)
        need_psi_ = false;
    }
    if (gen_pts_ < 0 && format_known_ && !f.payload.empty()) {
      gen_pts_ = first_pts(f.payload.data(), f.payload.size(), ts_mode_);
      if (gen_pts_ >= 0) {
        log(3, "first PTS of stream " + std::to_string(gen_) + ": " + std::to_string(gen_pts_));
        data_cv_.notify_all();
      }
    }
    if (ts_mode_ && need_psi_ && !f.payload.empty()) {
      // After a flush the demuxer starts from scratch. If the new data
      // does not begin with a PAT (channel switch: the server sends the
      // new PAT/PMT first), repeat the last known PAT/PMT (seek or trick
      // mode change within the same stream).
      need_psi_ = false;
      bool starts_with_pat = f.payload.size() >= 3 && f.payload[0] == 0x47 &&
                             (f.payload[1] & 0x1f) == 0 && f.payload[2] == 0;
      if (!starts_with_pat)
        psi = psi_.psi();
    }
    if (retime_.active()) {
      size_t before = retime_.pictures();
      if (ts_mode_)
        retime_.process(f.payload.data(), f.payload.size());
      else
        retime_.process_pes(f.payload.data(), f.payload.size());
      if (retime_.pictures() != before) {
        auto pic = retime_.last_picture();
        log(3, "trick picture " + std::to_string(retime_.pictures()) + ": pts " +
                   std::to_string(pic.second) + " -> " + std::to_string(pic.first));
        // silence from the first picture of this stream to one picture
        // interval past the newest: the audio clock never waits for
        // pictures already here
        if (silent_.active() && ts_mode_)
          silent_.fill(retime_.first_picture(), pic.first + retime_.interval(), silence);
      }
    }
    if (ts_mode_) {
      psi_.feed(f.payload.data(), f.payload.size());
      // audio_pid_ outlives a flush: trick play silence needs the track of
      // the stream before it
      int apid = psi_.active_audio_pid();
      if (apid >= 0 && (apid != audio_pid_ || !audio_reported_)) {
        audio_pid_      = apid;
        audio_reported_ = true;
        player_.set_audio_pid(apid);
      }
    }
    gen = gen_;
    if (still_ && !f.payload.empty()) {
      if (still_data_gen_ != gen_) {
        still_data_.clear();
        still_data_gen_ = gen_;
      }
      if (still_data_.size() + psi.size() + f.payload.size() <= kMaxStillData) {
        still_data_.insert(still_data_.end(), psi.begin(), psi.end());
        still_data_.insert(still_data_.end(), f.payload.begin(), f.payload.end());
      } else {
        still_data_gen_ = 0;  // too big for a still picture: keep nothing
        still_data_.clear();
      }
    }
  }
  if (!psi.empty())
    player_.write(gen, psi.data(), psi.size());
  player_.write(gen, f.payload.data(), f.payload.size());
  if (!silence.empty())
    player_.write(gen, silence.data(), silence.size());
}

void Session::tick(std::chrono::steady_clock::time_point now)
{
  // Paused with nothing of the stream shown: VDR 2.8 at the last cut mark
  // (Play from the still there reports the mark, VDR pauses and then sends
  // the mark's frames). A paused decoder holds them back (B-frame reorder)
  // and the screen stays black.
  bool nothing_shown = player_.stc() < 0;
  std::lock_guard<std::mutex> lk(mutex_);
  bool paused_unshown = paused_ && nothing_shown && !live_;
  if (!(retime_.active() || still_ || paused_unshown) || !stream_started_ ||
      ended_gen_ == gen_)
    return;
  if (now - last_data_ < std::chrono::milliseconds(kTrickIdleMs))
    return;
  ended_gen_ = gen_;
  log(2, std::string("no ") +
             (still_ ? "still picture" : retime_.active() ? "trick play" : "more") +
             " data for " + std::to_string(kTrickIdleMs) +
             " ms: ending the stream to show the last pictures");
  player_.end_stream(gen_);
}

} // namespace vdrfe
