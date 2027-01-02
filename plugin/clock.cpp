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
// Reports come from the network; nothing real is beyond these.
constexpr int     kMaxSpeed = 64 * 1000;
constexpr int64_t kMaxAgeUs = 10 * 1000000;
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
  stretches_.clear();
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
  stretches_.clear();
  have_report_ = false;
}

bool StreamClock::Stretch::has(int64_t pts) const
{
  // a little more: mpv's position can be off by a few pictures
  return pts_diff(pts, first) >= -kJump / 2 && pts_diff(pts, last) <= kJump / 2;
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
  // I-frame trick play jumps with every picture and counts pictures.
  int64_t step = last_sent_ < 0 ? 0 : pts_diff(pts, last_sent_);
  bool jump = !iframes_ && (step > kJump || step < -kJump);
  last_sent_ = pts;
  if (stretches_.empty() || jump) {
    stretches_.push_back({pts, pts});
    if (stretches_.size() > kMaxStretches)
      stretches_.pop_front();
  } else {
    Stretch &s = stretches_.back();
    if (pts_diff(pts, s.last) > 0)
      s.last = pts;
    if (!iframes_ && pts_diff(pts, s.first) < 0)
      s.first = pts;  // B-frames before the first I-frame
  }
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
  pts &= kPtsMask;
  // The stretch this picture is in; those before it are played. A position
  // that went back has left the front one (a jump back over the same PTS).
  size_t from = have_report_ && pts_diff(pts, rep_pts_) < -kJump / 2 ? 1 : 0;
  for (size_t i = from; i < stretches_.size(); i++)
    if (stretches_[i].has(pts)) {
      stretches_.erase(stretches_.begin(), stretches_.begin() + i);
      break;
    }
  have_report_ = true;
  keep_last_ = false;
  rep_pts_ = pts;
  rep_speed_ = std::clamp(speed_milli, 0, kMaxSpeed);
  rep_time_us_ = now_us - std::clamp<int64_t>(age_us, 0, kMaxAgeUs);
  return true;
}

int64_t StreamClock::stc(int64_t now_us) const
{
  if (!have_report_) {
    if (keep_last_)  // a new client: what the previous one showed
      return last_pos_;
    if (!stretches_.empty())  // in trick play the first picture itself (lessons)
      return (stretches_.front().first - (iframes_ ? 0 : kBeforeFirst)) & kPtsMask;
    if (last_pos_ >= 0)
      return (last_pos_ - kBeforeFirst) & kPtsMask;
    return -1;
  }
  int64_t pts = rep_pts_;
  if (rep_speed_ > 0 && !iframes_) {
    int64_t dt = std::max<int64_t>(0, now_us - rep_time_us_);
    int64_t adv = dt * 90 / 1000 * rep_speed_ / 1000;
    int64_t next = (pts + adv) & kPtsMask;
    // Not past the last frame handed out: the picture stops there. Nor past
    // a jump, until a report comes from behind it.
    if (!stretches_.empty()) {
      int64_t last = stretches_.front().last;
      if (pts_diff(next, last) > 0 && pts_diff(last, pts) >= 0)
        next = last;
    }
    pts = next;
  }
  return pts;
}

int64_t StreamClock::ahead_ticks(int64_t now_us) const
{
  if (stretches_.empty())
    return 0;
  // Before the first picture: count from the first frame handed out, so
  // the client gets the same amount of data to start with.
  const Stretch &cur = stretches_.front();
  int64_t ahead = pts_diff(cur.last, cur.first);
  // A position outside of every stretch says nothing about the data ahead:
  // at most the whole stretch is.
  if (have_report_)
    ahead = std::clamp<int64_t>(pts_diff(cur.last, stc(now_us)), 0, ahead);
  for (size_t i = 1; i < stretches_.size(); i++)
    ahead += pts_diff(stretches_[i].last, stretches_[i].first);
  return ahead;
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
