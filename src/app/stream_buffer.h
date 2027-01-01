// SPDX-License-Identifier: GPL-2.0-or-later
//
// Bounded byte queue between the network thread (writer) and mpv's demuxer
// thread (reader). Each restart() starts a new "generation": readers of an
// older generation see end-of-file once mpv has opened it (before, they wait
// for mpv to cancel them), writes for an older generation are dropped. Writers block while the buffer is full (TCP flow control towards
// the server).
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
  bool write(uint64_t gen, const uint8_t *data, size_t len);

  // Blocking read for generation `gen`. Returns bytes read, 0 on
  // end-of-file (generation changed, EOF marked, or closed) and -1 if
  // the read was cancelled via cancel(). A generation replaced before it
  // was opened() gets no end-of-file: mpv would fail it as an unknown
  // format, go idle and close its audio output until the next loadfile,
  // which cancels the read instead.
  int64_t read(uint64_t gen, uint8_t *dst, size_t len);

  // mpv has opened `gen` (its demuxer recognized the stream).
  void opened(uint64_t gen);

  // Mark end-of-file for `gen` once its queued data has been read.
  void set_eof(uint64_t gen);
  bool eof(uint64_t gen) const;

  // Wake up blocked readers of `gen` (mpv cancel callback).
  void cancel(uint64_t gen);

  // Wake everybody; all further calls fail.
  void close();

  uint64_t generation() const;
  size_t   size() const;
  size_t   capacity() const { return capacity_; }

private:
  mutable std::mutex mutex_;
  std::condition_variable cond_;
  std::deque<std::vector<uint8_t>> chunks_;
  size_t   head_off_ = 0;  // consumed bytes of chunks_.front()
  size_t   bytes_    = 0;
  size_t   capacity_;
  uint64_t gen_      = 0;
  uint64_t eof_gen_  = UINT64_MAX;
  uint64_t cancel_gen_ = UINT64_MAX;
  uint64_t opened_gen_ = 0;
  bool     closed_   = false;
};

} // namespace vdrfe
