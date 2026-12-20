// SPDX-License-Identifier: GPL-2.0-or-later
// The server plugin's stream clock (plugin/clock.cpp, no VDR headers).
#include "minitest.h"
#include "clock.h"

using namespace mpvfe;

namespace {
constexpr int64_t kSec = 90000;
constexpr int64_t kUs = 1000000;
}

TEST(plugin_clock_pts_diff_wraps)
{
  CHECK_EQ(pts_diff(10, 5), int64_t(5));
  CHECK_EQ(pts_diff(5, 10), int64_t(-5));
  CHECK_EQ(pts_diff(3, kPtsMask - 2), int64_t(6));   // across the 33 bit wrap
  CHECK_EQ(pts_diff(kPtsMask - 2, 3), int64_t(-6));
}

TEST(plugin_clock_before_the_first_picture)
{
  StreamClock c;
  CHECK_EQ(c.stc(0), int64_t(-1));  // nothing known
  c.flush(1000, 0);
  c.frame_sent(10 * kSec);
  // a little before the first frame handed out (VDR 2.8 and the last mark)
  CHECK_EQ(c.stc(0), 10 * kSec - StreamClock::kBeforeFirst);
  // in I-frame trick play the first picture itself
  c.set_iframes(true);
  CHECK_EQ(c.stc(0), 10 * kSec);
}

TEST(plugin_clock_extrapolates_and_stops_at_the_last_frame_sent)
{
  StreamClock c;
  c.flush(1000, 0);
  for (int i = 0; i < 100; i++)  // 4 s of 25 fps
    c.frame_sent(10 * kSec + i * 3600);
  CHECK(c.report(1000, 10 * kSec, 1000, 0, 0));
  CHECK_EQ(c.stc(kUs), 11 * kSec);           // one second later
  CHECK_EQ(c.stc(kUs / 2), 10 * kSec + kSec / 2);
  // the report was 100 ms old when it was sent
  CHECK(c.report(1000, 10 * kSec, 1000, 100000, kUs));
  CHECK_EQ(c.stc(kUs), 10 * kSec + kSec / 10);
  // never past the last frame handed out: the picture stops there
  CHECK_EQ(c.stc(10 * kUs), 10 * kSec + 99 * 3600);
  // paused: no extrapolation
  CHECK(c.report(1000, 12 * kSec, 0, 0, kUs));
  CHECK_EQ(c.stc(5 * kUs), 12 * kSec);
  // half speed
  CHECK(c.report(1000, 12 * kSec, 500, 0, kUs));
  CHECK_EQ(c.stc(2 * kUs), 12 * kSec + kSec / 2);
}

TEST(plugin_clock_drops_reports_of_other_generations)
{
  StreamClock c;
  c.flush(1000, 0);
  c.frame_sent(10 * kSec);
  CHECK(c.report(1000, 10 * kSec, 1000, 0, 0));
  c.flush(2000, kUs);  // a jump: the client has not seen it yet
  c.frame_sent(50 * kSec);
  CHECK(!c.report(1000, 11 * kSec, 1000, 0, kUs));  // old stream
  CHECK(!c.report(3000, 11 * kSec, 1000, 0, kUs));  // unknown stream
  CHECK(!c.shown());
  CHECK_EQ(c.stc(kUs), 50 * kSec - StreamClock::kBeforeFirst);
  CHECK(c.report(2000, 50 * kSec, 1000, 0, 2 * kUs));
  CHECK_EQ(c.stc(2 * kUs), 50 * kSec);
}

TEST(plugin_clock_keeps_the_position_over_a_flush_without_data)
{
  StreamClock c;
  c.flush(1000, 0);
  c.frame_sent(10 * kSec);
  c.frame_sent(20 * kSec);
  CHECK(c.report(1000, 10 * kSec, 1000, 0, 0));
  c.flush(2000, 2 * kUs);  // position 12 s at the flush
  CHECK_EQ(c.stc(3 * kUs), 12 * kSec - StreamClock::kBeforeFirst);
}

TEST(plugin_clock_pace_in_time)
{
  StreamClock c;
  CHECK_EQ(c.ahead_ticks(0), int64_t(0));
  c.flush(1000, 0);
  for (int i = 0; i < 75; i++)  // 3 s
    c.frame_sent(10 * kSec + i * 3600);
  // nothing shown yet: counted from the first frame
  CHECK_EQ(c.ahead_ticks(0), int64_t(74 * 3600));
  CHECK(c.report(1000, 10 * kSec, 1000, 0, 0));
  CHECK_EQ(c.ahead_ticks(kUs), int64_t(74 * 3600 - kSec));
  // B-frames: the highest PTS counts, not the last one
  c.frame_sent(10 * kSec + 80 * 3600);
  c.frame_sent(10 * kSec + 76 * 3600);
  CHECK_EQ(c.max_sent(), 10 * kSec + 80 * 3600);
  CHECK_EQ(c.ahead_ticks(kUs), int64_t(80 * 3600 - kSec));
}

TEST(plugin_clock_pace_in_pictures)
{
  StreamClock c;
  c.flush(1000, 0);
  c.set_iframes(true);
  for (int i = 0; i < 6; i++)  // fast rewind: PTS go down
    c.frame_sent(100 * kSec - i * kSec);
  CHECK_EQ(c.ahead_pictures(), 6);  // nothing shown yet
  CHECK(c.report(1000, 98 * kSec, 0, 0, 0));
  CHECK_EQ(c.ahead_pictures(), 3);  // 97, 96, 95 still to come
  CHECK_EQ(c.stc(5 * kUs), 98 * kSec);  // the picture, not extrapolated
  // a picture that was not handed out (should not happen): all count
  CHECK(c.report(1000, 42 * kSec, 0, 0, 0));
  CHECK_EQ(c.ahead_pictures(), 6);
}
