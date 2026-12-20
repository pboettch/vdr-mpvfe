// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bounded byte queue between the network thread (writer) and mpv's demuxer
// thread (reader). Each restart() starts a new "generation": readers of an
// older generation see end-of-file, writes for an older generation are
// dropped. Writers block while the buffer is full (TCP flow control towards
// the server): by size, and by playing time if set_max_duration() is used.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace vdrfe {

class StreamBuffer {
public:
  explicit StreamBuffer(size_t capacity = 8u * 1024 * 1024);

  // Drop all data, start a new generation that begins with `prefix`.
  uint64_t restart(const std::vector<uint8_t> &prefix);

  // Returns false if closed. Data for a stale generation is dropped (true).
  // `pts`: a 33 bit PTS (90 kHz) found in the data, -1 if there is none.
  bool write(uint64_t gen, const uint8_t *data, size_t len, int64_t pts = -1);

  // Also block writers while this much playing time (90 kHz) is queued;
  // 0 = limit the size only. Takes effect at once.
  void set_max_duration(int64_t ticks);

  // Blocking read for generation `gen`. Returns bytes read, 0 on
  // end-of-file (generation changed, EOF marked, or closed) and -1 if
  // the read was cancelled via cancel().
  int64_t read(uint64_t gen, uint8_t *dst, size_t len);

  // Mark end-of-file for `gen` once its queued data has been read.
  void set_eof(uint64_t gen);
  bool eof(uint64_t gen) const;

  // Wake up blocked readers of `gen` (mpv cancel callback).
  void cancel(uint64_t gen);

  // Wake everybody; all further calls fail.
  void close();

  uint64_t generation() const;
  size_t   size() const;
  int64_t  duration() const;  // queued playing time (90 kHz)
  size_t   capacity() const { return capacity_; }

private:
  struct Chunk {
    std::vector<uint8_t> data;
    int64_t ticks;  // how far it moved the newest PTS on
  };
  int64_t advance(int64_t pts);

  mutable std::mutex mutex_;
  std::condition_variable cond_;
  std::deque<Chunk> chunks_;
  size_t   head_off_ = 0;  // consumed bytes of chunks_.front()
  size_t   bytes_    = 0;
  size_t   capacity_;
  int64_t  ticks_     = 0;   // sum over chunks_
  int64_t  max_ticks_ = 0;
  int64_t  newest_    = -1;  // newest PTS of this generation
  uint64_t gen_      = 0;
  uint64_t eof_gen_  = UINT64_MAX;
  uint64_t cancel_gen_ = UINT64_MAX;
  bool     closed_   = false;
};

} // namespace vdrfe
