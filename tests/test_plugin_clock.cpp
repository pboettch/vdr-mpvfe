// SPDX-License-Identifier: GPL-2.0-or-later
// The server plugin's stream clock (plugin/clock.cpp, no VDR headers).
#include "minitest.h"
#include "clock.h"

#include <algorithm>
#include <deque>
#include <limits>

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

TEST(plugin_clock_survives_impossible_reports)
{
  // Values from the network: the sanitizer build sees an overflow.
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  StreamClock c;
  c.flush(1000, 0);
  for (int i = 0; i < 100; i++)
    c.frame_sent(10 * kSec + i * 3600);
  for (int64_t age : {kMax, kMin, int64_t(0)})
    for (int speed : {std::numeric_limits<int>::max(), std::numeric_limits<int>::min(), 1000}) {
      CHECK(c.report(1000, 10 * kSec, speed, age, 100 * kUs));
      int64_t pos = c.stc(160 * kUs);
      CHECK(pos >= 10 * kSec && pos <= 10 * kSec + 99 * 3600);
      CHECK(c.ahead_ticks(160 * kUs) >= 0);
    }
  c.report(1000, kMax, 1000, 0, 100 * kUs);
  CHECK(c.stc(160 * kUs) >= 0 && c.stc(160 * kUs) <= kPtsMask);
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
  for (int i = 0; i <= 250; i++)
    c.frame_sent(10 * kSec + i * 3600);
  CHECK(c.report(1000, 10 * kSec, 1000, 0, 0));
  c.flush(2000, 2 * kUs);  // position 12 s at the flush
  CHECK_EQ(c.stc(3 * kUs), 12 * kSec - StreamClock::kBeforeFirst);
}

TEST(plugin_clock_a_new_client_starts_the_count_afresh)
{
  // Client A played 10..13 s (PACE lets the data run 3 s ahead), paused at
  // 10 s and left; client B joined the paused replay and got none of that
  // data. Counted for B, the 3 s ahead held VDR back after Play forever:
  // B could not report a picture before it got data.
  StreamClock c;
  c.flush(1000, 0);
  for (int i = 0; i <= 75; i++)
    c.frame_sent(10 * kSec + i * 3600);
  CHECK(c.report(1000, 10 * kSec, 0, 0, 0));  // paused
  CHECK_EQ(c.ahead_ticks(kUs), int64_t(3 * kSec));
  c.new_client(5 * kUs);
  CHECK_EQ(c.ahead_ticks(6 * kUs), int64_t(0));
  CHECK_EQ(c.stc(6 * kUs), 10 * kSec);  // A's picture until B reports
  c.frame_sent(13 * kSec + 3600);        // Play: what VDR reads next
  CHECK_EQ(c.stc(7 * kUs), 10 * kSec);
  CHECK_EQ(c.ahead_ticks(7 * kUs), int64_t(0));
  CHECK(c.report(1000, 13 * kSec + 3600, 1000, 0, 8 * kUs));
  CHECK_EQ(c.stc(8 * kUs), 13 * kSec + 3600);
  // without anything known there is nothing to keep
  StreamClock d;
  d.new_client(0);
  CHECK_EQ(d.stc(0), int64_t(-1));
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

namespace {

// A replay whose PTS jump once, 6 s after the start, without a flush: VDR
// hands out 25 fps whenever PACE lets it (3 s ahead), the client plays what
// it has in real time and reports every 200 ms. Returns the longest time
// the picture stood, in ms; `ahead_ms`: the most playing time the client
// held in advance.
int64_t longest_stop_ms(int64_t jump, int64_t *ahead_ms)
{
  StreamClock c;
  c.flush(1000, 0);
  std::deque<int64_t> held;  // handed out, not shown yet
  int64_t pts = 100 * kSec, shown = -1;
  int sent = 0;
  int64_t last_shown_us = 0, stop_us = 0;
  size_t most = 0;
  for (int64_t now = 0; now < 30 * kUs; now += 5000) {
    while (c.ahead_ticks(now) < 3 * kSec) {
      if (sent++ == 150)
        pts += jump;
      c.frame_sent(pts & kPtsMask);
      held.push_back(pts & kPtsMask);
      pts += 3600;
    }
    most = std::max(most, held.size());
    // lavf completes a picture when the next one starts
    if (held.size() > 1 && now % 40000 == 0) {
      shown = held.front();
      held.pop_front();
      if (now - last_shown_us > stop_us)
        stop_us = now - last_shown_us;
      last_shown_us = now;
    }
    if (shown >= 0 && now % 200000 == 0)
      c.report(1000, shown, 1000, 0, now);
  }
  *ahead_ms = int64_t(most) * 40;
  return std::max(stop_us, 30 * kUs - last_shown_us) / 1000;
}

} // namespace

TEST(plugin_clock_pace_goes_on_over_a_pts_jump)
{
  // "Skip edited parts" or a reception gap: the size of the jump counted as
  // playing time ahead, and PACE held VDR for 5 s (PaceWatch) while the
  // client ran dry (real VDR 2.8.4: the picture stood for 2.3 s at a cut).
  // Backwards nothing was counted until the client passed the old maximum.
  for (int64_t jump : {2 * kSec, 20 * kSec, 3000 * kSec, -2 * kSec, -5 * kSec, -90 * kSec}) {
    int64_t ahead = 0;
    CHECK_EQ(longest_stop_ms(jump, &ahead), int64_t(40));
    CHECK(ahead >= 3000 && ahead <= 3500);
  }
}

TEST(plugin_clock_position_stops_at_a_pts_jump)
{
  StreamClock c;
  c.flush(1000, 0);
  for (int i = 0; i < 25; i++)
    c.frame_sent(10 * kSec + i * 3600);
  for (int i = 0; i < 25; i++)
    c.frame_sent(60 * kSec + i * 3600);
  CHECK_EQ(c.ahead_ticks(0), int64_t(2 * 24 * 3600));
  CHECK(c.report(1000, 10 * kSec + kSec / 2, 1000, 0, 0));
  // never a time of the part that was skipped
  CHECK_EQ(c.stc(5 * kUs), 10 * kSec + 24 * 3600);
  CHECK_EQ(c.ahead_ticks(5 * kUs), int64_t(24 * 3600));
  CHECK(c.report(1000, 60 * kSec, 1000, 0, 5 * kUs));
  CHECK_EQ(c.stc(5 * kUs + kUs / 2), 60 * kSec + kSec / 2);
  CHECK_EQ(c.ahead_ticks(5 * kUs), int64_t(24 * 3600));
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

TEST(plugin_clock_pace_counts_field_pairs_as_one_picture)
{
  // Interlaced HD coded as fields (PAFF): one PES per field, the second
  // 20 ms after the first. Counted per PES, PACE stopped VDR between the
  // fields of a picture; the client got the second field only after it had
  // ended the stream, and could not decode it (real VDR, BBC HD recording).
  StreamClock c;
  c.flush(1000, 0);
  c.set_iframes(true);
  CHECK(!c.continues_picture(100 * kSec));  // nothing handed out yet
  for (int i = 0; i < 4; i++) {             // fast forward
    int64_t first = 100 * kSec + i * kSec;
    CHECK(!c.continues_picture(first));
    c.frame_sent(first);
    CHECK(c.continues_picture(first + 1800));
    c.frame_sent(first + 1800);
  }
  CHECK_EQ(c.ahead_pictures(), 4);
  CHECK_EQ(c.max_sent(), 103 * kSec + 1800);
  CHECK(c.report(1000, 101 * kSec, 0, 0, 0));  // the client reports the first field
  CHECK_EQ(c.ahead_pictures(), 2);
  // fast rewind: the next picture is earlier, its second field later
  c.frame_sent(99 * kSec);
  CHECK(!c.continues_picture(98 * kSec));
  CHECK(c.continues_picture(99 * kSec + 1800));
  CHECK(!c.continues_picture(99 * kSec + 9000));  // 100 ms: another picture
  // normal play counts time, not pictures: no grouping there
  c.set_iframes(false);
  CHECK(!c.continues_picture(99 * kSec + 1800));
  // a flush forgets the last PES
  c.set_iframes(true);
  c.flush(2000, 0);
  CHECK(!c.continues_picture(99 * kSec + 1800));
}

TEST(plugin_pace_watch_tells_a_hold_without_break)
{
  // A clock client that never shows its picture: PACE says no for good.
  PaceWatch w;
  CHECK(!w.held(true, 0));
  int64_t t = 1 * kUs;
  for (; t < 1 * kUs + PaceWatch::kStuckUs; t += 5000)  // VDR asks every 5 ms
    CHECK(!w.held(false, t));
  CHECK(w.held(false, t));
  // it counts anew after telling
  CHECK(!w.held(false, t + 5000));
}

TEST(plugin_pace_watch_a_playing_client_is_not_stuck)
{
  // A client that plays lets VDR go on at every picture (25 fps): PACE
  // holds for 40 ms at a time, never for long.
  PaceWatch w;
  for (int64_t t = 0; t < 30 * kUs; t += 5000)
    CHECK(!w.held(t % 40000 == 0, t));
}

TEST(plugin_pace_watch_gap_starts_a_new_hold)
{
  // VDR stops asking (paused): the time until it asks again is no hold.
  PaceWatch w;
  CHECK(!w.held(false, 0));
  CHECK(!w.held(false, 60 * kUs));
  CHECK(!w.held(false, 60 * kUs + PaceWatch::kStuckUs - 5000));
  w.reset();
  CHECK(!w.held(false, 70 * kUs));
}

TEST(plugin_report_motion)
{
  ReportMotion m;
  CHECK(!m.report(1000, 10 * kSec));  // the first report
  CHECK(!m.report(1000, 10 * kSec));  // the same picture: stuck
  CHECK(m.report(1000, 10 * kSec + 3600));
  // a new generation: its first picture, no playing yet
  CHECK(!m.report(2000, 50 * kSec));
  CHECK(m.report(2000, 50 * kSec + 3600));
}
