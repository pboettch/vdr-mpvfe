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
  b.opened(g1);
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

TEST(buffer_unopened_generation_waits_for_cancel)
{
  // replaced before mpv recognized it: no end-of-file (mpv would fail the
  // file and go idle), the next loadfile cancels the read
  StreamBuffer b;
  uint64_t g1 = b.restart({1});
  uint8_t out[8];
  CHECK_EQ(b.read(g1, out, 8), int64_t(1));
  std::atomic<int64_t> r{-99};
  std::thread t([&] { r = b.read(g1, out, 8); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  b.restart({9});
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK_EQ(int64_t(r), int64_t(-99));  // still waiting
  b.cancel(g1);
  t.join();
  CHECK_EQ(int64_t(r), int64_t(-1));
  // once opened, a replaced generation ends at once
  uint64_t g3 = b.restart({});
  b.opened(g3);
  b.restart({});
  CHECK_EQ(b.read(g3, out, 8), int64_t(0));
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
