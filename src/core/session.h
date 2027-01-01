// SPDX-License-Identifier: GPL-2.0-or-later
//
// Protocol logic of a xineliboutput remote frontend, independent of the
// network I/O and of the media player. The network layer feeds control
// lines, OSD commands and data frames; the session drives an IPlayer and
// sends replies through a callback.
#pragma once

#include "osd_compositor.h"
#include "stream_parsers.h"
#include "silent_audio.h"
#include "ts_psi.h"
#include "ts_retime.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace vdrfe {

// What the session needs from the media player. All methods may be called
// from the control thread or the data thread.
class IPlayer {
public:
  virtual ~IPlayer() = default;

  // Drop everything buffered and start a new demuxer session. `prefix`
  // (PAT/PMT) is delivered before any further data. Returns the new
  // stream generation.
  virtual uint64_t restart_stream(const std::vector<uint8_t> &prefix) = 0;

  // Queue stream data for generation `gen` (data for an older generation
  // is dropped). May block for flow control; returns false if the player
  // is shutting down.
  virtual bool write(uint64_t gen, const uint8_t *data, size_t len) = 0;

  // Playback speed control. speed: 0 = paused, 1 = normal, 0.5 = slow,
  // 4 = fast. `trick` is set for trick modes (no audio output).
  // `iframes`: the stream carries only I-frames, with timestamps rewritten
  // by the session; play it at `speed`. Audio tracks are disabled unless
  // `iframe_audio`: then the session adds silent frames to the selected
  // track (passthrough, see SilentAudio) and it stays selected.
  virtual void set_playback(double speed, bool trick, bool iframes, bool iframe_audio) = 0;
  // End stream generation `gen` once its queued data has been played: the
  // demuxer and decoder then hand out the pictures they still hold, and
  // the last one stays on screen.
  virtual void end_stream(uint64_t gen) = 0;
  virtual void set_live(bool live) = 0;
  virtual void set_volume(int percent) = 0;
  virtual void set_audio_delay_ms(int ms) = 0;
  virtual void set_deinterlace(bool on) = 0;
  virtual void set_no_video(bool novideo) = 0;
  // Audio PID of the stream since the last restart_stream, from its first
  // audio packet on; again when VDR switches tracks.
  virtual void set_audio_pid(int pid) = 0;
  // Format of the streams that follow (from the next restart_stream on):
  // MPEG-TS, or PES (old recordings), which demuxers cannot reliably detect.
  virtual void set_stream_format(bool pes) = 0;

  // PTS (90 kHz) of the picture on screen; -1 while none is shown (after
  // a flush) or unknown.
  virtual int64_t stc() = 0;

  // Wait until queued data has been played. Returns the number of
  // "buffers" still pending (0 = drained).
  virtual int drain(int timeout_ms) = 0;

  // The OSD changed; the player should render compositor state.
  virtual void osd_changed() = 0;
};

class Session {
public:
  using SendFn = std::function<void(const std::string &line)>;  // without CRLF
  using LogFn  = std::function<void(int level, const std::string &msg)>;

  Session(IPlayer &player, SendFn send, LogFn log = nullptr);

  // From the control connection (after the greeting).
  void handle_line(const std::string &line);
  void handle_osd(OsdCommand &&cmd);
  // From the data connection.
  void handle_frame(DataFrame &&frame);

  // Called after (re)connect, before CONFIG is sent.
  void reset();

  // Thread-safe snapshot access for the renderer.
  template <class F> void with_osd(F &&f)
  {
    std::lock_guard<std::mutex> lk(osd_mutex_);
    f(osd_);
  }

  bool config_done() const { return config_done_; }
  bool live() const { return live_; }
  std::string server_version() const { return server_version_; }

  struct Stats {
    uint64_t frames = 0, bytes = 0, dropped = 0, discards = 0, osd_cmds = 0;
    uint64_t stc_polls = 0, stc_pushes = 0, stc_held = 0;
  };
  // Call regularly (every ~200 ms). In I-frame trick play, still mode and
  // when paused with nothing of the stream on screen,
  // ends the player's stream when the server has sent nothing for kTrickIdleMs:
  // the demuxer and mpv hold back the last pictures until more data
  // follows, which never comes at the start or end of a recording, where
  // VDR waits for the frontend to report the last picture (lessons.md).
  void tick(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
  static constexpr int kTrickIdleMs = 500;

  // Position pushing: each GETSTC costs VDR's replay thread a network round
  // trip, and at the start/end of a recording or before the last cut mark
  // (VDR 2.8) it asks on every turn of its loop, which over a slow link
  // throttles replay. The plugin takes any "STC" line as the answer to the
  // pending request, so while the server polls, the client sends its
  // position unasked every kStcPushMs, for kStcPushWindowMs after the last
  // GETSTC: each request is then answered within a few ms (lessons.md).
  // Returns the line to send now, empty when no push is due.
  std::string stc_push_line(std::chrono::steady_clock::time_point now =
                                std::chrono::steady_clock::now());
  static constexpr int kStcPushMs       = 3;
  static constexpr int kStcPushWindowMs = 250;
  // A key can make the server flush (Play, jumps, trick play). Lines pushed
  // after the key was sent may reach it after the flush, and the plugin
  // takes the first one as the answer to its next request: a position of
  // the old picture (VDR 2.8: the still at the last cut mark) then pauses
  // replay before anything new is shown. Call before sending a key: no
  // pushes until the next flush arrives, or kKeyPushHoldMs have passed.
  void key_sent(std::chrono::steady_clock::time_point now =
                    std::chrono::steady_clock::now());
  static constexpr int kKeyPushHoldMs = 1000;
  // The answer to a request already answered by a pushed line is one line
  // too many: the plugin keeps it as the answer to its next request. A
  // request that arrives less than a round trip after a key, while lines
  // were pushed up to the key, was sent before the server read the key and
  // was answered by them; the explicit answer would leave after the key and
  // could reach the server after the flush (VDR 2.8: the still picture at
  // the last cut mark, replay paused before anything new is shown). Such an
  // answer waits for the flush and then carries the position after it.
  // Without a flush a round trip plus kDeferredAnswerMs after the key, one
  // of them goes out with the position as it is (the server may have read
  // the key and asked before flushing: VDR's Empty()); the others still
  // wait for the flush and are dropped when the key hold ends (a key that
  // flushes nothing). The round trip is timed from CONFIG to the server's
  // first reply (config_sent()).
  void config_sent(std::chrono::steady_clock::time_point now =
                       std::chrono::steady_clock::now());
  static constexpr int kDeferredAnswerMs = 100;
  // A held answer is due (stc_push_line() returns it): keep calling.
  bool answer_held() const
  {
    std::lock_guard<std::mutex> lk(mutex_);
    return held_answers_ > 0;
  }
  // A GETSTC right after a flush can come before the new data: the plugin
  // writes data from its own queue, 30-40 ms behind the control lines on a
  // LAN. Before answering the first one of a stream, wait this long at most
  // for the new data (VDR gives up on an answer after 300 ms).
  static constexpr int kFirstDataWaitMs = 150;
  // CLOCK extension (mpvfe server plugin, docs/server-plugin.md): the
  // client reports the picture on screen, "CLOCK <gen> <pts> <speed> <age>"
  // (gen: position of the last DISCARD, speed in 1/1000, 0 in I-frame trick
  // play and pause; age in us), and the server answers VDR's position
  // requests itself. Reports go out when a picture of a new stream is
  // shown, when the speed changes, for every new picture while the
  // position does not run on its own, and every kClockReportMs.
  // Returns the line to send now, empty when none is due; call every few
  // ms (kClockPollMs).
  std::string clock_line(std::chrono::steady_clock::time_point now =
                             std::chrono::steady_clock::now());
  static constexpr int kClockReportMs = 200;
  static constexpr int kClockPollMs = 20;
  bool clock_on() const
  {
    std::lock_guard<std::mutex> lk(mutex_);
    return clock_on_;
  }

  // Called after each GETSTC answered (wakes the pushing thread).
  std::function<void()> on_stc_poll;

  // Audio codecs passed undecoded to the output ("ac3,eac3", mpv's
  // audio-spdif; empty: none). With AC-3 or E-AC-3 among them, I-frame
  // trick play keeps a matching selected track alive with silence.
  void set_passthrough(const std::string &codecs);

  Stats stats() const
  {
    std::lock_guard<std::mutex> lk(mutex_);
    return stats_;
  }

private:
  void log(int level, const std::string &m) const;
  void discard(uint64_t index);
  void apply_trick_speed(int speed, bool backwards);
  void restart_locked(const std::vector<uint8_t> &prefix = {});
  // `fresh` (optional): false when the value is only the last position
  // repeated, as nothing of the current stream is known yet
  int64_t current_stc(bool tight_polling, bool *fresh = nullptr);
  // A GETSTC already answered by a pushed line (see key_sent); mutex_ held
  bool answered_by_push(std::chrono::steady_clock::time_point now) const;
  void    wait_for_stream_data();
  bool    note_stc_poll(std::chrono::steady_clock::time_point now);

  IPlayer &player_;
  SendFn   send_;
  LogFn    log_;

  mutable std::mutex mutex_;     // stream position state
  uint64_t discard_index_ = 0;
  uint64_t curpos_        = 0;
  uint64_t gen_           = 0;
  bool     stream_started_ = false;  // format of the data since the last flush checked
  bool     format_known_   = false;
  bool     player_pes_     = false;  // format the player was told
  bool     ts_mode_       = false;
  bool     need_psi_      = false;  // insert cached PAT/PMT before next data
  TsPsiCache psi_;
  TsRetimer  retime_;             // I-frame trick mode timestamps
  bool       iframe_mode_ = false;  // last set_playback(..., iframes)
  bool       still_       = false;  // STILL 1: one picture follows (paused + jump)
  // What the player got of a still picture's stream (with the PAT/PMT put
  // before it): when data follows after the stream was ended to show the
  // picture (Play without a flush: xineliboutput's IBP trick speed), the
  // new stream starts with it, so that the decoder has the I-frame the
  // following frames refer to. VDR 2.8 at the last cut mark sends a few of
  // them and pauses: without the I-frame nothing could be shown.
  std::vector<uint8_t> still_data_;
  uint64_t   still_data_gen_ = 0;
  static constexpr size_t kMaxStillData = 4 * 1024 * 1024;
  SilentAudio silent_;            // silence for passthrough in trick play
  std::string passthrough_;
  std::chrono::steady_clock::time_point last_data_{};  // last stream data
  uint64_t   ended_gen_   = UINT64_MAX;  // generation ended by tick()
  int64_t    last_stc_    = -1;  // last position reported to the server
  int64_t    gen_pts_     = -1;  // first PTS in this stream's data (-1: none yet)
  std::condition_variable data_cv_;  // gen_pts_ found
  uint64_t   waited_gen_  = UINT64_MAX;  // stream for which GETSTC waited
  uint64_t   first_pts_logged_gen_ = UINT64_MAX;
  // GETSTC in a tight loop: VDR at the start or end of a recording in trick
  // play (cDvbPlayer::Action). Other users (progress display, Empty()) poll
  // a few times a second at most.
  static constexpr size_t kTightPolls  = 8;    // this many GETSTC
  static constexpr int    kTightPollMs = 200;  // within this time
  std::array<std::chrono::steady_clock::time_point, kTightPolls> stc_polls_{};
  size_t     stc_poll_count_ = 0;
  uint64_t   tight_logged_gen_ = UINT64_MAX;
  bool       tight_ = false;  // last GETSTC came in a tight loop
  std::chrono::steady_clock::time_point push_until_{};
  std::chrono::steady_clock::time_point last_push_{};    // last pushed line
  std::chrono::steady_clock::time_point last_key_{};     // key_sent()
  std::chrono::steady_clock::time_point config_sent_at_{};
  int        rtt_us_ = -1;          // CONFIG to the first reply; -1: unknown
  int        held_answers_ = 0;     // answers waiting for the flush
  bool       held_one_sent_ = false;  // one went out without a flush
  uint64_t   held_discards_ = 0;    // stats_.discards when they were held
  std::chrono::steady_clock::time_point held_until_{};
  std::chrono::steady_clock::time_point push_hold_until_{};  // key_sent()
  int      audio_pid_     = -1;
  bool     audio_reported_ = false;  // audio_pid_ told for the current stream
  Stats    stats_;
  // CLOCK extension
  bool     clock_on_       = false;
  uint64_t clock_gen_      = 0;     // DISCARD position (or CLOCKGEN) of this stream
  int      clock_speed_    = 1000;  // playing speed in 1/1000 for the reports
  uint64_t clock_sent_gen_ = UINT64_MAX;
  int64_t  clock_sent_pts_ = -1;
  int      clock_sent_speed_ = -1;
  std::chrono::steady_clock::time_point clock_sent_at_{};

  std::mutex    osd_mutex_;
  OsdCompositor osd_;

  int  token_       = 0;
  bool live_        = false;
  bool paused_      = false;
  bool config_done_ = false;
  int  trick_speed_ = 1;
  std::string server_version_;
};

} // namespace vdrfe
