// SPDX-License-Identifier: GPL-2.0-or-later
#include "stream_buffer.h"

#include <algorithm>
#include <cstring>

namespace vdrfe {

namespace {
constexpr int64_t kPtsMod = int64_t(1) << 33;
// A larger step is a jump (cut mark, stream error), not playing time. Audio
// and video PTS are interleaved and B-frames reordered, well within this.
constexpr int64_t kMaxStep = 2 * 90000;
} // namespace

StreamBuffer::StreamBuffer(size_t capacity) : capacity_(capacity) {}

uint64_t StreamBuffer::restart(const std::vector<uint8_t> &prefix)
{
  std::lock_guard<std::mutex> lk(mutex_);
  chunks_.clear();
  head_off_ = 0;
  bytes_    = 0;
  ticks_    = 0;
  newest_   = -1;
  gen_++;
  if (!prefix.empty()) {
    chunks_.push_back({prefix, 0});
    bytes_ = prefix.size();
  }
  cond_.notify_all();
  return gen_;
}

// Playing time added by data with this PTS. Summing steps instead of taking
// the distance from the first to the last PTS keeps the result right when VDR
// skips from one cut mark to the next: the PTS jump there without a flush.
int64_t StreamBuffer::advance(int64_t pts)
{
  if (pts < 0)
    return 0;
  if (newest_ < 0) {
    newest_ = pts;
    return 0;
  }
  int64_t d = (pts - newest_) & (kPtsMod - 1);
  if (d >= kPtsMod / 2)
    d -= kPtsMod;
  if (d < 0 && d >= -kMaxStep)
    return 0;  // reordered or interleaved
  newest_ = pts;
  return d >= 0 && d <= kMaxStep ? d : 0;
}

bool StreamBuffer::write(uint64_t gen, const uint8_t *data, size_t len, int64_t pts)
{
  std::unique_lock<std::mutex> lk(mutex_);
  if (len == 0)
    return !closed_;
  cond_.wait(lk, [&] {
    return closed_ || gen != gen_ || eof_gen_ == gen_ || bytes_ == 0 ||
           (bytes_ + len <= capacity_ && (max_ticks_ == 0 || ticks_ < max_ticks_));
  });
  if (closed_)
    return false;
  if (gen != gen_ || eof_gen_ == gen_)
    return true;  // stale generation or finished stream: drop
  int64_t ticks = advance(pts);
  chunks_.push_back({std::vector<uint8_t>(data, data + len), ticks});
  bytes_ += len;
  ticks_ += ticks;
  cond_.notify_all();
  return true;
}

int64_t StreamBuffer::read(uint64_t gen, uint8_t *dst, size_t len)
{
  std::unique_lock<std::mutex> lk(mutex_);
  cond_.wait(lk, [&] {
    return closed_ || gen != gen_ || bytes_ > 0 || eof_gen_ == gen || cancel_gen_ == gen;
  });
  if (cancel_gen_ == gen)
    return -1;
  if (closed_ || gen != gen_)
    return 0;
  if (bytes_ == 0)
    return 0;  // eof
  size_t done = 0;
  while (done < len && !chunks_.empty()) {
    auto &c = chunks_.front();
    size_t n = std::min(len - done, c.data.size() - head_off_);
    std::memcpy(dst + done, c.data.data() + head_off_, n);
    done += n;
    head_off_ += n;
    if (head_off_ == c.data.size()) {
      ticks_ -= c.ticks;
      chunks_.pop_front();
      head_off_ = 0;
    }
  }
  bytes_ -= done;
  cond_.notify_all();
  return int64_t(done);
}

void StreamBuffer::set_max_duration(int64_t ticks)
{
  std::lock_guard<std::mutex> lk(mutex_);
  max_ticks_ = ticks;
  cond_.notify_all();
}

void StreamBuffer::set_eof(uint64_t gen)
{
  std::lock_guard<std::mutex> lk(mutex_);
  eof_gen_ = gen;
  cond_.notify_all();
}

bool StreamBuffer::eof(uint64_t gen) const
{
  std::lock_guard<std::mutex> lk(mutex_);
  return eof_gen_ == gen;
}

void StreamBuffer::cancel(uint64_t gen)
{
  std::lock_guard<std::mutex> lk(mutex_);
  cancel_gen_ = gen;
  cond_.notify_all();
}

void StreamBuffer::close()
{
  std::lock_guard<std::mutex> lk(mutex_);
  closed_ = true;
  cond_.notify_all();
}

uint64_t StreamBuffer::generation() const
{
  std::lock_guard<std::mutex> lk(mutex_);
  return gen_;
}

size_t StreamBuffer::size() const
{
  std::lock_guard<std::mutex> lk(mutex_);
  return bytes_;
}

int64_t StreamBuffer::duration() const
{
  std::lock_guard<std::mutex> lk(mutex_);
  return ticks_;
}

} // namespace vdrfe
