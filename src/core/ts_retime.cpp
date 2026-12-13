// SPDX-License-Identifier: GPL-2.0-or-later
#include "ts_retime.h"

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
  active_   = video_pid >= 0 && interval > 0;
  pid_      = video_pid;
  interval_ = interval;
  h264_     = h264;
}

void TsRetimer::reset_timeline()
{
  have_group_ = false;
  map_.clear();
  renumber_.reset();
}

void TsRetimer::process(uint8_t *data, size_t len)
{
  if (!active_)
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

void TsRetimer::rewrite_pes(uint8_t *pes, size_t n)
{
  if (pes[0] != 0 || pes[1] != 0 || pes[2] != 1 || (pes[3] & 0xf0) != 0xe0)
    return;  // not a video PES
  int flags = pes[7] >> 6;
  if (flags < 2 || n < 14)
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
