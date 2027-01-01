// SPDX-License-Identifier: GPL-2.0-or-later
#include "stream_buffer.h"

#include <algorithm>
#include <cstring>

namespace vdrfe {

StreamBuffer::StreamBuffer(size_t capacity) : capacity_(capacity) {}

uint64_t StreamBuffer::restart(const std::vector<uint8_t> &prefix)
{
  std::lock_guard<std::mutex> lk(mutex_);
  chunks_.clear();
  head_off_ = 0;
  bytes_    = 0;
  gen_++;
  if (!prefix.empty()) {
    chunks_.push_back(prefix);
    bytes_ = prefix.size();
  }
  cond_.notify_all();
  return gen_;
}

bool StreamBuffer::write(uint64_t gen, const uint8_t *data, size_t len)
{
  std::unique_lock<std::mutex> lk(mutex_);
  if (len == 0)
    return !closed_;
  cond_.wait(lk, [&] {
    return closed_ || gen != gen_ || eof_gen_ == gen_ || bytes_ + len <= capacity_ ||
           bytes_ == 0;
  });
  if (closed_)
    return false;
  if (gen != gen_ || eof_gen_ == gen_)
    return true;  // stale generation or finished stream: drop
  chunks_.emplace_back(data, data + len);
  bytes_ += len;
  cond_.notify_all();
  return true;
}

int64_t StreamBuffer::read(uint64_t gen, uint8_t *dst, size_t len)
{
  std::unique_lock<std::mutex> lk(mutex_);
  cond_.wait(lk, [&] {
    if (closed_ || cancel_gen_ == gen)
      return true;
    if (gen != gen_)
      return gen <= opened_gen_;  // not opened yet: wait for the cancel
    return bytes_ > 0 || eof_gen_ == gen;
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
    size_t n = std::min(len - done, c.size() - head_off_);
    std::memcpy(dst + done, c.data() + head_off_, n);
    done += n;
    head_off_ += n;
    if (head_off_ == c.size()) {
      chunks_.pop_front();
      head_off_ = 0;
    }
  }
  bytes_ -= done;
  cond_.notify_all();
  return int64_t(done);
}

void StreamBuffer::opened(uint64_t gen)
{
  std::lock_guard<std::mutex> lk(mutex_);
  opened_gen_ = std::max(opened_gen_, gen);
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

} // namespace vdrfe
