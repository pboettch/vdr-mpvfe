// SPDX-License-Identifier: GPL-2.0-or-later
#include "minitest.h"
#include "ts_psi.h"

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
