// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "ts_psi.h"
#include "ts_retime.h"

#include <string>

using namespace vdrfe;

namespace {

std::vector<uint8_t> packet_from_hex(const std::string &hex)
{
  std::vector<uint8_t> p(188, 0xff);
  for (size_t i = 0; i + 1 < hex.size() && i / 2 < 188; i += 2)
    p[i / 2] = uint8_t(std::stoi(hex.substr(i, 2), nullptr, 16));
  return p;
}

// PAT + PMT as captured from a VDR 2.6 / xineliboutput 2.3 server
// (H.264 video, E-AC-3 audio "fra", DVB subtitles).
const char *kPat = "474000190000b00d8008c100000084e084e7018b94";
const char *kPmt = "474084190002b02f0084c10000e2d0f0001be2d0f00006e2daf0097a01000a046672"
                   "610006e2eef00a59086672612400010001acf751d6";

std::vector<uint8_t> pes_start(int pid)
{
  std::vector<uint8_t> p(188, 0xff);
  p[0] = 0x47;
  p[1] = uint8_t(0x40 | (pid >> 8));
  p[2] = uint8_t(pid);
  p[3] = 0x10;
  p[4] = 0; p[5] = 0; p[6] = 1; p[7] = 0xbd;
  return p;
}

} // namespace

TEST(classify)
{
  const uint8_t ts[] = {0x47, 0, 0};
  const uint8_t pes[] = {0, 0, 1, 0xe0};
  const uint8_t junk[] = {1, 2, 3};
  CHECK(classify_payload(ts, 3) == PayloadKind::TransportStream);
  CHECK(classify_payload(pes, 4) == PayloadKind::Pes);
  CHECK(classify_payload(junk, 3) == PayloadKind::Unknown);
}

TEST(psi_cache_from_real_capture)
{
  TsPsiCache c;
  auto pat = packet_from_hex(kPat), pmt = packet_from_hex(kPmt);
  std::vector<uint8_t> buf(pat);
  buf.insert(buf.end(), pmt.begin(), pmt.end());
  CHECK(c.psi().empty());
  c.feed(buf.data(), buf.size());
  CHECK_EQ(c.pmt_pid(), 0x84);
  auto psi = c.psi();
  CHECK_EQ(psi.size(), size_t(376));
  CHECK(psi == buf);
  const auto &es = c.streams();
  CHECK_EQ(es.size(), size_t(3));
  CHECK_EQ(es[0].pid, 0x2d0);
  CHECK(es[0].is_video());
  CHECK_EQ(es[1].pid, 0x2da);
  CHECK_EQ(es[1].stream_type, 0x87);  // E-AC-3 via descriptor 0x7a
  CHECK(es[1].is_audio());
  CHECK(!es[2].is_audio());           // subtitles
}

TEST(psi_pmt_without_an_end_does_not_grow)
{
  // Packets of the PMT PID that never start a new section: all of them were
  // kept, and then sent to mpv in front of every new stream.
  TsPsiCache c;
  auto pat = packet_from_hex(kPat);
  auto start = packet_from_hex("474084190002b1900084c10000e2d0f000");  // section of 400 bytes
  auto more = packet_from_hex("47008419");
  c.feed(pat.data(), 188);
  c.feed(start.data(), 188);
  for (int i = 0; i < 10000; i++)
    c.feed(more.data(), 188);
  c.feed(start.data(), 188);
  CHECK(c.psi().size() <= size_t(33 * 188));
  // a PMT of three packets is still taken, when the next one starts
  c.feed(more.data(), 188);
  c.feed(more.data(), 188);
  c.feed(start.data(), 188);
  CHECK_EQ(c.psi().size(), size_t(4 * 188));
}

TEST(psi_tracks_active_audio_pid)
{
  TsPsiCache c;
  auto pat = packet_from_hex(kPat), pmt = packet_from_hex(kPmt);
  c.feed(pat.data(), 188);
  c.feed(pmt.data(), 188);
  CHECK_EQ(c.active_audio_pid(), -1);
  auto v = pes_start(0x2d0);
  c.feed(v.data(), 188);
  CHECK_EQ(c.active_audio_pid(), -1);
  auto a = pes_start(0x2da);
  c.feed(a.data(), 188);
  CHECK_EQ(c.active_audio_pid(), 0x2da);
  c.clear();
  CHECK(c.psi().empty());
  CHECK_EQ(c.active_audio_pid(), -1);
}

TEST(first_pts_in_ts_packets)
{
  // PAT, then a video PES start behind an adaptation field
  std::vector<uint8_t> v = packet_from_hex(kPat);
  std::vector<uint8_t> video(188, 0xff);
  const uint8_t h[] = {0x47, 0x41, 0x00, 0x30, 7, 0x50, 0, 0, 0, 0, 0, 0,
                       0, 0, 1, 0xe0, 0, 0, 0x80, 0x80, 5};
  std::copy(std::begin(h), std::end(h), video.begin());
  TsRetimer::write_ts(&video[21], 2, 3242855324);
  v.insert(v.end(), video.begin(), video.end());
  CHECK_EQ(first_pts(v.data(), v.size(), true), int64_t(3242855324));
  // the PES header without the PTS flag: nothing
  video[19] = 0x00;
  CHECK_EQ(first_pts(video.data(), video.size(), true), int64_t(-1));
  // a start code in a packet without the payload unit start bit is no header
  video[19] = 0x80;
  video[1]  = 0x01;
  CHECK_EQ(first_pts(video.data(), video.size(), true), int64_t(-1));
}

TEST(first_pts_in_pes_stream)
{
  // MPEG-2 pack header, a padding PES, then MPEG audio with a PTS above 2^32
  std::vector<uint8_t> v = {0, 0, 1, 0xba, 0x44, 0, 4, 0, 4, 1, 1, 0x89, 0xc3, 0xf8,
                            0, 0, 1, 0xbe, 0, 2, 0xff, 0xff,
                            0, 0, 1, 0xc0, 0, 8, 0x80, 0x80, 5, 0, 0, 0, 0, 0};
  TsRetimer::write_ts(&v[31], 2, (int64_t(1) << 32) + 5);
  CHECK_EQ(first_pts(v.data(), v.size(), false), (int64_t(1) << 32) + 5);
  CHECK_EQ(first_pts(v.data(), 30, false), int64_t(-1));  // header cut off
}
