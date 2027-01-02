// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "session.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>

using namespace vdrfe;

namespace {

struct FakePlayer : IPlayer {
  uint64_t gen = 0;
  std::vector<uint8_t> data;        // data of the current generation
  std::vector<uint8_t> last_prefix;
  int restarts = 0;
  double speed = 1;
  bool pes = false;
  bool trick = false, iframes = false, iframe_audio = false, live = false,
       deint = false;
  int volume = -1, delay = 0, audio_pid = -1, osd_changes = 0, drain_result = 0;
  int audio_pid_calls = 0;
  int64_t stc_value = 900000;
  std::vector<uint64_t> ended;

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
  void set_playback(double s, bool t, bool i, bool a) override
  {
    speed = s;
    trick = t;
    iframes = i;
    iframe_audio = a;
  }
  void end_stream(uint64_t g) override { ended.push_back(g); }
  void set_live(bool l) override { live = l; }
  void set_volume(int v) override { volume = v; }
  void set_audio_delay_ms(int ms) override { delay = ms; }
  void set_deinterlace(bool on) override { deint = on; }
  void set_no_video(bool) override {}
  void set_audio_pid(int pid) override
  {
    audio_pid = pid;
    audio_pid_calls++;
  }
  void set_stream_format(bool p) override { pes = p; }
  std::function<void()> during_stc;  // runs inside stc(): another thread's work
  int64_t stc() override
  {
    if (during_stc)
      during_stc();
    return stc_value;
  }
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

// PAT (program 1 -> PMT pid 0x84) + PMT with H.264 video on pid 0x100
std::vector<uint8_t> psi_header()
{
  std::vector<uint8_t> pat(188, 0xff), pmt(188, 0xff);
  const uint8_t pat_h[] = {0x47, 0x40, 0x00, 0x10, 0x00, 0x00, 0xb0, 0x0d, 0x00, 0x01, 0xc1,
                           0x00, 0x00, 0x00, 0x01, 0xe0, 0x84, 0, 0, 0, 0};
  const uint8_t pmt_h[] = {0x47, 0x40, 0x84, 0x10, 0x00, 0x02, 0xb0, 0x12, 0x00, 0x01, 0xc1,
                           0x00, 0x00, 0xe1, 0x00, 0xf0, 0x00, 0x1b, 0xe1, 0x00, 0xf0, 0x00,
                           0, 0, 0, 0};
  std::copy(std::begin(pat_h), std::end(pat_h), pat.begin());
  std::copy(std::begin(pmt_h), std::end(pmt_h), pmt.begin());
  pat.insert(pat.end(), pmt.begin(), pmt.end());
  return pat;
}

// TS packet starting a video PES (pid 0x100) with PTS only
std::vector<uint8_t> video_pes(int64_t pts)
{
  std::vector<uint8_t> p(188, 0xff);
  const uint8_t h[] = {0x47, 0x41, 0x00, 0x10, 0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 5};
  std::copy(std::begin(h), std::end(h), p.begin());
  TsRetimer::write_ts(&p[13], 2, pts);
  return p;
}

// PAT + PMT: H.264 video on pid 0x100 and an audio track on pid 0x101,
// DVB style (private stream 0x06 with an AC-3 (0x6a) or E-AC-3 (0x7a)
// descriptor)
std::vector<uint8_t> psi_with_audio(uint8_t descriptor)
{
  std::vector<uint8_t> v = psi_header();
  std::fill(v.begin() + 188, v.end(), 0xff);
  const uint8_t pmt_h[] = {0x47, 0x40, 0x84, 0x10, 0x00, 0x02, 0xb0, 0x1a, 0x00, 0x01, 0xc1,
                           0x00, 0x00, 0xe1, 0x00, 0xf0, 0x00, 0x1b, 0xe1, 0x00, 0xf0, 0x00,
                           0x06, 0xe1, 0x01, 0xf0, 0x03, descriptor, 0x01, 0x00, 0, 0, 0, 0};
  std::copy(std::begin(pmt_h), std::end(pmt_h), v.begin() + 188);
  return v;
}

// TS packet starting an audio PES on pid 0x101 (VDR's selected track)
std::vector<uint8_t> audio_pes(int64_t pts)
{
  std::vector<uint8_t> p(188, 0xff);
  const uint8_t h[] = {0x47, 0x41, 0x01, 0x10, 0, 0, 1, 0xbd, 0, 0, 0x80, 0x80, 5};
  std::copy(std::begin(h), std::end(h), p.begin());
  TsRetimer::write_ts(&p[13], 2, pts);
  p[18] = 0x0b;
  p[19] = 0x77;
  return p;
}

// PTS of the audio PES (pid 0x101) in a TS byte stream, and whether each
// carries an AC-3 frame (sync word) of 768 bytes in TS packets of 188
std::vector<int64_t> audio_pts(const std::vector<uint8_t> &ts, bool *frames_ok = nullptr)
{
  std::vector<int64_t> r;
  bool ok = true;
  size_t frame_bytes = 0;
  bool in_frame = false;
  for (size_t o = 0; o + 188 <= ts.size(); o += 188) {
    const uint8_t *p = &ts[o];
    if (p[0] != 0x47 || (((p[1] & 0x1f) << 8) | p[2]) != 0x101)
      continue;
    size_t h = 4;
    if (p[3] & 0x20)
      h += 1 + p[4];
    if (p[1] & 0x40) {
      if (in_frame && frame_bytes != 768)
        ok = false;
      if (p[h + 3] != 0xbd)
        ok = false;
      r.push_back(TsRetimer::read_ts(p + h + 9));
      size_t data = h + 9 + p[h + 8];
      if (p[data] != 0x0b || p[data + 1] != 0x77)
        ok = false;
      frame_bytes = 188 - data;
      in_frame = true;
    } else {
      frame_bytes += 188 - h;
    }
  }
  if (in_frame && frame_bytes != 768)
    ok = false;
  if (frames_ok)
    *frames_ok = ok;
  return r;
}

} // namespace

TEST(session_iframe_trick_mode_retimes_and_reports_real_stc)
{
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  CHECK(f.player.iframes && f.player.trick);
  CHECK_EQ(f.player.speed, 1.0);
  // fast rewind: I-frames 2 s apart, running backwards
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, video_pes(900000 - i * 180000));
    pos += 188;
  }
  // after the re-sent PAT/PMT come the 3 retimed pictures, 40 ms apart
  CHECK_EQ(f.player.data.size(), size_t(376 + 3 * 188));
  for (int i = 0; i < 3; i++)
    CHECK_EQ(TsRetimer::read_ts(&f.player.data[376 + 188 * size_t(i) + 13]), 900000 + i * 3600);
  // player shows the second picture -> VDR gets its real position
  f.player.stc_value = 900000 + 3600 + 100;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 720000"));
  // back to play: timeline still used until the flush, then raw STC
  f.s.handle_line("TRICKSPEED 1");
  CHECK(!f.player.iframes);
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 720000"));
  f.s.handle_line("DISCARD 2000 0");
  // nothing shown yet after the flush: 2 s before the last position
  f.player.stc_value = -1;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 540000"));
  f.player.stc_value = 123;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 123"));
  // normal play data is not touched
  f.frame(2000, video_pes(555555));
  CHECK_EQ(TsRetimer::read_ts(&f.player.data[376 + 13]), 555555);
}

TEST(session_reports_position_before_first_picture_of_new_stream)
{
  // VDR 2.8 with "Pause at last mark": Play from the still picture at the
  // last cut mark sends the mark's frame again and asks for the STC on
  // every frame until it reaches that frame. The old position (the still,
  // the same frame) paused replay before the new stream showed anything.
  // Until a picture is shown, the client reports 2 s before the frame
  // expected first.
  Fixture f;
  f.frame(0, psi_header());
  f.frame(376, video_pes(3242855324));
  f.player.stc_value = 3242855324;  // the still picture is shown
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242855324"));
  f.s.handle_line("DISCARD 564 0");
  f.player.stc_value = -1;  // nothing of the new stream shown yet
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242675324"));  // no data: before the last
  f.frame(564, video_pes(3243035324));
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242855324"));  // before the first new PTS
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242855324"));  // no drift
  f.player.stc_value = 3243035324;  // now shown
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3243035324"));
  // first PTS near 0: wraps to the end of the 33 bit range
  f.s.handle_line("DISCARD 752 0");
  f.player.stc_value = -1;
  f.frame(752, video_pes(0));
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 8589754592"));
}

TEST(session_position_request_waits_for_the_new_data_after_a_flush)
{
  // The plugin writes stream data from its own queue, behind the control
  // lines: the first GETSTC after a flush can come before the new frame.
  // The first one of a stream waits for it (briefly), and nothing stale
  // is pushed meanwhile.
  Fixture f;
  f.frame(0, psi_header());
  f.frame(376, video_pes(3242855324));
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 900000"));
  f.s.handle_line("DISCARD 564 0");
  f.player.stc_value = -1;
  CHECK(f.s.stc_push_line().empty());  // only the old position known
  std::thread data([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    f.frame(564, video_pes(3242855324));
  });
  auto t0 = std::chrono::steady_clock::now();
  f.s.handle_line("GETSTC");
  auto waited = std::chrono::steady_clock::now() - t0;
  data.join();
  CHECK_EQ(f.sent.back(), std::string("STC 3242675324"));
  CHECK(waited >= std::chrono::milliseconds(20));
  CHECK(waited < std::chrono::milliseconds(Session::kFirstDataWaitMs));
  CHECK_EQ(f.s.stc_push_line(), std::string("STC 3242675324"));
  // no data at all: one wait per stream, then before the last position
  // at once
  f.s.handle_line("DISCARD 752 0");
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242675324"));
  t0 = std::chrono::steady_clock::now();
  f.s.handle_line("GETSTC");
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(50));
}

TEST(session_old_pes_recording_after_live_ts)
{
  // live TV is TS; replay of a pre-2009 recording sends bare PES packets
  auto pes = [](int64_t pts) {
    std::vector<uint8_t> p = {0, 0, 1, 0xe0, 0, 108, 0x80, 0x80, 5};
    p.resize(14);
    TsRetimer::write_ts(&p[9], 2, pts);
    p.resize(114, 0x55);
    return p;
  };
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  int restarts = f.player.restarts;
  f.frame(376, pes(800000));
  // the player is told and reopens the stream before the data goes in
  CHECK(f.player.pes);
  CHECK_EQ(f.player.restarts, restarts + 1);
  // no PAT/PMT put in front of PES data, timestamps untouched
  CHECK_EQ(f.player.data.size(), size_t(114));
  CHECK_EQ(TsRetimer::read_ts(&f.player.data[9]), 800000);
  // fast rewind in the old recording
  f.s.handle_line("DISCARD 490 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  CHECK(f.player.iframes);
  uint64_t pos = 490;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, pes(900000 - i * 180000));
    pos += 114;
  }
  CHECK_EQ(f.player.data.size(), size_t(3 * 114));
  for (int i = 0; i < 3; i++)
    CHECK_EQ(TsRetimer::read_ts(&f.player.data[114 * size_t(i) + 9]), 900000 + i * 3600);
  f.player.stc_value = 900000 + 2 * 3600;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 540000"));
  // replay stopped, back to live TV (TS): PAT/PMT handling as before
  f.s.handle_line("TRICKSPEED 1");
  f.s.handle_line("DISCARD 2000 0");
  restarts = f.player.restarts;
  f.frame(2000, video_pes(555555));
  CHECK(!f.player.pes);
  CHECK_EQ(f.player.restarts, restarts + 1);
  CHECK_EQ(f.player.data.size(), size_t(376 + 188));
}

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
  f.s.handle_line("TRICKSPEED 2 Backwards");  // no PMT known: no retiming
  CHECK(f.player.trick && !f.player.iframes);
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

TEST(session_trick_play_ends_stream_when_data_stops)
{
  // At the start of a recording (rewind) VDR sends nothing more and waits
  // until the frontend reports the first frame; mpv shows the last
  // pictures only at the end of the stream.
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  auto now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::seconds(5));  // empty stream: left alone
  CHECK(f.player.ended.empty());
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, video_pes(900000 - i * 180000));
    pos += 188;
  }
  now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::milliseconds(100));  // still coming
  CHECK(f.player.ended.empty());
  f.s.tick(now + std::chrono::milliseconds(Session::kTrickIdleMs + 50));
  CHECK_EQ(f.player.ended.size(), size_t(1));
  CHECK_EQ(f.player.ended[0], f.player.gen);
  f.s.tick(now + std::chrono::seconds(5));  // once
  CHECK_EQ(f.player.ended.size(), size_t(1));
  // the last picture is reported, as VDR needs it
  f.player.stc_value = 900000 + 2 * 3600;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 540000"));
  // more data after all: a new stream, not lost data
  uint64_t g = f.player.gen;
  f.frame(pos, video_pes(360000));
  CHECK(f.player.gen != g);
  CHECK(!f.player.data.empty());
  // normal play is never ended
  f.s.handle_line("TRICKSPEED 1");
  f.s.handle_line("DISCARD 5000 0");
  f.frame(5000, video_pes(1));
  f.s.tick(std::chrono::steady_clock::now() + std::chrono::seconds(5));
  CHECK_EQ(f.player.ended.size(), size_t(1));
}

TEST(session_tight_stc_polling_reports_newest_trick_picture)
{
  // At the start of a recording VDR polls GETSTC in a tight loop while the
  // pictures it still has trickle out; mpv shows an older one for seconds.
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, video_pes(900000 - i * 180000));
    pos += 188;
  }
  f.player.stc_value = 900000;  // first picture on screen
  // a single poll (progress display, Play pressed): the picture shown
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 900000"));
  // a tight loop: the newest picture received
  for (int i = 0; i < 10; i++)
    f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 540000"));
  // normal play again: the picture shown, however often VDR asks
  f.s.handle_line("TRICKSPEED 1");
  for (int i = 0; i < 10; i++)
    f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 900000"));
}

TEST(session_pushes_stc_while_server_polls)
{
  // Each GETSTC costs VDR a round trip; while it polls, the position is
  // sent unasked so that the next request is answered at once.
  Fixture f;
  int woken = 0;
  f.s.on_stc_poll = [&] { woken++; };
  auto now = std::chrono::steady_clock::now();
  CHECK(f.s.stc_push_line(now).empty());  // nothing asked: nothing pushed
  f.player.stc_value = 123456;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 123456"));
  CHECK_EQ(woken, 1);
  now = std::chrono::steady_clock::now();
  f.player.stc_value = 124356;  // the picture moved on
  CHECK_EQ(f.s.stc_push_line(now), std::string("STC 124356"));
  CHECK_EQ(f.s.stc_push_line(now + std::chrono::milliseconds(Session::kStcPushWindowMs - 50)),
           std::string("STC 124356"));
  CHECK(f.s.stc_push_line(now + std::chrono::milliseconds(Session::kStcPushWindowMs + 50))
            .empty());
  CHECK_EQ(f.s.stats().stc_polls, uint64_t(1));
  CHECK_EQ(f.s.stats().stc_pushes, uint64_t(2));
}

TEST(session_no_pushes_after_a_key_until_the_flush)
{
  // A key can make the server flush. Over a slow link a pushed line sent
  // after the key arrives after the flush and answers the next request
  // with the old picture: nothing is pushed from the key to the flush.
  Fixture f;
  f.frame(0, psi_header());
  f.frame(376, video_pes(3242855324));
  f.player.stc_value = 3242855324;  // the still picture at the mark
  f.s.handle_line("GETSTC");        // progress display: pushes start
  auto now = std::chrono::steady_clock::now();
  CHECK_EQ(f.s.stc_push_line(now), std::string("STC 3242855324"));
  f.s.key_sent(now);  // Play
  CHECK(f.s.stc_push_line(now).empty());
  CHECK(f.s.stc_push_line(now + std::chrono::milliseconds(100)).empty());
  // a request is still answered
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.back(), std::string("STC 3242855324"));
  CHECK(f.s.stc_push_line().empty());
  // the flush arrives: pushes resume once the new stream is known
  f.s.handle_line("DISCARD 564 0");
  f.player.stc_value = -1;
  f.s.handle_line("GETSTC");
  CHECK(f.s.stc_push_line().empty());  // no new data yet
  f.frame(564, video_pes(3242855324));
  CHECK_EQ(f.s.stc_push_line(), std::string("STC 3242675324"));
  // a key that flushes nothing: pushes resume after the hold
  now = std::chrono::steady_clock::now();
  f.s.key_sent(now - std::chrono::milliseconds(Session::kKeyPushHoldMs - 100));
  f.s.handle_line("GETSTC");
  CHECK(f.s.stc_push_line(now + std::chrono::milliseconds(50)).empty());
  CHECK_EQ(f.s.stc_push_line(now + std::chrono::milliseconds(150)),
           std::string("STC 3242675324"));
}

TEST(session_holds_the_answer_to_a_request_sent_before_the_key)
{
  // Slow link: the progress display asks, a pushed line answers it, the
  // client sends Play, then receives the request. Its own answer would
  // reach the server after the flush and pause replay at the still picture
  // (VDR 2.8, last cut mark): it waits for the flush and then reports the
  // position before the new stream.
  Fixture f;
  f.s.config_sent(std::chrono::steady_clock::now() - std::chrono::milliseconds(40));
  f.s.handle_line("CONFIG END");  // round trip: 40 ms
  f.frame(0, psi_header());
  f.frame(376, video_pes(3242855324));
  f.player.stc_value = 3242855324;  // the still picture at the mark
  f.s.handle_line("GETSTC");        // progress display: pushes start
  size_t answers = f.sent.size();
  auto now = std::chrono::steady_clock::now();
  CHECK_EQ(f.s.stc_push_line(now), std::string("STC 3242855324"));
  f.s.key_sent(now);  // Play
  f.s.handle_line("GETSTC");  // sent before the server read Play
  CHECK_EQ(f.sent.size(), answers);
  CHECK(f.s.answer_held());
  CHECK(f.s.stc_push_line(now + std::chrono::milliseconds(10)).empty());
  f.s.handle_line("DISCARD 564 0");
  f.player.stc_value = -1;
  CHECK_EQ(f.s.stc_push_line(now + std::chrono::milliseconds(20)),
           std::string("STC 3242675324"));  // 2 s before the old picture
  CHECK(!f.s.answer_held());
  CHECK_EQ(f.s.stats().stc_held, uint64_t(1));

  // two requests held, no flush within a round trip plus
  // kDeferredAnswerMs: one of them may have been sent after the server read
  // the key (Empty() asks before flushing) and gets the position as it is;
  // the other waits for the flush
  f.frame(564, video_pes(3242855324));
  f.player.stc_value = 3242855324;
  f.s.handle_line("GETSTC");
  answers = f.sent.size();
  now = std::chrono::steady_clock::now();
  CHECK(!f.s.stc_push_line(now).empty());
  f.s.key_sent(now);  // FastFwd
  f.s.handle_line("GETSTC");
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.size(), answers);
  auto deadline = now + std::chrono::milliseconds(40 + Session::kDeferredAnswerMs);
  CHECK(f.s.stc_push_line(deadline - std::chrono::milliseconds(10)).empty());
  CHECK_EQ(f.s.stc_push_line(deadline + std::chrono::milliseconds(1)),
           std::string("STC 3242855324"));
  CHECK(f.s.stc_push_line(deadline + std::chrono::milliseconds(5)).empty());
  CHECK(f.s.answer_held());
  f.s.handle_line("DISCARD 640 0");
  f.player.stc_value = -1;
  CHECK_EQ(f.s.stc_push_line(deadline + std::chrono::milliseconds(10)),
           std::string("STC 3242675324"));
  CHECK(!f.s.answer_held());

  // a stream reopened after a still picture is no flush: the held answer
  // still waits (VDR 2.8 at the last mark asks it to decide on pausing)
  f.s.handle_line("STILL 1");
  f.frame(640, video_pes(3242855324));
  f.s.handle_line("FLUSH 0 0 0");  // ends the still's stream
  f.s.handle_line("STILL 0");
  f.player.stc_value = 3242855324;
  f.s.handle_line("GETSTC");
  now = std::chrono::steady_clock::now();
  CHECK(!f.s.stc_push_line(now).empty());
  f.s.key_sent(now);  // Play
  f.s.handle_line("GETSTC");
  CHECK(f.s.answer_held());
  f.frame(800, video_pes(3242858924));  // reopens the stream
  CHECK(f.s.stc_push_line(now + std::chrono::milliseconds(10)).empty());
  CHECK(f.s.answer_held());
  CHECK_EQ(f.s.stc_push_line(now + std::chrono::milliseconds(40 + Session::kDeferredAnswerMs + 1)),
           std::string("STC 3242855324"));
  f.s.handle_line("DISCARD 900 0");
  f.frame(900, video_pes(3242855324));

  // a key that flushes nothing: held answers are dropped when the key
  // hold ends (pushed lines answered them)
  f.frame(950, video_pes(3242855324));
  f.player.stc_value = 3242855324;
  f.s.handle_line("GETSTC");
  now = std::chrono::steady_clock::now();
  CHECK(!f.s.stc_push_line(now).empty());
  f.s.key_sent(now);  // Menu
  f.s.handle_line("GETSTC");
  f.s.handle_line("GETSTC");
  CHECK(!f.s.stc_push_line(now + std::chrono::milliseconds(200)).empty());  // one
  CHECK(f.s.answer_held());
  f.s.stc_push_line(now + std::chrono::milliseconds(Session::kKeyPushHoldMs + 1));
  CHECK(!f.s.answer_held());

  // a request more than a round trip after the key was sent after the
  // server read it (Empty() before the flush): answered at once
  f.s.handle_line("DISCARD 1000 0");
  f.frame(1000, video_pes(3242855324));
  f.s.handle_line("GETSTC");
  answers = f.sent.size();
  now = std::chrono::steady_clock::now();
  CHECK(!f.s.stc_push_line(now).empty());
  f.s.key_sent(now - std::chrono::milliseconds(60));
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.sent.size(), answers + 1);
  CHECK_EQ(f.sent.back(), std::string("STC 3242855324"));
}

TEST(session_pushed_stc_reports_newest_trick_picture_in_tight_loop)
{
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, video_pes(900000 - i * 180000));
    pos += 188;
  }
  f.player.stc_value = 900000;
  f.s.handle_line("GETSTC");
  CHECK_EQ(f.s.stc_push_line(), std::string("STC 900000"));
  for (int i = 0; i < 10; i++)
    f.s.handle_line("GETSTC");
  CHECK_EQ(f.s.stc_push_line(), std::string("STC 540000"));
}

TEST(session_reports_the_audio_pid_of_every_stream)
{
  // The player selects the audio track of a new stream before mpv opens
  // its decoders, so it must know which PID belongs to the new stream, not
  // only that the PID changed.
  Fixture f;
  f.frame(0, psi_with_audio(0x6a));
  CHECK_EQ(f.player.audio_pid_calls, 0);  // the PMT alone says nothing
  f.frame(376, audio_pes(800000));
  CHECK_EQ(f.player.audio_pid, 0x101);
  CHECK_EQ(f.player.audio_pid_calls, 1);
  f.frame(564, audio_pes(803000));
  CHECK_EQ(f.player.audio_pid_calls, 1);
  // a new stream with the same track: told again at its first audio packet
  f.s.handle_line("DISCARD 752 0");
  f.frame(752, video_pes(900000));
  CHECK_EQ(f.player.audio_pid_calls, 1);
  f.frame(940, audio_pes(900000));
  CHECK_EQ(f.player.audio_pid_calls, 2);
  CHECK_EQ(f.player.audio_pid, 0x101);
}

TEST(session_passthrough_trick_play_fills_silence)
{
  // mpv closes its audio output when the track is deselected for I-frame
  // trick play; with passthrough, reopening it stalls on PipeWire. So the
  // session keeps the AC-3 track alive with silent frames on the trick
  // play timeline.
  Fixture f;
  f.s.set_passthrough("ac3");
  f.frame(0, psi_with_audio(0x6a));
  f.frame(376, audio_pes(800000));  // VDR's selected track: pid 0x101
  f.s.handle_line("DISCARD 564 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  CHECK(f.player.iframes && f.player.iframe_audio);
  uint64_t pos = 564;
  for (int i = 0; i < 3; i++) {
    f.frame(pos, video_pes(900000 - i * 180000));
    pos += 188;
  }
  // pictures at 900000, +3600, +7200: silence from the first picture to one
  // interval (3600) past the newest, in 32 ms frames
  bool frames_ok = false;
  std::vector<int64_t> pts = audio_pts(f.player.data, &frames_ok);
  CHECK(frames_ok);
  CHECK_EQ(pts.size(), size_t(4));
  for (size_t i = 0; i < pts.size(); i++)
    CHECK_EQ(pts[i], 900000 + int64_t(i) * SilentAudio::kFrameTicks);
  // more pictures continue the audio without a gap
  f.frame(pos, video_pes(900000 - 3 * 180000));
  pts = audio_pts(f.player.data);
  CHECK_EQ(pts.size(), size_t(5));
  CHECK_EQ(pts.back(), 900000 + 4 * SilentAudio::kFrameTicks);
  // a flush within trick play starts a new timeline
  f.s.handle_line("DISCARD 2000 0");
  f.frame(2000, video_pes(300000));
  pts = audio_pts(f.player.data);
  CHECK(!pts.empty());
  CHECK_EQ(pts.front(), 300000);
  // back to play: no more silence, the track is VDR's again
  f.s.handle_line("TRICKSPEED 1");
  CHECK(!f.player.iframes && !f.player.iframe_audio);
  f.s.handle_line("DISCARD 3000 0");
  f.frame(3000, video_pes(400000));
  CHECK(audio_pts(f.player.data).empty());
}

TEST(session_trick_play_without_matching_passthrough_has_no_audio)
{
  // no passthrough: the track is switched off as before
  {
    Fixture f;
    f.frame(0, psi_with_audio(0x6a));
    f.frame(376, audio_pes(800000));
    f.s.handle_line("DISCARD 564 0");
    f.s.handle_line("TRICKSPEED -12 Backwards");
    CHECK(f.player.iframes && !f.player.iframe_audio);
    f.frame(564, video_pes(900000));
    f.frame(752, video_pes(720000));
    CHECK(audio_pts(f.player.data).empty());
  }
  // E-AC-3 track, passthrough only for AC-3: mpv decodes it, no silence
  {
    Fixture f;
    f.s.set_passthrough("ac3,dts");
    f.frame(0, psi_with_audio(0x7a));
    f.frame(376, audio_pes(800000));
    f.s.handle_line("DISCARD 564 0");
    f.s.handle_line("TRICKSPEED -12 Backwards");
    CHECK(!f.player.iframe_audio);
    f.frame(564, video_pes(900000));
    f.frame(752, video_pes(720000));
    CHECK(audio_pts(f.player.data).empty());
  }
  // E-AC-3 with eac3 passthrough: silence too
  {
    Fixture f;
    f.s.set_passthrough("eac3");
    f.frame(0, psi_with_audio(0x7a));
    f.frame(376, audio_pes(800000));
    f.s.handle_line("DISCARD 564 0");
    f.s.handle_line("TRICKSPEED -12 Backwards");
    CHECK(f.player.iframe_audio);
    f.frame(564, video_pes(900000));
    f.frame(752, video_pes(720000));
    bool frames_ok = false;
    CHECK_EQ(audio_pts(f.player.data, &frames_ok).size(), size_t(3));
    CHECK(frames_ok);
  }
}

TEST(session_still_picture_ends_stream_after_the_picture)
{
  // VDR's Goto while paused (xineliboutput StillPicture): STILL 1 comes
  // before the picture, FLUSH after it. Ending the stream at STILL 1 left
  // mpv an empty stream (black screen); end it once the picture is in.
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("TRICKSPEED 0");
  f.s.handle_line("TRICKSPEED 1");
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("STILL 0");
  f.s.handle_line("TRICKSPEED 1");
  f.s.handle_line("STILL 1");
  CHECK(f.player.ended.empty());
  auto now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::seconds(2));  // nothing received yet: left alone
  CHECK(f.player.ended.empty());
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    std::vector<uint8_t> p = psi_header(), v = video_pes(900000);
    p.insert(p.end(), v.begin(), v.end());
    f.frame(pos, p);
    pos += p.size();
  }
  CHECK(f.player.ended.empty());
  CHECK_EQ(f.player.speed, 1.0);
  f.s.handle_line("FLUSH 60 " + std::to_string(pos) + " 0");
  CHECK_EQ(f.player.ended.size(), size_t(1));
  CHECK_EQ(f.player.ended[0], f.player.gen);
  // Play: a new stream that is not ended
  f.s.handle_line("TRICKSPEED 1");
  f.s.handle_line("DISCARD " + std::to_string(pos) + " 0");
  f.s.handle_line("STILL 0");
  f.frame(pos, video_pes(903600));
  f.s.handle_line("FLUSH 60 " + std::to_string(pos + 188) + " 0");
  f.s.tick(std::chrono::steady_clock::now() + std::chrono::seconds(2));
  CHECK_EQ(f.player.ended.size(), size_t(1));
}

TEST(session_paused_stream_without_picture_ends_when_data_stops)
{
  // VDR 2.8, Play at the last cut mark: paused at once, then the mark's
  // frames arrive. A paused decoder would hold them back: end the stream.
  // With a picture on screen a pause ends nothing.
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("TRICKSPEED 0");
  f.frame(376, video_pes(900000));
  f.player.stc_value = 900000;  // shown
  auto now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::milliseconds(Session::kTrickIdleMs + 50));
  CHECK(f.player.ended.empty());
  f.s.handle_line("DISCARD 564 0");
  f.frame(564, video_pes(990000));
  f.player.stc_value = -1;  // nothing of the new stream shown
  now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::milliseconds(100));
  CHECK(f.player.ended.empty());
  f.s.tick(now + std::chrono::milliseconds(Session::kTrickIdleMs + 50));
  CHECK_EQ(f.player.ended.size(), size_t(1));
  // Play: more data reopens the stream
  int restarts = f.player.restarts;
  f.s.handle_line("TRICKSPEED 1");
  f.frame(900, video_pes(993600));
  CHECK_EQ(f.player.restarts, restarts + 1);
}

TEST(session_data_after_a_still_picture_starts_with_the_picture)
{
  // Play from a still without a flush (xineliboutput's IBP trick speed):
  // the frames after the still refer to its I-frame, so the stream opened
  // for them starts with the still picture's data.
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("STILL 1");
  auto pic = video_pes(900000);
  f.frame(376, pic);
  f.s.handle_line("FLUSH 0 0 0");
  CHECK_EQ(f.player.ended.size(), size_t(1));
  f.s.handle_line("STILL 0");
  f.s.handle_line("TRICKSPEED 1");
  int restarts = f.player.restarts;
  f.frame(376 + pic.size(), video_pes(903600));
  CHECK_EQ(f.player.restarts, restarts + 1);
  // PAT/PMT (repeated after the flush), then the still picture
  CHECK(f.player.last_prefix.size() > pic.size());
  CHECK(std::equal(pic.begin(), pic.end(), f.player.last_prefix.end() - pic.size()));
}

TEST(session_still_picture_without_flush_ends_when_data_stops)
{
  Fixture f;
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("STILL 1");
  f.frame(376, video_pes(900000));
  auto now = std::chrono::steady_clock::now();
  f.s.tick(now + std::chrono::milliseconds(100));
  CHECK(f.player.ended.empty());
  f.s.tick(now + std::chrono::milliseconds(Session::kTrickIdleMs + 50));
  CHECK_EQ(f.player.ended.size(), size_t(1));
}

TEST(session_clock_reports_after_ext)
{
  // CLOCK extension (mpvfe plugin): the picture on screen is reported
  // unasked, named by the stream generation (the last DISCARD position).
  Fixture f;
  auto now = std::chrono::steady_clock::now();
  f.player.stc_value = 900000;
  CHECK(f.s.clock_line(now).empty());  // not negotiated
  f.s.handle_line("EXT CLOCK PACE");
  CHECK(f.s.clock_on());
  f.s.handle_line("CLOCKGEN 4000");  // configured mid-stream
  CHECK_EQ(f.s.clock_line(now), std::string("CLOCK 4000 900000 1000 0"));
  CHECK(f.s.clock_line(now + std::chrono::milliseconds(50)).empty());  // not due
  f.player.stc_value = 909000;
  CHECK_EQ(f.s.clock_line(now + std::chrono::milliseconds(Session::kClockReportMs)),
           std::string("CLOCK 4000 909000 1000 0"));
  // a flush: nothing until a picture of the new stream is shown
  f.s.handle_line("DISCARD 5000 0");
  f.player.stc_value = -1;
  CHECK(f.s.clock_line(now + std::chrono::milliseconds(300)).empty());
  f.player.stc_value = 1800000;
  CHECK_EQ(f.s.clock_line(now + std::chrono::milliseconds(310)),
           std::string("CLOCK 5000 1800000 1000 0"));
  // pause: speed 0, reported at once
  f.s.handle_line("TRICKSPEED 0");
  CHECK_EQ(f.s.clock_line(now + std::chrono::milliseconds(320)),
           std::string("CLOCK 5000 1800000 0 0"));
  // a reconnect forgets the extension until it is negotiated again
  f.s.reset();
  CHECK(!f.s.clock_on());
}

TEST(session_clock_drops_a_position_read_before_a_flush)
{
  // The position comes from mpv outside the session lock; a DISCARD that
  // comes in meanwhile starts a new stream. Reported under the new
  // generation, the old stream's position made the mpvfe plugin take the
  // client for seconds behind, and PACE held VDR back after Play (real VDR:
  // one Play in 10-20 after fast forward stood 1-3 s without a picture).
  Fixture f;
  auto now = std::chrono::steady_clock::now();
  f.s.handle_line("EXT CLOCK PACE");
  f.s.handle_line("CLOCKGEN 4000");
  f.player.stc_value = 909000;
  CHECK_EQ(f.s.clock_line(now), std::string("CLOCK 4000 909000 1000 0"));
  f.player.during_stc = [&] { f.s.handle_line("DISCARD 6000 0"); };
  CHECK(f.s.clock_line(now + std::chrono::milliseconds(Session::kClockReportMs)).empty());
  f.player.during_stc = nullptr;
  f.player.stc_value = 1800000;  // a picture of the new stream
  CHECK_EQ(f.s.clock_line(now + std::chrono::milliseconds(Session::kClockReportMs + 10)),
           std::string("CLOCK 6000 1800000 1000 0"));
}

TEST(session_clock_reports_every_trick_picture_with_its_original_pts)
{
  Fixture f;
  f.s.handle_line("EXT CLOCK PACE");
  f.frame(0, psi_header());
  f.s.handle_line("DISCARD 376 0");
  f.s.handle_line("TRICKSPEED -12 Backwards");
  uint64_t pos = 376;
  for (int i = 0; i < 3; i++) {
    auto pes = video_pes(900000 - i * 180000);  // fast rewind
    f.frame(pos, pes);
    pos += pes.size();
  }
  auto now = std::chrono::steady_clock::now();
  // the first picture is shown at its own (retimed) timestamp
  f.player.stc_value = 900000;
  CHECK_EQ(f.s.clock_line(now), std::string("CLOCK 376 900000 0 0"));
  // the next one, 1 frame later on the new timeline, 2 s earlier in the recording
  f.player.stc_value = 900000 + 3600;
  CHECK_EQ(f.s.clock_line(now + std::chrono::milliseconds(20)),
           std::string("CLOCK 376 720000 0 0"));
  CHECK(f.s.clock_line(now + std::chrono::milliseconds(40)).empty());  // same picture
}

TEST(session_clock_survives_other_ext_lines)
{
  // xineliboutput's EXTSUBSIZE is not the answer to EXT
  Fixture f;
  f.s.handle_line("EXT CLOCK PACE");
  f.s.handle_line("EXTSUBSIZE 720 576");
  CHECK(f.s.clock_on());
  f.s.handle_line("EXT");  // nothing enabled
  CHECK(!f.s.clock_on());
}

TEST(session_limits_impossible_values)
{
  Fixture f;
  // a FLUSH for data that never comes, with a timeout of weeks: the control
  // connection stood still for that long
  auto t0 = std::chrono::steady_clock::now();
  f.s.handle_line("TOKEN 7");
  f.s.handle_line("FLUSH 2147483647 999999 0");
  CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
  CHECK_EQ(f.sent.back(), std::string("RESULT 7 0"));
  f.s.handle_line("FLUSH -2147483648 999999 0");
  // trick speeds: VDR's are 63 at most
  f.s.handle_line("TRICKSPEED -2147483648");
  CHECK_EQ(f.player.speed, 64.0);
  f.s.handle_line("TRICKSPEED 2147483647");
  CHECK_EQ(f.player.speed, 1.0 / 64);
  f.s.handle_line("TRICKSPEED -12");
  CHECK_EQ(f.player.speed, 12.0);
}
