// SPDX-License-Identifier: GPL-2.0-or-later
#include "mpv_player.h"

#include <mpv/client.h>
#include <mpv/stream_cb.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>

#ifdef __GLIBC__
#  include <malloc.h>
#endif

namespace vdrfe {

namespace {

struct StreamCookie {
  MpvPlayer *player;
  uint64_t   gen;
};

int64_t stream_read(void *cookie, char *buf, uint64_t nbytes)
{
  auto *c = static_cast<StreamCookie *>(cookie);
  return c->player->buffer().read(c->gen, reinterpret_cast<uint8_t *>(buf), size_t(nbytes));
}

void stream_close(void *cookie) { delete static_cast<StreamCookie *>(cookie); }

void stream_cancel(void *cookie)
{
  auto *c = static_cast<StreamCookie *>(cookie);
  c->player->buffer().cancel(c->gen);
}

int stream_open(void *user_data, char *uri, mpv_stream_cb_info *info)
{
  auto *player = static_cast<MpvPlayer *>(user_data);
  const char *p = std::strstr(uri, "://");
  uint64_t gen = p ? std::strtoull(p + 3, nullptr, 10) : 0;
  info->cookie    = new StreamCookie{player, gen};
  info->read_fn   = stream_read;
  info->seek_fn   = nullptr;
  info->size_fn   = nullptr;
  info->close_fn  = stream_close;
  info->cancel_fn = stream_cancel;
  return 0;
}

int log_level_of(const char *prefix, const char *mpv_level)
{
  // Decoder complaints are normal when joining a stream mid-GOP or after
  // a channel switch; show them only in debug output.
  if (!std::strncmp(prefix, "ffmpeg", 6) || !std::strcmp(prefix, "lavf"))
    return std::strcmp(mpv_level, "fatal") ? 2 : 0;
  if (!std::strcmp(mpv_level, "fatal") || !std::strcmp(mpv_level, "error"))
    return 0;
  if (!std::strcmp(mpv_level, "warn") || !std::strcmp(mpv_level, "info"))
    return 1;
  if (!std::strcmp(mpv_level, "v"))
    return 2;
  return 3;
}

} // namespace

MpvPlayer::MpvPlayer(const Options &opts) : opts_(opts) {}

MpvPlayer::~MpvPlayer()
{
  buffer_.close();
  if (mpv_)
    mpv_terminate_destroy(mpv_);
}

bool MpvPlayer::init(std::string &error)
{
  mpv_ = mpv_create();
  if (!mpv_) {
    error = "mpv_create() failed";
    return false;
  }
  auto opt = [&](const char *k, const std::string &v) {
    int r = mpv_set_option_string(mpv_, k, v.c_str());
    if (r < 0)
      log(1, std::string("mpv option ") + k + "=" + v + ": " + mpv_error_string(r));
  };

  opt("config", opts_.use_mpv_config ? "yes" : "no");
  opt("terminal", "no");
  opt("idle", "yes");
  opt("force-window", "yes");
  opt("keep-open", "always");
  // stay on the last picture without pausing: a stream ended by the
  // session (trick play) may be followed by a new one that must play
  opt("keep-open-pause", "no");
  opt("input-default-bindings", "no");
  opt("input-vo-keyboard", "yes");
  opt("input-cursor", "yes");
  opt("osc", "no");
  opt("osd-bar", "no");
  opt("osd-on-seek", "no");
  opt("cursor-autohide", "1000");
  opt("title", opts_.title);
  opt("audio-client-name", "vdr-mpvfe");
  opt("rebase-start-time", "no");
  opt("hwdec", opts_.hwdec);
  // Live TV starts in the middle of a GOP. Every picture before the first
  // SPS/PPS counts as an error, and mpv gives the hardware up for the whole
  // stream after 3 in a row. 100 is 2 s at 50 pictures/s. Above 32 a stream
  // the hardware cannot decode at all starts one GOP later (lessons.md).
  if (mpv_set_option_string(mpv_, hwdec_fallback_opt_, "100") < 0) {
    hwdec_fallback_opt_ = "vd-lavc-software-fallback";  // before mpv 0.40
    opt(hwdec_fallback_opt_, "100");
  }
  // Fast startup: take stream info from the PMT instead of probing the
  // stream (VDR lists all audio tracks but sends only the selected one,
  // so probing would wait for data that never arrives).
  opt("demuxer-lavf-probe-info", "nostreams");
  opt("demuxer-lavf-probesize", "524288");
  opt("demuxer-lavf-analyzeduration", "0.5");
  opt("demuxer-max-back-bytes", "0");
  opt("cache", "no");
  opt("stop-screensaver", "yes");
  opt("deinterlace", "auto");
  opt("sid", "no");  // VDR renders DVB subtitles itself, via the OSD
  // (the switch to X11 for a window position is made in main(), see
  // use_xwayland())
  for (const auto &kv : window_mpv_options(opts_))
    opt(kv.first.c_str(), kv.second);
  if (!opts_.vo.empty())
    opt("vo", mpv_driver_list(opts_.vo));
  // ao; Dolby / DTS passthrough (xine: pulseaudio_a52_pass_through)
  for (const auto &kv : audio_mpv_options(opts_))
    opt(kv.first.c_str(), kv.second);
  for (const auto &kv : opts_.mpv_options)
    opt(kv.first.c_str(), kv.second);

  mpv_request_log_messages(mpv_, opts_.verbose >= 2 ? "v" : "warn");

  int r = mpv_initialize(mpv_);
  if (r < 0) {
    error = std::string("mpv_initialize() failed: ") + mpv_error_string(r);
    return false;
  }
  mpv_hook_add(mpv_, 0, "on_preloaded", 0);
  r = mpv_stream_cb_add_ro(mpv_, "vdrfe", this, stream_open);
  if (r < 0) {
    error = std::string("cannot register stream protocol: ") + mpv_error_string(r);
    return false;
  }
  if (char *v = mpv_get_property_string(mpv_, "mpv-version")) {
    loadfile_index_ = loadfile_takes_index(v);
    log(2, std::string(v) + (loadfile_index_ ? "" : ": loadfile without index argument"));
    mpv_free(v);
  }
  if (char *v = mpv_get_property_string(mpv_, hwdec_fallback_opt_)) {
    log(2, std::string("hardware decoding: software after ") + v + " errors in a row");
    mpv_free(v);
  }
  mpv_observe_property(mpv_, 1, "osd-width", MPV_FORMAT_INT64);
  mpv_observe_property(mpv_, 2, "osd-height", MPV_FORMAT_INT64);
  mpv_observe_property(mpv_, 3, "track-list/count", MPV_FORMAT_INT64);
  setup_input();
  return true;
}

void MpvPlayer::setup_input()
{
  std::string me = mpv_client_name(mpv_);
  std::ostringstream sec;
  std::vector<std::string> local;
  if (opts_.hotkeys) {
    sec << "F11 cycle fullscreen\n";
    sec << "MBTN_LEFT_DBL cycle fullscreen\n";
    sec << "Ctrl+q quit\n";
    sec << "ESC quit\n";  // as vdr-sxfe; VDR's Back is usually BackSpace then
    local = {"F11", "Ctrl+q", "ESC"};
  }
  sec << "CLOSE_WIN quit\n";
  for (const auto &k : mpv_bindable_keys()) {
    if (std::find(local.begin(), local.end(), k) != local.end())
      continue;
    sec << k << " script-binding " << me << "/vdrkey\n";
  }
  std::string contents = sec.str();
  const char *def[] = {"define-section", "vdrfe", contents.c_str(), "force", nullptr};
  int r = mpv_command(mpv_, def);
  if (r < 0)
    log(0, std::string("define-section failed: ") + mpv_error_string(r));
  // mpv treats an enabled section as a mouse area covering the whole window
  // and keeps the cursor visible over it (cursor-autohide never fires)
  // unless the section allows hiding it
  const char *en[] = {"enable-section", "vdrfe", "allow-hide-cursor", nullptr};
  mpv_command(mpv_, en);
}

void MpvPlayer::handle_key(const std::string &state, const std::string &key)
{
  // states: d = down, u = up, r = repeat, p = press (down+up)
  if (state.empty() || state[0] == 'u')
    return;
  std::optional<std::string> mapped;
  if (opts_.keymode == KeyMode::XKeySym) {
    if (auto ks = mpv_to_xkeysym(key))
      mapped = "XKeySym " + *ks;
  } else {
    mapped = mpv_to_vdr_key(key);
  }
  if (!mapped) {
    log(2, "unmapped key " + key);
    return;
  }
  log(2, "key " + key + " -> " + *mapped);
  if (on_key)
    on_key(*mapped);
}

void MpvPlayer::show_message(const std::string &text, int duration_ms)
{
  if (!mpv_)
    return;
  std::string d = std::to_string(duration_ms);
  const char *cmd[] = {"show-text", text.c_str(), d.c_str(), nullptr};
  mpv_command_async(mpv_, 0, cmd);
}

void MpvPlayer::quit()
{
  quit_ = true;
  if (mpv_)
    mpv_wakeup(mpv_);
}

void MpvPlayer::run()
{
  auto start = std::chrono::steady_clock::now();
  auto next_tick = start;
  auto next_status = start;
  auto next_memory = start;
  std::thread keys_thread;
  if (!opts_.script_keys.empty())
    keys_thread = std::thread([this] { run_script_keys(); });

  while (!quit_) {
    mpv_event *ev = mpv_wait_event(mpv_, 0.05);
    switch (ev->event_id) {
    case MPV_EVENT_SHUTDOWN:
      quit_ = true;
      break;
    case MPV_EVENT_LOG_MESSAGE: {
      auto *m = static_cast<mpv_event_log_message *>(ev->data);
      std::string t = std::string("mpv[") + m->prefix + "] " + m->text;
      while (!t.empty() && t.back() == '\n')
        t.pop_back();
      log(log_level_of(m->prefix, m->level), t);
      break;
    }
    case MPV_EVENT_CLIENT_MESSAGE: {
      auto *m = static_cast<mpv_event_client_message *>(ev->data);
      if (m->num_args >= 4 && !std::strcmp(m->args[0], "key-binding") &&
          !std::strcmp(m->args[1], "vdrkey"))
        handle_key(m->args[2], m->args[3]);
      break;
    }
    case MPV_EVENT_PROPERTY_CHANGE: {
      auto *p = static_cast<mpv_event_property *>(ev->data);
      if (!std::strcmp(p->name, "track-list/count"))
        apid_dirty_ = true;
      else
        osd_dirty_ = true;
      break;
    }
    case MPV_EVENT_END_FILE: {
      auto *e = static_cast<mpv_event_end_file *>(ev->data);
      if (e->reason == MPV_END_FILE_REASON_ERROR)
        log(2, std::string("stream ended: ") + mpv_error_string(e->error));
      break;
    }
    case MPV_EVENT_COMMAND_REPLY:
      if (ev->reply_userdata && ev->error >= 0) {
        auto *r = static_cast<mpv_event_command *>(ev->data);
        if (r->result.format == MPV_FORMAT_NODE_MAP)
          for (int i = 0; i < r->result.u.list->num; i++)
            if (!std::strcmp(r->result.u.list->keys[i], "playlist_entry_id") &&
                r->result.u.list->values[i].format == MPV_FORMAT_INT64)
              stream_.loaded(ev->reply_userdata, r->result.u.list->values[i].u.int64);
      }
      break;
    case MPV_EVENT_START_FILE:
      stream_.started(static_cast<mpv_event_start_file *>(ev->data)->playlist_entry_id);
      break;
    case MPV_EVENT_PLAYBACK_RESTART:
      if (!stream_.picture())
        log(3, "playback restart of the previous stream: ignored");
      break;
    case MPV_EVENT_FILE_LOADED:
      apid_dirty_ = true;
      break;
    case MPV_EVENT_HOOK: {
      auto *h = static_cast<mpv_event_hook *>(ev->data);
      if (!std::strcmp(h->name, "on_preloaded")) {
        // the demuxer recognized this stream: a restart may end it now
        if (char *path = mpv_get_property_string(mpv_, "stream-open-filename")) {
          if (const char *g = std::strstr(path, "://"))
            buffer_.opened(std::strtoull(g + 3, nullptr, 10));
          mpv_free(path);
        }
      }
      if (!std::strcmp(h->name, "on_preloaded") && !hook_pending_) {
        hook_pending_  = true;
        hook_id_       = h->id;
        hook_deadline_ = std::chrono::steady_clock::now() + kAudioWait;
      } else {
        mpv_hook_continue(mpv_, h->id);
      }
      break;
    }
    default:
      break;
    }
    if (hook_pending_) {
      // the current stream's audio PID, or nothing to wait for
      bool known = apid_gen_ == loaded_gen_;
      bool late  = std::chrono::steady_clock::now() >= hook_deadline_;
      bool playing = stream_.playing();
      if (known || late || !playing || !wait_audio_) {
        if (late && !known && playing && wait_audio_)
          log(2, "no audio packet in stream " + std::to_string(loaded_gen_) +
                     " yet: mpv picks the audio track");
        apid_dirty_ = false;
        apply_audio_pid();
        mpv_hook_continue(mpv_, hook_id_);
        hook_pending_ = false;
      }
    }
    if (osd_dirty_.exchange(false))
      render_osd();
    // a PID of the stream before a new one is not applied to it: the hook
    // waits for the new stream's own
    if (!hook_pending_ && apid_dirty_.exchange(false) &&
        (apid_gen_ == loaded_gen_ || !wait_audio_))
      apply_audio_pid();

    auto now = std::chrono::steady_clock::now();
    if (now >= next_tick) {
      next_tick = now + std::chrono::milliseconds(100);
      live_sync_tick();
      if (on_tick)
        on_tick();
    }
    if (opts_.verbose >= 2 && now >= next_status) {
      next_status = now + std::chrono::seconds(1);
      log_status();
    }
#if defined(__GLIBC__) && (__GLIBC__ > 2 || __GLIBC_MINOR__ >= 33)
    if (opts_.verbose >= 1 && now >= next_memory) {
      // allocated vs held by malloc: tells a leak from fragmentation
      next_memory = now + std::chrono::seconds(60);
      struct mallinfo2 mi = mallinfo2();
      log(2, "memory: heap in use " + std::to_string((mi.uordblks + mi.hblkhd) >> 10) +
                 " KiB of " + std::to_string((mi.arena + mi.hblkhd) >> 10) + " KiB");
    }
#endif
    if (!opts_.screenshot.empty() && !screenshot_done_ &&
        std::chrono::duration<double>(now - start).count() > opts_.screenshot_at) {
      screenshot_done_ = true;
      const char *cmd[] = {"screenshot-to-file", opts_.screenshot.c_str(), "window", nullptr};
      int r = mpv_command(mpv_, cmd);
      log(r < 0 ? 0 : 1, "screenshot " + opts_.screenshot + ": " + mpv_error_string(r));
    }
    if (opts_.exit_after > 0 &&
        std::chrono::duration<double>(now - start).count() > opts_.exit_after)
      quit_ = true;
  }
  if (keys_thread.joinable())
    keys_thread.join();
}

void MpvPlayer::run_script_keys()
{
  // test aid: wait for the connection to settle, then press the keys
  std::this_thread::sleep_for(std::chrono::milliseconds(1500));
  std::stringstream ss(opts_.script_keys);
  std::string k;
  while (!quit_ && std::getline(ss, k, ',')) {
    if (k.rfind("sleep:", 0) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(k.c_str() + 6)));
      continue;
    }
    const char *cmd[] = {"keypress", k.c_str(), nullptr};
    mpv_command(mpv_, cmd);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
  }
}

// ------------------------------------------------------------------ IPlayer

uint64_t MpvPlayer::restart_stream(const std::vector<uint8_t> &prefix)
{
  uint64_t gen = buffer_.restart(prefix);
  stream_.restart(gen);  // the old one plays on until the new one is loaded
  if (!opts_.stream_dump.empty()) {
    std::lock_guard<std::mutex> lk(dump_mutex_);
    if (dump_file_)
      std::fclose(dump_file_);
    std::string fn = opts_.stream_dump + "/gen-" + std::to_string(gen) + ".ts";
    dump_file_ = std::fopen(fn.c_str(), "wb");
    dump_gen_  = gen;
    if (dump_file_ && !prefix.empty())
      std::fwrite(prefix.data(), 1, prefix.size(), dump_file_);
  }
  std::string url = "vdrfe://" + std::to_string(gen);
  // I-frame trick play (VDR flushes, then sends TRICKSPEED, and the session
  // restarts the still empty stream once more): pictures arrive a few per
  // second, so show each as soon as possible. File-local options: changing
  // e.g. hwdec at runtime makes mpv reinit the decoder with a seek, which a
  // live stream cannot do.
  //  - short probing: an audio track listed in the PMT never gets data
  //  - software decoding, one thread: frame threads and hwdec queues hold
  //    back the first pictures
  //  - low_delay: I-frames only, in order, nothing to reorder
  //  - no pause to buffer a second of pictures after every underrun
  std::string fopts;
  if (pes_)  // lavf's probe scores bare PES too low for mpv to accept it
    fopts = "demuxer-lavf-format=mpeg";
  if (iframes_) {
    if (!fopts.empty())
      fopts += ",";
    const std::string lavc = "flags=+low_delay";
    fopts += "demuxer-lavf-analyzeduration=0.05,vd-lavc-threads=1,hwdec=no,"
            "cache-pause=no,vd-lavc-o=%" + std::to_string(lavc.size()) + "%" + lavc;
  }
  {
    std::lock_guard<std::mutex> lk(load_mutex_);
    pending_gen_  = gen;
    pending_url_  = url;
    pending_opts_ = fopts;
  }
  log(2, "stream restart (generation " + std::to_string(gen) + ")");
  return gen;
}

void MpvPlayer::load_pending(uint64_t gen)
{
  std::lock_guard<std::mutex> lk(load_mutex_);
  if (pending_gen_ == 0 || gen != pending_gen_)
    return;
  pending_gen_ = 0;
  loaded_gen_  = gen;
  // I-frame trick play has no audio of its own, PES no PIDs
  wait_audio_  = !iframes_ && !pes_;
  // mpv 0.38 added an index argument before the options
  const char *cmd[] = {"loadfile", pending_url_.c_str(), "replace", "-1",
                       pending_opts_.c_str(), nullptr};
  const char *old[] = {"loadfile", pending_url_.c_str(), "replace", pending_opts_.c_str(),
                       nullptr};
  if (mpv_) {
    mpv_command_async(mpv_, gen, loadfile_index_ ? cmd : old);  // the reply names its entry
    // keep-open paused mpv at the end of the old stream
    set_flag("pause", want_pause_);
  }
}

bool MpvPlayer::write(uint64_t gen, const uint8_t *data, size_t len)
{
  bytes_in_ += len;
  if (len)
    load_pending(gen);
  if (!opts_.stream_dump.empty()) {
    std::lock_guard<std::mutex> lk(dump_mutex_);
    if (dump_file_ && gen == dump_gen_)
      std::fwrite(data, 1, len, dump_file_);
  }
  return buffer_.write(gen, data, len);
}

void MpvPlayer::set_flag(const char *name, bool v)
{
  int f = v;
  mpv_set_property_async(mpv_, 0, name, MPV_FORMAT_FLAG, &f);
}

void MpvPlayer::set_double(const char *name, double v)
{
  mpv_set_property_async(mpv_, 0, name, MPV_FORMAT_DOUBLE, &v);
}

void MpvPlayer::apply_mute()
{
  // caller holds state_mutex_
  set_flag("mute", volume_mute_ || trick_ || speed_ != 1.0);
}

void MpvPlayer::set_playback(double speed, bool trick, bool iframes, bool iframe_audio)
{
  std::lock_guard<std::mutex> lk(state_mutex_);
  speed_   = speed;
  trick_   = trick;
  iframes_ = iframes;
  bool off = iframes && !iframe_audio;
  if (off != audio_off_.load()) {
    audio_off_ = off;
    if (off) {
      // no audio in I-frame trick play; a selected audio track would make
      // mpv wait for audio data forever. With passthrough the session sends
      // silence instead and the track stays: closing and reopening the
      // passthrough output stalls on PipeWire (lessons).
      const char *no = "no";
      mpv_set_property_async(mpv_, 0, "aid", MPV_FORMAT_STRING, &no);
    } else {
      const char *autosel = "auto";
      mpv_set_property_async(mpv_, 0, "aid", MPV_FORMAT_STRING, &autosel);
      apid_dirty_ = true;
      mpv_wakeup(mpv_);
    }
  }
  want_pause_ = speed <= 0;
  if (speed <= 0) {
    set_flag("pause", true);
  } else {
    set_flag("pause", false);
    sync_speed_ = 1.0;
    set_double("speed", speed);
  }
  apply_mute();
  log(2, "playback speed " + std::to_string(speed) + (trick ? " (trick)" : "") +
             (iframes ? " I-frames" : ""));
}

void MpvPlayer::set_live(bool live)
{
  std::lock_guard<std::mutex> lk(state_mutex_);
  live_ = live;
  sync_speed_ = 1.0;
}

void MpvPlayer::set_volume(int percent)
{
  std::lock_guard<std::mutex> lk(state_mutex_);
  volume_mute_ = percent <= 0;
  set_double("volume", std::clamp(percent, 0, 100));
  apply_mute();
}

void MpvPlayer::set_audio_delay_ms(int ms) { set_double("audio-delay", ms / 1000.0); }

void MpvPlayer::set_deinterlace(bool on)
{
  const char *v = on ? "auto" : "no";
  if (mpv_set_property_string(mpv_, "deinterlace", v) < 0 && on)
    mpv_set_property_string(mpv_, "deinterlace", "yes");
}

void MpvPlayer::set_no_video(bool) {}

void MpvPlayer::set_audio_pid(int pid)
{
  pending_apid_ = pid;
  apid_gen_     = stream_.wanted();
  apid_dirty_   = true;
  if (mpv_)
    mpv_wakeup(mpv_);
}

void MpvPlayer::apply_audio_pid()
{
  int pid = pending_apid_;
  if (pid < 0 || audio_off_)
    return;
  mpv_node list;
  if (mpv_get_property(mpv_, "track-list", MPV_FORMAT_NODE, &list) < 0)
    return;
  int64_t id = -1, cur_selected = -1;
  if (list.format == MPV_FORMAT_NODE_ARRAY) {
    for (int i = 0; i < list.u.list->num; i++) {
      mpv_node &t = list.u.list->values[i];
      if (t.format != MPV_FORMAT_NODE_MAP)
        continue;
      std::string type;
      int64_t tid = -1, src = -1;
      bool selected = false;
      for (int k = 0; k < t.u.list->num; k++) {
        const char *key = t.u.list->keys[k];
        mpv_node &v = t.u.list->values[k];
        if (!std::strcmp(key, "type") && v.format == MPV_FORMAT_STRING)
          type = v.u.string;
        else if (!std::strcmp(key, "id") && v.format == MPV_FORMAT_INT64)
          tid = v.u.int64;
        else if (!std::strcmp(key, "src-id") && v.format == MPV_FORMAT_INT64)
          src = v.u.int64;
        else if (!std::strcmp(key, "selected") && v.format == MPV_FORMAT_FLAG)
          selected = v.u.flag;
      }
      if (type == "audio") {
        if (src == pid)
          id = tid;
        if (selected)
          cur_selected = tid;
      }
    }
  }
  mpv_free_node_contents(&list);
  // mpv shows a selection made in the on_preloaded hook in track-list
  // only once the file is loaded: not twice for one stream
  if (id >= 0 && id != cur_selected && !(id == applied_aid_ && loaded_gen_ == applied_gen_)) {
    applied_aid_ = id;
    applied_gen_ = loaded_gen_;
    log(2, "selecting audio track " + std::to_string(id) + " (pid " + std::to_string(pid) + ")");
    // synchronous: in the on_preloaded hook it must be done before the
    // hook continues
    mpv_set_property(mpv_, "aid", MPV_FORMAT_INT64, &id);
  }
}

int64_t MpvPlayer::stc()
{
  double t = 0;
  // before the first picture of a stream mpv reports time-pos 0
  if (!mpv_ || !stream_.shown() || mpv_get_property(mpv_, "time-pos", MPV_FORMAT_DOUBLE, &t) < 0)
    return -1;
  return int64_t(std::llround(t * 90000.0)) & ((int64_t(1) << 33) - 1);
}

int MpvPlayer::drain(int timeout_ms)
{
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  for (;;) {
    double cache = 0;
    int paused = 0, idle = 0;
    mpv_get_property(mpv_, "demuxer-cache-duration", MPV_FORMAT_DOUBLE, &cache);
    mpv_get_property(mpv_, "pause", MPV_FORMAT_FLAG, &paused);
    mpv_get_property(mpv_, "idle-active", MPV_FORMAT_FLAG, &idle);
    bool drained = buffer_.size() == 0 && (cache < 0.1 || paused || idle);
    if (drained)
      return 0;
    if (std::chrono::steady_clock::now() >= deadline)
      return 1;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

void MpvPlayer::osd_changed()
{
  osd_dirty_ = true;
  if (mpv_)
    mpv_wakeup(mpv_);
}

void MpvPlayer::log_status()
{
  double pos = -1, speed = 0, cache = -1;
  int    paused = 0;
  int64_t drops = 0;
  mpv_get_property(mpv_, "time-pos", MPV_FORMAT_DOUBLE, &pos);
  mpv_get_property(mpv_, "speed", MPV_FORMAT_DOUBLE, &speed);
  mpv_get_property(mpv_, "pause", MPV_FORMAT_FLAG, &paused);
  mpv_get_property(mpv_, "demuxer-cache-duration", MPV_FORMAT_DOUBLE, &cache);
  mpv_get_property(mpv_, "frame-drop-count", MPV_FORMAT_INT64, &drops);
  char b[200];
  std::snprintf(b, sizeof b, "status: pos %.2f speed %.3f%s cache %.2fs buffer %zu KiB drops %lld",
                pos, speed, paused ? " paused" : "", cache, buffer_.size() / 1024,
                static_cast<long long>(drops));
  log(2, b);
}

void MpvPlayer::live_sync_tick()
{
  auto now = std::chrono::steady_clock::now();
  if (rate_t0_.time_since_epoch().count() == 0)
    rate_t0_ = now;
  double dt = std::chrono::duration<double>(now - rate_t0_).count();
  if (dt >= 2.0) {
    uint64_t b = bytes_in_.load();
    double r = (b - rate_bytes_) / dt;
    byte_rate_ = byte_rate_ > 0 ? 0.7 * byte_rate_ + 0.3 * r : r;
    rate_bytes_ = b;
    rate_t0_ = now;
  }
  if (std::chrono::duration<double>(now - last_sync_).count() < 1.0)
    return;
  last_sync_ = now;

  std::lock_guard<std::mutex> lk(state_mutex_);
  if (!live_ || speed_ != 1.0 || trick_ || byte_rate_ < 10000) {
    if (sync_speed_ != 1.0 && speed_ > 0) {
      sync_speed_ = 1.0;
      set_double("speed", speed_);
    }
    return;
  }
  // Seconds of stream waiting in our buffer in front of mpv's demuxer.
  // In live mode the server sends in real time, so a growing buffer means
  // our clock (sound card) runs slower than the broadcaster's.
  double backlog = buffer_.size() / byte_rate_;
  double target = sync_speed_;
  if (backlog > 2.0)
    target = 1.02;
  else if (backlog > 1.0)
    target = 1.005;
  else if (backlog < 0.4 && sync_speed_ > 1.0)
    target = 1.0;
  if (target != sync_speed_) {
    sync_speed_ = target;
    set_double("speed", sync_speed_);
    log(2, "live sync: backlog " + std::to_string(backlog) + " s, speed " +
               std::to_string(sync_speed_));
  }
}

void MpvPlayer::render_osd()
{
  if (!session_)
    return;
  int64_t ow = 0, oh = 0;
  mpv_get_property(mpv_, "osd-width", MPV_FORMAT_INT64, &ow);
  mpv_get_property(mpv_, "osd-height", MPV_FORMAT_INT64, &oh);

  int cw = 0, ch = 0, bx = 0, by = 0, bw = 0, bh = 0;
  bool has = false;
  ArgbImage canvas;
  session_->with_osd([&](OsdCompositor &c) {
    cw  = c.width();
    ch  = c.height();
    has = c.bounds(bx, by, bw, bh);
    if (has)
      canvas = c.compose();
  });

  if (!opts_.osd_dump.empty() && has) {
    // test aid: write the composed OSD (over black) as binary PPM
    char name[64];
    std::snprintf(name, sizeof(name), "/osd-%04d.ppm", osd_dump_count_++);
    if (FILE *f = std::fopen((opts_.osd_dump + name).c_str(), "wb")) {
      std::fprintf(f, "P6\n%d %d\n255\n", cw, ch);
      for (Argb p : canvas.px) {
        unsigned a = p >> 24;
        unsigned char rgb[3] = {(unsigned char)(((p >> 16) & 0xff) * a / 255),
                                (unsigned char)(((p >> 8) & 0xff) * a / 255),
                                (unsigned char)((p & 0xff) * a / 255)};
        std::fwrite(rgb, 1, 3, f);
      }
      std::fclose(f);
    }
  }

  if (ow <= 0 || oh <= 0)
    return;  // no window yet; re-rendered when osd-width changes

  if (!has) {
    if (osd_visible_) {
      const char *cmd[] = {"overlay-remove", "0", nullptr};
      mpv_command(mpv_, cmd);
      osd_visible_ = false;
    }
    return;
  }

  // Fit the OSD canvas into the window, keeping its aspect ratio.
  double s = std::min(double(ow) / cw, double(oh) / ch);
  double offx = (ow - cw * s) / 2, offy = (oh - ch * s) / 2;
  int dx = int(std::lround(offx + bx * s)), dy = int(std::lround(offy + by * s));
  int dw = std::max(1, int(std::lround(bw * s))), dh = std::max(1, int(std::lround(bh * s)));

  for (int attempt = 0; attempt < 2; attempt++) {
    int iw = overlay_scaling_ ? bw : dw, ih = overlay_scaling_ ? bh : dh;
    auto &buf = osd_buf_[osd_buf_idx_];
    size_t stride = size_t(iw) * 4;
    buf.resize(stride * ih);
    scale_to_premultiplied_bgra(canvas, bx, by, bw, bh, iw, ih, buf.data(), stride);

    std::string sx = std::to_string(dx), sy = std::to_string(dy);
    std::string addr = "&" + std::to_string(reinterpret_cast<uintptr_t>(buf.data()));
    std::string sw = std::to_string(iw), sh = std::to_string(ih), ss = std::to_string(stride);
    std::string sdw = std::to_string(dw), sdh = std::to_string(dh);
    const char *cmd_scaled[] = {"overlay-add", "0", sx.c_str(), sy.c_str(), addr.c_str(), "0",
                                "bgra", sw.c_str(), sh.c_str(), ss.c_str(), sdw.c_str(),
                                sdh.c_str(), nullptr};
    const char *cmd_plain[] = {"overlay-add", "0", sx.c_str(), sy.c_str(), addr.c_str(), "0",
                               "bgra", sw.c_str(), sh.c_str(), ss.c_str(), nullptr};
    int r = mpv_command(mpv_, overlay_scaling_ ? cmd_scaled : cmd_plain);
    if (r >= 0) {
      osd_buf_idx_ ^= 1;
      osd_visible_ = true;
      return;
    }
    if (!overlay_scaling_) {
      log(0, std::string("overlay-add failed: ") + mpv_error_string(r));
      return;
    }
    log(1, "mpv overlay-add without scaling support, scaling OSD in software");
    overlay_scaling_ = false;
  }
}

} // namespace vdrfe
