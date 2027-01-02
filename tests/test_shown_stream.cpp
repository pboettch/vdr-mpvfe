// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "shown_stream.h"

#include <thread>

using namespace vdrfe;

TEST(shown_stream_follows_the_files)
{
  ShownStream s;
  CHECK(!s.shown());
  CHECK(!s.picture());  // mpv's idle start
  s.restart(1);
  s.loaded(1, 10);
  CHECK(!s.playing());
  s.started(10);
  CHECK(s.playing());
  CHECK(!s.shown());
  CHECK(s.picture());
  CHECK(s.shown());
  // the next one: the old file plays on until it is loaded
  s.restart(2);
  CHECK(!s.shown());
  CHECK(!s.playing());
  CHECK(!s.picture());  // the old file's audio track changed
  CHECK(!s.shown());
  s.started(11);  // before the reply
  CHECK(!s.playing());
  s.loaded(2, 11);
  CHECK(s.playing());
  CHECK(!s.shown());
  CHECK(s.picture());
  CHECK(s.shown());
}

TEST(shown_stream_late_picture_of_the_old_stream)
{
  // Two restarts before anything is loaded (I-frame trick play), and the
  // reply of a load that was replaced meanwhile.
  ShownStream s;
  s.restart(1);
  s.loaded(1, 1);
  s.started(1);
  s.picture();
  s.restart(2);
  s.loaded(2, 2);
  s.restart(3);
  s.started(2);
  CHECK(!s.picture());
  CHECK(!s.shown());
  s.loaded(3, 3);
  CHECK(!s.picture());
  s.started(3);
  CHECK(s.picture());
  CHECK(s.shown());
}

TEST(shown_stream_restart_during_an_event)
{
  // mpv's loop reports pictures of a stream all the time while another
  // thread starts the next one: that one is never shown before it is
  // loaded. With flags ("is this the current file?", then "shown") an event
  // between the two steps showed the new stream.
  ShownStream s;
  std::atomic<uint64_t> load{0}, done{0};
  std::atomic<bool> stop{false};
  std::thread events([&] {
    while (!stop) {
      uint64_t gen = load;
      if (gen != done) {
        s.loaded(gen, int64_t(gen));
        s.started(int64_t(gen));
        s.picture();
        done = gen;
      }
      s.picture();
    }
  });
  int early = 0, missing = 0;
  for (uint64_t gen = 1; gen <= 100000; gen++) {
    s.restart(gen);
    for (int i = 0; i < 4; i++)
      early += s.shown();
    load = gen;
    while (done != gen)
      std::this_thread::yield();
    missing += !s.shown();
  }
  stop = true;
  events.join();
  CHECK_EQ(early, 0);
  CHECK_EQ(missing, 0);
}
