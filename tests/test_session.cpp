// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "session.h"

#include <algorithm>

using namespace vdrfe;

namespace {

struct FakePlayer : IPlayer {
  uint64_t gen = 0;
  std::vector<uint8_t> data;        // data of the current generation
  std::vector<uint8_t> last_prefix;
  int restarts = 0;
  double speed = 1;
  bool trick = false, backwards = false, still = false, live = false, deint = false;
  int volume = -1, delay = 0, audio_pid = -1, osd_changes = 0, drain_result = 0;
  int64_t stc_value = 900000;

  uint64_t restart_stream(const std::vector<uint8_t> &prefix) override
  {
    restarts++;
    data = prefix;
    last_prefix = prefix;
    return ++gen;
  }
  bool write(uint64_t g, const uint8_t *d, size_t n) override
  {
    if (g == gen)
      data.insert(data.end(), d, d + n);
    return true;
  }
  void set_playback(double s, bool t, bool b) override { speed = s; trick = t; backwards = b; }
  void set_still(bool s) override { still = s; }
  void set_live(bool l) override { live = l; }
  void set_volume(int v) override { volume = v; }
  void set_audio_delay_ms(int ms) override { delay = ms; }
  void set_deinterlace(bool on) override { deint = on; }
  void set_no_video(bool) override {}
  void set_audio_pid(int pid) override { audio_pid = pid; }
  int64_t stc() override { return stc_value; }
  int drain(int) override { return drain_result; }
  void osd_changed() override { osd_changes++; }
};

struct Fixture {
  FakePlayer player;
  std::vector<std::string> sent;
  Session s{player, [this](const std::string &l) { sent.push_back(l); }};
  Fixture() { s.reset(); }

  void frame(uint64_t pos, std::vector<uint8_t> payload, uint8_t sid = kSidVdr)
  {
    DataFrame f;
    f.pos = pos;
    f.stream = sid;
    f.payload = std::move(payload);
    s.handle_frame(std::move(f));
  }
};

std::vector<uint8_t> ts_packets(int n, uint8_t fill)
{
  std::vector<uint8_t> v(188 * size_t(n), fill);
  for (int i = 0; i < n; i++) {
    v[188 * size_t(i)] = 0x47;
    v[188 * size_t(i) + 1] = 0x01;  // pid 0x100
    v[188 * size_t(i) + 2] = 0x00;
    v[188 * size_t(i) + 3] = 0x10;
  }
  return v;
}

} // namespace

TEST(session_config_and_settings)
{
  Fixture f;
  for (auto l : {"NOVIDEO 0", "LIVE 1", "TRICKSPEED 0", "VOLUME 75", "DEINTERLACE tvtime",
                 "AUDIODELAY 120", "POST tvtime On method=x", "CONFIG END"})
    f.s.handle_line(l);
  CHECK(f.s.config_done());
  CHECK(f.player.live);
  CHECK_EQ(f.player.speed, 0.0);  // paused
  CHECK_EQ(f.player.volume, 75);
  CHECK(f.player.deint);
  CHECK_EQ(f.player.delay, 120);
  f.s.handle_line("DEINTERLACE none");
  CHECK(!f.player.deint);
}

TEST(session_trickspeed_mapping)
{
  Fixture f;
  f.s.handle_line("TRICKSPEED -1");
  CHECK_EQ(f.player.speed, 1.0);
  CHECK(!f.player.trick);
  f.s.handle_line("TRICKSPEED 4");
  CHECK_EQ(f.player.speed, 0.25);
  CHECK(!f.player.trick);
  f.s.handle_line("TRICKSPEED -8");
  CHECK_EQ(f.player.speed, 8.0);
  CHECK(f.player.trick);
  f.s.handle_line("TRICKSPEED 2 Backwards");
  CHECK(f.player.trick && f.player.backwards);
  f.s.handle_line("TRICKSPEED 1");
  CHECK_EQ(f.player.speed, 1.0);
  CHECK(!f.player.trick);
}

TEST(session_replies_with_token)
{
  Fixture f;
  f.s.handle_line("TOKEN 17");
  f.s.handle_line("SYNC");
  f.s.handle_line("GETSTC");
  f.player.drain_result = 0;
  f.s.handle_line("FLUSH 5 0 0");
  f.s.handle_line("TOKEN 18");
  f.s.handle_line("GRAB JPEG 80 720 576");
  f.s.handle_line("PLAYFILE 0 0 http://x/y");
  CHECK_EQ(f.sent.size(), size_t(5));
  CHECK_EQ(f.sent[0], std::string("RESULT 17 1"));
  CHECK_EQ(f.sent[1], std::string("STC 900000"));
  CHECK_EQ(f.sent[2], std::string("RESULT 17 0"));
  CHECK_EQ(f.sent[3], std::string("GRAB 18 0"));
  CHECK_EQ(f.sent[4], std::string("RESULT 18 -1"));
}

TEST(session_discard_drops_old_data_and_restarts)
{
  Fixture f;
  int r0 = f.player.restarts;
  f.frame(0, ts_packets(2, 0xaa));
  CHECK_EQ(f.player.data.size(), size_t(376));
  f.s.handle_line("DISCARD 1000 5");
  CHECK_EQ(f.player.restarts, r0 + 1);
  CHECK_EQ(f.player.data.size(), size_t(0));
  f.frame(376, ts_packets(1, 0xbb));  // older than discard index -> dropped
  CHECK_EQ(f.player.data.size(), size_t(0));
  f.frame(1000, ts_packets(1, 0xcc));
  CHECK_EQ(f.player.data.size(), size_t(188));
  // the same DISCARD in-band (data channel) must not restart again
  std::string inband = "DISCARD 1000 5\r\n";
  std::vector<uint8_t> ib(inband.begin(), inband.end());
  ib.push_back(0);
  f.frame(~0ull, ib, kSidControl);
  CHECK_EQ(f.player.restarts, r0 + 1);
  CHECK_EQ(f.s.stats().dropped, 1u);
}

TEST(session_inband_discard_first)
{
  Fixture f;
  int r0 = f.player.restarts;
  std::string inband = "DISCARD 500 1\r\n";
  std::vector<uint8_t> ib(inband.begin(), inband.end());
  ib.push_back(0);
  f.frame(~0ull, ib, kSidControl);
  CHECK_EQ(f.player.restarts, r0 + 1);
  f.s.handle_line("DISCARD 500 1");  // delayed control copy
  CHECK_EQ(f.player.restarts, r0 + 1);
}

TEST(session_reinjects_psi_after_discard)
{
  Fixture f;
  // minimal PAT (program 1 -> PMT pid 0x84) and a single packet PMT
  std::vector<uint8_t> pat(188, 0xff), pmt(188, 0xff);
  const uint8_t pat_h[] = {0x47, 0x40, 0x00, 0x10, 0x00, 0x00, 0xb0, 0x0d, 0x00, 0x01, 0xc1,
                           0x00, 0x00, 0x00, 0x01, 0xe0, 0x84, 0, 0, 0, 0};
  const uint8_t pmt_h[] = {0x47, 0x40, 0x84, 0x10, 0x00, 0x02, 0xb0, 0x12, 0x00, 0x01, 0xc1,
                           0x00, 0x00, 0xe1, 0x00, 0xf0, 0x00, 0x1b, 0xe1, 0x00, 0xf0, 0x00,
                           0, 0, 0, 0};
  std::copy(std::begin(pat_h), std::end(pat_h), pat.begin());
  std::copy(std::begin(pmt_h), std::end(pmt_h), pmt.begin());
  std::vector<uint8_t> hdr(pat);
  hdr.insert(hdr.end(), pmt.begin(), pmt.end());
  f.frame(0, hdr);
  // seek within the stream: next data has no PAT -> cached PAT/PMT first
  f.s.handle_line("DISCARD 376 0");
  CHECK_EQ(f.player.data.size(), size_t(0));
  f.frame(376, ts_packets(1, 0xdd));
  CHECK_EQ(f.player.data.size(), size_t(376 + 188));
  CHECK(std::equal(hdr.begin(), hdr.end(), f.player.data.begin()));
  // channel switch: new data starts with a PAT -> nothing inserted
  f.s.handle_line("DISCARD 1000 0");
  f.frame(1000, hdr);
  CHECK_EQ(f.player.data.size(), size_t(376));
}

TEST(session_osd_updates_notify_player)
{
  Fixture f;
  int n0 = f.player.osd_changes;
  OsdCommand size;
  size.hdr.cmd = OsdCmdId::Size;
  size.hdr.w = 1920;
  size.hdr.h = 1080;
  f.s.handle_osd(std::move(size));
  CHECK_EQ(f.player.osd_changes, n0 + 1);
  int w = 0;
  f.s.with_osd([&](OsdCompositor &c) { w = c.width(); });
  CHECK_EQ(w, 1920);
}
