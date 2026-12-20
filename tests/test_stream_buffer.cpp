// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "stream_buffer.h"

#include <atomic>
#include <chrono>
#include <thread>

using namespace vdrfe;

TEST(buffer_basic_fifo)
{
  StreamBuffer b(1024);
  uint64_t g = b.restart({1, 2});
  const uint8_t d[] = {3, 4, 5};
  CHECK(b.write(g, d, 3));
  uint8_t out[10];
  CHECK_EQ(b.read(g, out, 4), int64_t(4));
  CHECK_EQ(int(out[0]), 1);
  CHECK_EQ(int(out[3]), 4);
  CHECK_EQ(b.read(g, out, 10), int64_t(1));
  CHECK_EQ(int(out[0]), 5);
}

TEST(buffer_restart_gives_eof_to_old_reader)
{
  StreamBuffer b;
  uint64_t g1 = b.restart({});
  std::atomic<int64_t> r{-99};
  std::thread t([&] {
    uint8_t out[8];
    r = b.read(g1, out, 8);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  uint64_t g2 = b.restart({9});
  t.join();
  CHECK_EQ(int64_t(r), int64_t(0));
  // stale writes are dropped
  const uint8_t d[] = {1};
  CHECK(b.write(g1, d, 1));
  CHECK_EQ(b.size(), size_t(1));
  uint8_t out[4];
  CHECK_EQ(b.read(g2, out, 4), int64_t(1));
  CHECK_EQ(int(out[0]), 9);
}

TEST(buffer_writer_blocks_when_full)
{
  StreamBuffer b(100);
  uint64_t g = b.restart({});
  std::vector<uint8_t> chunk(60, 1);
  CHECK(b.write(g, chunk.data(), chunk.size()));
  std::atomic<bool> done{false};
  std::thread t([&] {
    b.write(g, chunk.data(), chunk.size());
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(!done);
  uint8_t out[60];
  CHECK_EQ(b.read(g, out, 60), int64_t(60));
  t.join();
  CHECK(done);
  CHECK_EQ(b.size(), size_t(60));
}

TEST(buffer_eof_cancel_close)
{
  StreamBuffer b;
  uint64_t g = b.restart({7});
  b.set_eof(g);
  uint8_t out[4];
  CHECK_EQ(b.read(g, out, 4), int64_t(1));  // queued data first
  CHECK_EQ(b.read(g, out, 4), int64_t(0));  // then eof
  uint64_t g2 = b.restart({});
  CHECK(!b.eof(g2));
  b.cancel(g2);
  CHECK_EQ(b.read(g2, out, 4), int64_t(-1));
  b.close();
  const uint8_t d[] = {1};
  CHECK(!b.write(g2, d, 1));
}

namespace {
// Writes one byte chunks with the given PTS until the writer blocks.
// Returns how many went in.
size_t fill(StreamBuffer &b, uint64_t gen, const std::vector<int64_t> &pts)
{
  std::atomic<size_t> n{0};
  std::thread t([&] {
    const uint8_t d[] = {1};
    for (int64_t p : pts) {
      b.write(gen, d, 1, p);
      n++;
    }
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  size_t in = n;
  b.set_eof(gen);  // releases the writer, drops the rest
  t.join();
  return in;
}

std::vector<int64_t> frames(int64_t first, int64_t step, size_t n)
{
  std::vector<int64_t> v;
  for (size_t i = 0; i < n; i++)
    v.push_back((first + int64_t(i) * step) & ((int64_t(1) << 33) - 1));
  return v;
}
} // namespace

TEST(buffer_limits_playing_time)
{
  StreamBuffer b;
  uint64_t g = b.restart({});
  CHECK_EQ(fill(b, g, frames(1000, 1800, 500)), size_t(500));  // no limit: live TV
  b.set_max_duration(3 * 90000);
  g = b.restart({});
  CHECK_EQ(b.duration(), int64_t(0));
  CHECK_EQ(fill(b, g, frames(1000, 1800, 500)), size_t(151));  // 3 s at 50 fps
  CHECK_EQ(b.duration(), int64_t(3 * 90000));
  uint8_t out[51];
  CHECK_EQ(b.read(g, out, 51), int64_t(51));
  CHECK_EQ(b.duration(), int64_t(2 * 90000));
}

TEST(buffer_playing_time_wraps)
{
  StreamBuffer b;
  b.set_max_duration(3 * 90000);
  uint64_t g = b.restart({});
  CHECK_EQ(fill(b, g, frames((int64_t(1) << 33) - 90000, 1800, 500)), size_t(151));
}

TEST(buffer_playing_time_ignores_jumps_and_reordering)
{
  // cut marks: the PTS jump forward or back by minutes without a flush
  for (int64_t jump : {int64_t(600), int64_t(-600)}) {
    StreamBuffer b;
    b.set_max_duration(3 * 90000);
    uint64_t g = b.restart({});
    auto pts   = frames(int64_t(1000) * 90000, 1800, 51);  // 1 s
    auto after = frames(int64_t(1000 + jump) * 90000, 1800, 500);
    pts.insert(pts.end(), after.begin(), after.end());
    CHECK_EQ(fill(b, g, pts), size_t(51 + 101));  // 2 s more
  }
  // B-frames and audio: back and forth, data without PTS in between
  StreamBuffer b;
  b.set_max_duration(3 * 90000);
  uint64_t g = b.restart({});
  std::vector<int64_t> pts;
  for (int64_t p : frames(90000, 1800, 500)) {
    pts.push_back(p);
    pts.push_back(p - 45000);
    pts.push_back(-1);
  }
  CHECK_EQ(fill(b, g, pts), size_t(3 * 150 + 1));
}

TEST(buffer_playing_time_limit_change_wakes_writer)
{
  StreamBuffer b;
  b.set_max_duration(1);
  uint64_t g = b.restart({});
  const uint8_t d[] = {1};
  CHECK(b.write(g, d, 1, 0));
  CHECK(b.write(g, d, 1, 1800));
  std::atomic<bool> done{false};
  std::thread t([&] {
    b.write(g, d, 1, 3600);
    done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(!done);
  b.set_max_duration(0);
  t.join();
  CHECK(done);
}
