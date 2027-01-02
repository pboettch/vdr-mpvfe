// SPDX-License-Identifier: GPL-2.0-or-later
//
// Which stream mpv plays and shows. mpv's events name a file only when it
// starts (its playlist entry); PLAYBACK_RESTART, "a picture is on screen",
// names none. One of the old stream can come after a new one was started
// (e.g. its audio track changed on TRICKSPEED 1), and its time-pos would
// then be reported as the new stream's position.
//
// restart() comes from the connection's threads, the rest from mpv's event
// loop. Everything is kept as the generation it belongs to, never as "the
// current one": an event that is handled while restart() runs then counts
// for its own stream, whichever comes first.
#pragma once

#include <atomic>
#include <cstdint>

namespace vdrfe {

class ShownStream {
public:
  // A new stream (generation, > 0): nothing of it is shown yet.
  void restart(uint64_t gen) { wanted_ = gen; }
  uint64_t wanted() const { return wanted_; }

  // ---- mpv's event loop ----
  // The loadfile of this generation made this playlist entry. Its
  // START_FILE can come before the reply that tells.
  void loaded(uint64_t gen, int64_t entry)
  {
    entry_     = entry;
    entry_gen_ = gen;
    if (started_ == entry)
      playing_ = gen;
  }
  void started(int64_t entry)
  {
    started_ = entry;
    playing_ = entry == entry_ ? entry_gen_ : 0;
  }
  // A picture of the file mpv plays is on screen. False: not one of the
  // stream wanted now.
  bool picture()
  {
    shown_ = playing_;
    return shown();
  }
  // mpv plays the stream wanted now.
  bool playing() const { return playing_ != 0 && playing_ == wanted_; }

  // ---- any thread ----
  // A picture of the stream wanted now was shown.
  bool shown() const
  {
    uint64_t s = shown_;
    return s != 0 && s == wanted_;
  }

private:
  std::atomic<uint64_t> wanted_{0};
  std::atomic<uint64_t> shown_{0};
  int64_t  entry_ = -1, started_ = -1;
  uint64_t entry_gen_ = 0, playing_ = 0;  // 0: a file that is none of ours
};

} // namespace vdrfe
