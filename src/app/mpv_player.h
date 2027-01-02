// SPDX-License-Identifier: GPL-2.0-or-later
//
// IPlayer implementation on top of libmpv: the TS stream is fed through a
// custom stream protocol ("vdrfe://<generation>"), the VDR OSD is shown with
// mpv's overlay-add, and keys are captured with an input section that sends
// every key back to us as a script-binding message.
#pragma once

#include "options.h"
#include "session.h"
#include "stream_buffer.h"

#include <atomic>
#include <cstdio>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct mpv_handle;

namespace vdrfe {

class MpvPlayer : public IPlayer {
public:
  explicit MpvPlayer(const Options &opts);
  ~MpvPlayer() override;

  bool init(std::string &error);

  // OSD source (must be set before run()).
  void set_session(Session *s) { session_ = s; }

  // Called with the text after "KEY " (e.g. "XKeySym Up" or "Menu").
  std::function<void(const std::string &)> on_key;
  // Called about every 100 ms from the event loop thread.
  std::function<void()> on_tick;
  std::function<void(int level, const std::string &)> on_log;

  // Run the event loop until the window is closed or quit() is called.
  void run();
  void quit();

  // Show a status text in the window (mpv OSD).
  void show_message(const std::string &text, int duration_ms = 3000);

  // --- IPlayer
  uint64_t restart_stream(const std::vector<uint8_t> &prefix) override;
  bool     write(uint64_t gen, const uint8_t *data, size_t len) override;
  void     set_playback(double speed, bool trick, bool iframes, bool iframe_audio) override;
  void     end_stream(uint64_t gen) override
  {
    load_pending(gen);
    buffer_.set_eof(gen);
  }
  void     set_live(bool live) override;
  void     set_volume(int percent) override;
  void     set_audio_delay_ms(int ms) override;
  void     set_deinterlace(bool on) override;
  void     set_no_video(bool novideo) override;
  void     set_audio_pid(int pid) override;
  void     set_stream_format(bool pes) override { pes_ = pes; }
  int64_t  stc() override;
  int      drain(int timeout_ms) override;
  void     osd_changed() override;

  // stream_cb glue (public for the C callbacks)
  StreamBuffer &buffer() { return buffer_; }

private:
  void log(int level, const std::string &m) const { if (on_log) on_log(level, m); }
  void setup_input();
  void handle_key(const std::string &state, const std::string &key);
  void render_osd();
  void apply_audio_pid();
  void apply_mute();
  void live_sync_tick();
  void log_status();
  void run_script_keys();
  void set_flag(const char *name, bool v);
  void set_double(const char *name, double v);

  Options opts_;
  mpv_handle *mpv_ = nullptr;
  Session *session_ = nullptr;
  StreamBuffer buffer_;

  std::atomic<bool> quit_{false};
  std::atomic<bool> osd_dirty_{true};
  std::atomic<int>  pending_apid_{-1};
  std::atomic<bool> apid_dirty_{false};
  // The audio track of a new stream is chosen in mpv's on_preloaded hook,
  // before decoders and the audio output are set up: mpv's own choice (the
  // previous stream's track number) may be a track without data, and a
  // switch afterwards can reopen the passthrough output (docs/lessons.md).
  // Live TV: the first audio packet comes about 0.1 s after the first data.
  static constexpr std::chrono::milliseconds kAudioWait{500};
  std::atomic<uint64_t> restart_gen_{0};  // last restart_stream
  std::atomic<uint64_t> apid_gen_{0};     // stream that pending_apid_ is from
  std::atomic<bool>     wait_audio_{false};  // the last loadfile has audio to wait for
  int64_t  applied_aid_  = -1;  // last aid set, and for which stream
  uint64_t applied_gen_  = 0;
  bool     hook_pending_ = false;
  uint64_t hook_id_      = 0;
  std::chrono::steady_clock::time_point hook_deadline_;

  std::mutex state_mutex_;
  double speed_ = 1.0;
  bool   trick_ = false;
  std::atomic<bool> iframes_{false};    // I-frame trick play
  std::atomic<bool> audio_off_{false};  // ... without audio: aid=no
  std::atomic<bool> pes_{false};      // PES stream (old recording)
  std::atomic<bool> shown_{false};    // a picture of the current stream shown
  // mpv's PLAYBACK_RESTART names no file: one of the old stream (e.g. after
  // its audio track changed on TRICKSPEED 1) can come after the switch to a
  // new stream, and its time-pos would then be reported as the new stream's
  // position. It counts only after the START_FILE of the last loadfile.
  std::atomic<uint64_t> loaded_gen_{0};      // generation of the last loadfile
  std::atomic<int64_t>  want_entry_{-1};     // its playlist entry, from the reply
  int64_t               started_entry_ = -1; // entry of the last START_FILE
  std::atomic<bool>     current_file_{false};  // mpv plays the last loadfile's file
  bool   loadfile_index_ = true;      // mpv >= 0.38 loadfile syntax
  bool   live_  = false;
  bool   volume_mute_ = false;
  double sync_speed_ = 1.0;  // live drift compensation

  // OSD overlay buffers (double buffered, mpv reads them asynchronously)
  std::vector<uint8_t> osd_buf_[2];
  int  osd_buf_idx_ = 0;
  bool osd_visible_ = false;
  bool overlay_scaling_ = true;  // overlay-add supports dw/dh
  int  osd_dump_count_ = 0;
  bool screenshot_done_ = false;
  std::mutex dump_mutex_;          // --stream-dump
  // A new stream is loaded into mpv only when its first data arrives (or it
  // ends): until then mpv keeps the last picture of the old one on screen
  // (keep-open), as xine does over a flush. VDR 2.6's Play at the last cut
  // mark flushes and sends nothing more: loaded at once, the screen went
  // black. The session reports no position from the flush on anyway.
  std::mutex load_mutex_;
  uint64_t   pending_gen_ = 0;     // 0: loaded
  std::atomic<bool> want_pause_{false};  // set_playback: speed 0
  std::string pending_url_, pending_opts_;
  void load_pending(uint64_t gen);
  FILE      *dump_file_ = nullptr;
  uint64_t   dump_gen_  = 0;

  // byte rate estimate for live sync
  std::chrono::steady_clock::time_point rate_t0_;
  uint64_t rate_bytes_ = 0;
  std::atomic<uint64_t> bytes_in_{0};
  double byte_rate_ = 0;
  std::chrono::steady_clock::time_point last_sync_;
};

} // namespace vdrfe
