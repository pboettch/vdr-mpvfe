// SPDX-License-Identifier: GPL-2.0-or-later
#include "clock.h"

#include <algorithm>

namespace mpvfe {

int64_t pts_diff(int64_t a, int64_t b)
{
  int64_t d = (a - b) & kPtsMask;
  if (d > (int64_t(1) << 32))
    d -= int64_t(1) << 33;
  return d;
}

namespace {
constexpr size_t kMaxSent = 4096;
}

void StreamClock::flush(uint64_t gen, int64_t now_us)
{
  // Keep the position for the answer before the first new picture.
  if (have_report_)
    last_pos_ = stc(now_us);
  gen_ = gen;
  keep_last_ = false;
  sent_.clear();
  last_sent_ = -1;
  first_sent_ = -1;
  max_sent_ = -1;
  have_report_ = false;
}

void StreamClock::new_client(int64_t now_us)
{
  int64_t pos = stc(now_us);
  if (pos >= 0) {
    last_pos_ = pos;
    keep_last_ = true;
  }
  sent_.clear();
  last_sent_ = -1;
  first_sent_ = -1;
  max_sent_ = -1;
  have_report_ = false;
}

bool StreamClock::continues_picture(int64_t pts) const
{
  if (!iframes_ || last_sent_ < 0)
    return false;
  int64_t d = pts_diff(pts & kPtsMask, last_sent_);
  return d > 0 && d <= kSamePicture;
}

void StreamClock::frame_sent(int64_t pts)
{
  pts &= kPtsMask;
  bool same = continues_picture(pts);
  last_sent_ = pts;
  if (first_sent_ < 0)
    first_sent_ = max_sent_ = pts;
  else if (pts_diff(pts, max_sent_) > 0)
    max_sent_ = pts;
  if (same)
    return;  // e.g. the second field: no picture of its own
  sent_.push_back(pts);
  if (sent_.size() > kMaxSent)
    sent_.pop_front();
}

bool StreamClock::report(uint64_t gen, int64_t pts, int speed_milli, int64_t age_us,
                         int64_t now_us)
{
  if (gen != gen_ || pts < 0)
    return false;
  have_report_ = true;
  keep_last_ = false;
  rep_pts_ = pts & kPtsMask;
  rep_speed_ = std::max(0, speed_milli);
  rep_time_us_ = now_us - std::max<int64_t>(0, age_us);
  return true;
}

int64_t StreamClock::stc(int64_t now_us) const
{
  if (!have_report_) {
    if (keep_last_)  // a new client: what the previous one showed
      return last_pos_;
    if (first_sent_ >= 0)  // in trick play the first picture itself (lessons)
      return (first_sent_ - (iframes_ ? 0 : kBeforeFirst)) & kPtsMask;
    if (last_pos_ >= 0)
      return (last_pos_ - kBeforeFirst) & kPtsMask;
    return -1;
  }
  int64_t pts = rep_pts_;
  if (rep_speed_ > 0 && !iframes_) {
    int64_t dt = std::max<int64_t>(0, now_us - rep_time_us_);
    int64_t adv = dt * 90 / 1000 * rep_speed_ / 1000;
    int64_t next = (pts + adv) & kPtsMask;
    // Not past the last frame handed out: the picture stops there.
    if (max_sent_ >= 0 && pts_diff(next, max_sent_) > 0 && pts_diff(max_sent_, pts) >= 0)
      next = max_sent_;
    pts = next;
  }
  return pts;
}

int64_t StreamClock::ahead_ticks(int64_t now_us) const
{
  if (sent_.empty())
    return 0;
  int64_t last = max_sent_;
  // Before the first picture: count from the first frame handed out, so
  // the client gets the same amount of data to start with.
  int64_t from = have_report_ ? stc(now_us) : first_sent_;
  return std::max<int64_t>(0, pts_diff(last, from));
}

bool PaceWatch::held(bool allows, int64_t now_us)
{
  if (allows) {
    since_us_ = -1;
    return false;
  }
  if (since_us_ < 0 || now_us - last_us_ > kGapUs)
    since_us_ = now_us;
  last_us_ = now_us;
  if (now_us - since_us_ < kStuckUs)
    return false;
  since_us_ = -1;
  return true;
}

bool ReportMotion::report(uint64_t gen, int64_t pts)
{
  pts &= kPtsMask;
  bool moved = have_ && gen == gen_ && pts != pts_;
  have_ = true;
  gen_ = gen;
  pts_ = pts;
  return moved;
}

int StreamClock::ahead_pictures() const
{
  if (!have_report_)
    return int(sent_.size());
  // Pictures handed out after the one on screen (the last with its PTS).
  for (size_t i = sent_.size(); i-- > 0;)
    if (sent_[i] == rep_pts_)
      return int(sent_.size() - 1 - i);
  return int(sent_.size());
}

} // namespace mpvfe
