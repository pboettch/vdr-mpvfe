// SPDX-License-Identifier: GPL-2.0-or-later
#include "ts_retime.h"

#include <algorithm>

namespace vdrfe {

namespace {

constexpr size_t  kTs         = 188;
constexpr int64_t kPtsMask    = (INT64_C(1) << 33) - 1;
constexpr int64_t kGroupGap   = 4500;  // 50 ms: PES closer than this belong
                                       // to the same picture (field pairs)
constexpr size_t  kMaxMap     = 512;

// signed difference a - b of two 33 bit timestamps
int64_t ts_diff(int64_t a, int64_t b)
{
  int64_t d = (a - b) & kPtsMask;
  if (d >= (INT64_C(1) << 32))
    d -= (INT64_C(1) << 33);
  return d;
}

} // namespace

int64_t TsRetimer::read_ts(const uint8_t *p)
{
  return (int64_t(p[0] & 0x0e) << 29) | (int64_t(p[1]) << 22) |
         (int64_t(p[2] & 0xfe) << 14) | (int64_t(p[3]) << 7) | (int64_t(p[4]) >> 1);
}

void TsRetimer::write_ts(uint8_t *p, int prefix, int64_t ts)
{
  ts &= kPtsMask;
  p[0] = uint8_t((prefix << 4) | ((ts >> 29) & 0x0e) | 1);
  p[1] = uint8_t(ts >> 22);
  p[2] = uint8_t(((ts >> 14) & 0xfe) | 1);
  p[3] = uint8_t(ts >> 7);
  p[4] = uint8_t(((ts << 1) & 0xfe) | 1);
}

void TsRetimer::start(int video_pid, int64_t interval, bool h264)
{
  active_   = interval > 0;
  pid_      = video_pid;
  interval_ = interval;
  h264_     = h264;
}

void TsRetimer::reset_timeline()
{
  have_group_ = false;
  pes_skip_   = 0;
  map_.clear();
  renumber_.reset();
}

void TsRetimer::process(uint8_t *data, size_t len)
{
  if (!active_ || pid_ < 0)
    return;
  segs_.clear();
  for (size_t off = 0; off + kTs <= len; off += kTs) {
    uint8_t *p = data + off;
    if (p[0] != 0x47)
      continue;
    int pid = ((p[1] & 0x1f) << 8) | p[2];
    if (pid != pid_ || !(p[3] & 0x10))   // no payload
      continue;
    size_t h = 4;
    if (p[3] & 0x20)
      h += 1 + p[4];
    if (h >= kTs)
      continue;
    if (p[1] & 0x40) {  // payload_unit_start: PES header
      if (h + 14 > kTs)
        continue;
      rewrite_pes(p + h, kTs - h);
      if (p[h] == 0 && p[h + 1] == 0 && p[h + 2] == 1)
        h += 9 + p[h + 8];
      if (h >= kTs)
        continue;
    }
    if (h264_)
      segs_.emplace_back(p + h, kTs - h);
  }
  if (h264_ && !segs_.empty())
    renumber_.process(segs_);
}

void TsRetimer::process_pes(uint8_t *data, size_t len)
{
  if (!active_)
    return;
  if (pes_skip_ >= len) {
    pes_skip_ -= len;
    return;
  }
  size_t off = pes_skip_;
  pes_skip_  = 0;
  while (off + 6 <= len) {
    uint8_t *p = data + off;
    if (p[0] != 0 || p[1] != 0 || p[2] != 1 || p[3] < 0xb9) {
      // out of sync: look for the next start code of a pack or PES
      size_t q = off + 1;
      while (q + 4 <= len &&
             !(data[q] == 0 && data[q + 1] == 0 && data[q + 2] == 1 && data[q + 3] >= 0xb9))
        q++;
      if (q + 4 > len)
        return;
      off = q;
      continue;
    }
    size_t n;
    if (p[3] == 0xba) {  // pack header
      if (off + 14 > len)
        return;
      n = (p[4] & 0xc0) == 0x40 ? 14 + (p[13] & 7) : 12;  // MPEG-2 : MPEG-1
    } else if (p[3] == 0xb9) {  // end code
      n = 4;
    } else {
      n = 6 + ((size_t(p[4]) << 8) | p[5]);
      if (n == 6) {  // unbounded video PES: runs to the end of the data
        rewrite_pes(p, len - off);
        return;
      }
    }
    if ((p[3] & 0xf0) == 0xe0)
      rewrite_pes(p, std::min(n, len - off));
    off += n;
  }
  if (off > len)
    pes_skip_ = off - len;
}

void TsRetimer::rewrite_pes(uint8_t *pes, size_t n)
{
  if (n < 14)
    return;  // cut before the end of a PTS
  if (pes[0] != 0 || pes[1] != 0 || pes[2] != 1 || (pes[3] & 0xf0) != 0xe0)
    return;  // not a video PES
  int flags = pes[7] >> 6;
  if (flags < 2)
    return;  // no PTS
  bool has_dts = flags == 3;
  if (has_dts && n < 19)
    return;

  int64_t pts = read_ts(pes + 9);

  if (!have_group_) {
    have_group_ = true;
    orig_base_  = pts;
    fake_base_  = pts;  // first picture keeps its own time
  } else {
    int64_t d = ts_diff(pts, orig_last_);
    if (d < 0 || d > kGroupGap) {  // next picture of the trick sequence
      orig_base_  = pts;
      fake_base_ += interval_;
    }
  }
  orig_last_ = pts;

  // Pictures are decoded and shown one by one, so DTS = PTS (keeping the
  // original PTS-DTS offset would make DTS go backwards between the second
  // field of one picture and the next picture).
  int64_t fake_pts = fake_base_ + ts_diff(pts, orig_base_);
  write_ts(pes + 9, has_dts ? 3 : 2, fake_pts);
  if (has_dts)
    write_ts(pes + 14, 1, fake_pts);

  if (map_.empty() || map_.back().first != fake_base_) {
    map_.emplace_back(fake_base_, orig_base_);
    pictures_++;
    if (map_.size() > kMaxMap)
      map_.pop_front();
  }
}

int64_t TsRetimer::original_for(int64_t t) const
{
  if (map_.empty())
    return -1;
  // before the first picture is shown (or no position at all): the
  // trick play has not moved yet
  if (t < 0 || ts_diff(t, map_.front().first) < 0)
    return map_.front().second;
  // last group that started at or before t
  for (auto it = map_.rbegin(); it != map_.rend(); ++it) {
    if (ts_diff(t, it->first) >= 0)
      return it->second;
  }
  return -1;
}

} // namespace vdrfe
